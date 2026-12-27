#!/usr/bin/env python3
"""The server with engine threads (--engine-threads): copies of the
database that answer reads, kept current by the primary's changes.

With every read that can go sent to them (--engine-min-us 0) and writes
kept on the server's engine (--engine-writes off; tests/engine_writes.py
checks writes on them): a corpus of queries answers the same on them as
on the server's own engine (a transaction block keeps a statement
there), over the simple protocol and
the extended one, text and binary; the session's state goes with each
statement (time zones, the search path, a user under row security,
date and interval styles); every write is seen by the next read, from
any connection; temporary tables, sequences, set_config, advisory locks,
the server's own views and errors stay with the server's engine; schema
changes, VACUUM and a restart reach the copies; a statement running on
one is cancelled. An unnamed statement's Parse goes with its Bind,
Describe and Execute when its Sync came with them, and the statement
stays on the server for what the connection does with it next (raw
protocol: binary values, types the statement infers, errors, two in one
write, a transaction block). Under a threshold (--engine-min-us, 50 by default)
quick reads stay with the server's engine and slow ones go. pgbench, when installed, runs its
read-only script in each protocol mode without a failure.

Usage: engine_threads.py DSADB_BINARY
"""

import os
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time

# How many engine threads the servers run (DSADB_TEST_ENGINE_THREADS, 2 by default).
THREADS = os.environ.get("DSADB_TEST_ENGINE_THREADS", "2")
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
        # Reads alone: a transaction block keeps its statements on the
        # server's engine, which answers what the copies are checked
        # against (tests/engine_writes.py checks writes and blocks there).
        self.proc = subprocess.Popen(
            [program, "--database", directory, "--serve", "--host", "127.0.0.1", "--port", str(self.port),
             "--no-socket", "--engine-writes", "off"] + extra,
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


def parses(c):
    return int(c.execute("SHOW engine_parses").fetchone()[0])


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


def message(kind, body):
    return kind + struct.pack("!i", len(body) + 4) + body


def parse(sql, types=()):
    return message(b"P", b"\0" + sql.encode() + b"\0" + struct.pack("!h", len(types)) +
                   b"".join(struct.pack("!i", t) for t in types))


def bind(values=(), formats=(), results=()):
    body = b"\0\0" + struct.pack("!h", len(formats)) + b"".join(struct.pack("!h", f) for f in formats)
    body += struct.pack("!h", len(values))
    for v in values:
        body += struct.pack("!i", -1) if v is None else struct.pack("!i", len(v)) + v
    return message(b"B", body + struct.pack("!h", len(results)) + b"".join(struct.pack("!h", f) for f in results))


DESCRIBE = message(b"D", b"P\0")
EXECUTE = message(b"E", b"\0\0\0\0\0")
SYNC = message(b"S", b"")


class Raw:
    """A connection that speaks the protocol's messages."""

    def __init__(self, port):
        self.sock = socket.create_connection(("127.0.0.1", port))
        self.sock.settimeout(60)
        self.data = b""
        params = b"user\0dsadb\0database\0db\0\0"
        self.sock.sendall(struct.pack("!ii", len(params) + 8, 196608) + params)
        check(self.ready()[-1][0], b"Z", "raw startup")

    def ready(self):
        """The messages up to the next ReadyForQuery."""
        out = []
        while True:
            while len(self.data) >= 5:
                size = struct.unpack("!i", self.data[1:5])[0]
                if len(self.data) < size + 1:
                    break
                out.append((self.data[:1], self.data[5:size + 1]))
                self.data = self.data[size + 1:]
                if out[-1][0] == b"Z":
                    return out
            chunk = self.sock.recv(65536)
            if not chunk:
                return out
            self.data += chunk

    def run(self, *messages, syncs=1):
        self.sock.sendall(b"".join(messages))
        out = [self.ready() for _ in range(syncs)]
        return out if syncs > 1 else out[0]

    def primary(self, *messages):
        """The same in a transaction block: the server's own engine."""
        self.run(message(b"Q", b"BEGIN\0"))
        got = self.run(*messages)
        self.run(message(b"Q", b"ROLLBACK\0"))
        return got

    def close(self):
        self.sock.sendall(message(b"X", b""))
        self.sock.close()


def kinds(replies):
    return [kind for kind, _ in replies]


def rows(replies):
    out = []
    for kind, body in replies:
        if kind != b"D":
            continue
        at, row = 2, []
        for _ in range(struct.unpack("!h", body[:2])[0]):
            size = struct.unpack("!i", body[at:at + 4])[0]
            at += 4
            row.append(None if size < 0 else body[at:at + size])
            at += max(size, 0)
        out.append(tuple(row))
    return out


def code(replies):
    for kind, body in replies:
        if kind == b"E":
            for part in body.split(b"\0"):
                if part[:1] == b"C":
                    return part[1:].decode()
    return None


def parse_handover(psycopg, server):
    with psycopg.connect(server.dsn(), autocommit=True) as c:
        raw = Raw(server.port)
        before, parsed = counts(c), parses(c)
        query = "SELECT id, name FROM items WHERE id = $1"
        for value in (b"5", b"6"):
            got = raw.run(parse(query), bind([value]), DESCRIBE, EXECUTE, SYNC)
            check(kinds(got), [b"1", b"2", b"T", b"D", b"C", b"Z"], ("a Parse with its Bind", value))
            check(rows(got), [(value, b"item " + value)], ("its row", value))
            check(got[2][1], raw.primary(parse(query), bind([value]), DESCRIBE, EXECUTE, SYNC)[2][1],
                  ("its RowDescription", value))
        middle = counts(c)
        check((middle[0] - before[0], middle[1] - before[1]), (2, 0), ("the engines answered", before, middle))
        check(parses(c) - parsed, 2, "with their Parses")
        # Binary values: of a declared type, and of one the statement infers.
        for messages in ((parse("SELECT id, id * 2, price, name FROM items WHERE id = $1", [23]),
                          bind([struct.pack("!i", 7)], [1], [1]), EXECUTE, SYNC),
                         (parse("SELECT name, id FROM items WHERE id = $1"), bind([struct.pack("!i", 9)], [1]),
                          EXECUTE, SYNC),
                         (parse("SELECT name FROM items WHERE id = $1 OR name = $2"),
                          bind([struct.pack("!i", 12), b"item 13"], [1, 0]), DESCRIBE, EXECUTE, SYNC)):
            got = raw.run(*messages)
            want = raw.primary(*messages)
            check((kinds(got)[:-1], rows(got)), (kinds(want)[:-1], rows(want)), ("binary", messages[0]))
            check(len(rows(got)) >= 1, True, ("binary rows", messages[0]))
        check(rows(raw.run(parse("SELECT name FROM items WHERE id = $1"), bind([struct.pack("!i", 9)], [1]),
                           EXECUTE, SYNC)), [(b"item 9",)], "a binary value of an inferred type")
        # The statement used again: a Bind alone, then a Describe of it.
        mark, parsed = counts(c), parses(c)
        got = raw.run(bind([struct.pack("!i", 11)], [1]), EXECUTE, SYNC)
        check((kinds(got), rows(got)), ([b"2", b"D", b"C", b"Z"], [(b"item 11",)]), "bound again")
        check((counts(c)[0] - mark[0], parses(c) - parsed), (1, 0), "bound again on an engine")
        got = raw.run(message(b"D", b"S\0"), SYNC)
        check(kinds(got), [b"t", b"T", b"Z"], "described")
        check(got[0][1], struct.pack("!hi", 1, 23), "its parameter's type")
        got = raw.run(bind([b"14"]), DESCRIBE, EXECUTE, SYNC)
        check((kinds(got), rows(got)), ([b"2", b"T", b"D", b"C", b"Z"], [(b"item 14",)]), "prepared here now")
        # Errors are the server's, as if the Parse had stayed.
        for sql, state in (("SELECT nope FROM items WHERE id = $1", "42703"), ("SELECT * FROM missing", "42P01"),
                           ("SELECT 1; SELECT 2", "42601")):
            mark = counts(c)
            got = raw.run(parse(sql), bind([b"1"] if "$1" in sql else []), DESCRIBE, EXECUTE, SYNC)
            check((kinds(got), code(got)), ([b"E", b"Z"], state), ("an error", sql))
            check(counts(c)[0], mark[0], ("no engine's answer", sql))
            got = raw.run(bind(), EXECUTE, SYNC)
            check(code(got), "26000", ("no statement after a failed Parse", sql))
        got = raw.run(parse(query), bind([b"1", b"2"]), EXECUTE, SYNC)
        check(code(got), "08P01", "a Bind with too many values")
        messages = (parse("SELECT id FROM items WHERE id = $1"), bind([b"x"]), EXECUTE, SYNC)
        got = raw.run(*messages)
        check((kinds(got), code(got)), ([b"1", b"E", b"Z"], code(raw.primary(*messages))), "a value that does not read")
        # Two in one write: their answers in order.
        first, second = raw.run(parse(query), bind([b"20"]), EXECUTE, SYNC,
                                parse("SELECT count(*) FROM items WHERE id < $1"), bind([b"30"]), EXECUTE, SYNC,
                                syncs=2)
        check((rows(first), rows(second)), ([(b"20", b"item 20")], [(b"29",)]), "two in one write")
        # Without its Sync, or in a transaction block, the server's engine.
        mark, parsed = counts(c), parses(c)
        got = raw.run(parse(query), bind([b"21"]), EXECUTE, message(b"H", b""), SYNC)
        check(rows(got), [(b"21", b"item 21")], "a Flush between")
        raw.run(message(b"Q", b"BEGIN\0"))
        got = raw.run(parse(query), bind([b"22"]), EXECUTE, SYNC)
        check(rows(got), [(b"22", b"item 22")], "in a block")
        raw.run(message(b"Q", b"ROLLBACK\0"))
        check((counts(c)[0], parses(c)), (mark[0], parsed), ("stayed with the server's engine", mark))
        raw.close()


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
    server = Server(program, directory, ["--engine-threads", THREADS])
    try:
        with psycopg.connect(server.dsn(), autocommit=True) as c:
            check(c.execute("SHOW engine_min_us").fetchone(), ("50",), "the default")
    finally:
        code, err = server.stop()
    check(code, 0, ("a clean stop", err[-400:]))
    server = Server(program, directory, ["--engine-threads", THREADS, "--engine-min-us", "2000"])
    try:
        with psycopg.connect(server.dsn(), autocommit=True) as c:
            check(c.execute("SHOW engine_min_us").fetchone(), ("2000",), "the threshold given")
            before = counts(c)
            for i in range(300):
                c.execute("SELECT name FROM items WHERE id = %s", (i % 400 + 1,)).fetchone()
            middle = counts(c)
            check(middle[0] - before[0] <= 1 + 300 // 64 + 1, True, ("quick reads stay", before, middle))
            # Each with its Parse: the first goes with it, and each run kept
            # here counts once toward the next measure.
            raw = Raw(server.port)
            mark, parsed = counts(c), parses(c)
            for i in range(300):
                got = raw.run(parse("SELECT name, id FROM items WHERE id = $1"), bind([b"%d" % (i % 400 + 1)]),
                              EXECUTE, SYNC)
                check(rows(got), [(b"item %d" % (i % 400 + 1), b"%d" % (i % 400 + 1))], ("a quick read", i))
            raw.close()
            middle = counts(c)
            check(middle[0] - mark[0] <= 1 + 300 // 64 + 1, True, ("quick reads with a Parse stay", mark, middle))
            check(1 <= parses(c) - parsed <= 2, True, ("the first Parse went", parsed, parses(c)))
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
        server = Server(program, directory, ["--engine-threads", THREADS, "--engine-min-us", "0"])
        try:
            with psycopg.connect(server.dsn(), autocommit=True) as c:
                check(c.execute("SHOW engine_threads").fetchone(), (THREADS,), "the engine threads asked for")
                for statement in SETUP:
                    c.execute(statement)
            same_answers(psycopg, server)
            parse_handover(psycopg, server)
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
        server = Server(program, directory, ["--engine-threads", THREADS, "--engine-min-us", "0"])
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
