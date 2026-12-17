#!/usr/bin/env python3
"""Check physical replication over loopback with only the native dsadb CLI."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
from pathlib import Path
import socket
import subprocess
import tempfile
import threading
import time


def reserve_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def eventually(fn, expected, description, timeout=15):
    deadline = time.monotonic() + timeout
    while True:
        actual = fn()
        if actual == expected:
            return
        if time.monotonic() >= deadline:
            raise AssertionError(f"{description}: expected {expected!r}, got {actual!r}")
        time.sleep(0.05)


class Peer:
    def __init__(self, binary, port, process):
        self.binary = binary
        self.port = port
        self.process = process

    def crash(self):
        """End this disposable test peer with no graceful shutdown."""
        self.process.kill()
        if self.process.wait(timeout=5) >= 0:
            raise AssertionError("expected the peer to exit from a signal")

    @property
    def conninfo(self):
        return f"host=127.0.0.1 port={self.port} user=dsadb application_name=tcp_smoke"

    def run(self, sql, *, user="dsadb"):
        if self.process.poll() is not None:
            raise AssertionError(f"server on loopback port {self.port} exited unexpectedly")
        return subprocess.run(
            [self.binary, "-X", "-At", "-h", "127.0.0.1", "-p", str(self.port),
             "-U", user, "-d", "db", "-c", sql],
            capture_output=True, text=True, timeout=5,
        )

    def query(self, sql, *, user="dsadb"):
        result = self.run(sql, user=user)
        if result.returncode:
            raise AssertionError(f"{sql}: {result.stderr.strip()}")
        return result.stdout.strip()


@contextmanager
def serve(binary, directory, *, upstream=None):
    port = reserve_port()
    while upstream is not None and port == upstream.port:
        port = reserve_port()
    command = [binary, "--database", str(directory), "--serve", "--host", "127.0.0.1",
               "--port", str(port), "--no-socket"]
    if upstream is not None:
        command += ["--replica-of", upstream.conninfo]
    with tempfile.TemporaryFile(mode="w+t", encoding="utf-8") as log:
        proc = subprocess.Popen(command, stdout=log, stderr=log)
        peer = Peer(binary, port, proc)
        try:
            def accepts():
                if proc.poll() is not None:
                    raise AssertionError(f"server exited during startup ({proc.returncode})")
                try:
                    with socket.create_connection(("127.0.0.1", port), timeout=0.15):
                        return True
                except OSError:
                    return False

            eventually(accepts, True, "server startup")
            yield peer
        except Exception as exc:
            log.seek(0)
            details = log.read()
            if details:
                raise RuntimeError(f"Server log for {directory.name}:\n{details}") from exc
            raise
        finally:
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait(timeout=5)
                    raise AssertionError(f"server {directory.name} did not terminate")


def rows(peer):
    return peer.query("SELECT id,v FROM tracked ORDER BY id")


def wait_rows(peer, expected, label):
    eventually(lambda: rows(peer), expected, label)


def exercise(binary, root):
    main = root / "primary"
    standby = root / "standby"
    with serve(binary, main) as primary:
        primary.query("CREATE TABLE tracked (id INTEGER PRIMARY KEY, v INTEGER NOT NULL)")
        primary.query("INSERT INTO tracked VALUES (1,10),(2,20)")
        with serve(binary, standby, upstream=primary) as replica:
            wait_rows(replica, "1|10\n2|20", "base backup rows")
            assert replica.query("SELECT pg_is_in_recovery()").lower() in ("t", "true")
            rejected = replica.run("UPDATE tracked SET v=99 WHERE id=1")
            assert rejected.returncode and "read-only" in rejected.stderr.lower(), rejected.stderr

            primary.query("BEGIN; UPDATE tracked SET v=999; ROLLBACK")
            primary.query("CREATE TABLE vertex(id INTEGER PRIMARY KEY)")
            primary.query("CREATE TABLE edge(id INTEGER PRIMARY KEY, src INTEGER, dst INTEGER)")
            primary.query(
                "CREATE PROPERTY GRAPH topology VERTEX TABLES (vertex KEY (id)) "
                "EDGE TABLES (edge KEY (id) SOURCE KEY (src) REFERENCES vertex (id) "
                "DESTINATION KEY (dst) REFERENCES vertex (id))"
            )
            primary.query("BEGIN; UPDATE tracked SET v=11 WHERE id=1; INSERT INTO tracked VALUES(3,30); COMMIT")
            lsn = primary.query("SELECT pg_current_wal_lsn()")
            eventually(lambda: replica.query("SELECT pg_last_wal_replay_lsn()"), lsn,
                       "committed WAL replay")
            wait_rows(replica, "1|11\n2|20\n3|30", "streamed transaction rows")

        primary.query("BEGIN; DELETE FROM tracked WHERE id=2; INSERT INTO tracked VALUES (4,40); COMMIT")
        with serve(binary, standby, upstream=primary) as replica:
            wait_rows(replica, "1|11\n3|30\n4|40", "catch-up after standby restart")
            assert replica.query("SELECT pg_promote()").lower() in ("t", "true")
            eventually(lambda: replica.query("SELECT pg_is_in_recovery()").lower() in ("f", "false"),
                       True, "standby promotion")
            blocked = replica.run("DROP TABLE vertex")
            assert blocked.returncode and "property graph" in blocked.stderr.lower(), blocked.stderr
            replica.query("INSERT INTO tracked VALUES (5,50)")
            assert rows(replica) == "1|11\n3|30\n4|40\n5|50"
            assert rows(primary) == "1|11\n3|30\n4|40"
            replica.crash()

    with serve(binary, standby) as promoted:
        assert promoted.query("SELECT pg_is_in_recovery()").lower() in ("f", "false")
        assert rows(promoted) == "1|11\n3|30\n4|40\n5|50"
        blocked = promoted.run("DROP TABLE vertex")
        assert blocked.returncode and "property graph" in blocked.stderr.lower(), blocked.stderr
        promoted.query("DROP PROPERTY GRAPH topology")
        promoted.query("DROP TABLE vertex")



def exercise_rewind(binary, root):
    """Fork disposable stores, then explicitly rewind and rejoin the former primary."""
    old, new = root / "rewind-old", root / "rewind-new"
    graph = ("CREATE PROPERTY GRAPH {} VERTEX TABLES "
             "(vertex KEY (id) LABEL node PROPERTIES (nickname AS name), "
             "place KEY (id) LABEL loc PROPERTIES (city)) "
             "EDGE TABLES (edge KEY (id) SOURCE KEY (src) REFERENCES vertex (id) "
             "DESTINATION KEY (dst) REFERENCES vertex (id) LABEL linked, "
             "visit KEY (id) SOURCE KEY (src) REFERENCES vertex (id) "
             "DESTINATION KEY (dst) REFERENCES place (id) LABEL visited PROPERTIES (distance))")
    graph_sql = ("SELECT src, edge_id, dst FROM GRAPH_TABLE(fresh_graph "
                 "MATCH (a IS node)-[e IS visited]->(b IS loc) "
                 "COLUMNS (a.id AS src, e.id AS edge_id, b.id AS dst))")
    property_sql = ("SELECT source_name, km, city_name FROM GRAPH_TABLE(fresh_graph "
                    "MATCH (a IS node)-[e IS visited]->(b IS loc) "
                    "COLUMNS (a.name AS source_name, e.distance AS km, b.city AS city_name))")
    with serve(binary, old) as primary:
        primary.query("CREATE TABLE tracked (id INTEGER PRIMARY KEY, v INTEGER NOT NULL)")
        primary.query("INSERT INTO tracked VALUES (1,10),(2,20)")
        primary.query("CREATE TABLE vertex(id INTEGER PRIMARY KEY, nickname TEXT)")
        primary.query("CREATE TABLE edge(id INTEGER PRIMARY KEY, src INTEGER, dst INTEGER)")
        primary.query("CREATE TABLE place(id INTEGER PRIMARY KEY, city TEXT)")
        primary.query(
            "CREATE TABLE visit(id INTEGER PRIMARY KEY, src INTEGER, dst INTEGER, distance INTEGER)"
        )
        primary.query("INSERT INTO vertex VALUES (1,'Ari')")
        primary.query("INSERT INTO place VALUES (2,'Lecce')")
        primary.query("INSERT INTO edge VALUES (5,1,1)")
        primary.query("INSERT INTO visit VALUES (8,1,2,47)")
        with serve(binary, new, upstream=primary) as replica:
            wait_rows(replica, "1|10\n2|20", "replica at the fork")
            fork = primary.query("SELECT pg_current_wal_lsn()")
            eventually(lambda: replica.query("SELECT pg_last_wal_replay_lsn()"),
                       fork, "catalog DDL replayed at the fork")
        primary.query("UPDATE tracked SET v=99 WHERE id=1")
        primary.query("INSERT INTO tracked VALUES(11,110)")
        primary.query(graph.format("stale_graph"))
        assert rows(primary) == "1|99\n2|20\n11|110"

    with serve(binary, new, upstream=primary) as promoted:
        assert promoted.query("SELECT pg_promote()").lower() in ("t", "true")
        eventually(lambda: promoted.query("SELECT pg_is_in_recovery()").lower() in ("f", "false"),
                   True, "promotion at the fork")
        promoted.query("INSERT INTO tracked VALUES(12,120)")
        promoted.query(graph.format("fresh_graph"))
        assert promoted.query(graph_sql) == "1|8|2"
        assert promoted.query(property_sql) == "Ari|47|Lecce"
        wait_rows(promoted, "1|10\n2|20\n12|120", "new branch rows")
        cmd = [binary, "--database", str(old), "--rewind-from", promoted.conninfo]
        first = subprocess.run(cmd, capture_output=True, text=True, timeout=30)
        assert first.returncode == 0 and "rewound from serial" in first.stderr, first.stderr
        for metadata in ("dsadb.identity", "dsadb.history"):
            assert (old / metadata).read_bytes() == (new / metadata).read_bytes(), metadata
        second = subprocess.run(cmd, capture_output=True, text=True, timeout=30)
        assert second.returncode == 0 and "already" in second.stderr, second.stderr
        with serve(binary, old, upstream=promoted) as rejoined:
            assert rejoined.query("SELECT pg_is_in_recovery()").lower() in ("t", "true")
            wait_rows(rejoined, "1|10\n2|20\n12|120", "rewound row set")
            assert rejoined.query(graph_sql) == "1|8|2"
            assert rejoined.query(property_sql) == "Ari|47|Lecce"
            promoted.query("INSERT INTO tracked VALUES(13,130)")
            wait_rows(rejoined, "1|10\n2|20\n12|120\n13|130", "streaming after rejoin")

    with serve(binary, old, upstream=promoted) as rejoined:
        assert rejoined.query("SELECT pg_promote()").lower() in ("t", "true")
        eventually(lambda: rejoined.query("SELECT pg_is_in_recovery()").lower() in ("f", "false"),
                   True, "promotion of the rewound fixture")
        absent = rejoined.run("DROP PROPERTY GRAPH stale_graph")
        assert absent.returncode and "unknown property graph" in absent.stderr.lower(), absent.stderr
        blocked = rejoined.run("DROP TABLE place")
        assert blocked.returncode and "property graph" in blocked.stderr.lower(), blocked.stderr
        rejoined.query("CREATE ROLE gallery LOGIN")
        rejoined.query("CREATE ROLE graph_keys LOGIN")
        for table, columns in (("vertex", "id"), ("place", "id"), ("visit", "id,src,dst")):
            rejoined.query(f"GRANT SELECT ({columns}) ON {table} TO graph_keys")
        assert rejoined.query(graph_sql, user="graph_keys") == "1|8|2"
        denied = rejoined.run(property_sql, user="graph_keys")
        assert denied.returncode and "permission denied" in denied.stderr.lower(), denied.stderr
        blocked_property = rejoined.run("ALTER TABLE place DROP COLUMN city")
        assert blocked_property.returncode and "property graph" in blocked_property.stderr.lower()
        for table in ("vertex", "place", "visit"):
            rejoined.query("GRANT SELECT ON " + table + " TO gallery")
        rejoined.query("ALTER TABLE place ENABLE ROW LEVEL SECURITY")
        rejoined.query("CREATE POLICY visible_place ON place TO gallery USING (id=1)")
        assert rejoined.query(graph_sql, user="gallery") == ""
        assert rejoined.query(property_sql, user="gallery") == ""
        rejoined.query("CREATE UNIQUE INDEX tracked_v_expr ON tracked ((v+1))")

    # A logical backup of the recovered store must be independent of
    # both the old physical history and the current TCP process.
    dumped = subprocess.run([binary, "--database", str(old), "--dump"],
                            capture_output=True, timeout=30)
    assert dumped.returncode == 0, dumped.stderr.decode(errors="replace")
    backup, restored = root / "rewind-logical.sql", root / "rewind-restored"
    command = [binary, "--database", str(old), "--dump-to", str(backup)]
    published = subprocess.run(command, capture_output=True, timeout=30)
    assert published.returncode == 0, published.stderr.decode(errors="replace")
    assert backup.read_bytes() == dumped.stdout
    duplicate = subprocess.run(command, capture_output=True, timeout=30)
    assert duplicate.returncode != 0 and backup.read_bytes() == dumped.stdout

    def restore(directory, script):
        return subprocess.run([binary, "--database", str(directory), "-1",
                               "-v", "ON_ERROR_STOP=1", "-f", str(script)],
                              capture_output=True, text=True, timeout=30)

    loaded = restore(restored, backup)
    assert loaded.returncode == 0, loaded.stderr
    with serve(binary, restored) as imported:
        assert rows(imported) == "1|10\n2|20\n12|120\n13|130"
        assert imported.query(graph_sql) == "1|8|2"
        assert imported.query(graph_sql, user="gallery") == ""
        assert imported.query(property_sql) == "Ari|47|Lecce"
        assert imported.query(property_sql, user="gallery") == ""
        denied = imported.run(property_sql, user="graph_keys")
        assert denied.returncode and "permission denied" in denied.stderr.lower(), denied.stderr
        expression_probe = "SELECT id FROM tracked WHERE v+1=121"
        assert imported.query(expression_probe) == "12"
        assert "tracked_v_expr" in imported.query("EXPLAIN " + expression_probe)
        conflict = imported.run("INSERT INTO tracked VALUES (99,120)")
        assert conflict.returncode and "tracked_v_expr" in conflict.stderr, conflict.stderr
        absent = imported.run("DROP PROPERTY GRAPH stale_graph")
        assert absent.returncode and "unknown property graph" in absent.stderr.lower(), absent.stderr
        blocked = imported.run("DROP TABLE place")
        assert blocked.returncode and "property graph" in blocked.stderr.lower(), blocked.stderr
        imported.query("DROP PROPERTY GRAPH fresh_graph")
        imported.query("DROP TABLE place")

    # A failure near the end must not leave the earlier rows and catalog
    # already committed. This uses the documented transactional CLI mode.
    broken = root / "rewind-logical-broken.sql"
    broken.write_bytes(backup.read_bytes() + b"\nSELECT 1 / 0;\n")
    aborted = root / "rewind-aborted"
    failed = restore(aborted, broken)
    assert failed.returncode != 0 and "division by zero" in failed.stderr.lower(), failed.stderr
    with serve(binary, aborted) as empty:
        assert empty.query("SELECT COUNT(*) FROM information_schema.tables "
                           "WHERE table_name = 'tracked'") == "0"
        assert empty.query("SELECT COUNT(*) FROM information_schema.indexes "
                           "WHERE index_name = 'tracked_v_expr'") == "0"
        absent = empty.run("DROP PROPERTY GRAPH fresh_graph")
        assert absent.returncode and "unknown property graph" in absent.stderr.lower(), absent.stderr


def exercise_expression_wal(binary, root):
    """Build and populate a new indexed table atomically over TCP."""
    primary_dir, replica_dir = root / "expr-primary", root / "expr-replica"
    script = root / "expr-transaction.sql"
    script.write_text(
        "CREATE TABLE expr(k INTEGER PRIMARY KEY, v INTEGER NOT NULL);\n"
        "SAVEPOINT discard_index;\n"
        "CREATE INDEX expr_discard ON expr ((v*3));\n"
        "ROLLBACK TO discard_index; RELEASE discard_index;\n"
        "CREATE UNIQUE INDEX expr_plus ON expr ((v+1));\n"
        "CREATE INDEX expr_double ON expr ((v*2));\n"
        "INSERT INTO expr VALUES (1,10),(2,20);\n",
        encoding="utf-8",
    )
    probe = "SELECT k FROM expr WHERE v+1=21"
    with serve(binary, primary_dir) as primary:
        primary.query("CREATE TABLE anchor(k INTEGER PRIMARY KEY)")
        with serve(binary, replica_dir, upstream=primary) as replica:
            proc = subprocess.run(
                [binary, "-h", "127.0.0.1", "-p", str(primary.port), "-U", "dsadb",
                 "-d", "db", "-X", "-1", "-v", "ON_ERROR_STOP=1", "-f", str(script)],
                capture_output=True, text=True, timeout=30,
            )
            assert proc.returncode == 0, proc.stderr
            lsn = primary.query("SELECT pg_current_wal_lsn()")
            eventually(lambda: replica.query("SELECT pg_last_wal_replay_lsn()"), lsn,
                       "new table, expression indexes and rows applied together")
            assert replica.query("SELECT k,v FROM expr ORDER BY k") == "1|10\n2|20"
            assert replica.query(probe) == "2"
            assert "expr_plus" in replica.query("EXPLAIN " + probe)
            assert replica.query("SELECT k FROM expr WHERE v*2=20") == "1"
            assert replica.query("SELECT COUNT(*) FROM information_schema.indexes "
                                 "WHERE index_name = 'expr_discard'") == "0"
            conflict = primary.run("INSERT INTO expr VALUES(3,10)")
            assert conflict.returncode and "expr_plus" in conflict.stderr, conflict.stderr
    with serve(binary, replica_dir) as reopened:
        assert reopened.query("SELECT k,v FROM expr ORDER BY k") == "1|10\n2|20"
        assert reopened.query(probe) == "2"
        assert "expr_plus" in reopened.query("EXPLAIN " + probe)


def exercise_concurrent_replay(binary, root):
    """Readers in separate native clients observe only committed prefixes."""
    primary_dir, replica_dir = root / "race-primary", root / "race-replica"
    batches = 12
    probe = (
        "SELECT COUNT(*), SUM(debit), "
        "(SELECT COUNT(*) FROM credits), (SELECT SUM(credit) FROM credits) "
        "FROM debits"
    )

    def expected(prefix):
        # The input value is the cube of the sequence number, not a row ID.
        weighted_prefix = (prefix * (prefix + 1) // 2) ** 2
        return f"{prefix + 1}|{weighted_prefix}|{prefix + 1}|{-weighted_prefix}"

    committed = {expected(n): n for n in range(batches + 1)}
    exact = "\n".join(f"{n}|{n ** 3}|{-n ** 3}" for n in range(batches + 1))
    row_probe = ("SELECT debits.id, debit, credit FROM debits "
                 "JOIN credits ON debits.id = credits.id ORDER BY debits.id")
    with serve(binary, primary_dir) as primary:
        primary.query(
            "CREATE TABLE debits(id INTEGER PRIMARY KEY, debit INTEGER NOT NULL);"
            "CREATE TABLE credits(id INTEGER PRIMARY KEY, credit INTEGER NOT NULL);"
            "INSERT INTO debits VALUES(0,0); INSERT INTO credits VALUES(0,0);"
        )
        with serve(binary, replica_dir, upstream=primary) as replica:
            eventually(lambda: replica.query(probe), expected(0), "initial ledger")
            first_commit = threading.Event()
            active_reads = [threading.Event() for _ in range(3)]
            cancel_readers = threading.Event()

            def read_series(peer, active):
                # Capture a genuine sample while the writer is running and
                # explicitly release the writer only after the first commit
                # is visible. No assertion depends on seeing every LSN.
                assert first_commit.wait(timeout=20), "writer did not commit"
                eventually(lambda: peer.query(probe), expected(1), "first commit visible")
                active.set()
                last = 1
                deadline = time.monotonic() + 20
                while time.monotonic() < deadline:
                    current = peer.query(probe)
                    assert current in committed, f"partial or rolled-back commit: {current!r}"
                    assert committed[current] >= last, f"replay went backward: {current!r}"
                    last = committed[current]
                    if last == batches:
                        return
                    if cancel_readers.wait(0.01):
                        return
                raise AssertionError(f"reader stopped at {last}, expected {batches}")

            with ThreadPoolExecutor(max_workers=3) as pool:
                readers = [pool.submit(read_series, peer, event) for peer, event in
                           zip((primary, replica, replica), active_reads)]
                try:
                    for n in range(1, batches + 1):
                        value = n ** 3
                        primary.query(
                            "BEGIN; SAVEPOINT ignored; "
                            f"INSERT INTO debits VALUES({1000 + n},999999); "
                            "ROLLBACK TO ignored; RELEASE ignored; "
                            f"INSERT INTO debits VALUES({n},{value}); "
                            f"INSERT INTO credits VALUES({n},{-value}); COMMIT;"
                        )
                        if n == 1:
                            first_commit.set()
                            for active in active_reads:
                                assert active.wait(20), "reader did not observe the first commit"
                        if n % 3 == 0:
                            primary.query("BEGIN; UPDATE credits SET credit=999999; ROLLBACK")
                    for reader in readers:
                        reader.result(timeout=23)
                finally:
                    first_commit.set()
                    cancel_readers.set()

            lsn = primary.query("SELECT pg_current_wal_lsn()")
            eventually(lambda: replica.query("SELECT pg_last_wal_replay_lsn()"),
                       lsn, "replica at ledger high water")
            assert replica.query(probe) == expected(batches)
            assert replica.query(row_probe) == exact
            assert primary.query(row_probe) == exact

    with serve(binary, replica_dir) as reopened:
        assert reopened.query(probe) == expected(batches)
        assert reopened.query(row_probe) == exact


def exercise_constraint_wal(binary, root):
    """Late ordinary indexes and foreign keys retain chronological WAL."""
    primary_dir, replica_dir = root / "constraints-main", root / "constraints-copy"
    transaction = root / "late-constraints.sql"
    transaction.write_text(
        "CREATE TABLE a_child(id INTEGER PRIMARY KEY, b INTEGER, a INTEGER);\n"
        "CREATE TABLE z_parent(id INTEGER PRIMARY KEY, a INTEGER, b INTEGER);\n"
        "INSERT INTO z_parent VALUES (1,21,31),(2,22,32),(3,21,31);\n"
        "INSERT INTO a_child VALUES (1,31,21),(2,32,22),(3,99,49);\n"
        "DELETE FROM z_parent WHERE id=3; DELETE FROM a_child WHERE id=3;\n"
        "CREATE UNIQUE INDEX restored_key ON z_parent(a,b);\n"
        "SAVEPOINT discard_fk;\n"
        "ALTER TABLE a_child ADD CONSTRAINT dropped_fk FOREIGN KEY(b,a) "
        "REFERENCES z_parent(b,a);\n"
        "ROLLBACK TO discard_fk; RELEASE discard_fk;\n"
        "ALTER TABLE a_child ADD CONSTRAINT restored_fk FOREIGN KEY(b,a) "
        "REFERENCES z_parent(b,a) MATCH FULL ON DELETE CASCADE;\n"
        "INSERT INTO a_child VALUES (4,31,21),(5,NULL,NULL);\n",
        encoding="utf-8",
    )
    rejected_sql = root / "rejected-constraint.sql"
    rejected_sql.write_text(
        "CREATE TABLE rejected_child(id INTEGER PRIMARY KEY, b INTEGER, a INTEGER);\n"
        "INSERT INTO rejected_child VALUES(1,99,88);\n"
        "ALTER TABLE rejected_child ADD CONSTRAINT bad_fk FOREIGN KEY(b,a) "
        "REFERENCES z_parent(b,a);\n",
        encoding="utf-8",
    )
    index_query = (
        "SELECT column_name, is_unique FROM information_schema.indexes "
        "WHERE table_name = 'z_parent' AND index_name = 'restored_key' ORDER BY ordinal_position"
    )
    fk_query = (
        "SELECT constraint_name FROM information_schema.table_constraints "
        "WHERE table_name = 'a_child' AND constraint_type = 'FOREIGN KEY' "
        "ORDER BY constraint_name"
    )
    child_query = "SELECT id,b,a FROM a_child ORDER BY id"
    rejected_query = (
        "SELECT COUNT(*) FROM information_schema.tables "
        "WHERE table_name = 'rejected_child'"
    )

    def run_script(peer, script):
        return subprocess.run(
            [binary, "-h", "127.0.0.1", "-p", str(peer.port), "-U", "dsadb",
             "-d", "db", "-X", "-1", "-v", "ON_ERROR_STOP=1",
             "-v", "VERBOSITY=verbose", "-f", str(script)],
            capture_output=True, text=True, timeout=30,
        )

    def check_schema(peer):
        assert peer.query(index_query) == "a|YES\nb|YES"
        assert peer.query(fk_query) == "restored_fk"
        assert peer.query(rejected_query) == "0"

    with serve(binary, primary_dir) as primary:
        primary.query("CREATE TABLE anchor(k INTEGER PRIMARY KEY)")
        with serve(binary, replica_dir, upstream=primary) as replica:
            proc = run_script(primary, transaction)
            assert proc.returncode == 0, proc.stderr
            lsn = primary.query("SELECT pg_current_wal_lsn()")
            eventually(lambda: replica.query("SELECT pg_last_wal_replay_lsn()"), lsn,
                       "atomic late constraints streamed to standby")
            assert replica.query(child_query) == primary.query(child_query) == "1|31|21\n2|32|22\n4|31|21\n5||"
            check_schema(replica)
            failed = run_script(primary, rejected_sql)
            assert failed.returncode and "23503" in failed.stderr, failed.stderr
            assert primary.query(rejected_query) == "0"
            assert primary.query("SELECT pg_current_wal_lsn()") == lsn

            # Promote only after the source fixture is stopped (below).
            check_schema(primary)

    with serve(binary, replica_dir, upstream=primary) as promoted:
        assert promoted.query("SELECT pg_promote()").lower() in ("t", "true")
        eventually(lambda: promoted.query("SELECT pg_is_in_recovery()").lower() in ("f", "false"),
                   True, "promote the constraint-WAL fixture")
        check_schema(promoted)
        duplicate = promoted.run("INSERT INTO z_parent VALUES(6,21,31)")
        assert duplicate.returncode and "restored_key" in duplicate.stderr, duplicate.stderr
        for insert in ("VALUES(7,88,99)", "VALUES(7,NULL,21)"):
            bad = promoted.run("INSERT INTO a_child " + insert)
            assert bad.returncode and "restored_fk" in bad.stderr, bad.stderr
        promoted.query("DELETE FROM z_parent WHERE id=1")
        assert promoted.query(child_query) == "2|32|22\n5||"
        promoted.crash()

    with serve(binary, replica_dir) as reopened:
        check_schema(reopened)
        assert reopened.query(child_query) == "2|32|22\n5||"


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("dsadb", type=lambda p: str(Path(p).resolve()))
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="dsadb-tcp-") as home:
        exercise(args.dsadb, Path(home))
        exercise_rewind(args.dsadb, Path(home))
        exercise_expression_wal(args.dsadb, Path(home))
        exercise_concurrent_replay(args.dsadb, Path(home))
        exercise_constraint_wal(args.dsadb, Path(home))
    print("TCP replication smoke passed: base backup, read-only guard, committed replay, "
          "standby restart/catch-up, graph dependency replay, promotion, crash recovery, "
          "diverged-primary rewind/rejoin, logical restore, transactional expression-index replay, "
          "concurrent commit-prefix visibility, and chronological constraint replay")
