#!/usr/bin/env python3
"""Writes on the engine threads (--engine-writes, on with --engine-threads):
an INSERT, UPDATE, DELETE or MERGE outside a block runs on a copy, which
hands the rows it changed to the server's engine; the server applies
them unless one moved on meanwhile, and then runs the statement itself.

A server with two engine threads, every statement sent to them
(--engine-min-us 0), runs a corpus of writes and a random workload
beside a server without engine threads, over the simple protocol and the
extended one: every reply (rows, command tags, errors) and every table
afterwards must be the same, and the writes the copies could carry must
have been applied from them; SERIAL and IDENTITY columns and NEXTVAL
give every value the server without engine threads gives, through
setval, RESTART, TRUNCATE ... RESTART IDENTITY, a rollback, a cycle and
a maximum. Then, on the threaded server: clients that write the same
rows at once keep every invariant (counters, transfers, keys inserted
from several clients), and the copies answer as the primary; a write of
a row another session's open transaction holds waits for it, as on the
primary; a write running on an engine thread is cancelled and changes
nothing; short writes do not wait for a long one; a pipeline reads its
own writes; a schema change between two writes; clients drawing from the
same sequences at once get every value once, each client's rising; a
restart, after which the sequences go on from the last value handed out,
and --engine-writes off.

Usage: engine_writes.py DSADB_BINARY
"""

import os
import random
import socket
import struct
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

    def stop(self):
        self.proc.terminate()
        _, err = self.proc.communicate(timeout=60)
        return self.proc.returncode, err.decode(errors="replace")


def message(kind, body):
    return kind + struct.pack("!i", len(body) + 4) + body


SYNC = message(b"S", b"")
DESCRIBE = message(b"D", b"P\0")
EXECUTE = message(b"E", b"\0\0\0\0\0")


def parse(sql):
    return message(b"P", b"\0" + sql.encode() + b"\0" + struct.pack("!h", 0))


def bind(values):
    body = b"\0\0" + struct.pack("!h", 0) + struct.pack("!h", len(values))
    for v in values:
        body += struct.pack("!i", -1) if v is None else struct.pack("!i", len(v.encode())) + v.encode()
    return message(b"B", body + struct.pack("!h", 0))


class Client:
    """A connection that speaks the protocol's messages."""

    def __init__(self, port):
        self.sock = socket.create_connection(("127.0.0.1", port))
        self.sock.settimeout(120)
        self.data = b""
        params = b"user\0dsadb\0database\0db\0\0"
        self.sock.sendall(struct.pack("!ii", len(params) + 8, 196608) + params)
        self.ready()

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

    def send(self, *messages):
        self.sock.sendall(b"".join(messages))

    def query(self, sql):
        """(rows, tags, error code) of a simple query."""
        self.send(message(b"Q", sql.encode() + b"\0"))
        return answer(self.ready())

    def extended(self, sql, values):
        self.send(parse(sql), bind(values), DESCRIBE, EXECUTE, SYNC)
        return answer(self.ready())

    def value(self, sql):
        rows, _, error = self.query(sql)
        assert error is None, (sql, error)
        return rows[0][0]

    def close(self):
        try:
            self.send(message(b"X", b""))
        finally:
            self.sock.close()


def answer(replies):
    rows, tags, error = [], [], None
    for kind, body in replies:
        if kind == b"D":
            at, row = 2, []
            for _ in range(struct.unpack("!h", body[:2])[0]):
                size = struct.unpack("!i", body[at:at + 4])[0]
                at += 4
                row.append(None if size < 0 else body[at:at + size].decode())
                at += max(size, 0)
            rows.append(tuple(row))
        elif kind == b"C":
            tags.append(body[:-1].decode())
        elif kind == b"E":
            for part in body.split(b"\0"):
                if part[:1] == b"C":
                    error = part[1:].decode()
        elif kind == b"Z":
            # The transaction's state after it: idle, in a block, or failed.
            tags.append("Z:" + body.decode())
    return rows, tags, error


def counts(c):
    return int(c.value("SHOW engine_writes_applied")), int(c.value("SHOW engine_writes_rerun"))


SCHEMA = [
    "CREATE TABLE kinds (id int PRIMARY KEY, i bigint, s smallint, n numeric(12,3), d double precision, "
    "r real, b boolean, t text, v varchar(20), ch char(4), by bytea, dt date, tm time, ts timestamp, "
    "tz timestamptz, iv interval, u uuid, j json, jb jsonb, ia int[], ta text[])",
    "CREATE TABLE plain (a int, b text)",
    "CREATE TABLE uq (id int PRIMARY KEY, code text UNIQUE, qty int CHECK (qty >= 0), note text NOT NULL "
    "DEFAULT 'none', total int GENERATED ALWAYS AS (qty * 2) STORED)",
    "CREATE TABLE ix (id int PRIMARY KEY, grp int, tag text)",
    "CREATE INDEX ix_grp ON ix (grp)",
    "CREATE TABLE src (id int PRIMARY KEY, val int)",
    "CREATE TABLE wide (id int PRIMARY KEY, big text, other int)",
    "CREATE TABLE seq (id serial PRIMARY KEY, x int)",
    "CREATE TABLE parent (id int PRIMARY KEY)",
    "CREATE TABLE child (id int PRIMARY KEY, p int REFERENCES parent (id))",
    "CREATE TABLE trig (id int PRIMARY KEY, x int)",
    "CREATE TABLE trig_log (n int)",
    "INSERT INTO parent VALUES (1), (2)",
    "INSERT INTO src SELECT x, x * 3 FROM generate_series(1, 50) x",
    "CREATE TABLE events (id int, at date NOT NULL, body text) PARTITION BY RANGE (at)",
    "CREATE TABLE events_2025 PARTITION OF events FOR VALUES FROM ('2025-01-01') TO ('2026-01-01')",
    "CREATE TABLE events_rest PARTITION OF events DEFAULT",
    "CREATE SCHEMA shop",
    "CREATE TABLE shop.orders (id int PRIMARY KEY, qty int)",
]

CORPUS = [
    "INSERT INTO kinds VALUES (1, 9000000000, 7, 123.456, 1.5, 2.25, true, 'hello', 'var', 'ab', '\\x00ff', "
    "'2026-12-27', '10:11:12', '2026-12-27 10:11:12.5', '2026-12-27 10:11:12+01', '1 day 2 hours', "
    "'a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11', '{\"a\": [1, 2]}', '{\"b\": {\"c\": null}}', '{1,2,3}', "
    "'{x,NULL,\"y z\"}')",
    "INSERT INTO kinds (id) VALUES (2), (3)",
    "UPDATE kinds SET n = n * 2, t = t || ' world', jb = jb || '{\"d\": 4}', ia = array_append(ia, 4) WHERE id = 1",
    "UPDATE kinds SET t = 'two', iv = interval '3 minutes', by = NULL WHERE id IN (2, 3) RETURNING id, t, iv",
    "SELECT * FROM kinds ORDER BY id",
    "DELETE FROM kinds WHERE id = 3 RETURNING id, b",
    "INSERT INTO plain VALUES (1, 'a'), (1, 'a'), (2, NULL)",
    "UPDATE plain SET b = 'z' WHERE a = 1",
    "DELETE FROM plain WHERE b IS NULL",
    "SELECT a, b FROM plain ORDER BY a, b",
    "INSERT INTO uq (id, code, qty) VALUES (1, 'A', 3), (2, 'B', 4) RETURNING total, note",
    "INSERT INTO uq (id, code, qty) VALUES (3, 'A', 1)",
    "INSERT INTO uq (id, code, qty) VALUES (3, 'C', -1)",
    "INSERT INTO uq (id, code, qty) VALUES (1, 'D', 1)",
    "UPDATE uq SET code = 'B' WHERE id = 1",
    "UPDATE uq SET qty = qty + 10 WHERE code = 'B' RETURNING id, qty, total",
    "UPDATE uq SET id = id + 100 WHERE id = 2",
    "INSERT INTO uq (id, code, qty) VALUES (5, 'E', 1) ON CONFLICT (id) DO NOTHING",
    "INSERT INTO uq (id, code, qty) VALUES (5, 'F', 2) ON CONFLICT (id) DO NOTHING",
    "INSERT INTO uq (id, code, qty) VALUES (5, 'G', 9) ON CONFLICT (id) DO UPDATE SET qty = excluded.qty "
    "RETURNING id, code, qty",
    "INSERT INTO uq (id, code, qty) VALUES (6, 'H', 1) ON CONFLICT (id) DO UPDATE SET qty = 0",
    "SELECT id, code, qty, note, total FROM uq ORDER BY id",
    "INSERT INTO ix SELECT x, x % 7, 't' || x FROM generate_series(1, 200) x",
    "UPDATE ix SET grp = 99 WHERE grp = 3",
    "DELETE FROM ix WHERE grp = 5",
    "SELECT count(*), sum(id) FROM ix WHERE grp = 99",
    "SELECT count(*) FROM ix WHERE grp = 5",
    "UPDATE ix SET tag = s.val::text FROM src s WHERE s.id = ix.id AND ix.id <= 10",
    "UPDATE ix SET tag = 'sub' WHERE id IN (SELECT id FROM src WHERE val % 2 = 0) AND id < 20",
    "DELETE FROM ix WHERE id > (SELECT max(id) - 5 FROM ix)",
    "SELECT id, grp, tag FROM ix WHERE id <= 30 ORDER BY id",
    "MERGE INTO ix t USING src s ON t.id = s.id WHEN MATCHED AND s.val > 120 THEN DELETE "
    "WHEN MATCHED THEN UPDATE SET tag = 'merged' WHEN NOT MATCHED THEN INSERT VALUES (s.id, -1, 'new')",
    "SELECT count(*), sum(grp) FROM ix",
    "INSERT INTO wide SELECT x, repeat('w', 5000) || x, 0 FROM generate_series(1, 30) x",
    "UPDATE wide SET other = other + 1",
    "UPDATE wide SET big = big || '!' WHERE id = 7",
    "SELECT id, length(big), other FROM wide WHERE id IN (1, 7, 30) ORDER BY id",
    "INSERT INTO seq (x) VALUES (1), (2)",
    "UPDATE seq SET x = x + 1",
    "SELECT id, x FROM seq ORDER BY id",
    "INSERT INTO child VALUES (1, 1)",
    "INSERT INTO child VALUES (2, 9)",
    "DELETE FROM parent WHERE id = 1",
    "UPDATE child SET p = 2 WHERE id = 1",
    "DELETE FROM parent WHERE id = 1",
    "SELECT * FROM child ORDER BY id",
    "INSERT INTO events VALUES (1, '2025-03-01', 'a'), (2, '2027-01-01', 'b'), (3, '2025-12-31', 'c')",
    "UPDATE events SET at = '2028-01-01' WHERE id = 1",
    "UPDATE events SET body = body || '!' WHERE at < '2026-01-01'",
    "DELETE FROM events WHERE id = 2",
    "SELECT id, at, body FROM events ORDER BY id",
    "SELECT id FROM events_rest ORDER BY id",
    "SET search_path = shop, public",
    "INSERT INTO orders VALUES (1, 5), (2, 6)",
    "UPDATE orders SET qty = qty * 10 WHERE id = 2",
    "SELECT * FROM shop.orders ORDER BY id",
    "RESET search_path",
    "INSERT INTO kinds (id, n) VALUES (4, 'NaN'::numeric)",
    "UPDATE kinds SET d = 1.0 / 0.0 WHERE id = 4",
    "INSERT INTO kinds (id, t) VALUES (NULL, 'no key')",
]


BLOCKS = [
    ["BEGIN", "INSERT INTO blk VALUES (1, 'a'), (2, 'b')", "UPDATE blk SET v = v || '!' WHERE id = 1",
     "SELECT * FROM blk ORDER BY id", "INSERT INTO blk VALUES (3, 'c')", "DELETE FROM blk WHERE id = 2",
     "SELECT count(*) FROM blk", "UPDATE blk SET id = id + 10 WHERE id = 3 RETURNING id, v", "COMMIT",
     "SELECT * FROM blk ORDER BY id"],
    ["BEGIN", "UPDATE blk SET v = 'x' WHERE id = 1", "INSERT INTO blk VALUES (4, 'd')", "SELECT * FROM blk ORDER BY id",
     "ROLLBACK", "SELECT * FROM blk ORDER BY id"],
    ["BEGIN", "INSERT INTO blk VALUES (5, 'e')", "INSERT INTO blk VALUES (5, 'dup')", "SELECT 1",
     "ROLLBACK", "SELECT * FROM blk ORDER BY id"],
    ["BEGIN", "INSERT INTO blk VALUES (6, 'f')", "SAVEPOINT s", "UPDATE blk SET v = 'g' WHERE id = 6",
     "ROLLBACK TO s", "UPDATE blk SET v = v || '?' WHERE id = 6", "SELECT * FROM blk ORDER BY id", "COMMIT"],
    ["BEGIN", "SELECT count(*) FROM blk", "UPDATE blk SET v = upper(v)", "SELECT * FROM blk ORDER BY id",
     "INSERT INTO blk SELECT id + 100, v FROM blk", "UPDATE blk SET v = v || '+' WHERE id > 100",
     "DELETE FROM blk WHERE id = 101", "SELECT * FROM blk ORDER BY id", "COMMIT"],
    ["BEGIN READ ONLY", "SELECT count(*) FROM blk", "UPDATE blk SET v = 'no'", "ROLLBACK"],
    ["BEGIN ISOLATION LEVEL REPEATABLE READ", "UPDATE blk SET v = v || 'r' WHERE id = 1",
     "SELECT * FROM blk WHERE id = 1", "COMMIT"],
    ["BEGIN", "INSERT INTO seq (x) VALUES (9)", "UPDATE blk SET v = 'after a sequence' WHERE id = 1",
     "SELECT x FROM seq ORDER BY id", "COMMIT"],
    ["BEGIN", "UPDATE blk SET v = 'locked' WHERE id = 1", "SELECT * FROM blk WHERE id = 1 FOR UPDATE",
     "UPDATE blk SET v = v || '.' WHERE id = 1", "COMMIT", "SELECT * FROM blk WHERE id = 1"],
    ["BEGIN", "INSERT INTO blk VALUES (20, 'u')", "INSERT INTO blk VALUES (21, 'v')",
     "INSERT INTO blk VALUES (22, 'w')", "SELECT * FROM blk WHERE id >= 20 ORDER BY id",
     "DELETE FROM blk WHERE id = 21", "INSERT INTO blk VALUES (21, 'again')", "INSERT INTO blk VALUES (23, 'x')",
     "UPDATE blk SET v = v || '#' WHERE id > 20", "SELECT * FROM blk WHERE id >= 20 ORDER BY id", "COMMIT",
     "SELECT * FROM blk WHERE id >= 20 ORDER BY id"],
]


def blocks(threaded, plain):
    """Transaction blocks: every statement answers alike, its block's
    state too; their reads and writes ran on the copies."""
    a, b = Client(threaded.port), Client(plain.port)
    for c in (a, b):
        check(c.query("CREATE TABLE blk (id int PRIMARY KEY, v text)")[2], None, "blk")
    before = counts(a)
    for block in BLOCKS:
        for statement in block:
            check(a.query(statement), b.query(statement), ("in a block", statement))
    # The extended protocol inside a block, as drivers send it.
    for c in (a, b):
        c.query("BEGIN")
    for sql, values in [("INSERT INTO blk VALUES ($1, $2)", ["50", "p"]),
                        ("UPDATE blk SET v = v || $1 WHERE id = $2 RETURNING v", ["q", "50"]),
                        ("SELECT v FROM blk WHERE id = $1", ["50"])]:
        check(a.extended(sql, values), b.extended(sql, values), ("extended in a block", sql))
    for c in (a, b):
        check(c.query("COMMIT")[1], ["COMMIT", "Z:I"], "the extended block commits")
    applied, rerun = counts(a)
    check(applied - before[0] >= 12, True, ("block statements applied from the copies", applied - before[0]))
    a.close()
    b.close()


def corpus(threaded, plain):
    """Every statement of the corpus, simple and extended, answers alike."""
    a, b = Client(threaded.port), Client(plain.port)
    for statement in SCHEMA:
        for c in (a, b):
            check(c.query(statement)[2], None, statement)
    before = counts(a)
    for statement in CORPUS:
        check(a.query(statement), b.query(statement), statement)
    # The extended protocol: a Parse, Bind, Describe and Execute with a Sync.
    for sql, values in [("INSERT INTO src VALUES ($1, $2)", ["100", "7"]),
                        ("UPDATE src SET val = val + $1 WHERE id = $2 RETURNING val", ["5", "100"]),
                        ("UPDATE src SET val = $1 WHERE id > $2", ["0", "45"]),
                        ("DELETE FROM src WHERE id = $1 RETURNING id", ["49"]),
                        ("INSERT INTO src VALUES ($1, $2)", ["100", "1"]),
                        ("SELECT sum(val) FROM src", [])]:
        check(a.extended(sql, values), b.extended(sql, values), sql)
    # Triggers: the database keeps its writes on the primary, alike.
    trigger = ("CREATE TRIGGER t AFTER INSERT ON trig FOR EACH ROW INSERT INTO trig_log VALUES (1)")
    for c in (a, b):
        check(c.query(trigger)[2], None, "a trigger")
    for statement in ["INSERT INTO trig VALUES (1, 1)", "UPDATE src SET val = val + 1 WHERE id = 1",
                      "SELECT count(*) FROM trig_log", "SELECT val FROM src WHERE id = 1"]:
        check(a.query(statement), b.query(statement), statement)
    for c in (a, b):
        check(c.query("DROP TRIGGER t")[2], None, "the trigger dropped")
    applied, rerun = counts(a)
    check(applied - before[0] >= 25, True, ("the corpus's writes applied from the copies", applied, rerun))
    check(rerun - before[1] >= 12, True, ("errors, sequences, foreign keys and triggers ran on the primary", rerun))
    a.close()
    b.close()


TABLES = ["kinds", "plain", "uq", "ix", "src", "wide", "seq", "child", "parent", "trig", "trig_log", "rnd",
          "rnd_u", "events", "shop.orders", "blk"]


def random_workload(threaded, plain, seed, rounds):
    """Random statements over two tables, the same on both servers."""
    rng = random.Random(seed)
    a, b = Client(threaded.port), Client(plain.port)
    for statement in ["CREATE TABLE rnd (id int PRIMARY KEY, x int, y text, z double precision)",
                      "CREATE TABLE rnd_u (k int PRIMARY KEY, u text UNIQUE, n int)",
                      "CREATE INDEX rnd_x ON rnd (x)"]:
        for c in (a, b):
            check(c.query(statement)[2], None, statement)
    block = None
    for _ in range(rounds):
        # Now and then a transaction block, committed or rolled back.
        if block is None and rng.random() < 0.08:
            block = rng.randrange(2, 6)
            check(a.query("BEGIN"), b.query("BEGIN"), "a random block")
        elif block is not None:
            block -= 1
            if block <= 0:
                end = rng.choice(["COMMIT", "COMMIT", "ROLLBACK"])
                check(a.query(end), b.query(end), ("a random block's end", end))
                block = None
        kind = rng.randrange(9)
        k = rng.randrange(60)
        if kind == 0:
            sql = "INSERT INTO rnd VALUES (%d, %d, %s, %s)" % (
                k, rng.randrange(10), rng.choice(["NULL", "'y%d'" % rng.randrange(5), "''"]),
                rng.choice(["NULL", "%d.5" % rng.randrange(100)]))
        elif kind == 1:
            sql = "UPDATE rnd SET x = x + %d, y = coalesce(y, '') || 'u' WHERE id %% 7 = %d" % (
                rng.randrange(5), rng.randrange(7))
        elif kind == 2:
            sql = "DELETE FROM rnd WHERE x = %d RETURNING id" % rng.randrange(10)
        elif kind == 3:
            sql = "INSERT INTO rnd_u VALUES (%d, 'u%d', %d) ON CONFLICT (k) DO UPDATE SET n = rnd_u.n + 1" % (
                k % 20, rng.randrange(25), rng.randrange(9))
        elif kind == 4:
            sql = "UPDATE rnd_u SET u = 'u%d' WHERE k = %d" % (rng.randrange(25), k % 20)
        elif kind == 5:
            sql = "UPDATE rnd SET id = id + 100 WHERE id = %d" % k
        elif kind == 6:
            sql = ("MERGE INTO rnd t USING (SELECT %d AS id, %d AS x) s ON t.id = s.id WHEN MATCHED THEN "
                   "UPDATE SET x = t.x * 2 WHEN NOT MATCHED THEN INSERT VALUES (s.id, s.x, 'm', 0)" % (
                       k, rng.randrange(10)))
        elif kind == 7:
            sql = "INSERT INTO rnd SELECT id + 200, x, y, z FROM rnd WHERE x = %d ON CONFLICT DO NOTHING" % (
                rng.randrange(10))
        else:
            sql = "SELECT count(*), sum(x), min(y) FROM rnd WHERE x < %d" % rng.randrange(10)
        if rng.random() < 0.3:
            check(a.extended(sql, []), b.extended(sql, []), sql)
        else:
            check(a.query(sql), b.query(sql), sql)
    if block is not None:
        check(a.query("COMMIT"), b.query("COMMIT"), "the last random block")
    a.close()
    b.close()


SEQUENCE_SCHEMA = [
    "CREATE TABLE s_serial (id serial PRIMARY KEY, x int)",
    "CREATE TABLE s_big (id bigserial PRIMARY KEY, x int)",
    "CREATE TABLE s_small (id smallserial PRIMARY KEY, x int)",
    "CREATE TABLE s_always (id int GENERATED ALWAYS AS IDENTITY PRIMARY KEY, x int)",
    "CREATE TABLE s_default (id bigint GENERATED BY DEFAULT AS IDENTITY (START WITH 100 INCREMENT BY 5) "
    "PRIMARY KEY, x int)",
    "CREATE SEQUENCE s_down INCREMENT -3 MINVALUE 1 MAXVALUE 1000 START 1000",
    "CREATE SEQUENCE s_cycle MAXVALUE 3 CYCLE",
    "CREATE SEQUENCE s_short MAXVALUE 70",
    "CREATE TABLE s_log (a bigint, b bigint, c int)",
]

# Statements that move the sequences another way between the rounds.
SEQUENCE_CHANGES = {
    20: ["SELECT setval('s_serial_id_seq', 500)", "SELECT last_value, is_called FROM s_serial_id_seq"],
    25: ["ALTER SEQUENCE s_big_id_seq RESTART WITH 7000", "ALTER SEQUENCE s_down INCREMENT BY -2"],
    30: ["TRUNCATE s_always RESTART IDENTITY"],
    35: ["ALTER TABLE s_default ALTER COLUMN id RESTART WITH 3", "SELECT setval('s_down', 400, false)"],
    40: ["BEGIN", "TRUNCATE s_always RESTART IDENTITY", "INSERT INTO s_always (x) VALUES (-1) RETURNING id",
         "ROLLBACK", "SELECT sequencename, last_value FROM pg_sequences ORDER BY 1"],
    45: ["ALTER SEQUENCE s_serial_id_seq INCREMENT BY 10"],
    50: ["BEGIN", "INSERT INTO s_serial (x) VALUES (0) RETURNING id",
         "INSERT INTO s_always (x) VALUES (0) RETURNING id", "COMMIT"],
}


def sequence_round(i):
    return ["INSERT INTO s_serial (x) VALUES (%d) RETURNING id, x" % i,
            "INSERT INTO s_big (x) VALUES (%d), (%d) RETURNING id" % (i, -i),
            "INSERT INTO s_small (x) VALUES (%d) RETURNING id" % i,
            "INSERT INTO s_always (x) VALUES (%d) RETURNING id" % i,
            "INSERT INTO s_default (x) VALUES (%d) RETURNING id" % i,
            "INSERT INTO s_log VALUES (nextval('s_down'), nextval('s_cycle'), %d) RETURNING a, b, c" % i,
            "UPDATE s_serial SET x = nextval('s_short') WHERE id = (SELECT max(id) FROM s_serial) RETURNING x",
            "SELECT currval('s_serial_id_seq'), currval('s_down')"]


def sequences(threaded, plain):
    """SERIAL and IDENTITY columns and NEXTVAL draw on the copies, from
    the values the server's engine shares with them: every id and value
    as a server without engine threads gives, through setval, RESTART,
    TRUNCATE ... RESTART IDENTITY, a rollback, a cycle and a maximum."""
    a, b = Client(threaded.port), Client(plain.port)
    for statement in SEQUENCE_SCHEMA:
        for c in (a, b):
            check(c.query(statement)[2], None, statement)
    before = counts(a)
    ranges = int(a.value("SHOW engine_sequence_ranges"))
    for i in range(75):
        for statement in SEQUENCE_CHANGES.get(i, []) + sequence_round(i):
            check(a.query(statement), b.query(statement), (i, statement))
    for table in ("s_serial", "s_big", "s_small", "s_always", "s_default", "s_log"):
        sql = "SELECT * FROM %s ORDER BY 1, 2" % table
        check(a.query(sql), b.query(sql), ("the table afterwards", table))
    sql = "SELECT sequencename, last_value FROM pg_sequences ORDER BY 1"
    check(a.query(sql), b.query(sql), "the sequences afterwards")
    applied, rerun = counts(a)
    check(applied - before[0] >= 300, True, ("sequences' writes applied from the copies", applied - before[0],
                                             rerun - before[1]))
    check(int(a.value("SHOW engine_sequence_ranges")) > ranges, True, "values shared with the copies")
    a.close()
    b.close()


def sequence_clients(server, clients, rounds):
    """Clients drawing from the same sequences at once: every id once,
    each client's rising in the order it drew them, as one sequence's."""
    setup = Client(server.port)
    for statement in ["CREATE TABLE sc_serial (id serial PRIMARY KEY, who int)",
                      "CREATE TABLE sc_ident (id bigint GENERATED ALWAYS AS IDENTITY PRIMARY KEY, who int)"]:
        check(setup.query(statement)[2], None, statement)
    before = counts(setup)
    got = [[] for _ in range(clients)]
    errors = []

    def work(w):
        c = Client(server.port)
        for i in range(rounds):
            for kind, sql in (("ser", "INSERT INTO sc_serial (who) VALUES (%d) RETURNING id" % w),
                              ("ide", "INSERT INTO sc_ident (who) VALUES (%d), (%d) RETURNING id" % (w, w))):
                rows, _, error = c.query(sql)
                if error:
                    errors.append(error)
                else:
                    got[w].append((kind, [int(r[0]) for r in rows]))
        c.close()

    threads = [threading.Thread(target=work, args=(w,)) for w in range(clients)]
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    check(errors, [], "no errors")
    every = {"ser": [], "ide": []}
    for w in range(clients):
        for kind in every:
            ids = [i for k, drawn in got[w] if k == kind for i in drawn]
            check(ids == sorted(ids), True, ("a client's ids rise", kind, w))
            every[kind] += ids
    for kind, table in (("ser", "sc_serial"), ("ide", "sc_ident")):
        check(len(set(every[kind])), len(every[kind]), ("every id once", kind))
        check(setup.query("SELECT count(*), count(DISTINCT id), max(id) FROM %s" % table)[0],
              [(str(len(every[kind])), str(len(every[kind])), str(max(every[kind])))], ("the table", table))
    after = counts(setup)
    check(after[0] - before[0] > clients * rounds, True, ("applied from the copies", after, before))
    # More values than a range holds, in one statement: consecutive, after the others.
    rows, _, error = setup.query("INSERT INTO sc_serial (who) SELECT -1 FROM generate_series(1, 5000) RETURNING id")
    ids = [int(r[0]) for r in rows]
    check(error, None, "a statement of 5000 values")
    check(ids, list(range(ids[0], ids[0] + 5000)), "its values consecutive")
    check(ids[0] > max(every["ser"]), True, "after every value drawn before")
    rows = setup.query("INSERT INTO sc_serial (who) VALUES (-2) RETURNING id")[0]
    check(int(rows[0][0]), ids[-1] + 1, "the next value")
    setup.close()


def same_tables(threaded, plain):
    a, b = Client(threaded.port), Client(plain.port)
    for table in TABLES:
        sql = "SELECT * FROM %s ORDER BY 1, 2" % table if table not in ("trig_log",) else \
              "SELECT * FROM %s ORDER BY 1" % table
        check(a.query(sql), b.query(sql), ("the table afterwards", table))
    a.close()
    b.close()


def contended(server, clients, rounds):
    """Clients writing the same rows at once keep the invariants."""
    setup = Client(server.port)
    for statement in ["CREATE TABLE counters (id int PRIMARY KEY, n int)",
                      "INSERT INTO counters SELECT x, 0 FROM generate_series(1, 8) x",
                      "CREATE TABLE acct (id int PRIMARY KEY, bal int)",
                      "INSERT INTO acct SELECT x, 1000 FROM generate_series(1, 50) x",
                      "CREATE TABLE keys (k int PRIMARY KEY, who int)"]:
        check(setup.query(statement)[2], None, statement)
    before = counts(setup)
    errors = []
    done = [0] * clients

    def work(w):
        rng = random.Random(w)
        c = Client(server.port)
        try:
            for i in range(rounds):
                for sql in ["UPDATE counters SET n = n + 1 WHERE id = %d" % rng.randint(1, 8),
                            "UPDATE acct SET bal = CASE WHEN id = %d THEN bal - %d ELSE bal + %d END "
                            "WHERE id IN (%d, %d)" % ((lambda a, b, m: (a, m, m, a, b))(
                                *rng.sample(range(1, 51), 2), rng.randint(1, 9))),
                            "INSERT INTO keys VALUES (%d, %d) ON CONFLICT DO NOTHING" % (rng.randrange(300), w)]:
                    rows, tags, error = c.query(sql)
                    if error:
                        errors.append((sql, error))
                done[w] += 1
        finally:
            c.close()

    threads = [threading.Thread(target=work, args=(w,)) for w in range(clients)]
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    check(errors, [], "no write failed")
    check(setup.value("SELECT sum(n) FROM counters"), str(clients * rounds), "every increment counted")
    check(setup.query("SELECT sum(bal), count(*) FROM acct")[0], [("50000", "50")], "transfers keep the total")
    distinct = setup.value("SELECT count(*) FROM keys")
    check(int(distinct) <= 300 and int(distinct) > 0, True, "keys from several clients, each once")
    applied, rerun = counts(setup)
    check(applied - before[0] > rounds, True, ("applied from the copies", applied - before[0]))
    # The primary (a block keeps a read there) and a copy answer alike.
    queries = ["SELECT id, n FROM counters ORDER BY id", "SELECT id, bal FROM acct ORDER BY id",
               "SELECT k, who FROM keys ORDER BY k"]
    setup.query("BEGIN")
    primary = [setup.query(q)[0] for q in queries]
    setup.query("COMMIT")
    check([setup.query(q)[0] for q in queries], primary, "the copies as the primary")
    setup.close()
    return applied - before[0], rerun - before[1]


def block_transfers(server, clients, rounds, scheduler):
    """Transfers in transaction blocks from several clients at once, their
    statements on the copies: deadlocks (pessimistic) and lost validations
    (optimistic) fail a block, which runs again; the total stays."""
    setup = Client(server.port)
    table = "bank_" + scheduler
    for statement in ["CREATE TABLE %s (id int PRIMARY KEY, bal int)" % table,
                      "INSERT INTO %s SELECT x, 100 FROM generate_series(1, 20) x" % table]:
        check(setup.query(statement)[2], None, statement)
    before = counts(setup)
    unexpected, retried = [], [0]

    def work(w):
        rng = random.Random(1000 + w)
        c = Client(server.port)
        check(c.query("SET concurrency_control = %s" % scheduler)[2], None, "the scheduler")
        try:
            for _ in range(rounds):
                a, b = rng.sample(range(1, 21), 2)
                m = rng.randint(1, 5)
                while True:
                    failed = None
                    for sql in ["BEGIN",
                                "UPDATE %s SET bal = bal - %d WHERE id = %d" % (table, m, a),
                                "SELECT bal FROM %s WHERE id = %d" % (table, a),
                                "UPDATE %s SET bal = bal + %d WHERE id = %d" % (table, m, b),
                                "COMMIT"]:
                        rows, tags, error = c.query(sql)
                        if error:
                            failed = error
                            break
                        if sql == "COMMIT" and "ROLLBACK" in tags:
                            failed = "rolled back"
                            break
                    if failed is None:
                        break
                    if failed not in ("40001", "40P01", "rolled back"):
                        unexpected.append(failed)
                    retried[0] += 1
                    c.query("ROLLBACK")
        finally:
            c.close()

    threads = [threading.Thread(target=work, args=(w,)) for w in range(clients)]
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    check(unexpected, [], ("only serialization failures and deadlocks", scheduler))
    check(setup.query("SELECT sum(bal), count(*) FROM %s" % table)[0], [("2000", "20")],
          ("blocks keep the total", scheduler))
    # How many the copies applied rests on timing: a busy machine has more
    # statements miss and run on the primary. Some must still be theirs.
    applied, rerun = counts(setup)
    check(applied - before[0] > 0, True, ("block statements applied", scheduler, applied - before[0]))
    setup.close()
    return retried[0]


def waits_for_lock(server):
    """A write of a row another open transaction updated waits for it."""
    a, b = Client(server.port), Client(server.port)
    check(a.query("CREATE TABLE held (id int PRIMARY KEY, n int)")[2], None, "held")
    check(a.query("INSERT INTO held VALUES (1, 0), (2, 0)")[2], None, "held rows")
    check(a.query("BEGIN")[2], None, "begin")
    check(a.query("UPDATE held SET n = n + 10 WHERE id = 1")[2], None, "the holder's update")
    result = []

    def second():
        t0 = time.time()
        result.append((b.query("UPDATE held SET n = n + 1 WHERE id = 1"), time.time() - t0))

    t = threading.Thread(target=second)
    t.start()
    time.sleep(0.6)
    check(t.is_alive(), True, "the second write waits for the holder")
    check(b.sock is not None, True, "")
    check(a.query("COMMIT")[2], None, "the holder commits")
    t.join(30)
    check(result[0][0][1], ["UPDATE 1", "Z:I"], "the second write ran after")
    check(result[0][1] >= 0.5, True, "it waited")
    check(a.value("SELECT n FROM held WHERE id = 1"), "11", "both changes kept")
    # A row the open transaction does not hold goes on at once.
    check(a.query("BEGIN")[2], None, "begin again")
    check(a.query("UPDATE held SET n = 5 WHERE id = 1")[2], None, "hold row 1")
    t0 = time.time()
    check(b.query("UPDATE held SET n = 7 WHERE id = 2")[1], ["UPDATE 1", "Z:I"], "another row")
    check(time.time() - t0 < 5, True, "no wait for another row")
    check(a.query("ROLLBACK")[2], None, "rollback")
    check(a.query("SELECT id, n FROM held ORDER BY id")[0], [("1", "11"), ("2", "7")], "after the rollback")
    a.close()
    b.close()


def cancelled(server):
    """A write running on an engine thread is cancelled and changes nothing."""
    c = Client(server.port)
    check(c.query("CREATE TABLE slow (id int PRIMARY KEY, v bigint)")[2], None, "slow")
    check(c.query("INSERT INTO slow SELECT x, 0 FROM generate_series(1, 4000) x")[2], None, "slow rows")
    pid = c.value("SELECT pg_backend_pid()")
    key = None
    # The BackendKeyData of a fresh connection carries its secret.
    raw = socket.create_connection(("127.0.0.1", server.port))
    params = b"user\0dsadb\0database\0db\0\0"
    raw.sendall(struct.pack("!ii", len(params) + 8, 196608) + params)
    data = b""
    while b"Z\0\0\0\x05" not in data:
        data += raw.recv(65536)
    at = data.index(b"K\0\0\0\x0c")
    pid2, key = struct.unpack("!ii", data[at + 5:at + 13])
    raw.sendall(message(b"Q", b"UPDATE slow SET v = (SELECT count(*) FROM slow s, slow t WHERE s.id % 97 = "
                        b"t.id % 89 AND s.id > slow.id) WHERE id < 3000\0"))
    time.sleep(0.5)
    cancel = socket.create_connection(("127.0.0.1", server.port))
    cancel.sendall(struct.pack("!iiii", 16, 80877102, pid2, key))
    cancel.close()
    data = b""
    raw.settimeout(120)
    while not data.endswith(b"Z\0\0\0\x05I"):
        chunk = raw.recv(65536)
        if not chunk:
            break
        data += chunk
    check(b"57014" in data, True, "the write was cancelled")
    raw.close()
    check(c.value("SELECT count(*) FROM slow WHERE v <> 0"), "0", "nothing of it applied")
    del pid
    c.close()


def long_and_short(server):
    """Short writes do not wait while a long one runs on an engine thread."""
    c = Client(server.port)
    check(c.query("CREATE TABLE longrun (id int PRIMARY KEY, g int, v bigint)")[2], None, "longrun")
    check(c.query("INSERT INTO longrun SELECT x, x % 50, 0 FROM generate_series(1, 5000) x")[2], None, "rows")
    check(c.query("CREATE TABLE quick (id int PRIMARY KEY)")[2], None, "quick")
    latencies, stop = [], [False]

    def shorts():
        q = Client(server.port)
        i = 0
        while not stop[0]:
            t0 = time.time()
            check(q.query("INSERT INTO quick VALUES (%d)" % i)[2], None, "a short insert")
            latencies.append(time.time() - t0)
            i += 1
        q.close()

    t = threading.Thread(target=shorts)
    t.start()
    time.sleep(0.3)
    t0 = time.time()
    rows, tags, error = c.query("UPDATE longrun SET v = (SELECT count(*) FROM longrun b WHERE (b.id * 7) % 5000 "
                                "> longrun.id) WHERE id <= 2500")
    took = time.time() - t0
    time.sleep(0.2)
    stop[0] = True
    t.join()
    check((error, tags), (None, ["UPDATE 2500", "Z:I"]), "the long write")
    check(c.value("SELECT count(*) FROM longrun WHERE v > 0"), "2500", "applied")
    slowest = max(latencies)
    check(slowest < max(took / 3, 0.05), True, ("short writes went on", slowest, took))
    c.close()
    return took, slowest


def pipelined(server):
    """A pipeline's write, then its read, in one round: the read sees it."""
    c = Client(server.port)
    check(c.query("CREATE TABLE pipe (id int PRIMARY KEY, v int)")[2], None, "pipe")
    for i in range(30):
        c.send(parse("INSERT INTO pipe VALUES (%d, %d)" % (i, i)), bind([]), EXECUTE, SYNC,
               parse("SELECT count(*), sum(v) FROM pipe"), bind([]), DESCRIBE, EXECUTE, SYNC)
        first = answer(c.ready())
        second = answer(c.ready())
        check(first[1], ["INSERT 0 1", "Z:I"], "the pipeline's write")
        check(second[0], [(str(i + 1), str(i * (i + 1) // 2))], "the pipeline's read sees it")
    c.close()


def schema_between(server):
    c = Client(server.port)
    for statement in ["CREATE TABLE evolve (id int PRIMARY KEY, a int)", "INSERT INTO evolve VALUES (1, 1)",
                      "ALTER TABLE evolve ADD COLUMN b text DEFAULT 'x'", "UPDATE evolve SET b = 'y' WHERE id = 1",
                      "INSERT INTO evolve VALUES (2, 2, 'z')", "ALTER TABLE evolve DROP COLUMN a",
                      "UPDATE evolve SET b = b || '!'"]:
        check(c.query(statement)[2], None, statement)
    check(c.query("SELECT * FROM evolve ORDER BY id")[0], [("1", "y!"), ("2", "z!")], "writes across changes")
    c.close()


def main():
    program = os.path.abspath(sys.argv[1])
    with tempfile.TemporaryDirectory() as root:
        threaded = Server(program, os.path.join(root, "threaded"),
                          ["--engine-threads", "2", "--engine-min-us", "0"])
        plain = Server(program, os.path.join(root, "plain"), [])
        try:
            c = Client(threaded.port)
            check(c.value("SHOW engine_writes"), "on", "writes go to the engines by default")
            c.close()
            corpus(threaded, plain)
            blocks(threaded, plain)
            for seed in range(3):
                random_workload(threaded, plain, seed, 150)
                for c in (Client(threaded.port), Client(plain.port)):
                    c.query("DROP TABLE rnd")
                    c.query("DROP TABLE rnd_u")
                    c.close()
            random_workload(threaded, plain, 99, 200)
            same_tables(threaded, plain)
            sequences(threaded, plain)
        finally:
            code, err = plain.stop()
        check(code, 0, ("a clean stop", err[-400:]))
        try:
            contended(threaded, 6, 120)
            block_transfers(threaded, 5, 60, "pessimistic")
            block_transfers(threaded, 5, 60, "optimistic")
            waits_for_lock(threaded)
            cancelled(threaded)
            long_and_short(threaded)
            pipelined(threaded)
            schema_between(threaded)
            sequence_clients(threaded, 4, 150)
            c = Client(threaded.port)
            kept = c.query("SELECT id, n FROM counters ORDER BY id")[0]
            last = [c.value("SELECT max(id) FROM %s" % table) for table in ("s_serial", "s_always", "sc_serial")]
            c.close()
        finally:
            code, err = threaded.stop()
        check(code, 0, ("a clean stop", err[-400:]))
        # Started again: every applied write is in the store.
        threaded = Server(program, os.path.join(root, "threaded"),
                          ["--engine-threads", "2", "--engine-min-us", "0", "--engine-writes", "off"])
        try:
            c = Client(threaded.port)
            check(c.query("SELECT id, n FROM counters ORDER BY id")[0], kept, "after a restart")
            check(c.value("SHOW engine_writes"), "off", "--engine-writes off")
            check(c.query("UPDATE counters SET n = n + 1")[1], ["UPDATE 8", "Z:I"], "a write")
            check(counts(c), (0, 0), "none on the copies")
            # The values the copies' ranges did not hand out came back.
            for table, step, top in zip(("s_serial", "s_always", "sc_serial"), (10, 1, 1), last):
                check(c.value("INSERT INTO %s DEFAULT VALUES RETURNING id" % table), str(int(top) + step),
                      ("the next value after a restart", table))
            c.close()
        finally:
            code, err = threaded.stop()
        check(code, 0, ("a clean stop after the restart", err[-400:]))
    print("engine writes: %d checks passed" % CHECKS[0])


if __name__ == "__main__":
    main()
