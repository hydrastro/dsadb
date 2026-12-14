#!/usr/bin/env python3
"""dsadb --serve: PostgreSQL's protocol, checked with psycopg and psql.

Simple and extended queries, every type in text and binary, parameters
($n, typed and untyped), prepared statements, command tags, errors with
their SQLSTATE, failed transaction blocks, multi-statement queries as one
transaction, COPY FROM STDIN and TO STDOUT, server-side cursors, the
reports drivers read, sessions of their own (SET,
search_path), a transaction block holding the database while others
wait, disconnects and the idle-in-transaction timeout, group commit of
concurrent writers that survives a restart, and psql and pgbench when
installed.

Usage: server.py DSADB_CLI
"""
import datetime
import decimal
import os
import random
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
    def __init__(self, program, directory=None, extra=()):
        self.port = free_port()
        self.socket_dir = tempfile.mkdtemp(prefix="dsadb-sock-")
        args = [program]
        if directory:
            args += ["--database", directory]
        args += ["--serve", "--port", str(self.port), "--socket-dir", self.socket_dir] + list(extra)
        self.process = subprocess.Popen(args, stderr=subprocess.PIPE, text=True)
        deadline = time.time() + 10
        while time.time() < deadline:
            try:
                socket.create_connection(("127.0.0.1", self.port), timeout=0.2).close()
                return
            except OSError:
                time.sleep(0.05)
        raise RuntimeError("server did not start")

    def dsn(self, **extra):
        text = "host=127.0.0.1 port=%d user=tester dbname=db" % self.port
        for k, v in extra.items():
            text += " %s=%s" % (k, v)
        return text

    def stop(self):
        self.process.terminate()
        _, err = self.process.communicate(timeout=20)
        shutil.rmtree(self.socket_dir, ignore_errors=True)
        check(self.process.returncode, 0, err)
        return err


def types_and_parameters(psycopg, server):
    conn = psycopg.connect(server.dsn())
    cur = conn.cursor()
    cur.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT, at DATE, ok BOOLEAN, x DOUBLE PRECISION, "
                "n NUMERIC(12,3), ts TIMESTAMP, tz TIMESTAMP WITH TIME ZONE, tm TIME, big BIGINT, raw BYTEA, "
                "small SMALLINT)")
    check(cur.statusmessage, "CREATE TABLE", "tag")
    row = (1, "one", datetime.date(2024, 1, 2), True, 1.5, decimal.Decimal("-12345.678"),
           datetime.datetime(2024, 1, 2, 3, 4, 5, 250000),
           datetime.datetime(2024, 1, 2, 3, 4, 5, tzinfo=datetime.timezone.utc), datetime.time(13, 14, 15, 500),
           9000000000, b"\x00\x01\xff\\", -7)
    cur.execute("INSERT INTO t VALUES (%s, %s, %s, %s, %s, %s, %s, %s, %s, %s, %s, %s)", row)
    check(cur.statusmessage, "INSERT 0 1", "insert tag")
    cur.execute("INSERT INTO t (id) VALUES (2)")
    conn.commit()
    for binary in (False, True):
        c = conn.cursor(binary=binary)
        c.execute("SELECT * FROM t WHERE id = %s", (1,))
        got = c.fetchone()
        check(got[:7] + got[8:], row[:7] + row[8:], ("row", binary))
        check(got[7].astimezone(datetime.timezone.utc), row[7], ("timestamptz", binary))
        c.execute("SELECT * FROM t WHERE id = %s", (2,))
        check(c.fetchone(), (2,) + (None,) * 11, ("nulls", binary))
        c.execute("SELECT %s::integer + %s, %s || 'x', %s::date + 1", (40, 2, "ab", datetime.date(2024, 2, 28)))
        check(c.fetchone(), (42, "abx", datetime.date(2024, 2, 29)), ("expressions", binary))
    # Untyped text parameters read as the column's type.
    cur.execute("SELECT id FROM t WHERE at = %s", ("2024-01-02",))
    check(cur.fetchall(), [(1,)], "untyped date")
    cur.execute("SELECT id FROM t WHERE ok = %s AND x > %s", ("true", "1.25"))
    check(cur.fetchall(), [(1,)], "untyped boolean and double")
    cur.execute("SELECT id FROM t ORDER BY id LIMIT %s OFFSET %s", (1, 1))
    check(cur.fetchall(), [(2,)], "LIMIT parameter")
    cur.execute("SELECT %s, %s, %s", (None, "x", 3))
    check(cur.fetchone(), (None, "x", 3), "NULL parameter")
    cur.executemany("INSERT INTO t (id, name) VALUES (%s, %s)", [(i, "n%d" % i) for i in range(10, 60)])
    cur.execute("UPDATE t SET name = name || '!' WHERE id >= %s", (50,))
    check(cur.statusmessage, "UPDATE 10", "update tag")
    check(cur.rowcount, 10, "rowcount")
    cur.execute("DELETE FROM t WHERE id >= 55")
    check(cur.statusmessage, "DELETE 5", "delete tag")
    cur.execute("SELECT count(*) FROM t")
    check(cur.statusmessage, "SELECT 1", "select tag")
    check(cur.fetchone(), (47,), "count")
    # Prepared statements, used again.
    for i in range(3):
        cur.execute("SELECT name FROM t WHERE id = %s", (10 + i,), prepare=True)
        check(cur.fetchone(), ("n%d" % (10 + i),), "prepared")
    # Arrays and intervals in text.
    cur.execute("SELECT ARRAY[1, 2, NULL], ARRAY['a b', 'c\"d'], INTERVAL '1-2' YEAR TO MONTH, "
                "INTERVAL '3 04:05:06.5' DAY TO SECOND")
    a, b, ym, dt = cur.fetchone()
    check((a, b), ([1, 2, None], ["a b", 'c"d']), "arrays")
    check(dt, datetime.timedelta(days=3, hours=4, minutes=5, seconds=6.5), "interval")
    conn.commit()
    conn.close()


def errors_and_blocks(psycopg, server):
    conn = psycopg.connect(server.dsn())
    cur = conn.cursor()
    try:
        cur.execute("SELECT * FROM missing")
        raise AssertionError("no error")
    except psycopg.errors.UndefinedTable as e:
        check(e.sqlstate, "42P01", "undefined table")
    conn.rollback()
    try:
        cur.execute("SELECT 1/0")
    except psycopg.errors.DivisionByZero as e:
        check(e.sqlstate, "22012", "division by zero")
    conn.rollback()
    # An error in a block fails it until ROLLBACK.
    cur.execute("INSERT INTO t (id) VALUES (500)")
    try:
        cur.execute("INSERT INTO t (id) VALUES (500)")
    except psycopg.errors.UniqueViolation as e:
        check(e.sqlstate, "23505", "duplicate")
    try:
        cur.execute("SELECT 1")
        raise AssertionError("block not failed")
    except psycopg.errors.InFailedSqlTransaction as e:
        check(e.sqlstate, "25P02", "failed block")
    conn.rollback()
    cur.execute("SELECT count(*) FROM t WHERE id = 500")
    check(cur.fetchone(), (0,), "rolled back")
    conn.commit()
    # Savepoints undo the failure.
    conn.autocommit = True
    cur.execute("BEGIN")
    cur.execute("INSERT INTO t (id) VALUES (501)")
    cur.execute("SAVEPOINT s")
    try:
        cur.execute("INSERT INTO t (id) VALUES (501)")
    except psycopg.errors.UniqueViolation:
        pass
    cur.execute("ROLLBACK TO SAVEPOINT s")
    cur.execute("INSERT INTO t (id) VALUES (502)")
    cur.execute("COMMIT")
    check(cur.statusmessage, "COMMIT", "commit tag")
    cur.execute("SELECT id FROM t WHERE id > 500 ORDER BY id")
    check(cur.fetchall(), [(501,), (502,)], "savepoint")
    # COMMIT of a failed block is a ROLLBACK.
    cur.execute("BEGIN")
    cur.execute("INSERT INTO t (id) VALUES (503)")
    try:
        cur.execute("SELECT * FROM missing")
    except psycopg.errors.UndefinedTable:
        pass
    cur.execute("COMMIT")
    check(cur.statusmessage, "ROLLBACK", "commit of failed block")
    cur.execute("SELECT count(*) FROM t WHERE id = 503")
    check(cur.fetchone(), (0,), "failed block gone")
    # Several statements in one query: one transaction.
    try:
        cur.execute("INSERT INTO t (id) VALUES (600); INSERT INTO t (id) VALUES (600)")
    except psycopg.errors.UniqueViolation:
        pass
    cur.execute("SELECT count(*) FROM t WHERE id = 600")
    check(cur.fetchone(), (0,), "multi-statement atomic")
    cur.execute("INSERT INTO t (id) VALUES (601); INSERT INTO t (id) VALUES (602)")
    cur.execute("SELECT count(*) FROM t WHERE id IN (601, 602)")
    check(cur.fetchone(), (2,), "multi-statement committed")
    conn.close()


def copy(psycopg, server):
    conn = psycopg.connect(server.dsn(), autocommit=True)
    cur = conn.cursor()
    cur.execute("CREATE TABLE c (id INTEGER PRIMARY KEY, v TEXT)")
    with cur.copy("COPY c (id, v) FROM STDIN") as cp:
        for i in range(1000):
            cp.write_row((i, "v%d" % i))
    check(cur.statusmessage, "COPY 1000", "copy in")
    cur.execute("SELECT count(*), sum(id) FROM c")
    check(cur.fetchone(), (1000, 499500), "copied rows")
    lines = []
    with cur.copy("COPY (SELECT id, v FROM c WHERE id < 3 ORDER BY id) TO STDOUT") as cp:
        for row in cp.rows():
            lines.append(row)
    check(lines, [("0", "v0"), ("1", "v1"), ("2", "v2")], "copy out")
    try:
        with cur.copy("COPY c (id, v) FROM STDIN") as cp:
            cp.write_row((5, "dup"))
    except psycopg.errors.UniqueViolation:
        pass
    cur.execute("SELECT count(*) FROM c")
    check(cur.fetchone(), (1000,), "failed copy left nothing")
    conn.close()


def sessions(psycopg, server):
    a = psycopg.connect(server.dsn(), autocommit=True)
    b = psycopg.connect(server.dsn(), autocommit=True)
    a.execute("SET synchronous_commit = off")
    check(a.execute("SHOW synchronous_commit").fetchone(), ("off",), "a's setting")
    check(b.execute("SHOW synchronous_commit").fetchone(), ("on",), "b's own")
    a.execute("CREATE SCHEMA sa")
    a.execute("SET SCHEMA 'sa'")
    a.execute("CREATE TABLE only_a (x INTEGER)")
    check(b.execute("SELECT count(*) FROM information_schema.tables WHERE table_name = 'only_a'").fetchone(), (1,),
          "the table exists")
    try:
        b.execute("SELECT * FROM only_a")
        raise AssertionError("b sees a's schema")
    except psycopg.errors.UndefinedTable:
        pass
    a.execute("INSERT INTO only_a VALUES (1)")
    check(a.execute("SELECT count(*) FROM only_a").fetchone(), (1,), "a's schema")
    a.execute("PREPARE q AS SELECT 7")
    try:
        b.execute("EXECUTE q")
        raise AssertionError("b sees a's PREPARE")
    except psycopg.Error:
        pass
    check(a.execute("EXECUTE q").fetchone(), (7,), "a's PREPARE")
    a.close()
    b.close()


def drivers(psycopg, server):
    """Server-side cursors (DECLARE opens, Describe of a cursor, FETCH,
    pg_cursors at close) and the reports drivers read."""
    conn = psycopg.connect(server.dsn())
    cur = conn.cursor()
    cur.execute("CREATE TABLE nc (id INTEGER PRIMARY KEY, v TEXT)")
    cur.executemany("INSERT INTO nc VALUES (%s, %s)", [(i, "v%d" % i) for i in range(100)])
    conn.commit()
    with conn.cursor(name="big") as sc:
        sc.execute("SELECT id, v FROM nc WHERE id >= %s AND v <> %s ORDER BY id", (10, "it's"))
        check((sc.fetchmany(3), sc.fetchone(), len(sc.fetchall())),
              ([(10, "v10"), (11, "v11"), (12, "v12")], (13, "v13"), 86), "named cursor")
    conn.commit()
    with conn.cursor(name="held", withhold=True) as sc:
        sc.execute("SELECT id FROM nc ORDER BY id DESC")
        check(sc.fetchmany(2), [(99,), (98,)], "WITH HOLD cursor")
    check(conn.execute("SHOW server_version_num").fetchone(), ("160000",), "server_version_num")
    check(conn.info.server_version, 160000, "server version")
    check(conn.execute("SELECT 'abc' ~ %s", ("^a",)).fetchone(), (True,), "regular expression parameter")
    check(conn.execute("SELECT setting FROM pg_catalog.pg_settings WHERE name = %s",
                       ("synchronous_commit",)).fetchone(), ("on",), "pg_settings")
    conn.close()
    # LISTEN and NOTIFY: at once outside a block, at COMMIT inside, never
    # after ROLLBACK.
    a = psycopg.connect(server.dsn(), autocommit=True)
    b = psycopg.connect(server.dsn(), autocommit=True)
    a.execute("LISTEN jobs")
    a.execute('LISTEN "Mixed"')
    b.execute("NOTIFY jobs, 'one'")
    b.execute("BEGIN")
    b.execute("NOTIFY jobs, 'in a block'")
    b.execute("NOTIFY \"Mixed\", 'it''s'")
    b.execute("COMMIT")
    b.execute("BEGIN")
    b.execute("NOTIFY jobs, 'rolled back'")
    b.execute("ROLLBACK")
    a.execute("SELECT 1")
    got = [(n.channel, n.payload, n.pid == b.info.backend_pid) for n in a.notifies(timeout=1, stop_after=3)]
    check(got, [("jobs", "one", True), ("jobs", "in a block", True), ("Mixed", "it's", True)], "notifications")
    a.execute("UNLISTEN *")
    b.execute("NOTIFY jobs, 'after'")
    check([n.payload for n in a.notifies(timeout=0.3)], [], "UNLISTEN *")
    a.close()
    b.close()


def holding(psycopg, server):
    """Transaction blocks run side by side (READ COMMITTED): a reader sees
    the committed row at once; a writer of a row another open block wrote
    waits for its end, then works on the committed row; a deadlock fails
    one of the two (40P01); a schema change waits for the open blocks; a
    SERIALIZABLE block under serializable_isolation = exclusive holds the
    database; a dropped connection rolls back."""
    a = psycopg.connect(server.dsn(), autocommit=True)
    b = psycopg.connect(server.dsn(), autocommit=True)
    a.execute("CREATE TABLE h (id INTEGER PRIMARY KEY, v INTEGER)")
    a.execute("INSERT INTO h VALUES (1, 0), (2, 0)")
    a.execute("BEGIN")
    a.execute("UPDATE h SET v = 1 WHERE id = 1")
    check(b.execute("SELECT v FROM h WHERE id = 1").fetchone(), (0,), "a reader sees the committed row")
    b.execute("UPDATE h SET v = 5 WHERE id = 2")
    check(a.execute("SELECT v FROM h ORDER BY id").fetchall(), [(1,), (5,)], "the block sees its row and the commit")
    done = []

    def writer():
        b.execute("UPDATE h SET v = v + 10 WHERE id = 1")
        done.append(b.execute("SELECT v FROM h WHERE id = 1").fetchone()[0])

    t = threading.Thread(target=writer)
    t.start()
    time.sleep(0.3)
    check(done, [], "a writer of the same row waits")
    a.execute("UPDATE h SET v = 2 WHERE id = 1")
    a.execute("COMMIT")
    t.join(10)
    check(done, [12], "it ran after the commit, on the committed row")
    # Each waits for the other's row: one of them fails (whichever asks
    # second), rolls back, and the other goes on and commits.
    a.execute("BEGIN")
    b.execute("BEGIN")
    a.execute("UPDATE h SET v = v + 1 WHERE id = 1")
    b.execute("UPDATE h SET v = v + 1 WHERE id = 2")
    errors = []

    def crosses(conn, name, row):
        try:
            conn.execute("UPDATE h SET v = v + 1 WHERE id = %d" % row)
            conn.execute("COMMIT")
        except psycopg.Error as e:
            errors.append(e.sqlstate)
            conn.execute("ROLLBACK")

    threads = [threading.Thread(target=crosses, args=(a, "a", 2)), threading.Thread(target=crosses, args=(b, "b", 1))]
    for t in threads:
        t.start()
    for t in threads:
        t.join(10)
    check(errors, ["40P01"], "deadlock detected, one victim")
    check(b.execute("SELECT v FROM h ORDER BY id").fetchall(), [(13,), (6,)], "the survivor committed")
    # A schema change waits for the open block.
    a.execute("BEGIN")
    a.execute("UPDATE h SET v = 0 WHERE id = 1")
    created = []

    def ddl():
        b.execute("CREATE TABLE h2 (x INTEGER)")
        created.append(1)

    t = threading.Thread(target=ddl)
    t.start()
    time.sleep(0.3)
    check(created, [], "a schema change waits for open blocks")
    a.execute("COMMIT")
    t.join(10)
    check(created, [1], "and runs after them")
    # SERIALIZABLE, exclusive: it holds the database.
    a.execute("SET serializable_isolation = exclusive")
    a.execute("BEGIN ISOLATION LEVEL SERIALIZABLE")
    a.execute("UPDATE h SET v = 7 WHERE id = 2")
    seen = []

    def reader():
        seen.append(b.execute("SELECT v FROM h WHERE id = 2").fetchone()[0])

    t = threading.Thread(target=reader)
    t.start()
    time.sleep(0.3)
    check(seen, [], "a SERIALIZABLE block holds the database")
    a.execute("COMMIT")
    t.join(10)
    check(seen, [7], "the reader ran after it")
    a.execute("RESET serializable_isolation")
    # A connection that goes away in a block: rolled back, the others go on.
    c = psycopg.connect(server.dsn(), autocommit=True)
    c.execute("BEGIN")
    c.execute("UPDATE h SET v = 99 WHERE id = 1")
    c.close()
    check(b.execute("SELECT v FROM h WHERE id = 1").fetchone(), (0,), "dropped connection rolled back")
    b.execute("UPDATE h SET v = 3 WHERE id = 1")
    check(a.execute("SELECT v FROM h WHERE id = 1").fetchone(), (3,), "its lock went with it")
    a.close()
    b.close()


def deadlock_policies(psycopg, server):
    """deadlock_policy: no_wait fails a conflict at once (55P03);
    wait_die lets an older block wait and fails a younger (40P01);
    wound_wait lets an older block doom the younger holder (40001) and go
    on, and a younger wait. concurrency_control optimistic: the first
    block to commit a row wins."""
    a = psycopg.connect(server.dsn(), autocommit=True)
    b = psycopg.connect(server.dsn(), autocommit=True)
    a.execute("CREATE TABLE dp (id INTEGER PRIMARY KEY, v INTEGER)")
    a.execute("INSERT INTO dp VALUES (1, 0), (2, 0)")

    def fails(conn, sql):
        try:
            conn.execute(sql)
        except psycopg.Error as e:
            return e.sqlstate
        return None

    b.execute("SET deadlock_policy = no_wait")
    a.execute("BEGIN")
    a.execute("UPDATE dp SET v = v + 1 WHERE id = 1")
    b.execute("BEGIN")
    check(fails(b, "UPDATE dp SET v = v + 1 WHERE id = 1"), "55P03", "no_wait fails at once")
    b.execute("ROLLBACK")
    a.execute("COMMIT")
    for conn in (a, b):
        conn.execute("SET deadlock_policy = wait_die")
    a.execute("BEGIN")
    a.execute("UPDATE dp SET v = v + 1 WHERE id = 1")
    b.execute("BEGIN")
    b.execute("UPDATE dp SET v = v + 1 WHERE id = 2")
    check(fails(b, "UPDATE dp SET v = v + 1 WHERE id = 1"), "40P01", "a younger dies")
    b.execute("ROLLBACK")
    b.execute("BEGIN")
    b.execute("UPDATE dp SET v = v + 1 WHERE id = 2")
    done = []

    def older():
        a.execute("UPDATE dp SET v = v + 1 WHERE id = 2")
        done.append(1)

    t = threading.Thread(target=older)
    t.start()
    time.sleep(0.3)
    check(done, [], "an older waits")
    b.execute("COMMIT")
    t.join(10)
    check(done, [1], "and goes on")
    a.execute("COMMIT")
    check(a.execute("SELECT v FROM dp ORDER BY id").fetchall(), [(2,), (2,)], "wait_die's commits")
    for conn in (a, b):
        conn.execute("SET deadlock_policy = wound_wait")
    a.execute("BEGIN")
    a.execute("UPDATE dp SET v = v + 1 WHERE id = 1")
    b.execute("BEGIN")
    b.execute("UPDATE dp SET v = v + 10 WHERE id = 2")
    check(fails(a, "UPDATE dp SET v = v + 1 WHERE id = 2"), None, "an older wounds the younger and goes on")
    a.execute("COMMIT")
    check(fails(b, "SELECT 1"), "40001", "the wounded block can only roll back")
    b.execute("ROLLBACK")
    check(b.execute("SELECT v FROM dp ORDER BY id").fetchall(), [(3,), (3,)], "the wounded block's change is gone")
    # concurrency_control optimistic: the first to commit wins.
    for conn in (a, b):
        conn.execute("SET concurrency_control = optimistic")
        conn.execute("SET deadlock_policy = detect")
    a.execute("BEGIN")
    a.execute("UPDATE dp SET v = 100 WHERE id = 1")
    b.execute("BEGIN")
    b.execute("UPDATE dp SET v = 200 WHERE id = 1")
    b.execute("COMMIT")
    check(fails(a, "COMMIT"), "40001", "the later committer fails")
    check(a.execute("SELECT v FROM dp WHERE id = 1").fetchone(), (200,), "the first committer's row")
    # lock_timeout: a wait longer than it fails the statement (55P03), its
    # block goes on (a savepoint keeps it usable); a shorter wait does not.
    for conn in (a, b):
        conn.execute("SET concurrency_control = pessimistic")
    a.execute("BEGIN")
    a.execute("UPDATE dp SET v = 300 WHERE id = 1")
    b.execute("SET lock_timeout = 200")
    check(b.execute("SHOW lock_timeout").fetchone(), ("200",), "lock_timeout is a setting")
    b.execute("BEGIN")
    b.execute("SAVEPOINT s")
    started = time.monotonic()
    check(fails(b, "UPDATE dp SET v = 400 WHERE id = 1"), "55P03", "a wait past lock_timeout fails")
    waited = time.monotonic() - started
    check(0.15 <= waited < 3, True, "after about lock_timeout (%.3f s)" % waited)
    b.execute("ROLLBACK TO SAVEPOINT s")
    check(fails(b, "UPDATE dp SET v = v + 1 WHERE id = 2"), None, "its block goes on")
    b.execute("COMMIT")
    b.execute("SET lock_timeout = 5000")
    done = []

    def shorter():
        b.execute("UPDATE dp SET v = 500 WHERE id = 1")
        done.append(1)

    t = threading.Thread(target=shorter)
    t.start()
    time.sleep(0.3)
    check(done, [], "a statement waits within lock_timeout")
    a.execute("COMMIT")
    t.join(10)
    check(done, [1], "and runs when the holder ends")
    check(a.execute("SELECT v FROM dp ORDER BY id").fetchall(), [(500,), (4,)], "lock_timeout's commits")
    b.execute("RESET lock_timeout")
    a.close()
    b.close()


def resumed_query(psycopg, server):
    """A simple query of two statements whose second waits for another
    block: it resumes there once that block ends, the first not run
    twice, and the two commit together (an implicit transaction)."""
    a = psycopg.connect(server.dsn(), autocommit=True)
    b = psycopg.connect(server.dsn(), autocommit=True)
    a.execute("CREATE TABLE rq (id INTEGER PRIMARY KEY, v INTEGER)")
    a.execute("INSERT INTO rq VALUES (1, 0), (2, 0)")
    a.execute("BEGIN")
    a.execute("UPDATE rq SET v = 100 WHERE id = 1")
    done = []

    def both():
        b.execute("UPDATE rq SET v = v + 1 WHERE id = 2; UPDATE rq SET v = v + 1 WHERE id = 1")
        done.append(1)

    t = threading.Thread(target=both)
    t.start()
    time.sleep(0.3)
    check(done, [], "the query waits at its second statement")
    check(a.execute("SELECT v FROM rq WHERE id = 2").fetchone(), (0,), "its first is not committed yet")
    a.execute("COMMIT")
    t.join(10)
    check(done, [1], "it resumed")
    check(a.execute("SELECT id, v FROM rq ORDER BY id").fetchall(), [(1, 101), (2, 1)], "each statement ran once")
    a.close()
    b.close()


def transfers(psycopg, program, root, scheduler="pessimistic", policy="detect"):
    """Connections move money between accounts in blocks, side by side:
    deadlocks and serialization failures retry; the total holds, every
    committed transfer is logged once, and a restart replays the same;
    under each scheduler and deadlock policy."""
    directory = os.path.join(root, "transfers-%s-%s" % (scheduler, policy))
    server = Server(program, directory)
    try:
        setup = psycopg.connect(server.dsn(), autocommit=True)
        setup.execute("CREATE TABLE acct (id INTEGER PRIMARY KEY, bal INTEGER)")
        setup.execute("CREATE TABLE xlog (n INTEGER PRIMARY KEY, src INTEGER, dst INTEGER, amount INTEGER)")
        setup.execute("INSERT INTO acct SELECT g, 1000 FROM generate_series(1, 12) AS t(g)")
        counter = [0]
        lock = threading.Lock()
        committed = []
        retried = [0]
        failures = []

        def worker(seed):
            rng = random.Random(seed)
            conn = psycopg.connect(server.dsn(), autocommit=True)
            conn.execute("SET concurrency_control = '%s'" % scheduler)
            conn.execute("SET deadlock_policy = '%s'" % policy)
            try:
                for _ in range(60):
                    src, dst = rng.sample(range(1, 13), 2)
                    amount = rng.randint(1, 50)
                    with lock:
                        counter[0] += 1
                        n = counter[0]
                    while True:
                        try:
                            conn.execute("BEGIN")
                            conn.execute("UPDATE acct SET bal = bal - %d WHERE id = %d" % (amount, src))
                            conn.execute("UPDATE acct SET bal = bal + %d WHERE id = %d" % (amount, dst))
                            conn.execute("INSERT INTO xlog VALUES (%d, %d, %d, %d)" % (n, src, dst, amount))
                            conn.execute("COMMIT")
                            with lock:
                                committed.append(n)
                            break
                        except psycopg.Error as e:
                            if e.sqlstate not in ("40P01", "40001", "55P03"):
                                failures.append((e.sqlstate, str(e)))
                                return
                            if conn.info.transaction_status != psycopg.pq.TransactionStatus.IDLE:
                                conn.execute("ROLLBACK")
                            with lock:
                                retried[0] += 1
            finally:
                conn.close()

        threads = [threading.Thread(target=worker, args=(k,)) for k in range(5)]
        for t in threads:
            t.start()
        for t in threads:
            t.join(120)
        check(failures, [], "no other errors")
        check(len(committed), 300, "every transfer committed")
        check(setup.execute("SELECT SUM(bal), COUNT(*) FROM acct").fetchone(), (12000, 12), "the total holds")
        check(setup.execute("SELECT COUNT(*) FROM xlog").fetchone(), (300,), "logged once each")
        expected = setup.execute("SELECT id, bal FROM acct ORDER BY id").fetchall()
        rows = setup.execute("SELECT n, src, dst, amount FROM xlog").fetchall()
        setup.close()
    finally:
        server.stop()
    server = Server(program, directory)
    try:
        conn = psycopg.connect(server.dsn(), autocommit=True)
        check(conn.execute("SELECT id, bal FROM acct ORDER BY id").fetchall(), expected, "the balances after a restart")
        check(conn.execute("SELECT n, src, dst, amount FROM xlog").fetchall(), rows, "the log in slot order after a restart")
        conn.close()
    finally:
        server.stop()


def authentication(psycopg, program, root):
    """--auth scram-sha-256 over TCP and trust over the socket: passwords
    checked with SCRAM (libpq's own client), roles' privileges applied to
    the sessions that log in, SET SESSION AUTHORIZATION refused to them;
    then --auth password."""
    directory = os.path.join(root, "auth")
    server = Server(program, directory, extra=["--auth", "scram-sha-256", "--auth-local", "trust"])

    def tcp(user, password, **extra):
        return psycopg.connect(host="127.0.0.1", port=server.port, user=user, password=password, dbname="db",
                               autocommit=True, **extra)

    def refused(user, password, text):
        try:
            tcp(user, password).close()
        except psycopg.OperationalError as e:
            check(text in str(e), True, ("refused", user, str(e)))
            return
        raise AssertionError(("logged in", user, password))

    try:
        owner = psycopg.connect(host=server.socket_dir, port=server.port, user="dsadb", dbname="db", autocommit=True)
        owner.execute("CREATE TABLE ledger (id INTEGER PRIMARY KEY, amount INTEGER)")
        owner.execute("INSERT INTO ledger VALUES (1, 10), (2, 20)")
        owner.execute("CREATE USER alice PASSWORD 'wonder land'")
        owner.execute("CREATE ROLE bob LOGIN PASSWORD 'bu\u00efld'")
        owner.execute("CREATE ROLE carol PASSWORD 'c'")
        owner.execute("CREATE USER old PASSWORD 'o' VALID UNTIL '2001-01-01'")
        owner.execute("GRANT SELECT ON ledger TO alice")
        refused("dsadb", "anything", "password authentication failed")
        owner.execute("ALTER ROLE dsadb PASSWORD 'own'")
        conn = tcp("alice", "wonder land")
        check(conn.execute("SELECT current_user, sum(amount) FROM ledger").fetchone(), ("alice", 30), "alice reads")
        check(conn.info.parameter_status("is_superuser"), "off", "alice is no superuser")
        try:
            conn.execute("INSERT INTO ledger VALUES (3, 30)")
            raise AssertionError("alice wrote")
        except psycopg.errors.InsufficientPrivilege:
            pass
        try:
            conn.execute("SET SESSION AUTHORIZATION dsadb")
            raise AssertionError("alice became the owner")
        except psycopg.errors.InsufficientPrivilege:
            pass
        conn.execute("ALTER USER CURRENT_USER PASSWORD 'new one'")
        conn.close()
        refused("alice", "wonder land", "password authentication failed")
        tcp("alice", "new one").close()
        check(tcp("bob", "bu\u00efld").execute("SELECT session_user").fetchone(), ("bob",), "bob (SASLprep)")
        refused("bob", "build", "password authentication failed")
        refused("carol", "c", "not permitted to log in")
        refused("old", "o", "password authentication failed")
        refused("nobody", "x", "password authentication failed")
        check(tcp("dsadb", "own").execute("SELECT count(*) FROM ledger").fetchone(), (2,), "the owner")
        # Trust over the socket: a role's privileges; a name that is no role runs as the owner.
        sock = psycopg.connect(host=server.socket_dir, port=server.port, user="alice", dbname="db", autocommit=True)
        try:
            sock.execute("DELETE FROM ledger")
            raise AssertionError("alice deleted over the socket")
        except psycopg.errors.InsufficientPrivilege:
            pass
        sock.close()
        refused_sock = None
        try:
            psycopg.connect(host=server.socket_dir, port=server.port, user="carol", dbname="db").close()
        except psycopg.OperationalError as e:
            refused_sock = str(e)
        check(refused_sock is not None and "not permitted to log in" in refused_sock, True, "NOLOGIN over trust")
        owner.execute("ALTER ROLE alice NOLOGIN")
        refused("alice", "new one", "not permitted to log in")
        owner.execute("DROP ROLE old")
        owner.close()
    finally:
        server.stop()
    server = Server(program, directory, extra=["--auth", "password"])
    try:
        check(tcp("bob", "bu\u00efld").execute("SELECT current_user").fetchone(), ("bob",), "the password method")
        refused("bob", "wrong", "password authentication failed")
        check(tcp("dsadb", "own").execute("SELECT count(*) FROM ledger").fetchone(), (2,), "the owner again")
    finally:
        server.stop()


def rewrites(psycopg, program, root):
    """--set values are every connection's; a store due for a rewrite is
    rewritten while connections keep transactions open (the server waits
    for a moment with none), and its rows survive a restart."""
    directory = os.path.join(root, "rewrites")
    server = Server(program, directory, extra=["--set", "compact_ratio=1", "--set", "synchronous_commit=off"])
    try:
        setup = psycopg.connect(server.dsn(), autocommit=True)
        check(setup.execute("SHOW compact_ratio").fetchone(), ("1",), "--set reaches connections")
        check(setup.execute("SHOW synchronous_commit").fetchone(), ("off",), "--set reaches connections, too")
        setup.execute("CREATE TABLE rw (id INTEGER PRIMARY KEY, v INTEGER)")
        setup.execute("INSERT INTO rw SELECT g, 0 FROM generate_series(0, 999) AS t(g)")
        path = os.path.join(directory, "dsadb.pages")
        sizes = []
        failures = []

        def writer(seed):
            rng = random.Random(seed)
            conn = psycopg.connect(server.dsn(), autocommit=True)
            try:
                for _ in range(450):
                    k = rng.randrange(0, 900)
                    conn.execute("BEGIN")
                    conn.execute("UPDATE rw SET v = v + 1 WHERE id BETWEEN %d AND %d" % (k, k + 99))
                    conn.execute("COMMIT")
            except psycopg.Error as e:
                failures.append(str(e))
            finally:
                conn.close()

        threads = [threading.Thread(target=writer, args=(k,)) for k in range(2)]
        for t in threads:
            t.start()
        while any(t.is_alive() for t in threads):
            sizes.append(os.path.getsize(path))
            time.sleep(0.05)
        for t in threads:
            t.join()
        sizes.append(os.path.getsize(path))
        check(failures, [], "the writers")
        check(any(b < a for a, b in zip(sizes, sizes[1:])), True, ("rewritten under load", sizes))
        total = setup.execute("SELECT sum(v) FROM rw").fetchone()
        check(total, (90000,), "every update")
        setup.close()
    finally:
        server.stop()
    server = Server(program, directory)
    try:
        conn = psycopg.connect(server.dsn(), autocommit=True)
        check(conn.execute("SELECT count(*), sum(v) FROM rw").fetchone(), (1000, 90000), "after a restart")
        conn.close()
    finally:
        server.stop()


def idle_timeout(psycopg, program):
    server = Server(program, extra=["--idle-transaction-timeout", "500"])
    try:
        a = psycopg.connect(server.dsn(), autocommit=True)
        b = psycopg.connect(server.dsn(), autocommit=True)
        a.execute("CREATE TABLE i (x INTEGER PRIMARY KEY)")
        a.execute("BEGIN")
        a.execute("INSERT INTO i VALUES (1)")
        start = time.time()
        check(b.execute("SELECT count(*) FROM i").fetchone(), (0,), "a reader does not wait")
        # A writer of the same key waits until the timeout ends the block.
        b.execute("INSERT INTO i VALUES (1)")
        check(time.time() - start < 5, True, "the timeout freed the key")
        check(b.execute("SELECT count(*) FROM i").fetchone(), (1,), "the idle block rolled back")
        try:
            a.execute("SELECT 1")
            raise AssertionError("the idle connection survived")
        except psycopg.Error:
            pass
        b.close()
    finally:
        server.stop()


def group_commit(psycopg, program, root):
    """Concurrent commits share syncs, and every acknowledged one survives."""
    directory = os.path.join(root, "group")
    server = Server(program, directory)
    try:
        conn = psycopg.connect(server.dsn(), autocommit=True)
        conn.execute("CREATE TABLE g (id INTEGER PRIMARY KEY, worker INTEGER)")
        conn.close()
        done = []

        def worker(w):
            c = psycopg.connect(server.dsn(), autocommit=True)
            for i in range(200):
                c.execute("INSERT INTO g VALUES (%s, %s)", (w * 1000 + i, w))
            c.close()
            done.append(w)

        threads = [threading.Thread(target=worker, args=(w,)) for w in range(8)]
        for t in threads:
            t.start()
        for t in threads:
            t.join(60)
        check(len(done), 8, "workers finished")
    finally:
        server.stop()
    server = Server(program, directory)
    try:
        conn = psycopg.connect(server.dsn())
        check(conn.execute("SELECT count(*), count(DISTINCT worker) FROM g").fetchone(), (1600, 8), "durable")
        conn.close()
    finally:
        server.stop()


def catalog(psycopg, program, root):
    """pg_catalog as psql's \\d commands and drivers' introspection read it."""
    server = Server(program, os.path.join(root, "catalog"))
    try:
        conn = psycopg.connect(server.dsn(), autocommit=True)
        for sql in ("CREATE TABLE customers (id INTEGER PRIMARY KEY, name TEXT NOT NULL, "
                    "email VARCHAR(100) UNIQUE, created DATE DEFAULT CURRENT_DATE)",
                    "CREATE TABLE orders (id BIGINT PRIMARY KEY, customer INTEGER REFERENCES customers(id) "
                    "ON DELETE CASCADE, total NUMERIC(10,2) CHECK (total >= 0), note TEXT)",
                    "CREATE INDEX orders_customer ON orders (customer)",
                    "CREATE VIEW big_orders AS SELECT * FROM orders WHERE total > 100",
                    "CREATE SCHEMA app", "CREATE TABLE app.settings (k TEXT PRIMARY KEY, v TEXT)",
                    "CREATE SEQUENCE tickets", "CREATE USER alice",
                    "CREATE FUNCTION add_tax(amount NUMERIC(10,2), rate DOUBLE PRECISION) RETURNS NUMERIC(10,2) "
                    "RETURN amount * (1 + rate)",
                    "COMMENT ON TABLE customers IS 'people who buy'",
                    "COMMENT ON COLUMN customers.email IS 'where receipts go'"):
            conn.execute(sql)
        q = lambda sql, *a: conn.execute(sql, a or None).fetchall()
        check(q("SELECT c.relname, c.relkind FROM pg_class c JOIN pg_namespace n ON n.oid = c.relnamespace "
                "WHERE n.nspname = 'public' AND c.relkind IN ('r', 'v', 'S') ORDER BY 1"),
              [("big_orders", "v"), ("customers", "r"), ("orders", "r"), ("tickets", "S")], "pg_class")
        check(q("SELECT a.attname, pg_catalog.format_type(a.atttypid, a.atttypmod), a.attnotnull, a.atthasdef "
                "FROM pg_catalog.pg_attribute a WHERE a.attrelid = 'orders'::regclass AND a.attnum > 0 "
                "AND NOT a.attisdropped ORDER BY a.attnum"),
              [("id", "bigint", True, False), ("customer", "integer", False, False),
               ("total", "numeric(10,2)", False, False), ("note", "text", False, False)], "pg_attribute")
        check(q("SELECT conname, contype, pg_get_constraintdef(oid) FROM pg_constraint "
                "WHERE conrelid = 'orders'::regclass ORDER BY contype, conname"),
              [("orders_total_check", "c", "CHECK (total >= 0)"),
               ("orders_customer_fkey", "f", "FOREIGN KEY (customer) REFERENCES customers(id) ON DELETE CASCADE"),
               ("pk_orders", "p", "PRIMARY KEY (id)")], "pg_constraint")
        check(q("SELECT indexname, indexdef FROM pg_indexes WHERE tablename = 'customers' ORDER BY 1"),
              [("customers_email_key", "CREATE UNIQUE INDEX customers_email_key ON customers USING btree (email)"),
               ("pk_customers", "CREATE UNIQUE INDEX pk_customers ON customers USING btree (id)")], "pg_indexes")
        check(q("SELECT pg_get_expr(d.adbin, d.adrelid) FROM pg_attrdef d WHERE d.adrelid = 'customers'::regclass"),
              [("CURRENT_DATE",)], "pg_attrdef")
        check(q("SELECT obj_description('customers'::regclass, 'pg_class'), "
                "col_description('customers'::regclass, 3)"), [("people who buy", "where receipts go")],
              "descriptions")
        check(q("SELECT rolname, rolcanlogin, rolsuper FROM pg_roles ORDER BY 1"),
              [("alice", True, False), ("dsadb", True, True)], "pg_roles")
        check(q("SELECT 'app.settings'::regclass::text, 'orders'::regclass = (SELECT oid FROM pg_class "
                "WHERE relname = 'orders')"), [("app.settings", True)], "regclass")
        check(q("SELECT proname, pg_get_function_arguments(oid), pg_get_function_result(oid) FROM pg_proc"),
              [("add_tax", "amount numeric, rate double precision", "numeric")], "pg_proc")
        check(q("SELECT n.nspname FROM pg_namespace n WHERE n.nspname OPERATOR(pg_catalog.~) '^(app)$' "
                "COLLATE pg_catalog.default"), [("app",)], "OPERATOR() and COLLATE")
        # pg_stat_statements: simple queries by shape, prepared ones by text.
        conn.execute("SELECT pg_stat_statements_reset()")
        for k in range(5):
            conn.execute("SELECT name FROM customers WHERE id = %d" % k)
        for k in range(3):
            conn.execute("SELECT name FROM customers WHERE id = %s", (k,), prepare=True)
        try:
            conn.execute("SELECT nothing FROM customers")
        except psycopg.Error:
            pass
        stats = dict((query, (calls, rows)) for query, calls, rows in
                     q("SELECT query, calls, rows FROM pg_stat_statements WHERE query LIKE '%customers%'"))
        # One shape: the literals' and the parameters' (as PostgreSQL normalizes both).
        check([v for k, v in stats.items() if "WHERE id = ?" in k], [(8, 0)], ("shaped", stats))
        check([k for k in stats if "nothing" in k], [], "failures are not counted")
        check(q("SELECT count(*) > 0, min(min_exec_time) >= 0, sum(total_exec_time) >= max(max_exec_time) "
                "FROM pg_stat_statements"), [(True, True, True)], "times")
        conn.execute("SET track_statements = off")
        conn.execute("SELECT pg_stat_statements_reset()")
        conn.execute("SELECT 1 FROM customers")
        check(q("SELECT count(*) FROM pg_stat_statements WHERE query LIKE '%customers%'"), [(0,)], "off")
        conn.close()
        psql = shutil.which("psql") or "/usr/lib/postgresql/16/bin/psql"
        if not os.path.exists(psql):
            return
        expected = {
            "\\dt": ["customers | table", "orders    | table"],
            "\\d": ["big_orders | view", "tickets    | sequence"],
            "\\d customers": ['Table "public.customers"', "email   | character varying(100)",
                               '"pk_customers" PRIMARY KEY, btree (id)', "Referenced by:",
                               'TABLE "orders" CONSTRAINT "orders_customer_fkey"'],
            "\\d orders": ["Check constraints:", '"orders_total_check" CHECK (total >= 0)',
                            "Foreign-key constraints:", '"orders_customer" btree (customer)'],
            "\\d+ customers": ["where receipts go", "Access method: heap"],
            "\\dt+ customers": ["people who buy"],
            "\\d big_orders": ['View "public.big_orders"'],
            "\\d tickets": ['Sequence "public.tickets"', "bigint"],
            "\\d app.settings": ['Table "app.settings"'],
            "\\di": ["customers_email_key | index"],
            "\\du": ["alice", "Superuser"],
            "\\l": ["dsadb", "UTF8"],
            "\\df": ["add_tax | numeric", "amount numeric, rate double precision"],
            "\\dn+": ["app", "public"],
        }
        for command, parts in expected.items():
            run = subprocess.run([psql, "-h", server.socket_dir, "-p", str(server.port), "-U", "dsadb", "-X",
                                  "-c", command], capture_output=True, text=True, timeout=30)
            check((run.returncode, run.stderr), (0, ""), command)
            for part in parts:
                check(part in run.stdout, True, (command, part, run.stdout))
    finally:
        server.stop()


def repeatable_read(psycopg, server):
    """REPEATABLE READ beside other connections: the same rows while they
    commit, and the first updater wins (40001)."""
    a = psycopg.connect(server.dsn())
    a.isolation_level = psycopg.IsolationLevel.REPEATABLE_READ
    b = psycopg.connect(server.dsn(), autocommit=True)
    b.execute("CREATE TABLE rr (id INTEGER PRIMARY KEY, v INTEGER)")
    b.execute("INSERT INTO rr SELECT x, 0 FROM generate_series(1, 100) AS g(x)")
    first = a.execute("SELECT count(*), sum(v) FROM rr").fetchone()
    b.execute("UPDATE rr SET v = v + 1")
    b.execute("INSERT INTO rr VALUES (101, 5)")
    check(a.execute("SELECT count(*), sum(v) FROM rr").fetchone(), first, "the snapshot's rows")
    try:
        a.execute("UPDATE rr SET v = 7 WHERE id = 1")
        got = None
    except psycopg.Error as e:
        got = e.sqlstate
    check(got, "40001", "first updater wins")
    a.rollback()
    check(a.execute("SELECT count(*), sum(v) FROM rr").fetchone(), (101, 105), "a new snapshot")
    a.rollback()
    a.close()
    b.close()


def serializable(psycopg, server):
    """SERIALIZABLE beside other connections (ssi.c): write skew fails one
    of its two transactions with 40001 and the retry sees the other's
    commit; threads that take a doctor off call while another is on call,
    and put one on when none is, retrying on 40001, never leave nobody on
    call."""
    import threading
    setup = psycopg.connect(server.dsn(), autocommit=True)
    setup.execute("CREATE TABLE oncall (id INTEGER PRIMARY KEY, on_call BOOLEAN NOT NULL)")
    setup.execute("INSERT INTO oncall SELECT x, x <= 2 FROM generate_series(1, 6) AS g(x)")
    a = psycopg.connect(server.dsn())
    a.isolation_level = psycopg.IsolationLevel.SERIALIZABLE
    b = psycopg.connect(server.dsn())
    b.isolation_level = psycopg.IsolationLevel.SERIALIZABLE
    check(a.execute("SELECT count(*) FROM oncall WHERE on_call").fetchone(), (2,), "a: two on call")
    check(b.execute("SELECT count(*) FROM oncall WHERE on_call").fetchone(), (2,), "b: two on call")
    check(a.execute("SHOW transaction_isolation").fetchone(), ("serializable",), "the block's level")
    a.execute("UPDATE oncall SET on_call = FALSE WHERE id = 1")
    b.execute("UPDATE oncall SET on_call = FALSE WHERE id = 2")
    a.commit()
    try:
        b.commit()
        got = None
    except psycopg.Error as e:
        got = e.sqlstate
    check(got, "40001", "write skew fails the second")
    b.rollback()
    check(b.execute("SELECT count(*) FROM oncall WHERE on_call").fetchone(), (1,), "the retry sees the first")
    b.rollback()
    a.close()
    b.close()
    failures = []
    errors = []

    def doctor(seed):
        import random
        rng = random.Random(seed)
        c = psycopg.connect(server.dsn())
        c.isolation_level = psycopg.IsolationLevel.SERIALIZABLE
        try:
            for _ in range(40):
                while True:
                    try:
                        on = [r[0] for r in c.execute("SELECT id FROM oncall WHERE on_call ORDER BY id")]
                        if len(on) >= 2:
                            c.execute("UPDATE oncall SET on_call = FALSE WHERE id = %s", (rng.choice(on),))
                        else:
                            off = [r[0] for r in c.execute("SELECT id FROM oncall WHERE NOT on_call")]
                            c.execute("UPDATE oncall SET on_call = TRUE WHERE id = %s", (rng.choice(off),))
                        c.commit()
                        break
                    except psycopg.Error as e:
                        c.rollback()
                        if e.sqlstate not in ("40001", "40P01"):
                            raise
                        failures.append(e.sqlstate)
                left = setup.execute("SELECT count(*) FROM oncall WHERE on_call").fetchone()[0]
                if left < 1:
                    errors.append(left)
        except Exception as e:  # noqa: BLE001
            errors.append(repr(e))
        finally:
            c.close()

    threads = [threading.Thread(target=doctor, args=(k,)) for k in range(4)]
    for t in threads:
        t.start()
    for t in threads:
        t.join(120)
    check(errors, [], "always someone on call")
    check(setup.execute("SELECT count(*) >= 1 FROM oncall WHERE on_call").fetchone(), (True,), "at the end too")
    setup.close()
    # libpq's options at startup: -c name=value, each SET in the new session.
    c = psycopg.connect(server.dsn(), autocommit=True,
                        options="-c default_transaction_isolation=serializable --statement-timeout=5000")
    check(c.execute("SHOW default_transaction_isolation").fetchone(), ("serializable",), "options -c")
    check(c.execute("SHOW statement_timeout").fetchone(), ("5000",), "options --name=value")
    c.close()
    try:
        psycopg.connect(server.dsn(), options="-c serializable_isolation=sometimes").close()
        got = "connected"
    except psycopg.OperationalError as e:
        got = "invalid value" in str(e)
    check(got, True, "an option's bad value ends the startup")


def row_locks(psycopg, server):
    """SELECT ... FOR UPDATE through the server: four threads add to a
    counter by reading it FOR UPDATE and writing back the sum they computed
    (no increment lost: each waits for the other's lock); four workers
    take jobs with FOR UPDATE SKIP LOCKED and each job is done once."""
    import threading
    setup = psycopg.connect(server.dsn(), autocommit=True)
    setup.execute("CREATE TABLE counter (id INTEGER PRIMARY KEY, v INTEGER NOT NULL)")
    setup.execute("INSERT INTO counter VALUES (1, 0)")
    setup.execute("CREATE TABLE queue (id INTEGER PRIMARY KEY, state TEXT NOT NULL, worker INTEGER)")
    setup.execute("INSERT INTO queue SELECT x, 'q', NULL FROM generate_series(1, 60) AS g(x)")
    errors = []

    def adder(k):
        c = psycopg.connect(server.dsn())
        try:
            for _ in range(40):
                while True:
                    try:
                        v = c.execute("SELECT v FROM counter WHERE id = 1 FOR UPDATE").fetchone()[0]
                        c.execute("UPDATE counter SET v = %s WHERE id = 1", (v + 1,))
                        c.commit()
                        break
                    except psycopg.Error as e:
                        c.rollback()
                        if e.sqlstate not in ("40001", "40P01"):
                            raise
        except Exception as e:  # noqa: BLE001
            errors.append(repr(e))
        finally:
            c.close()

    done = []

    def worker(k):
        c = psycopg.connect(server.dsn())
        try:
            while True:
                row = c.execute("SELECT id FROM queue WHERE state = 'q' ORDER BY id LIMIT 1 "
                                "FOR UPDATE SKIP LOCKED").fetchone()
                if row is None:
                    c.commit()
                    break
                time.sleep(0.002)
                c.execute("UPDATE queue SET state = 'done', worker = %s WHERE id = %s", (k, row[0]))
                c.commit()
                done.append(row[0])
        except Exception as e:  # noqa: BLE001
            errors.append(repr(e))
        finally:
            c.close()

    threads = [threading.Thread(target=adder, args=(k,)) for k in range(4)]
    threads += [threading.Thread(target=worker, args=(k,)) for k in range(4)]
    for t in threads:
        t.start()
    for t in threads:
        t.join(120)
    check(errors, [], "no errors")
    check(setup.execute("SELECT v FROM counter").fetchone(), (160,), "no increment lost")
    check(sorted(done), list(range(1, 61)), "each job once")
    check(setup.execute("SELECT count(*), count(DISTINCT worker) > 1 FROM queue WHERE state = 'done'").fetchone(),
          (60, True), "done by several workers")
    setup.close()


def advisory(psycopg, server):
    """Advisory locks through the server: four threads add to a counter in
    autocommit, each read and write between pg_advisory_lock and
    pg_advisory_unlock, and four more in transactions behind
    pg_advisory_xact_lock (no increment lost: the lock is the only thing
    that orders them); a cycle of advisory waits is a deadlock (40P01) for
    one, and the other goes on."""
    setup = psycopg.connect(server.dsn(), autocommit=True)
    setup.execute("CREATE TABLE adv_counter (id INTEGER PRIMARY KEY, v INTEGER NOT NULL)")
    setup.execute("INSERT INTO adv_counter VALUES (1, 0), (2, 0)")
    errors = []

    def session_level(k):
        c = psycopg.connect(server.dsn(), autocommit=True)
        try:
            for _ in range(30):
                c.execute("SELECT pg_advisory_lock(1001)")
                v = c.execute("SELECT v FROM adv_counter WHERE id = 1").fetchone()[0]
                c.execute("UPDATE adv_counter SET v = %s WHERE id = 1", (v + 1,))
                check(c.execute("SELECT pg_advisory_unlock(1001)").fetchone(), (True,), "unlocked")
        except Exception as e:  # noqa: BLE001
            errors.append(repr(e))
        finally:
            c.close()

    def transaction_level(k):
        c = psycopg.connect(server.dsn())
        try:
            for _ in range(30):
                while True:
                    try:
                        c.execute("SELECT pg_advisory_xact_lock(7, 2)")
                        v = c.execute("SELECT v FROM adv_counter WHERE id = 2").fetchone()[0]
                        c.execute("UPDATE adv_counter SET v = %s WHERE id = 2", (v + 1,))
                        c.commit()
                        break
                    except psycopg.Error as e:
                        c.rollback()
                        if e.sqlstate not in ("40001", "40P01"):
                            raise
        except Exception as e:  # noqa: BLE001
            errors.append(repr(e))
        finally:
            c.close()

    threads = [threading.Thread(target=session_level, args=(k,)) for k in range(4)]
    threads += [threading.Thread(target=transaction_level, args=(k,)) for k in range(4)]
    for t in threads:
        t.start()
    for t in threads:
        t.join(120)
    check(errors, [], "no errors")
    check(setup.execute("SELECT v FROM adv_counter ORDER BY id").fetchall(), [(120,), (120,)], "no increment lost")
    check(setup.execute("SELECT count(*) FROM pg_locks WHERE locktype = 'advisory'").fetchone(), (0,),
          "every lock let go")
    # A deadlock of advisory locks: one of the two fails, the other goes on.
    a = psycopg.connect(server.dsn(), autocommit=True)
    b = psycopg.connect(server.dsn(), autocommit=True)
    a.execute("SELECT pg_advisory_lock(1)")
    b.execute("SELECT pg_advisory_lock(2)")
    outcome = {}

    def second(conn, key, name):
        try:
            conn.execute("SELECT pg_advisory_lock(%s)" % key)
            outcome[name] = "ok"
        except psycopg.Error as e:
            outcome[name] = e.sqlstate
            conn.execute("SELECT pg_advisory_unlock_all()")

    ta = threading.Thread(target=second, args=(a, 2, "a"))
    ta.start()
    time.sleep(0.2)
    second(b, 1, "b")
    ta.join(30)
    check(sorted(outcome.values()), ["40P01", "ok"], "one deadlocks, the other gets its lock")
    a.execute("SELECT pg_advisory_unlock_all()")
    b.execute("SELECT pg_advisory_unlock_all()")
    check(setup.execute("SELECT count(*) FROM pg_locks").fetchone(), (0,), "all let go")
    for c in (a, b, setup):
        c.close()


def cancel_request(port, pid, key):
    """A CancelRequest packet, as libpq sends it, on a connection of its own."""
    import struct
    s = socket.create_connection(("127.0.0.1", port), timeout=5)
    s.sendall(struct.pack("!iiii", 16, 80877102, pid, key))
    s.close()


def operations(psycopg, program):
    """pg_stat_activity, cancellation (libpq's cancel, a wrong key, a lock
    wait, pg_cancel_backend), pg_terminate_backend, their permissions, and
    the log of log_min_duration_statement."""
    server = Server(program)
    try:
        dsn = server.dsn()
        a = psycopg.connect(dsn + " application_name=alpha", autocommit=True)
        b = psycopg.connect(dsn + " application_name=beta", autocommit=True)
        c = psycopg.connect(dsn)
        d = psycopg.connect(dsn)
        a.execute("CREATE TABLE ops (id INTEGER PRIMARY KEY, v INTEGER NOT NULL)")
        a.execute("INSERT INTO ops SELECT x, x FROM generate_series(1, 300000) AS g(x)")
        pid = {name: conn.execute("SELECT pg_backend_pid()").fetchone()[0]
               for name, conn in (("a", a), ("b", b), ("c", c), ("d", d))}
        c.execute("SELECT v FROM ops WHERE id = 1")
        try:
            d.execute("SELECT 1 / 0")
        except psycopg.Error:
            pass
        rows = {r[0]: r[1:] for r in a.execute(
            "SELECT pid, datname, usename, application_name, client_addr, client_port > 0, backend_type, state, "
            "wait_event_type, wait_event, xact_start IS NOT NULL, query_start <= now() + interval '1 hour', "
            "backend_start <= query_start, query FROM pg_stat_activity").fetchall()}
        check(sorted(rows), sorted(pid.values()), "every connection, by its pid")
        # tester is no role: it runs as the owner, whom usename names (as current_user does).
        check(rows[pid["a"]][:11], ("dsadb", "dsadb", "alpha", "127.0.0.1", True, "client backend", "active",
                                    None, None, True, True), "the one asking: active")
        check(rows[pid["a"]][12], "SELECT pid, datname, usename, application_name, client_addr, client_port > 0, "
              "backend_type, state, wait_event_type, wait_event, xact_start IS NOT NULL, query_start <= now() + "
              "interval '1 hour', backend_start <= query_start, query FROM pg_stat_activity", "its own query")
        check(rows[pid["b"]][2:11], ("beta", "127.0.0.1", True, "client backend", "idle", "Client", "ClientRead",
                                     False, True), "idle")
        check(rows[pid["c"]][6:9] + (rows[pid["c"]][9], rows[pid["c"]][12]),
              ("idle in transaction", "Client", "ClientRead", True, "SELECT v FROM ops WHERE id = 1"),
              "idle in a transaction: its start and last query")
        check(rows[pid["d"]][6], "idle in transaction (aborted)", "a failed block")
        c.rollback()
        d.rollback()
        # libpq's cancel stops a running statement; a wrong key does not.
        a.execute("SET statement_timeout = 30000")
        timer = threading.Timer(0.2, cancel_request, (server.port, pid["a"], 12345))
        later = threading.Timer(0.8, a.cancel)
        timer.start()
        later.start()
        start = time.time()
        try:
            a.execute("SELECT count(*) FROM ops x, ops y WHERE x.v + y.v < 0")
            check("finished", "cancelled", "a long statement")
        except psycopg.Error as e:
            check((e.sqlstate, str(e).strip()), ("57014", "canceling statement due to user request"), "cancelled")
        check(time.time() - start >= 0.75, True, "not by the wrong key")
        check(a.execute("SELECT 1").fetchone(), (1,), "the connection goes on")
        # A cancel stops a statement that waits for a lock, and fails its block.
        b.execute("BEGIN")
        b.execute("SELECT v FROM ops WHERE id = 1 FOR UPDATE")
        threading.Timer(0.3, c.cancel).start()
        try:
            c.execute("UPDATE ops SET v = 0 WHERE id = 1")
            check("finished", "cancelled", "a lock wait")
        except psycopg.Error as e:
            check(e.sqlstate, "57014", "the wait cancelled")
        try:
            c.execute("SELECT 1")
            check("ran", "aborted", "after the cancel")
        except psycopg.Error as e:
            check(e.sqlstate, "25P02", "the block failed")
        c.rollback()
        # pg_cancel_backend: the waiter fails, the call answers true.
        failures = []

        def waiter():
            try:
                c.execute("UPDATE ops SET v = 0 WHERE id = 1")
                failures.append("finished")
            except psycopg.Error as e:
                failures.append(e.sqlstate)
                c.rollback()

        t = threading.Thread(target=waiter)
        t.start()
        deadline = time.time() + 10
        while time.time() < deadline and not a.execute(
                "SELECT 1 FROM pg_stat_activity WHERE pid = %s AND wait_event_type = 'Lock' AND state = 'active'",
                (pid["c"],)).fetchone():
            time.sleep(0.02)
        check(a.execute("SELECT wait_event_type FROM pg_stat_activity WHERE pid = %s", (pid["c"],)).fetchone(),
              ("Lock",), "pg_stat_activity shows the wait")
        check(a.execute("SELECT pg_cancel_backend(%s), pg_cancel_backend(999999)", (pid["c"],)).fetchone(),
              (True, False), "pg_cancel_backend")
        t.join(10)
        check(failures, ["57014"], "the waiter was cancelled")
        b.execute("ROLLBACK")
        # pg_terminate_backend: the connection ends, its transaction rolls back.
        d.execute("UPDATE ops SET v = -5 WHERE id = 5")
        check(a.execute("SELECT pg_terminate_backend(%s)", (pid["d"],)).fetchone(), (True,), "terminated")
        time.sleep(0.1)
        try:
            d.execute("SELECT 1")
            check("alive", "terminated", "the terminated connection")
        except psycopg.OperationalError as e:
            check(getattr(e, "sqlstate", None) in ("57P01", None), True, "57P01")
        check(a.execute("SELECT v FROM ops WHERE id = 5").fetchone(), (5,), "its change rolled back")
        check(b.execute("SELECT v FROM ops WHERE id = 5 FOR UPDATE NOWAIT").fetchone(), (5,), "its locks let go")
        check(a.execute("SELECT count(*) FROM pg_stat_activity").fetchone(), (3,), "three left")
        # A role signals its own role's connections, not the owner's.
        a.execute("CREATE ROLE worker LOGIN")
        w1 = psycopg.connect(server.dsn().replace("user=tester", "user=worker"), autocommit=True)
        w2 = psycopg.connect(server.dsn().replace("user=tester", "user=worker"), autocommit=True)
        w2pid = w2.execute("SELECT pg_backend_pid()").fetchone()[0]
        try:
            w1.execute("SELECT pg_cancel_backend(%s)", (pid["a"],))
            check("allowed", "denied", "a role cancels the owner's")
        except psycopg.Error as e:
            check((e.sqlstate, str(e).strip()), ("42501", "permission denied to cancel query"), "denied")
        try:
            w1.execute("SELECT pg_terminate_backend(%s)", (pid["b"],))
            check("allowed", "denied", "a role terminates the owner's")
        except psycopg.Error as e:
            check(e.sqlstate, "42501", "denied too")
        check(w1.execute("SELECT pg_cancel_backend(%s)", (w2pid,)).fetchone(), (True,), "its own role's")
        check(w1.execute("SELECT usename FROM pg_stat_activity WHERE pid = pg_backend_pid()").fetchone(),
              ("worker",), "usename")
        check(w2.execute("SELECT pg_terminate_backend(pg_backend_pid())").fetchone(), (True,), "itself")
        time.sleep(0.1)
        try:
            w2.execute("SELECT 1")
            check("alive", "terminated", "a connection that terminated itself")
        except psycopg.OperationalError:
            pass
        # log_min_duration_statement: a statement's line, by session.
        b.execute("SET log_min_duration_statement = 0")
        b.execute("SELECT 'logged-simple'")
        b.execute("SELECT %s::text || '-extended'", ("logged",), prepare=True)
        b.execute("SET log_min_duration_statement = -1")
        b.execute("SELECT 'not-logged'")
        e = psycopg.connect(dsn + " options='-c log_min_duration_statement=0'", autocommit=True)
        e.execute("SELECT 'logged-by-startup'")
        check(e.execute("SHOW log_min_duration_statement").fetchone(), ("0",), "a startup option")
        b.execute("SET log_min_duration_statement = 100000")
        b.execute("SELECT 'too-quick'")
        # log_statement: by class, as the statements arrive.
        b.execute("SET log_statement = 'ddl'")
        b.execute("CREATE TABLE logged_ddl (x INTEGER)")
        b.execute("INSERT INTO logged_ddl VALUES (1)")
        b.execute("SET log_statement = 'mod'")
        b.execute("INSERT INTO logged_ddl VALUES (2)")
        b.execute("SELECT 'select-not-under-mod' FROM logged_ddl")
        b.execute("SET log_statement = 'all'")
        b.execute("SELECT 'select-under-all'")
        b.execute("SELECT %s::text", ("bound-under-all",), prepare=True)
        b.execute("SET log_statement = 'none'")
        b.execute("DROP TABLE logged_ddl")
        for conn in (a, b, c, e, w1):
            conn.close()
    finally:
        err = server.stop()
    lines = [line for line in err.splitlines() if " LOG:  duration: " in line]
    check(any("statement: SELECT 'logged-simple'" in line for line in lines), True, ("simple logged", lines))
    check(any("execute" in line and "-extended" in line for line in lines), True, ("execute logged", lines))
    check(any("SELECT 'logged-by-startup'" in line for line in lines), True, ("startup option", lines))
    check(any("not-logged" in line or "too-quick" in line for line in lines), False, ("not logged", lines))
    check(all(line[4] == "-" and " UTC [" in line for line in lines), True, ("the line's form", lines))
    statements = [line.split(" LOG:  ", 1)[1] for line in err.splitlines() if " LOG:  statement: " in line or
                  " LOG:  execute <unnamed>: " in line and "duration" not in line]
    check(statements,
          ["statement: CREATE TABLE logged_ddl (x INTEGER)", "statement: INSERT INTO logged_ddl VALUES (2)",
           "statement: SELECT 'select-under-all'", "execute <unnamed>: SELECT $1::text",
           "statement: SET log_statement = 'none'"],
          ("log_statement by class, as they arrive", statements))


def temporary_tables(psycopg, server):
    """Each connection's temporary tables are its own (pg_temp_<n>): the
    same name in two, beside a permanent table they hide, and gone with
    their connection, sequences and indexes too."""
    a = psycopg.connect(server.dsn(), autocommit=True)
    b = psycopg.connect(server.dsn(), autocommit=True)
    a.execute("CREATE TABLE tt (x INTEGER)")
    a.execute("INSERT INTO tt VALUES (100)")
    a.execute("CREATE TEMP TABLE tt (x INTEGER)")
    a.execute("INSERT INTO tt VALUES (1)")
    b.execute("CREATE TEMPORARY TABLE tt (y INTEGER PRIMARY KEY, z SERIAL)")
    b.execute("CREATE INDEX tt_y ON tt (y)")
    b.execute("INSERT INTO tt (y) VALUES (2), (3)")
    check(a.execute("SELECT * FROM tt").fetchall(), [(1,)], "the session's own first")
    check(a.execute("SELECT * FROM public.tt").fetchall(), [(100,)], "the permanent one, named")
    check(a.execute("SELECT * FROM pg_temp.tt").fetchall(), [(1,)], "pg_temp names the session's")
    check(b.execute("SELECT * FROM tt ORDER BY y").fetchall(), [(2, 1), (3, 2)], "another session's table")
    schemas = [r[0] for r in a.execute("SELECT schemaname FROM pg_tables WHERE tablename = 'tt' ORDER BY 1")]
    check((len(schemas), schemas[-1], all(x.startswith("pg_temp_") for x in schemas[:-1])), (3, "public", True),
          "pg_tables lists each namespace")
    b.close()
    a.close()
    time.sleep(0.3)
    c = psycopg.connect(server.dsn(), autocommit=True)
    check(c.execute("SELECT * FROM tt").fetchall(), [(100,)], "their tables left with them")
    c.execute("CREATE TEMP TABLE tt (y INTEGER PRIMARY KEY, z SERIAL)")
    c.execute("CREATE INDEX tt_y ON tt (y)")
    c.execute("INSERT INTO tt (y) VALUES (5)")
    check(c.execute("SELECT * FROM tt").fetchall(), [(5, 1)], "the names free again, the sequence new")
    c.execute("DROP TABLE tt")
    check(c.execute("SELECT * FROM tt").fetchall(), [(100,)], "dropped: the permanent one again")
    c.execute("DROP TABLE tt")
    c.close()


def tls(psycopg, program):
    """--tls-cert and --tls-key: TLS for those who ask (sslmode require
    and prefer), the clear for the others; large results and COPY both
    ways through it; --require-tls refuses TCP in the clear, not the Unix
    socket; a key that is not the certificate's stops the server."""
    work = tempfile.mkdtemp(prefix="dsadb-tls-")
    cert, key = os.path.join(work, "cert.pem"), os.path.join(work, "key.pem")
    made = subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-keyout", key,
                           "-out", cert, "-days", "2", "-subj", "/CN=localhost"], capture_output=True)
    if made.returncode != 0:
        shutil.rmtree(work, ignore_errors=True)
        return
    server = Server(program, None, ["--tls-cert", cert, "--tls-key", key])
    try:
        for mode, encrypted in (("require", True), ("prefer", True), ("disable", False)):
            with psycopg.connect(server.dsn(sslmode=mode), autocommit=True) as conn:
                check(bool(conn.pgconn.ssl_in_use), encrypted, "sslmode " + mode)
                check(conn.execute("SELECT length(repeat('x', 3000000))").fetchone(), (3000000,), "a large value")
                rows = conn.execute("SELECT x FROM generate_series(1, 100000) AS q(x)").fetchall()
                check((len(rows), rows[-1]), (100000, (100000,)), "many rows")
                conn.execute("CREATE TEMP TABLE c (a TEXT)")
                with conn.cursor().copy("COPY c FROM STDIN") as cp:
                    for i in range(20000):
                        cp.write_row(("row %d" % i,))
                check(conn.execute("SELECT count(*) FROM c").fetchone(), (20000,), "COPY in")
                out = []
                with conn.cursor().copy("COPY c TO STDOUT") as cp:
                    for row in cp.rows():
                        out.append(row)
                check(len(out), 20000, "COPY out")
    finally:
        server.stop()
    server = Server(program, None, ["--tls-cert", cert, "--tls-key", key, "--require-tls"])
    try:
        with psycopg.connect(server.dsn(sslmode="require"), autocommit=True) as conn:
            check(conn.execute("SELECT 1").fetchone(), (1,), "TLS when required")
        try:
            psycopg.connect(server.dsn(sslmode="disable"))
            got = None
        except psycopg.OperationalError as e:
            got = "requires TLS" in str(e)
        check(got, True, "the clear refused over TCP")
        with psycopg.connect("host=%s port=%d user=tester dbname=db" % (server.socket_dir, server.port),
                             autocommit=True) as conn:
            check(conn.execute("SELECT 2").fetchone(), (2,), "the Unix socket needs no TLS")
    finally:
        server.stop()
    other = os.path.join(work, "other.pem")
    subprocess.run(["openssl", "genrsa", "-out", other, "2048"], capture_output=True)
    bad = subprocess.run([program, "--serve", "--port", str(free_port()), "--no-socket", "--tls-cert", cert,
                          "--tls-key", other], capture_output=True, text=True, timeout=20)
    check((bad.returncode != 0, "TLS" in bad.stderr), (True, True), "a key that is not the certificate's")
    shutil.rmtree(work, ignore_errors=True)


def psql_and_pgbench(server):
    psql = shutil.which("psql") or "/usr/lib/postgresql/16/bin/psql"
    if not os.path.exists(psql):
        return
    run = subprocess.run([psql, "-h", server.socket_dir, "-p", str(server.port), "-X", "-A", "-t", "-c",
                          "SELECT 1 + 1; SELECT 'a' || 'b'"], capture_output=True, text=True, timeout=30)
    check((run.returncode, run.stdout.split()), (0, ["2", "ab"]), run.stderr)
    script = "CREATE TABLE q (id INTEGER PRIMARY KEY, v TEXT);\n\\copy q FROM stdin\n1\tone\n2\ttwo\n\\.\n" \
             "SELECT count(*) FROM q;\n"
    run = subprocess.run([psql, "-h", "127.0.0.1", "-p", str(server.port), "-X", "-A", "-t", "-v",
                          "ON_ERROR_STOP=1"], input=script, capture_output=True, text=True, timeout=30)
    check((run.returncode, run.stdout.split()[-1]), (0, "2"), run.stderr)
    pgbench = os.path.join(os.path.dirname(psql), "pgbench")
    if os.path.exists(pgbench):
        run = subprocess.run([pgbench, "-h", "127.0.0.1", "-p", str(server.port), "-i", "-s", "1", "-q"],
                             capture_output=True, text=True, timeout=120)
        check(run.returncode, 0, run.stderr)
        run = subprocess.run([pgbench, "-h", "127.0.0.1", "-p", str(server.port), "-c", "4", "-j", "2", "-t", "50",
                              "-n"], capture_output=True, text=True, timeout=120)
        check((run.returncode, "number of failed transactions: 0" in run.stdout), (0, True), run.stdout + run.stderr)


def main():
    program = os.path.abspath(sys.argv[1])
    try:
        import psycopg
    except ImportError:
        psycopg = None
    with tempfile.TemporaryDirectory() as root:
        server = Server(program, os.path.join(root, "live"))
        try:
            if psycopg:
                types_and_parameters(psycopg, server)
                errors_and_blocks(psycopg, server)
                copy(psycopg, server)
                sessions(psycopg, server)
                drivers(psycopg, server)
                holding(psycopg, server)
                deadlock_policies(psycopg, server)
                resumed_query(psycopg, server)
                temporary_tables(psycopg, server)
                repeatable_read(psycopg, server)
                serializable(psycopg, server)
                row_locks(psycopg, server)
                advisory(psycopg, server)
            psql_and_pgbench(server)
        finally:
            server.stop()
        if psycopg:
            idle_timeout(psycopg, program)
            operations(psycopg, program)
            group_commit(psycopg, program, root)
            transfers(psycopg, program, root)
            for scheduler, policy in (("optimistic", "detect"), ("adaptive", "wound_wait"),
                                      ("pessimistic", "wait_die"), ("adaptive(hot=1)", "no_wait")):
                transfers(psycopg, program, root, scheduler, policy)
            rewrites(psycopg, program, root)
            authentication(psycopg, program, root)
            catalog(psycopg, program, root)
            if subprocess.run([program, "--help"], capture_output=True, text=True).stderr.count("--tls-cert"):
                tls(psycopg, program)
    print("server: %d checks passed%s" % (CHECKS[0], "" if psycopg else " (psycopg missing: protocol checks skipped)"))


if __name__ == "__main__":
    main()
