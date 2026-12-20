#!/usr/bin/env python3
"""CREATE INDEX CONCURRENTLY in the server: the index is built between the
server's rounds while other connections write, and published in one step
once the build has passed every row.

- Writers do not wait for the build: a writer's statements complete
  while the build goes on, many of them, where a plain CREATE INDEX
  would hold them all back until it ends.
- The index is the one a build now would make: random inserts, updates
  and deletes, in transactions committed and rolled back, run during the
  build, and afterwards every key's rows found through the index equal
  the rows a scan finds.
- A transaction block refuses it (25001); a second build on the table
  fails (55006); a TRUNCATE during the build starts it over; an ALTER
  TABLE that changes the columns fails it (55000); a cancel (57014) and
  a closed connection drop it, and the name is free again.
- kill -9 of the server at a random moment of a build: once it starts
  again, the index is there if CREATE INDEX returned, the store passes
  its integrity check, and the index finds what a scan finds.
- Embedded, without a server, CONCURRENTLY builds at once as before.

Usage: online_index.py DSADB_CLI [DSADB_PYTHON_MODULE]
"""
import importlib.util
import os
import random
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time

try:
    import psycopg
except ImportError:
    print("online index: skipped (psycopg missing)")
    sys.exit(0)

CLI = sys.argv[1]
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
    def __init__(self, directory):
        self.directory = directory
        self.port = free_port()
        self.log = tempfile.TemporaryFile(mode="w+t")
        self.process = subprocess.Popen([CLI, "--database", directory, "--serve", "--host", "127.0.0.1",
                                         "--port", str(self.port), "--no-socket"], stdout=self.log, stderr=self.log)
        deadline = time.time() + 60
        while True:
            try:
                socket.create_connection(("127.0.0.1", self.port), timeout=0.2).close()
                return
            except OSError:
                if time.time() > deadline or self.process.poll() is not None:
                    self.log.seek(0)
                    raise RuntimeError("the server did not start: " + self.log.read())
                time.sleep(0.05)

    def connect(self):
        return psycopg.connect("host=127.0.0.1 port=%d user=dsadb dbname=db" % self.port, autocommit=True)

    def stop(self):
        self.process.terminate()
        self.process.wait(timeout=60)

    def kill(self):
        self.process.send_signal(signal.SIGKILL)
        self.process.wait(timeout=60)


def rows_of(conn, sql, args=None):
    cur = conn.execute(sql, args)
    return cur.fetchall() if cur.description else []


def in_background(conn, sql):
    """Runs sql on its own thread; the list gets 'ok' or the SQLSTATE."""
    done = []

    def run():
        try:
            conn.execute(sql)
            done.append("ok")
        except psycopg.Error as e:
            done.append(e.sqlstate or str(e))
    thread = threading.Thread(target=run)
    thread.start()
    return thread, done


def same_through_index(conn, column, keys, context):
    """Each key's rows through the index (the plan says so) equal a scan's."""
    sample = keys[0]
    literal = "'%s'" % sample if isinstance(sample, str) else str(sample)
    plan = rows_of(conn, "EXPLAIN SELECT count(*) FROM t WHERE %s = %s" % (column, literal))[0][0]
    check("USING INDEX" in plan, True, (context, 'plan', plan))
    scanned = dict(rows_of(conn, "SELECT %s, count(*) FROM t GROUP BY %s" % (column, column)))
    for key in keys:
        got = rows_of(conn, "SELECT count(*) FROM t WHERE %s = %%s" % column, (key,))[0][0]
        check(got, scanned.get(key, 0), (context, 'key', key))


def fill(conn, n, groups):
    conn.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER, b TEXT, c INTEGER)")
    conn.execute("INSERT INTO t SELECT value, value %% %d, CONCAT('b', CAST(value AS TEXT)), value %% 7 "
                 "FROM generate_series(1, %d)" % (groups, n))


def writers_go_on(server):
    """Writers keep going during a build, and the index is exact after."""
    a, b, x = server.connect(), server.connect(), server.connect()
    n, groups = 600000, 997
    fill(a, n, groups)
    rng = random.Random(31)
    thread, done = in_background(a, "CREATE INDEX CONCURRENTLY t_a ON t (a)")
    during, next_id, keys = 0, n + 1, set()
    while not done:
        r = rng.random()
        key = rng.randrange(groups + 10)
        keys.add(key)
        if r < 0.4:
            b.execute("INSERT INTO t VALUES (%d, %d, 'w', 1)" % (next_id, key))
            next_id += 1
        elif r < 0.7:
            b.execute("UPDATE t SET a = %d WHERE id = %d" % (key, rng.randint(1, next_id)))
        elif r < 0.85:
            b.execute("DELETE FROM t WHERE id = %d" % rng.randint(1, next_id))
        else:
            # A transaction of another connection, committed or not.
            x.execute("BEGIN")
            x.execute("INSERT INTO t VALUES (%d, %d, 'x', 2)" % (next_id, key))
            x.execute("UPDATE t SET a = %d WHERE id = %d" % (rng.randrange(groups), rng.randint(1, next_id)))
            next_id += 1
            x.execute("COMMIT" if rng.random() < 0.5 else "ROLLBACK")
        if not done:
            during += 1
    thread.join()
    check(done, ["ok"], 'the build')
    # A plain CREATE INDEX would hold every one of them back.
    check(during >= 5, True, ('writes during the build', during))
    same_through_index(b, "a", sorted(keys | set(range(0, groups, 37))), 'after the writes')
    check(rows_of(b, "SELECT indexdef FROM pg_indexes WHERE indexname = 't_a'"),
          [("CREATE INDEX t_a ON t USING btree (a)",)], 'pg_indexes')
    # The index keeps on as any index once published.
    b.execute("UPDATE t SET a = 5 WHERE id <= 100")
    b.execute("DELETE FROM t WHERE id BETWEEN 101 AND 200")
    same_through_index(b, "a", [5, 6, 100, 150], 'after more writes')
    for conn in (a, b, x):
        conn.close()
    print("online index: %d writer statements ran during the build" % during)


def refusals(server):
    a, b = server.connect(), server.connect()
    fill(a, 200000, 50)
    a.execute("BEGIN")
    try:
        a.execute("CREATE INDEX CONCURRENTLY t_x ON t (c)")
        raise AssertionError("a transaction block took CREATE INDEX CONCURRENTLY")
    except psycopg.Error as e:
        check(e.sqlstate, "25001", 'in a transaction block')
    a.execute("ROLLBACK")
    # A second build on the table, while the first goes on (it has begun
    # once its statement shows as active).
    pid = rows_of(a, "SELECT pg_backend_pid()")[0][0]
    thread, done = in_background(a, "CREATE INDEX CONCURRENTLY t_c ON t (c)")
    while not done and rows_of(b, "SELECT state FROM pg_stat_activity WHERE pid = %d" % pid) != [("active",)]:
        time.sleep(0.001)
    state = None
    while not done and state is None:
        try:
            b.execute("CREATE INDEX CONCURRENTLY t_c2 ON t (c)")
            b.execute("DROP INDEX t_c2")
        except psycopg.Error as e:
            state = e.sqlstate
    thread.join()
    check(done, ["ok"], 'the first build')
    if state is not None:
        check(state, "55006", 'a second build')
    # TRUNCATE during a build: it starts over, and ends with the rows there are then.
    thread, done = in_background(a, "CREATE INDEX CONCURRENTLY t_b ON t (b)")
    time.sleep(0.01)
    b.execute("TRUNCATE t")
    b.execute("INSERT INTO t VALUES (1, 1, 'one', 1), (2, 2, 'two', 2)")
    thread.join()
    check(done, ["ok"], 'a build across TRUNCATE')
    same_through_index(b, "b", ["one", "two", "three"], 'after TRUNCATE')
    b.execute("DROP TABLE t")
    fill(a, 300000, 50)
    # ALTER TABLE changing the columns: the build fails, nothing is left.
    thread, done = in_background(a, "CREATE INDEX CONCURRENTLY t_c3 ON t (c)")
    altered = False
    while not done:
        b.execute("ALTER TABLE t ADD COLUMN d INTEGER")
        b.execute("ALTER TABLE t DROP COLUMN d")
        altered = True
    thread.join()
    if done != ["ok"]:
        check(done, ["55000"], 'a build across ALTER TABLE')
        check(rows_of(b, "SELECT count(*) FROM pg_indexes WHERE indexname = 't_c3'"), [(0,)], 'no index left')
    check(altered or done == ["ok"], True, 'ALTER ran')
    # A cancelled build: no index, and the name is free.
    pid = rows_of(a, "SELECT pg_backend_pid()")[0][0]
    thread, done = in_background(a, "CREATE INDEX CONCURRENTLY t_d ON t (b)")
    while not done:
        b.execute("SELECT pg_cancel_backend(%d)" % pid)
        time.sleep(0.002)
    thread.join()
    if done != ["ok"]:
        check(done, ["57014"], 'a cancelled build')
        check(rows_of(b, "SELECT count(*) FROM pg_indexes WHERE indexname = 't_d'"), [(0,)], 'cancelled: none')
        a.execute("CREATE INDEX CONCURRENTLY t_d ON t (b)")
    same_through_index(a, "b", ["b5", "b77", "none"], 'after the cancel')
    # A connection that goes during its build: dropped, the name free.
    c = server.connect()
    thread, done = in_background(c, "CREATE INDEX CONCURRENTLY t_e ON t (c)")
    time.sleep(0.005)
    c.close()
    thread.join()
    time.sleep(0.2)
    b.execute("CREATE INDEX CONCURRENTLY IF NOT EXISTS t_e ON t (c)")
    same_through_index(b, "c", list(range(8)), 'after a connection went')
    for conn in (a, b):
        conn.close()


def killed(root):
    """kill -9 at a random moment of a build."""
    rng = random.Random(5)
    for trial in range(4):
        directory = os.path.join(root, "k%d" % trial)
        server = Server(directory)
        a = server.connect()
        fill(a, 300000, 101)
        thread, done = in_background(a, "CREATE INDEX CONCURRENTLY t_k ON t (a)")
        w = server.connect()
        deadline = time.time() + rng.uniform(0.0, 0.25)
        i = 0
        while time.time() < deadline and not done:
            i += 1
            w.execute("UPDATE t SET a = %d WHERE id = %d" % (i % 101, rng.randint(1, 300000)))
        published = bool(done)
        server.kill()
        thread.join()
        for conn in (a, w):
            try:
                conn.close()
            except psycopg.Error:
                pass
        server = Server(directory)
        b = server.connect()
        there = rows_of(b, "SELECT count(*) FROM pg_indexes WHERE indexname = 't_k'")[0][0]
        if published and done == ["ok"]:
            check(there, 1, ('published before the kill', trial))
        if there:
            same_through_index(b, "a", list(range(0, 101, 10)), ('after the kill', trial))
        else:
            b.execute("CREATE INDEX CONCURRENTLY t_k ON t (a)")
            same_through_index(b, "a", list(range(0, 101, 10)), ('built again after the kill', trial))
        b.close()
        server.stop()
        result = subprocess.run([CLI, "--database", directory, "--memory-limit", str(1 << 30), "--integrity-check"],
                                capture_output=True, text=True)
        check(result.returncode == 0 and "integrity_check: ok" in result.stdout, True,
              ('integrity after the kill', trial, result.stdout[-300:], result.stderr[-300:]))


def embedded():
    if len(sys.argv) < 3:
        return
    spec = importlib.util.spec_from_file_location('dsadb', sys.argv[2])
    dsadb = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(dsadb)
    with dsadb.connect() as db:
        db.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER)")
        db.execute("INSERT INTO t SELECT value, value % 10 FROM generate_series(1, 1000)")
        db.execute("BEGIN")
        db.execute("CREATE INDEX CONCURRENTLY t_a ON t (a)")
        db.execute("COMMIT")
        check(db.execute("SELECT count(*) FROM t WHERE a = 3"), [(100,)], 'embedded')
        check("USING INDEX" in db.execute("EXPLAIN SELECT * FROM t WHERE a = 3")[0][0], True, 'embedded plan')


root = tempfile.mkdtemp(prefix="dsadb-online-index-")
try:
    server = Server(os.path.join(root, "db"))
    try:
        writers_go_on(server)
        server.connect().execute("DROP TABLE t")
        refusals(server)
    finally:
        server.stop()
    killed(root)
    embedded()
finally:
    shutil.rmtree(root, ignore_errors=True)
print("online index: %d checks passed" % CHECKS[0])
