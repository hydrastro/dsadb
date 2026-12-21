#!/usr/bin/env python3
"""The server with engine threads (--engine-threads): copies of the
database that answer reads, kept current by the primary's changes.

With every read that can go sent to them (--engine-min-us 0): a corpus
of queries answers the same on them as on the server's own engine (a
transaction block keeps a statement there), over the simple protocol and
the extended one, text and binary; the session's state goes with each
statement (time zones, the search path, a user under row security,
date and interval styles); every write is seen by the next read, from
any connection; temporary tables, sequences, set_config, advisory locks,
the server's own views and errors stay with the server's engine; schema
changes, VACUUM and a restart reach the copies; a statement running on
one is cancelled. Under a threshold (--engine-min-us, 50 by default)
quick reads stay with the server's engine and slow ones go. pgbench, when installed, runs its
read-only script in each protocol mode without a failure.

Usage: engine_threads.py DSADB_BINARY
"""

import os
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time

CHECKS = [0]


def check(got, want, context):
    CHECKS[0] += 1
    assert got == want, (context, got, want)


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


class Server:
    def __init__(self, program, directory, extra):
        self.port = free_port()
        self.proc = subprocess.Popen(
            [program, "--database", directory, "--serve", "--host", "127.0.0.1", "--port", str(self.port),
             "--no-socket"] + extra,
            stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        for _ in range(400):
            try:
                socket.create_connection(("127.0.0.1", self.port), timeout=0.2).close()
                return
            except OSError:
                time.sleep(0.05)
        raise RuntimeError("the server did not start")

    def dsn(self):
        return "host=127.0.0.1 port=%d user=dsadb dbname=db" % self.port

    def stop(self):
        self.proc.terminate()
        _, err = self.proc.communicate(timeout=60)
        return self.proc.returncode, err.decode(errors="replace")


def counts(c):
    return (int(c.execute("SHOW engine_statements").fetchone()[0]),
            int(c.execute("SHOW engine_fallbacks").fetchone()[0]))


SETUP = [
    "CREATE TABLE items (id INTEGER PRIMARY KEY, name TEXT, price DECIMAL(10,2), made TIMESTAMP, "
    "seen TIMESTAMP WITH TIME ZONE, tags TEXT, owner TEXT, ratio DOUBLE PRECISION, span INTERVAL, data JSONB)",
    "INSERT INTO items SELECT x, 'item ' || x, x * 1.25, TIMESTAMP '2024-01-01 00:00:00' + x * INTERVAL '7' HOUR, "
    "TIMESTAMPTZ '2024-03-30 22:00:00+00' + x * INTERVAL '1' HOUR, CASE WHEN x % 3 = 0 THEN 'red' ELSE 'blue' END, "
    "CASE WHEN x % 2 = 0 THEN 'ana' ELSE 'bob' END, x / 7.0, x * INTERVAL '90' MINUTE, "
    "jsonb_build_object('k', x, 'odd', x % 2 = 1) FROM generate_series(1, 400) AS g(x)",
    "CREATE TABLE orders (id INTEGER PRIMARY KEY, item INTEGER REFERENCES items (id), qty INTEGER)",
    "INSERT INTO orders SELECT x, x % 400 + 1, x % 9 FROM generate_series(1, 1200) AS g(x)",
    "CREATE VIEW totals AS SELECT i.tags, sum(o.qty * i.price) AS amount FROM orders o JOIN items i ON i.id = o.item "
    "GROUP BY i.tags",
    "CREATE SCHEMA other",
    "CREATE TABLE other.items (id INTEGER PRIMARY KEY, name TEXT)",
    "INSERT INTO other.items VALUES (1, 'the other one')",
    "CREATE SEQUENCE numbers",
    "CREATE ROLE reader",
    "GRANT SELECT ON items TO reader",
    "ALTER TABLE items ENABLE ROW LEVEL SECURITY",
    "CREATE POLICY mine ON items FOR SELECT TO reader USING (owner = 'ana')",
    "CREATE TABLE big (id INTEGER PRIMARY KEY)",
    "INSERT INTO big SELECT x FROM generate_series(1, 3000) AS g(x)",
    "CREATE TABLE counter (id INTEGER PRIMARY KEY, v INTEGER)",
    "INSERT INTO counter VALUES (1, 0)",
]

QUERIES = [
    "SELECT count(*), sum(price), min(made), max(seen) FROM items",
    "SELECT id, name, price FROM items WHERE id BETWEEN 10 AND 20 ORDER BY id",
    "SELECT tags, count(*), avg(ratio) FROM items GROUP BY tags ORDER BY tags",
    "SELECT * FROM totals ORDER BY tags",
    "SELECT i.name, sum(o.qty) FROM items i JOIN orders o ON o.item = i.id WHERE i.id < 30 GROUP BY i.name "
    "ORDER BY 2 DESC, 1 LIMIT 5",
    "SELECT id, rank() OVER (PARTITION BY tags ORDER BY price DESC) FROM items WHERE id < 25 ORDER BY id",
    "WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM r WHERE n < 50) SELECT sum(n) FROM r",
    "VALUES (1, 'one'), (2, 'two')",
    "TABLE other.items",
    "SELECT made, seen, seen AT TIME ZONE 'America/New_York', date_trunc('day', seen) FROM items "
    "WHERE id IN (1, 7, 49) ORDER BY id",
    "SELECT span, span * 2, made + span, justify_hours(span) FROM items WHERE id IN (3, 40) ORDER BY id",
    "SELECT data, data -> 'k', data ->> 'odd' FROM items WHERE id < 4 ORDER BY id",
    "SELECT to_char(made, 'YYYY-MM-DD HH24:MI'), extract(epoch FROM seen) FROM items WHERE id = 5",
    "SELECT current_setting('TimeZone'), current_user, session_user",
    "SELECT name FROM items WHERE name LIKE 'item 1_' ORDER BY name",
    "SELECT count(*) FROM items WHERE tags = 'red' AND price > 100",
    "SELECT string_agg(name, ',' ORDER BY id) FROM items WHERE id <= 5",
    "SELECT ARRAY[1, 2, 3], ARRAY['a', 'b'] || ARRAY['c']",
    "SELECT 1.5::float8 / 3, power(2, 10), 7 / 2, 7 % 3",
    "SELECT EXISTS (SELECT 1 FROM orders WHERE qty = 8), (SELECT max(id) FROM orders)",
]


def answers(c, query, params=None):
    """The rows, or the error's SQLSTATE."""
    import psycopg
    try:
        return ("rows", c.execute(query, params).fetchall())
    except psycopg.Error as e:
        return ("error", e.sqlstate)


def primary_answer(c, query, params=None):
    """The same, in a transaction block: the server's own engine."""
    import psycopg
    c.execute("BEGIN")
    try:
        got = answers(c, query, params)
    finally:
        try:
            c.execute("ROLLBACK")
        except psycopg.Error:
            pass
    return got


def same_answers(psycopg, server):
    with psycopg.connect(server.dsn(), autocommit=True) as c:
        before = counts(c)
        for query in QUERIES:
            check(answers(c, query), primary_answer(c, query), ("extended, text", query))
        with c.cursor(binary=True) as cur:
            for query in QUERIES[:8]:
                cur.execute(query)
                got = cur.fetchall()
                c.execute("BEGIN")
                cur.execute(query)
                want = cur.fetchall()
                c.execute("ROLLBACK")
                check(got, want, ("extended, binary", query))
        for params in ((5,), (77,), (399,)):
            query = "SELECT id, name, price, seen FROM items WHERE id = %s"
            check(answers(c, query, params), primary_answer(c, query, params), ("parameters", params))
        after = counts(c)
        check(after[0] - before[0] >= len(QUERIES) + 8 + 3, True, ("the engines answered", before, after))
    with psycopg.connect(server.dsn(), autocommit=True, cursor_factory=psycopg.ClientCursor) as c:
        for query in QUERIES:
            check(answers(c, query), primary_answer(c, query), ("simple protocol", query))


def session_state(psycopg, server):
    with psycopg.connect(server.dsn(), autocommit=True) as c:
        probes = [
            "SELECT seen, seen::text, date_trunc('day', seen), extract(hour FROM seen) FROM items WHERE id IN (1, 30) "
            "ORDER BY id",
            "SELECT name FROM items WHERE id = 1",
            "SELECT count(*), min(owner), max(owner) FROM items",
            "SELECT current_setting('TimeZone'), current_user",
            "SELECT span::text, made::text FROM items WHERE id = 7",
        ]
        settings = [
            [],
            ["SET TIME ZONE 'Asia/Kolkata'"],
            ["SET TIME ZONE INTERVAL '-03:30' HOUR TO MINUTE"],
            ["SET search_path TO other, public"],
            ["SET search_path TO public", "SET SESSION AUTHORIZATION reader"],
            ["SET IntervalStyle TO iso_8601"],
            ["SET DateStyle TO 'SQL, DMY'"],
            ["RESET ALL", "SET TIME ZONE 'UTC'"],
        ]
        for sets in settings:
            for s in sets:
                try:
                    c.execute(s)
                except psycopg.Error:
                    pass
            for query in probes:
                check(answers(c, query), primary_answer(c, query), ("session state", sets, query))
            if "SET SESSION AUTHORIZATION reader" in sets:
                check(answers(c, "SELECT current_user, count(*) FROM items"), ("rows", [("reader", 200)]),
                      "row security on an engine")
                c.execute("RESET SESSION AUTHORIZATION")


def read_your_writes(psycopg, server):
    with psycopg.connect(server.dsn(), autocommit=True) as w, \
            psycopg.connect(server.dsn(), autocommit=True) as r:
        for i in range(1, 301):
            w.execute("UPDATE counter SET v = %s WHERE id = 1", (i,))
            check(r.execute("SELECT v FROM counter WHERE id = 1").fetchone(), (i,), ("another connection", i))
            check(w.execute("SELECT v FROM counter").fetchone(), (i,), ("its own", i))
        errors = []
        stop = threading.Event()

        def writer(k):
            try:
                with psycopg.connect(server.dsn(), autocommit=True) as c:
                    for j in range(150):
                        c.execute("INSERT INTO big VALUES (%s)", (100000 + k * 1000 + j,))
                        got = c.execute("SELECT count(*) FROM big WHERE id = %s", (100000 + k * 1000 + j,))
                        if got.fetchone() != (1,):
                            errors.append(("missing", k, j))
            except Exception as e:
                errors.append(repr(e))

        def reader():
            try:
                with psycopg.connect(server.dsn(), autocommit=True) as c:
                    last = 0
                    while not stop.is_set():
                        n = c.execute("SELECT count(*) FROM big").fetchone()[0]
                        if n < last:
                            errors.append(("went back", last, n))
                        last = n
            except Exception as e:
                errors.append(repr(e))

        threads = [threading.Thread(target=writer, args=(k,)) for k in range(3)] + [threading.Thread(target=reader)]
        for t in threads:
            t.start()
        for t in threads[:3]:
            t.join()
        stop.set()
        threads[3].join()
        check(errors, [], "concurrent writers and readers")
        check(w.execute("SELECT count(*) FROM big").fetchone(), (3450,), "every write")


def stays_primary(psycopg, server):
    with psycopg.connect(server.dsn(), autocommit=True) as c:
        c.execute("CREATE TABLE shadowed (n INTEGER)")
        c.execute("INSERT INTO shadowed VALUES (1)")
        c.execute("CREATE TEMP TABLE shadowed (n INTEGER)")
        c.execute("INSERT INTO shadowed VALUES (2), (3)")
        check(c.execute("SELECT sum(n) FROM shadowed").fetchone(), (5,), "a temporary table")
        with psycopg.connect(server.dsn(), autocommit=True) as d:
            check(d.execute("SELECT sum(n) FROM shadowed").fetchone(), (1,), "another session: the table")
            before = counts(d)
            check(d.execute("SELECT nextval('numbers'), nextval('numbers')").fetchone(), (1, 2), "nextval")
            check(d.execute("SELECT currval('numbers')").fetchone(), (2,), "currval")
            d.execute("SELECT set_config('statement_timeout', '5000', false)")
            check(d.execute("SELECT current_setting('statement_timeout')").fetchone(), ("5s",), "set_config")
            d.execute("SELECT set_config('statement_timeout', '0', false)")
            check(d.execute("SELECT count(*) > 0 FROM pg_stat_activity").fetchone(), (True,), "pg_stat_activity")
            check(d.execute("SELECT pg_try_advisory_lock(7)").fetchone(), (True,), "an advisory lock")
            check(c.execute("SELECT pg_try_advisory_lock(7)").fetchone(), (False,), "held by the other")
            check(d.execute("SELECT pg_advisory_unlock(7)").fetchone(), (True,), "let go")
            check(d.execute("SELECT pg_is_in_recovery()").fetchone(), (False,), "pg_is_in_recovery")
            # A SELECT of a data change delta table changes the primary.
            check(d.execute("SELECT n FROM FINAL TABLE (UPDATE shadowed SET n = n + 10)").fetchall(), [(11,)],
                  "a delta table's change")
            check(primary_answer(d, "SELECT n FROM shadowed"), ("rows", [(11,)]), "made on the primary")
            check(d.execute("WITH k AS (SELECT 11 AS n) SELECT count(*) FROM OLD TABLE "
                            "(UPDATE shadowed SET n = n - 10 WHERE n IN (SELECT n FROM k))").fetchone(), (1,),
                  "a delta table after WITH")
            check(primary_answer(d, "SELECT n FROM shadowed"), ("rows", [(1,)]), "both made on the primary")
            check(d.execute("SELECT txid_current() > 0").fetchone(), (True,), "txid_current")
            after = counts(d)
            check(after[1] > before[1], True, ("sent back to the server's engine", before, after))
            for query in ("SELECT 1 / 0", "SELECT * FROM missing", "SELECT id FROM items WHERE id = 'x'",
                          "SELECT nope FROM items"):
                check(answers(d, query), primary_answer(d, query), ("an error", query))
            c.execute("SET default_transaction_isolation TO serializable")
            check(c.execute("SELECT count(*) FROM items").fetchone(), (400,), "a serializable session")


def schema_changes(psycopg, server):
    with psycopg.connect(server.dsn(), autocommit=True) as a, \
            psycopg.connect(server.dsn(), autocommit=True) as b:
        a.execute("CREATE TABLE fresh (id INTEGER PRIMARY KEY, v TEXT)")
        a.execute("INSERT INTO fresh VALUES (1, 'x')")
        check(b.execute("SELECT * FROM fresh").fetchall(), [(1, "x")], "a new table")
        a.execute("ALTER TABLE fresh ADD COLUMN w INTEGER DEFAULT 5")
        check(b.execute("SELECT * FROM fresh").fetchall(), [(1, "x", 5)], "a new column")
        a.execute("CREATE INDEX fresh_v ON fresh (v)")
        check(b.execute("SELECT id FROM fresh WHERE v = 'x'").fetchall(), [(1,)], "a new index")
        a.execute("DROP TABLE fresh")
        check(answers(b, "SELECT * FROM fresh"), ("error", "42P01"), "a dropped table")
        a.execute("DELETE FROM big WHERE id >= 100000")
        a.execute("VACUUM")
        check(b.execute("SELECT count(*), sum(id) FROM big").fetchone(), (3000, 4501500), "after VACUUM")


def cancelled(psycopg, server):
    with psycopg.connect(server.dsn(), autocommit=True) as c:
        timer = threading.Timer(0.4, c.cancel)
        timer.start()
        started = time.time()
        try:
            c.execute("SELECT count(*) FROM big a, big b, big c WHERE a.id + b.id + c.id = 17")
            got = "finished"
        except psycopg.errors.QueryCanceled:
            got = "cancelled"
        timer.join()
        check(got, "cancelled", "a long read on an engine")
        check(time.time() - started < 30, True, "cancelled soon")
        check(c.execute("SELECT 1").fetchone(), (1,), "the connection goes on")


def routing(psycopg, program, directory):
    """Quick reads stay with the server's engine; slow ones go. (The
    threshold is the default's 40 times, so that a slow build's point
    reads are still quick beside it.)"""
    server = Server(program, directory, ["--engine-threads", "2"])
    try:
        with psycopg.connect(server.dsn(), autocommit=True) as c:
            check(c.execute("SHOW engine_min_us").fetchone(), ("50",), "the default")
    finally:
        code, err = server.stop()
    check(code, 0, ("a clean stop", err[-400:]))
    server = Server(program, directory, ["--engine-threads", "2", "--engine-min-us", "2000"])
    try:
        with psycopg.connect(server.dsn(), autocommit=True) as c:
            check(c.execute("SHOW engine_min_us").fetchone(), ("2000",), "the threshold given")
            before = counts(c)
            for i in range(300):
                c.execute("SELECT name FROM items WHERE id = %s", (i % 400 + 1,)).fetchone()
            middle = counts(c)
            check(middle[0] - before[0] <= 1 + 300 // 64 + 1, True, ("quick reads stay", before, middle))
            for i in range(12):
                c.execute("SELECT count(*) FROM big a, big b WHERE a.id < b.id AND a.id + b.id = %s",
                          (100 + i,)).fetchone()
            after = counts(c)
            check(after[0] - middle[0] >= 10, True, ("slow reads go", middle, after))
    finally:
        code, err = server.stop()
    check(code, 0, ("a clean stop", err[-400:]))


def pgbench(server, root):
    tool = shutil.which("pgbench")
    if not tool:
        return
    env = dict(os.environ, PGPASSWORD="")
    common = ["-h", "127.0.0.1", "-p", str(server.port), "-U", "dsadb"]
    init = subprocess.run([tool] + common + ["-i", "-s", "1", "-q", "db"], capture_output=True, text=True, env=env,
                          stdin=subprocess.DEVNULL, timeout=300)
    check(init.returncode, 0, ("pgbench -i", init.stderr[-400:]))
    for mode in ("simple", "extended", "prepared"):
        run = subprocess.run([tool] + common + ["-S", "-M", mode, "-c", "4", "-j", "2", "-T", "2", "db"],
                             capture_output=True, text=True, env=env, stdin=subprocess.DEVNULL, timeout=300)
        check(run.returncode, 0, ("pgbench", mode, run.stderr[-400:]))
        check("number of failed transactions: 0" in run.stdout, True, ("pgbench failures", mode, run.stdout[-400:]))


def main():
    program = os.path.abspath(sys.argv[1])
    try:
        import psycopg
    except ImportError:
        print("engine threads: psycopg missing, not run")
        return
    with tempfile.TemporaryDirectory() as root:
        directory = os.path.join(root, "db")
        server = Server(program, directory, ["--engine-threads", "2", "--engine-min-us", "0"])
        try:
            with psycopg.connect(server.dsn(), autocommit=True) as c:
                check(c.execute("SHOW engine_threads").fetchone(), ("2",), "two engine threads")
                for statement in SETUP:
                    c.execute(statement)
            same_answers(psycopg, server)
            session_state(psycopg, server)
            read_your_writes(psycopg, server)
            stays_primary(psycopg, server)
            schema_changes(psycopg, server)
            cancelled(psycopg, server)
            pgbench(server, root)
        finally:
            code, err = server.stop()
        check(code, 0, ("a clean stop", err[-400:]))
        # Started again: the copies start from what the database is now.
        server = Server(program, directory, ["--engine-threads", "2", "--engine-min-us", "0"])
        try:
            with psycopg.connect(server.dsn(), autocommit=True) as c:
                check(c.execute("SELECT count(*), sum(id) FROM big").fetchone(), (3000, 4501500), "after a restart")
                check(counts(c)[0] >= 1, True, "answered by an engine")
        finally:
            code, err = server.stop()
        check(code, 0, ("a clean stop after the restart", err[-400:]))
        routing(psycopg, program, directory)
    print("engine threads: %d checks passed" % CHECKS[0])


if __name__ == "__main__":
    main()
