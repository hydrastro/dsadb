#!/usr/bin/env python3
"""PostgreSQL's logical replication out of dsadb: replication slots and
pgoutput, read with the replication protocol and, when PostgreSQL's
binaries are at hand, by a PostgreSQL that subscribes.

A client of its own (replication=database) creates slots (permanent,
TEMPORARY, USE_SNAPSHOT), streams them (START_REPLICATION SLOT ...
LOGICAL) and decodes every message: Begin, Relation, Insert, Update with
the old key or row, Delete, Truncate and Commit. Applied to a replica of
the tables, they must give what dsadb holds, as its own text values.
A slot's consumer that comes back reads on from what it confirmed,
nothing twice and nothing lost: across restarts, writes made while the
server was down, a kill -9 in the middle of writes, a compaction and
one in the background.
The history kept for the slots is pruned as they confirm and goes with
the last of them. With PostgreSQL's binaries (initdb on PATH or under
/usr/lib/postgresql, not as root), a cluster of its own subscribes with
CREATE SUBSCRIPTION and ends with the same rows, of every type.

Usage: pgoutput.py DSADB_CLI [seed]
"""
import glob
import os
import random
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import uuid

CHECKS = [0]


def check(got, want, context):
    CHECKS[0] += 1
    if got != want and isinstance(got, list) and isinstance(want, list):
        extra = [r for r in got if r not in want]
        missing = [r for r in want if r not in got]
        if extra and missing and isinstance(extra[0], tuple):
            # The first row of each with the same first column: its columns that differ.
            pairs = [(e, m) for e in extra for m in missing if e[0] == m[0]][:1]
            for e, m in pairs:
                raise AssertionError((context, "row", e[0], "columns (got, want)",
                                      [(i, a, b) for i, (a, b) in enumerate(zip(e, m)) if a != b],
                                      len(extra), "rows differ"))
        raise AssertionError((context, "unexpected", extra[:3], "missing", missing[:3]))
    assert got == want, (context, got, want)


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


class Server:
    def __init__(self, program, directory, extra=()):
        self.program, self.directory, self.extra = program, directory, list(extra)
        self.port = free_port()
        self.start()

    def start(self):
        self.process = subprocess.Popen([self.program, "--database", self.directory, "--serve", "--host",
                                         "127.0.0.1", "--port", str(self.port), "--no-socket", "--auth", "trust"]
                                        + self.extra, stderr=subprocess.PIPE, text=True)
        deadline = time.time() + 20
        while time.time() < deadline:
            try:
                socket.create_connection(("127.0.0.1", self.port), timeout=0.2).close()
                return
            except OSError:
                time.sleep(0.05)
        raise RuntimeError("server did not start")

    def dsn(self):
        return "host=127.0.0.1 port=%d user=tester dbname=db" % self.port

    def stop(self):
        self.process.terminate()
        _, err = self.process.communicate(timeout=30)
        check(self.process.returncode, 0, err)

    def kill(self):
        self.process.send_signal(signal.SIGKILL)
        self.process.communicate(timeout=30)


def lsn(text):
    high, low = text.split("/")
    return (int(high, 16) << 32) | int(low, 16)


def lsn_text(n):
    return "%X/%X" % (n >> 32, n & 0xFFFFFFFF)


class Failed(Exception):
    def __init__(self, fields):
        Exception.__init__(self, fields.get("M"))
        self.sqlstate, self.fields = fields.get("C"), fields


def error_fields(body):
    fields = {}
    for part in body.split(b"\0"):
        if part:
            fields[chr(part[0])] = part[1:].decode()
    return fields


class Connection:
    """PostgreSQL's protocol, plainly: simple queries (values as the server
    sends their text) and, with replication=database, the replication
    commands and the COPY BOTH stream."""

    def __init__(self, port, replication=True):
        self.sock = socket.create_connection(("127.0.0.1", port))
        self.buffer = b""
        params = b"user\0tester\0database\0db\0"
        if replication:
            params += b"replication\0database\0"
        body = struct.pack("!I", 196608) + params + b"\0"
        self.sock.sendall(struct.pack("!I", len(body) + 4) + body)
        self.parameters = {}
        while True:
            kind, body = self.message()
            if kind == b"S":
                name, value = body.split(b"\0")[:2]
                self.parameters[name.decode()] = value.decode()
            elif kind == b"E":
                raise Failed(error_fields(body))
            elif kind == b"Z":
                break

    def fill(self, n, timeout):
        self.sock.settimeout(timeout)
        while len(self.buffer) < n:
            data = self.sock.recv(1 << 16)
            if not data:
                raise EOFError("the server closed the connection")
            self.buffer += data

    def message(self, timeout=30):
        """The next message whole: a timeout consumes nothing."""
        self.fill(5, timeout)
        size = struct.unpack("!I", self.buffer[1:5])[0]
        self.fill(1 + size, timeout)
        kind, body = self.buffer[:1], self.buffer[5:1 + size]
        self.buffer = self.buffer[1 + size:]
        return kind, body

    def send(self, kind, body):
        self.sock.sendall(kind + struct.pack("!I", len(body) + 4) + body)

    def query(self, sql):
        """Rows (text or None), the column names, the last command tag; an
        error raised once the server is ready again."""
        self.send(b"Q", sql.encode() + b"\0")
        rows, names, tag, failure = [], [], None, None
        while True:
            kind, body = self.message()
            if kind == b"T":
                count = struct.unpack("!H", body[:2])[0]
                at, names = 2, []
                for _ in range(count):
                    end = body.index(b"\0", at)
                    names.append(body[at:end].decode())
                    at = end + 1 + 18
            elif kind == b"D":
                rows.append(tuple_values(body))
            elif kind == b"C":
                tag = body[:-1].decode()
            elif kind == b"E":
                failure = Failed(error_fields(body))
            elif kind == b"H":
                pass
            elif kind == b"d":
                rows.append(body)
            elif kind == b"Z":
                if failure:
                    raise failure
                return rows, names, tag

    def start(self, slot, at="0/0", publications="p", extra=""):
        self.send(b"Q", ("START_REPLICATION SLOT %s LOGICAL %s (proto_version '1', publication_names '%s'%s)"
                         % (slot, at, publications, extra)).encode() + b"\0")
        kind, body = self.message()
        if kind == b"E":
            failure = Failed(error_fields(body))
            while self.message()[0] != b"Z":
                pass
            raise failure
        check(kind, b"W", "CopyBothResponse")

    def status(self, flushed, reply=False):
        now = int((time.time() - 946684800) * 1e6)
        self.send(b"d", b"r" + struct.pack("!QQQqB", flushed, flushed, flushed, now, 1 if reply else 0))

    def done(self):
        """CopyDone: what follows until the server is ready (a pgoutput
        stream's ending, as PostgreSQL's subscriber reads it)."""
        self.send(b"c", b"")
        seen = []
        while True:
            kind, body = self.message()
            if kind == b"d":
                continue
            seen.append((kind, body))
            if kind == b"Z":
                return seen

    def close(self):
        try:
            self.send(b"X", b"")
        except OSError:
            pass
        self.sock.close()


def copy_values(line):
    """A row of COPY's text format, its escapes undone."""
    values = []
    for field in line.rstrip(b"\n").split(b"\t"):
        if field == b"\\N":
            values.append(None)
            continue
        out, i = bytearray(), 0
        while i < len(field):
            c = field[i:i + 1]
            if c == b"\\" and i + 1 < len(field):
                n = field[i + 1:i + 2]
                simple = {b"b": b"\b", b"f": b"\f", b"n": b"\n", b"r": b"\r", b"t": b"\t", b"v": b"\v"}
                if n in simple:
                    out += simple[n]
                    i += 2
                elif n.isdigit():
                    j = i + 1
                    while j < len(field) and j < i + 4 and field[j:j + 1] in b"01234567":
                        j += 1
                    out.append(int(field[i + 1:j], 8) & 255)
                    i = j
                else:
                    out += n
                    i += 2
            else:
                out += c
                i += 1
        values.append(out.decode())
    return tuple(values)


def tuple_values(body):
    count = struct.unpack("!H", body[:2])[0]
    at, values = 2, []
    for _ in range(count):
        size = struct.unpack("!i", body[at:at + 4])[0]
        at += 4
        if size < 0:
            values.append(None)
        else:
            values.append(body[at:at + size].decode())
            at += size
    return tuple(values)


def cstring(body, at):
    end = body.index(b"\0", at)
    return body[at:end].decode(), end + 1


def pg_tuple(body, at):
    count = struct.unpack("!H", body[at:at + 2])[0]
    at += 2
    values = []
    for _ in range(count):
        kind = body[at:at + 1]
        at += 1
        if kind == b"t":
            size = struct.unpack("!I", body[at:at + 4])[0]
            values.append(body[at + 4:at + 4 + size].decode())
            at += 4 + size
        elif kind == b"n":
            values.append(None)
        else:
            raise AssertionError("tuple value kind %r" % kind)
    return tuple(values), at


def decode(message):
    """One pgoutput message as a tuple."""
    kind = message[:1]
    if kind == b"B":
        final, when, xid = struct.unpack("!QqI", message[1:21])
        return ("B", final, when, xid)
    if kind == b"C":
        flags, commit, end, when = struct.unpack("!BQQq", message[1:26])
        return ("C", flags, commit, end, when)
    if kind == b"R":
        rel = struct.unpack("!I", message[1:5])[0]
        schema, at = cstring(message, 5)
        name, at = cstring(message, at)
        identity = chr(message[at])
        count = struct.unpack("!H", message[at + 1:at + 3])[0]
        at += 3
        columns = []
        for _ in range(count):
            flags = message[at]
            column, at = cstring(message, at + 1)
            type_oid, typmod = struct.unpack("!Ii", message[at:at + 8])
            at += 8
            columns.append((flags, column, type_oid, typmod))
        return ("R", rel, schema, name, identity, columns)
    if kind in (b"I", b"U", b"D"):
        rel = struct.unpack("!I", message[1:5])[0]
        at, parts = 5, []
        while at < len(message):
            part = chr(message[at])
            values, at = pg_tuple(message, at + 1)
            parts.append((part, values))
        return (kind.decode(), rel, parts)
    if kind == b"T":
        count, options = struct.unpack("!IB", message[1:6])
        return ("T", options, list(struct.unpack("!%dI" % count, message[6:6 + 4 * count])))
    raise AssertionError("pgoutput message %r" % message[:1])


class Replica:
    """Tables rebuilt from pgoutput's messages: by their key ('d'), or as
    a bag of rows matched whole ('f')."""

    def __init__(self):
        self.relations, self.tables = {}, {}
        # last_end: the last commit's end, what a consumer confirms.
        self.commits, self.last_commit, self.last_end, self.markers = 0, 0, 0, set()

    def rows(self, name):
        table = self.tables.get(name)
        if table is None:
            return []
        return sorted(table.values() if isinstance(table, dict) else table, key=repr)

    def key_of(self, rel, values):
        _, _, identity, columns = self.relations[rel]
        return tuple(v for (flags, _, _, _), v in zip(columns, values) if flags & 1)

    def apply(self, transaction):
        """One transaction's messages, Begin to Commit."""
        begin, commit = transaction[0], transaction[-1]
        check((begin[0], commit[0]), ("B", "C"), "a transaction's ends")
        # A commit's messages take its serial's span of LSNs (the serial
        # times 65536, then their places), its end the next serial's start.
        check(begin[1] == commit[2], True, "Begin's and Commit's LSN")
        check(commit[3], ((commit[2] >> 16) + 1) << 16, "the commit's end: the next serial's start")
        check(commit[2] > self.last_commit and commit[2] >= self.last_end, True,
              ("commits in order, once", commit[2], self.last_commit, self.last_end))
        self.last_commit, self.last_end = commit[2], commit[3]
        self.commits += 1
        described = set()
        for m in transaction[1:-1]:
            if m[0] == "R":
                self.relations[m[1]] = m[2:]
                described.add(m[1])
                name = m[3]
                if name not in self.tables:
                    self.tables[name] = {} if m[4] == "d" else []
                continue
            if m[0] == "T":
                for rel in m[2]:
                    check(rel in described, True, "a Relation before Truncate")
                    table = self.tables[self.relations[rel][1]]
                    table.clear()
                continue
            rel = m[1]
            check(rel in described, True, "a Relation before the change")
            name = self.relations[rel][1]
            table = self.tables[name]
            parts = dict(m[2])
            if name == "markers" and m[0] == "I":
                self.markers.add(int(parts["N"][0]))
            if isinstance(table, dict):
                if m[0] == "I":
                    key = self.key_of(rel, parts["N"])
                    check(key in table, False, ("an insert's key is new", name, key))
                    table[key] = parts["N"]
                elif m[0] == "U":
                    check("O" in parts, False, "a keyed table's update sends no old row")
                    old = self.key_of(rel, parts["K"]) if "K" in parts else self.key_of(rel, parts["N"])
                    check(old in table, True, ("an update's row is there", name, old))
                    del table[old]
                    table[self.key_of(rel, parts["N"])] = parts["N"]
                else:
                    check(list(parts), ["K"], "a keyed table's delete sends its key")
                    key = self.key_of(rel, parts["K"])
                    check(key in table, True, ("a delete's row is there", name, key))
                    old = parts["K"]
                    flags = [c[0] for c in self.relations[rel][3]]
                    check(all(v is None for f, v in zip(flags, old) if not f & 1), True, "a key's other columns")
                    del table[key]
            else:
                if m[0] == "I":
                    table.append(parts["N"])
                elif m[0] == "U":
                    check("O" in parts, True, "a keyless table's update sends its old row")
                    table.remove(parts["O"])
                    table.append(parts["N"])
                else:
                    check(list(parts), ["O"], "a keyless table's delete sends its row")
                    table.remove(parts["O"])


class Stream:
    """A slot streamed: transactions gathered and applied to a replica up
    to a marker row (a published commit after the writes awaited)."""

    def __init__(self, port, replica, slot, at="0/0", publications="p"):
        self.conn = Connection(port)
        self.replica, self.slot = replica, slot
        self.conn.start(slot, at, publications)
        self.pending, self.first, self.place = None, None, None

    def until(self, marker, seconds=60):
        deadline = time.time() + seconds
        while marker not in self.replica.markers:
            if time.time() > deadline:
                raise AssertionError(("the marker never came", marker))
            try:
                kind, body = self.conn.message(timeout=1)
            except socket.timeout:
                self.conn.status(self.replica.last_end, reply=True)
                continue
            check(kind, b"d", "CopyData while streaming")
            if body[:1] == b"k":
                if body[17]:
                    self.conn.status(self.replica.last_end)
                continue
            check(body[:1], b"w", "XLogData")
            start, end, _ = struct.unpack("!QQq", body[1:25])
            m = decode(body[25:])
            if m[0] == "B":
                check(self.pending, None, "Begin inside a transaction")
                check(start, (m[1] >> 16 << 16) | 1, "XLogData's start: the first of the commit's span")
                self.place = start
                self.pending = [m]
                if self.first is None:
                    self.first = m[1]
            else:
                check(self.pending is not None, True, "a message outside a transaction")
                # Each change at its own place, a Relation or Type message
                # at the place of the change it describes (as PostgreSQL),
                # the Commit at its end.
                if self.pending[-1][0] in ("R", "Y"):
                    check(start, self.place, ("the described change's LSN", start, m[0]))
                else:
                    check(start > self.place, True, ("its own LSN", start, m[0]))
                if m[0] == "C":
                    check(start, m[3], "the Commit's XLogData at the commit's end")
                    check(m[2] > self.place, True, "the commit's LSN after its messages'")
                else:
                    check(start >> 16, self.place >> 16, "a message within its commit's span")
                self.place = start
                self.pending.append(m)
                if m[0] == "C":
                    self.replica.apply(self.pending)
                    self.pending = None

    def finish(self, confirm=True):
        if confirm:
            self.conn.status(self.replica.last_end)
        seen = self.conn.done()
        check([k for k, _ in seen], [b"c", b"C", b"C", b"Z"], "the stream's end")
        check([b[:-1].decode() for k, b in seen if k == b"C"], ["COPY 0", "START_REPLICATION"],
              "the two completions PostgreSQL's subscriber reads")
        self.conn.close()


class Writer:
    """dsadb's tables written at random, with a marker row to await."""

    def __init__(self, port, rng):
        self.port, self.rng, self.next_id, self.marker = port, rng, 1, 0
        self.conn = Connection(port, replication=False)

    def run(self, sql):
        return self.conn.query(sql)

    def mark(self):
        self.marker += 1
        self.run("INSERT INTO markers VALUES (%d)" % self.marker)
        return self.marker

    def text(self):
        alphabet = "abcxyz '\\\"\n\t,{}é€😀"
        return "".join(self.rng.choice(alphabet) for _ in range(self.rng.randrange(0, 12)))

    def literal(self, kind):
        r = self.rng
        if r.random() < 0.15:
            return "NULL"
        if kind == "text":
            return "'" + self.text().replace("'", "''") + "'"
        if kind == "numeric":
            return "%d.%02d" % (r.randrange(-99999, 99999), r.randrange(100))
        if kind == "bool":
            return r.choice(["TRUE", "FALSE"])
        if kind == "date":
            return "DATE '%04d-%02d-%02d'" % (r.randrange(1900, 2100), r.randrange(1, 13), r.randrange(1, 29))
        if kind == "ts":
            return "TIMESTAMP '%04d-%02d-%02d %02d:%02d:%02d.%06d'" % (
                r.randrange(1990, 2040), r.randrange(1, 13), r.randrange(1, 29), r.randrange(24), r.randrange(60),
                r.randrange(60), r.choice([0, 500000, r.randrange(1000000)]))
        if kind == "bytea":
            return "decode('" + "".join("%02x" % r.randrange(256) for _ in range(r.randrange(0, 6))) + "', 'hex')"
        if kind == "array":
            items = [str(r.randrange(-50, 50)) if r.random() < 0.85 else "NULL" for _ in range(r.randrange(0, 4))]
            return "ARRAY[" + ",".join(items) + "]::INTEGER[]" if items else "'{}'::INTEGER[]"
        if kind == "interval":
            return "INTERVAL '%d days %d hours %d minutes'" % (r.randrange(-40, 40), r.randrange(24), r.randrange(60))
        if kind == "double":
            return repr(r.choice([0.5, -2.25, 1e20, 3.0, 1.0 / 3]))
        raise AssertionError(kind)

    KINDS = ["text", "numeric", "bool", "date", "ts", "bytea", "array", "interval", "double"]

    def keyed_row(self, ident):
        return "(%d, %s)" % (ident, ", ".join(self.literal(k) for k in self.KINDS))

    def statement(self, keys, bag):
        r = self.rng
        roll = r.random()
        if roll < 0.35 or not keys:
            ident = self.next_id
            self.next_id += 1
            keys.add(ident)
            return "INSERT INTO a VALUES " + self.keyed_row(ident)
        if roll < 0.55:
            ident = r.choice(sorted(keys))
            column = r.choice(["v", "n", "b", "d", "ts", "raw", "tags", "span", "x"])
            kind = self.KINDS[["v", "n", "b", "d", "ts", "raw", "tags", "span", "x"].index(column)]
            return "UPDATE a SET %s = %s WHERE id = %d" % (column, self.literal(kind), ident)
        if roll < 0.62:
            ident = r.choice(sorted(keys))
            keys.discard(ident)
            fresh = self.next_id
            self.next_id += 1
            keys.add(fresh)
            return "UPDATE a SET id = %d WHERE id = %d" % (fresh, ident)
        if roll < 0.72:
            ident = r.choice(sorted(keys))
            keys.discard(ident)
            return "DELETE FROM a WHERE id = %d" % ident
        if roll < 0.85:
            value = r.randrange(5)
            bag.append(value)
            return "INSERT INTO b VALUES (%d, %s)" % (value, self.literal("text"))
        if roll < 0.92 and bag:
            value = r.choice(bag)
            return "UPDATE b SET k = k + 10 WHERE k = %d" % value
        if bag:
            value = r.choice(bag)
            return "DELETE FROM b WHERE k = %d" % value
        return "INSERT INTO b VALUES (1, 'one')"

    def transactions(self, count):
        keys = set(int(r[0]) for r in self.run("SELECT id FROM a")[0])
        bag = [int(r[0]) for r in self.run("SELECT k FROM b")[0]]
        for _ in range(count):
            statements = [self.statement(keys, bag) for _ in range(self.rng.randrange(1, 4))]
            if self.rng.random() < 0.1:
                # Rolled back: nothing of it streams.
                self.run("BEGIN; " + "; ".join(statements) + "; ROLLBACK")
                keys = set(int(r[0]) for r in self.run("SELECT id FROM a")[0])
                bag = [int(r[0]) for r in self.run("SELECT k FROM b")[0]]
            elif len(statements) > 1:
                self.run("BEGIN; " + "; ".join(statements) + "; COMMIT")
            else:
                self.run(statements[0])
            if self.rng.random() < 0.15:
                # Statements that change nothing published.
                self.run("INSERT INTO unpublished VALUES (%d)" % self.rng.randrange(1 << 30))

    def rows(self, table):
        return sorted(self.run("SELECT * FROM %s" % table)[0], key=repr)


def compare(writer, replica, context):
    check(replica.rows("a"), writer.rows("a"), (context, "a"))
    check(replica.rows("b"), writer.rows("b"), (context, "b"))


def slot_row(writer, name):
    rows, names, _ = writer.run("SELECT * FROM pg_replication_slots WHERE slot_name = '%s'" % name)
    return dict(zip(names, rows[0])) if rows else None


def history_files(directory):
    return sorted(glob.glob(os.path.join(directory, "dsadb.slots", "*.dsar")))


def errors(port):
    conn = Connection(port)
    for command, state in (("CREATE_REPLICATION_SLOT s1 LOGICAL pgoutput", "42710"),
                           ("CREATE_REPLICATION_SLOT \"Bad-Name\" LOGICAL pgoutput", "42602"),
                           ("CREATE_REPLICATION_SLOT x LOGICAL test_decoding", "58P01"),
                           ("CREATE_REPLICATION_SLOT x PHYSICAL", "0A000"),
                           ("DROP_REPLICATION_SLOT nowhere", "42704")):
        try:
            conn.query(command)
            check(command, "an error", "replication command")
        except Failed as e:
            check(e.sqlstate, state, command)
    for slot, options, state in (("nowhere", "", "42704"), ("s1", ", binary 'true'", "0A000")):
        try:
            conn.start(slot, "0/0", "p", options)
            check(slot, "an error", "START_REPLICATION")
        except Failed as e:
            check(e.sqlstate, state, ("START_REPLICATION", slot, options))
    try:
        conn.send(b"Q", b"START_REPLICATION SLOT s1 LOGICAL 0/0 (proto_version '9', publication_names 'p')\0")
        kind, body = conn.message()
        check(kind, b"E", "proto_version 9")
        while conn.message()[0] != b"Z":
            pass
    finally:
        conn.close()


def protocol(program, seed):
    rng = random.Random(seed)
    root = tempfile.mkdtemp(prefix="dsadb-pgoutput-")
    store = os.path.join(root, "db")
    server = Server(program, store)
    try:
        writer = Writer(server.port, rng)
        writer.run("CREATE TABLE a (id INTEGER PRIMARY KEY, v TEXT, n NUMERIC(10,2), b BOOLEAN, d DATE, "
                   "ts TIMESTAMP, raw BYTEA, tags INTEGER[], span INTERVAL, x DOUBLE PRECISION)")
        writer.run("CREATE TABLE b (k INTEGER, note TEXT)")
        writer.run("CREATE TABLE markers (id INTEGER PRIMARY KEY)")
        writer.run("CREATE TABLE unpublished (k INTEGER)")
        writer.run("CREATE PUBLICATION p FOR TABLE a, b, markers")
        writer.run("CREATE PUBLICATION pa FOR TABLE a, markers")
        writer.transactions(20)

        conn = Connection(server.port)
        check(conn.parameters["server_version"].split()[0], "14.0", "a replication connection's version")
        rows, names, _ = conn.query("IDENTIFY_SYSTEM")
        check(names[:4], ["systemid", "timeline", "xlogpos", "dbname"], "IDENTIFY_SYSTEM")
        rows, names, tag = conn.query("CREATE_REPLICATION_SLOT s1 LOGICAL pgoutput")
        check(names, ["slot_name", "consistent_point", "snapshot_name", "output_plugin"], "the slot's row")
        check((rows[0][0], rows[0][3], tag), ("s1", "pgoutput", "CREATE_REPLICATION_SLOT"), "the slot made")
        start = lsn(rows[0][1])
        conn.close()
        check(len(history_files(store)), 1, "the history kept from the slot on")
        before = writer.rows("a"), writer.rows("b")

        # From the slot's consistent point: a replica seeded with the rows
        # then, which the stream brings up to now.
        replica = Replica()
        replica.tables["a"] = dict((r[:1], r) for r in before[0])
        replica.tables["b"] = list(before[1])
        replica.last_commit = replica.last_end = start
        writer.transactions(60)
        writer.run("TRUNCATE b")
        writer.transactions(20)
        stream = Stream(server.port, replica, "s1")
        stream.until(writer.mark())
        check(stream.first > start, True, "the first commit after the slot's point")
        compare(writer, replica, "streamed")
        stream.finish()
        row = slot_row(writer, "s1")
        check((row["plugin"], row["slot_type"], row["active"], row["wal_status"]),
              ("pgoutput", "logical", "f", "reserved"), "pg_replication_slots")
        check(lsn(row["confirmed_flush_lsn"]), replica.last_end, "the slot keeps what was confirmed")

        # Back again: on from the confirmed position.
        writer.transactions(30)
        stream = Stream(server.port, replica, "s1")
        stream.until(writer.mark())
        compare(writer, replica, "a second stream")
        row = slot_row(writer, "s1")
        check(row["active"], "t", "a streamed slot is active")
        check(row["active_pid"] is not None, True, "its walsender's pid")
        stream.finish()

        # A restart, then writes while the server is down (the CLI on the
        # store), then more through the restarted server.
        writer.transactions(10)
        server.stop()
        offline = subprocess.run([program, store, "-c", "INSERT INTO a (id, v) VALUES (900001, 'offline')",
                                  "-c", "DELETE FROM b WHERE k = 1"], capture_output=True, text=True, timeout=60)
        check(offline.returncode, 0, offline.stderr)
        server.start()
        writer = Writer(server.port, rng)
        writer.next_id, writer.marker = 1000000, 1000
        writer.transactions(10)
        stream = Stream(server.port, replica, "s1")
        stream.until(writer.mark())
        compare(writer, replica, "after a restart and offline writes")
        stream.finish()

        # kill -9 in the middle of a burst of commits: what the store kept,
        # the slot streams, once.
        writer.next_id = 2000000
        burst = Writer(server.port, random.Random(seed + 1))
        burst.next_id = 3000000
        stop = threading.Event()

        def write():
            try:
                while not stop.is_set():
                    burst.transactions(1)
            except (EOFError, OSError, Failed):
                pass
        thread = threading.Thread(target=write)
        thread.start()
        time.sleep(0.3)
        server.kill()
        stop.set()
        thread.join()
        server.start()
        writer = Writer(server.port, rng)
        writer.next_id, writer.marker = 4000000, 2000
        stream = Stream(server.port, replica, "s1")
        stream.until(writer.mark())
        compare(writer, replica, "after kill -9")
        stream.finish()

        # A compaction while the slot is behind rewrites the store's
        # segments: the kept history still has them.
        writer.transactions(40)
        writer.run("VACUUM")
        writer.transactions(10)
        server.stop()
        server.start()
        writer = Writer(server.port, rng)
        writer.next_id, writer.marker = 5000000, 3000
        stream = Stream(server.port, replica, "s1")
        stream.until(writer.mark())
        compare(writer, replica, "after a compaction")
        stream.finish()

        # A compaction in the background while the slot is behind: the kept
        # history holds its renumbering of the slots (a record 'R'), which a
        # logical slot passes over; the commits on either side stream.
        writer.transactions(40)
        writer.run("VACUUM (BACKGROUND)")
        deadline = time.time() + 60
        while True:
            rows, _, _ = writer.run("SELECT background_finished, background_running FROM dsadb_store")
            if str(rows[0][1]) == "0":
                break
            if time.time() > deadline:
                raise AssertionError(("the background compaction did not finish", rows))
            writer.transactions(2)
        check(str(rows[0][0]), "1", "a background compaction with a slot behind")
        writer.transactions(10)
        stream = Stream(server.port, replica, "s1")
        stream.until(writer.mark())
        compare(writer, replica, "after a background compaction")
        stream.finish()

        # A slot made in a REPEATABLE READ transaction (USE_SNAPSHOT): the
        # rows copied are those of its point, the stream brings the rest.
        conn = Connection(server.port)
        conn.query("BEGIN READ ONLY ISOLATION LEVEL REPEATABLE READ")
        rows, _, _ = conn.query("CREATE_REPLICATION_SLOT s2 LOGICAL pgoutput USE_SNAPSHOT")
        point = lsn(rows[0][1])
        writer.transactions(15)
        copied, _, tag = conn.query("COPY a TO STDOUT")
        check(tag.split()[0], "COPY", "COPY in the slot's snapshot")
        conn.query("COMMIT")
        conn.close()
        second = Replica()
        second.tables["a"] = {}
        for line in copied:
            values = copy_values(line)
            second.tables["a"][values[:1]] = values
        second.last_commit = second.last_end = point
        a_only = Stream(server.port, second, "s2", publications="pa")
        a_only.until(writer.mark())
        check(second.rows("a"), writer.rows("a"), "USE_SNAPSHOT's copy, then its stream")
        a_only.finish()

        # A temporary slot lasts as long as its connection.
        conn = Connection(server.port)
        rows, _, _ = conn.query("CREATE_REPLICATION_SLOT t1 TEMPORARY LOGICAL pgoutput")
        check(rows[0][0], "t1", "a temporary slot")
        check(slot_row(writer, "t1"), None, "a temporary slot is no row of the store's")
        conn.close()
        deadline = time.time() + 5
        while True:
            conn = Connection(server.port)
            try:
                conn.query("CREATE_REPLICATION_SLOT t1 TEMPORARY LOGICAL pgoutput")
                break
            except Failed as e:
                check(e.sqlstate, "42710", "the temporary slot not yet let go")
                if time.time() > deadline:
                    raise
                time.sleep(0.05)
            finally:
                conn.close()

        errors(server.port)

        # The history the slots keep is pruned as they confirm: past a file
        # (16 MiB) of records, the files they confirmed go.
        big = "x" * 100000
        for k in range(4):
            writer.run("BEGIN; " + "; ".join("INSERT INTO b VALUES (%d, '%s')" % (100 + k, big) for _ in range(50)) +
                       "; COMMIT")
        marker = writer.mark()
        many = len(history_files(store))
        check(many >= 2, True, ("the history grew past a file", many))
        stream = Stream(server.port, replica, "s1")
        stream.until(marker)
        stream.finish()
        check(len(history_files(store)), many, "kept while one slot has not confirmed")
        a_only = Stream(server.port, second, "s2", publications="pa")
        a_only.until(marker)
        a_only.finish()
        check(len(history_files(store)) < many, True, ("confirmed files pruned", many, history_files(store)))
        compare(writer, replica, "after the big rows")

        # CREATE_REPLICATION_SLOT exports its moment (unless told not to):
        # another session reads as of it after SET TRANSACTION SNAPSHOT,
        # until the replication connection's next command.
        conn = Connection(server.port)
        rows, _, _ = conn.query("CREATE_REPLICATION_SLOT s3 LOGICAL pgoutput")
        exported = rows[0][2]
        check(exported is not None and len(exported) >= 19, True, ("a snapshot exported", exported))
        before = writer.rows("a")
        writer.run("INSERT INTO a (id, v) VALUES (7000001, 'after the export')")
        reader = Connection(server.port, replication=False)
        for sql, state in (("SET TRANSACTION SNAPSHOT '%s'" % exported, "25P01"),):
            try:
                reader.query(sql)
                check("no error", state, sql)
            except Failed as e:
                check(e.sqlstate, state, sql)
        reader.query("BEGIN ISOLATION LEVEL REPEATABLE READ")
        reader.query("SET TRANSACTION SNAPSHOT '%s'" % exported)
        rows, _, _ = reader.query("SELECT * FROM a")
        check(sorted(rows), sorted(before), "the rows as of the slot's moment")
        reader.query("COMMIT")
        for setup, sql, state in (("BEGIN", "SET TRANSACTION SNAPSHOT '%s'" % exported, "0A000"),
                                  ("BEGIN ISOLATION LEVEL REPEATABLE READ", "SET TRANSACTION SNAPSHOT 'x'", "22023")):
            reader.query(setup)
            try:
                reader.query(sql)
                check("no error", state, sql)
            except Failed as e:
                check(e.sqlstate, state, sql)
            reader.query("ROLLBACK")
        reader.query("BEGIN ISOLATION LEVEL REPEATABLE READ")
        reader.query("SELECT 1")
        try:
            reader.query("SET TRANSACTION SNAPSHOT '%s'" % exported)
            check("no error", "25001", "after a query")
        except Failed as e:
            check(e.sqlstate, "25001", "SET TRANSACTION SNAPSHOT after a query")
        reader.query("ROLLBACK")
        conn.query("IDENTIFY_SYSTEM")
        reader.query("BEGIN ISOLATION LEVEL REPEATABLE READ")
        try:
            reader.query("SET TRANSACTION SNAPSHOT '%s'" % exported)
            check("no error", "22023", "released at the next command")
        except Failed as e:
            check(e.sqlstate, "22023", "an export released at the slot connection's next command")
        reader.query("ROLLBACK")
        rows, _, _ = conn.query("CREATE_REPLICATION_SLOT s4 LOGICAL pgoutput NOEXPORT_SNAPSHOT")
        check(rows[0][2], None, "NOEXPORT_SNAPSHOT: none")
        reader.close()
        for name in ("s1", "s2", "s3", "s4"):
            _, _, tag = conn.query("DROP_REPLICATION_SLOT %s" % name)
            check(tag, "DROP_REPLICATION_SLOT", name)
        conn.close()
        check(os.path.exists(os.path.join(store, "dsadb.slots")), False, "the history goes with the last slot")
        server.stop()
    except BaseException:
        if server.process.poll() is None:
            server.kill()
        raise
    finally:
        shutil.rmtree(root, ignore_errors=True)


def replica_identities(program):
    """What pgoutput sends of an updated or deleted row under each REPLICA
    IDENTITY, as PostgreSQL sends it: DEFAULT's key ('K') only when a key
    column changes and on delete; FULL's whole old row ('O'); USING
    INDEX's index columns, the Relation flagging them; NOTHING's none, a
    published table refusing updates and deletes."""
    root = tempfile.mkdtemp(prefix="dsadb-identity-")
    server = Server(program, os.path.join(root, "db"))
    try:
        w = Connection(server.port, replication=False)
        for sql in ("CREATE TABLE k (id INTEGER PRIMARY KEY, v TEXT, w INTEGER NOT NULL)", "CREATE UNIQUE INDEX k_w ON k (w)",
                    "CREATE PUBLICATION p FOR TABLE k", "INSERT INTO k VALUES (1, 'a', 10), (2, 'b', 20), (3, 'c', 30)"):
            w.query(sql)
        r = Connection(server.port)
        r.query("CREATE_REPLICATION_SLOT s LOGICAL pgoutput")
        r.start("s")

        def messages(statements):
            """The changes' messages (Relation: its identity and flagged
            columns), the statements run one by one with the stream open."""
            for sql in statements:
                w.query(sql)
            w.query("INSERT INTO k VALUES (%d, 'marker', %d)" % (900 + len(seen), 900 + len(seen)))
            got = []
            while True:
                kind, body = r.message(timeout=30)
                if body[:1] != b"w":
                    continue
                m = decode(body[25:])
                if m[0] == "R":
                    got.append(("R", m[4], [c[1] for c in m[5] if c[0] & 1]))
                elif m[0] in "UDI":
                    if m[0] == "I" and m[2][0][1][1] == "marker":
                        got.pop()
                        seen.append(1)
                        return got
                    got.append((m[0],) + tuple(m[2]))
        seen = []
        check(messages(["UPDATE k SET v = 'A' WHERE id = 1", "UPDATE k SET id = 11 WHERE id = 1",
                        "DELETE FROM k WHERE id = 11"]),
              [("R", "d", ["id"]), ("U", ("N", ("1", "A", "10"))),
               ("R", "d", ["id"]), ("U", ("K", ("1", None, None)), ("N", ("11", "A", "10"))),
               ("R", "d", ["id"]), ("D", ("K", ("11", None, None)))], "DEFAULT")
        w.query("ALTER TABLE k REPLICA IDENTITY FULL")
        check(messages(["UPDATE k SET v = 'B' WHERE id = 2", "DELETE FROM k WHERE id = 2"]),
              [("R", "f", ["id", "v", "w"]), ("U", ("O", ("2", "b", "20")), ("N", ("2", "B", "20"))),
               ("R", "f", ["id", "v", "w"]), ("D", ("O", ("2", "B", "20")))], "FULL")
        w.query("ALTER TABLE k REPLICA IDENTITY USING INDEX k_w")
        check(messages(["UPDATE k SET v = 'C' WHERE id = 3", "UPDATE k SET w = 31 WHERE id = 3",
                        "DELETE FROM k WHERE id = 3"]),
              [("R", "i", ["w"]), ("U", ("N", ("3", "C", "30"))),
               ("R", "i", ["w"]), ("U", ("K", (None, None, "30")), ("N", ("3", "C", "31"))),
               ("R", "i", ["w"]), ("D", ("K", (None, None, "31")))], "USING INDEX")
        w.query("ALTER TABLE k REPLICA IDENTITY NOTHING")
        for sql, state in (("UPDATE k SET v = 'D' WHERE id = 900", "55000"), ("DELETE FROM k WHERE id = 900", "55000")):
            try:
                w.query(sql)
                check(sql, "refused", "NOTHING")
            except Failed as e:
                check(e.sqlstate, state, sql)
        check(messages(["INSERT INTO k VALUES (4, 'd', 40)"]), [("R", "n", []), ("I", ("N", ("4", "d", "40")))],
              "NOTHING")
        r.close()
        w.close()
        server.stop()
    except BaseException:
        if server.process.poll() is None:
            server.kill()
        raise
    finally:
        shutil.rmtree(root, ignore_errors=True)


def postgres_bin():
    if os.geteuid() == 0:
        return None
    found = shutil.which("initdb")
    if found:
        return os.path.dirname(found)
    for candidate in sorted(glob.glob("/usr/lib/postgresql/*/bin/initdb"), reverse=True):
        return os.path.dirname(candidate)
    return None


def with_postgres(program, seed):
    """A PostgreSQL of its own subscribes to dsadb's publication: the copy
    then the changes, of every type both have, the same rows on both."""
    bindir = postgres_bin()
    try:
        import psycopg
    except ImportError:
        psycopg = None
    if not bindir or not psycopg:
        print("pgoutput: no PostgreSQL to subscribe (initdb, psycopg, not root): its part skipped")
        return
    root = tempfile.mkdtemp(prefix="dsadb-pgsub-")
    data, store = os.path.join(root, "pg"), os.path.join(root, "db")
    pg_port = free_port()
    from postgres_fixture import cluster
    conninfo = cluster(os.path.join(bindir, "initdb"), root, pg_port, "wal_retrieve_retry_interval = '500ms'\n")
    subprocess.run([os.path.join(bindir, "pg_ctl"), "-D", data, "-l", os.path.join(root, "log"), "-w", "start"],
                   check=True, capture_output=True)
    server = Server(program, store)
    try:
        mine = psycopg.connect(server.dsn(), autocommit=True)
        pg = psycopg.connect(conninfo, autocommit=True)
        columns = ("id INTEGER PRIMARY KEY, s SMALLINT, big BIGINT, r REAL, x DOUBLE PRECISION, n NUMERIC(14,4), "
                   "v VARCHAR(20), c CHAR(4), t TEXT, b BOOLEAN, d DATE, tm TIME, ts TIMESTAMP, tz TIMESTAMPTZ, "
                   "span INTERVAL, raw BYTEA, u UUID, j JSONB, tags INTEGER[], words TEXT[]")
        for conn in (mine, pg):
            conn.execute("CREATE TABLE wide (%s)" % columns)
            conn.execute("CREATE TABLE plain (k INTEGER, note TEXT)")
        rng = random.Random(seed)

        def row(i):
            return (i, rng.randrange(-30000, 30000), rng.randrange(-1 << 62, 1 << 62), 0.25, rng.random() * 1e6,
                    "%d.%04d" % (rng.randrange(-10 ** 9, 10 ** 9), rng.randrange(10000)), "v%d" % i, "ab",
                    rng.choice(["", "é ' \\ \"", "line\nbreak", "tab\tx"]), rng.random() < 0.5,
                    "2024-02-%02d" % rng.randrange(1, 29), "12:34:56.5", "2024-01-02 03:04:05.25",
                    "2024-01-02 03:04:05+00", "%d days 03:00:00" % rng.randrange(-9, 9),
                    bytes(rng.randrange(256) for _ in range(5)), "0f1e2d3c-4b5a-6978-8796-a5b4c3d2e1f0",
                    '{"k": [1, 2.5, "x"], "nested": {"a": null}}', [1, None, 3], ["a b", "c,d", '"q"'])
        insert = "INSERT INTO wide VALUES (%s)" % ", ".join(["%s"] * 20)
        for i in range(1, 21):
            mine.execute(insert, row(i))
        mine.execute("INSERT INTO plain VALUES (1, 'one'), (2, 'two'), (2, 'two')")
        mine.execute("CREATE PUBLICATION p FOR TABLE wide, plain")
        pg.execute("CREATE SUBSCRIPTION s CONNECTION 'host=127.0.0.1 port=%d user=tester dbname=db' PUBLICATION p"
                   % server.port)

        def same(context, seconds=60):
            deadline = time.time() + seconds
            while True:
                want = [mine.execute("SELECT * FROM %s ORDER BY 1, 2" % t).fetchall() for t in ("wide", "plain")]
                got = [pg.execute("SELECT * FROM %s ORDER BY 1, 2" % t).fetchall() for t in ("wide", "plain")]
                # dsadb's UUID is VARCHAR(36): its value, a string.
                got = [[tuple(str(v) if isinstance(v, uuid.UUID) else v for v in r) for r in t] for t in got]
                if got == want or time.time() > deadline:
                    check(got[0], want[0], (context, "wide"))
                    check(got[1], want[1], (context, "plain"))
                    return
                time.sleep(0.2)

        same("PostgreSQL's copy of the tables")
        for i in range(21, 41):
            mine.execute(insert, row(i))
        mine.execute("UPDATE wide SET t = 'changed', j = '{\"z\": 1}', tags = ARRAY[7] WHERE id % 3 = 0")
        mine.execute("UPDATE wide SET id = id + 1000 WHERE id = 5")
        mine.execute("DELETE FROM wide WHERE id % 7 = 0")
        mine.execute("UPDATE plain SET note = 'TWO' WHERE k = 2")
        mine.execute("DELETE FROM plain WHERE k = 1")
        same("PostgreSQL applying the changes")
        # A commit of more changes than a span has positions: applied
        # whole, and what follows it too.
        mine.execute("INSERT INTO plain SELECT g, 'many' FROM generate_series(10, 70009) AS t(g)")
        mine.execute("UPDATE plain SET note = 'after many' WHERE k = 10")
        same("PostgreSQL applying a commit of two spans", 180)
        server.stop()
        server.start()
        mine = psycopg.connect(server.dsn(), autocommit=True)
        mine.execute("TRUNCATE plain")
        mine.execute("INSERT INTO plain VALUES (3, 'after the restart')")
        mine.execute(insert, row(5000))
        same("PostgreSQL after dsadb's restart")
        pg.execute("DROP SUBSCRIPTION s")
        check(mine.execute("SELECT count(*) FROM pg_replication_slots").fetchone()[0], 0, "the slots dropped")
        check(os.path.exists(os.path.join(store, "dsadb.slots")), False, "no history kept without a slot")
        mine.close()
        pg.close()
        server.stop()
    except BaseException:
        print(open(os.path.join(root, "log")).read()[-3000:])
        if server.process.poll() is None:
            server.kill()
        raise
    finally:
        subprocess.run([os.path.join(bindir, "pg_ctl"), "-D", data, "-m", "immediate", "stop"],
                       capture_output=True)
        shutil.rmtree(root, ignore_errors=True)


def recvlogical_bin():
    found = shutil.which("pg_recvlogical")
    if found:
        return found
    for candidate in sorted(glob.glob("/usr/lib/postgresql/*/bin/pg_recvlogical"), reverse=True):
        return candidate
    return None


def endpos(program):
    """PostgreSQL's pg_recvlogical stops at the LSN pg_current_wal_lsn
    gave after a commit (--endpos), with that commit and nothing of the
    next; started again, it reads on from what it confirmed."""
    tool = recvlogical_bin()
    if not tool:
        print("pgoutput: no pg_recvlogical: --endpos skipped")
        return
    root = tempfile.mkdtemp(prefix="dsadb-endpos-")
    server = Server(program, os.path.join(root, "db"))
    try:
        w = Connection(server.port, replication=False)
        w.query("CREATE TABLE e (id INTEGER PRIMARY KEY, v TEXT)")
        w.query("CREATE PUBLICATION pe FOR TABLE e")
        conn = Connection(server.port)
        conn.query("CREATE_REPLICATION_SLOT se LOGICAL pgoutput")
        conn.close()
        ends = []
        for i in range(1, 7):
            w.query("INSERT INTO e VALUES (%d, 'mark-%d'), (%d, 'more-%d')" % (i, i, 100 + i, i))
            ends.append(w.query("SELECT pg_current_wal_lsn()")[0][0][0])
        check(sorted(ends, key=lsn), ends, "pg_current_wal_lsn grows with each commit")

        def receive(stop, name):
            out = os.path.join(root, name)
            run = subprocess.run([tool, "-d", server.dsn(), "-S", "se", "--start", "--endpos", stop,
                                  "-o", "proto_version=1", "-o", "publication_names=pe", "-f", out,
                                  "--no-loop"], capture_output=True, timeout=60)
            check(run.returncode, 0, run.stderr)
            with open(out, "rb") as f:
                data = f.read()
            return [i for i in range(1, 7) if ("mark-%d" % i).encode() in data]
        check(receive(ends[2], "first"), [1, 2, 3], "--endpos after the third commit")
        check(lsn(slot_row(Writer(server.port, random.Random(0)), "se")["confirmed_flush_lsn"]), lsn(ends[2]),
              "the slot confirmed up to the end it stopped at")
        check(receive(ends[5], "second"), [4, 5, 6], "on from what it confirmed, nothing twice")
        w.close()
        server.stop()
    except BaseException:
        if server.process.poll() is None:
            server.kill()
        raise
    finally:
        shutil.rmtree(root, ignore_errors=True)


def slot_feedback(program, perturb=False):
    """The very first slot survives restart before any flush. A sender
    must reject impossible progress and keep the last valid feedback."""
    with tempfile.TemporaryDirectory() as root:
        # On glibc the fill byte for new allocations is then ASCII '2'.
        # TEXT fields in a batch can end immediately before another digit.
        from unittest.mock import patch
        with patch.dict(os.environ, {"MALLOC_PERTURB_": "205"} if perturb else {}):
            server = Server(program, os.path.join(root, "db"))
        try:
            def checkpoint(expected):
                c = Connection(server.port, False)
                rows = c.query("SELECT confirmed_flush_lsn, wal_status FROM pg_replication_slots "
                               "WHERE slot_name='first_slot'")[0]
                c.close()
                check(rows, [(lsn_text(expected), "reserved")], "slot position and retained history")

            w = Connection(server.port, False)
            w.query("CREATE TABLE t(id INT PRIMARY KEY)")
            w.query("CREATE PUBLICATION p FOR TABLE t")
            c = Connection(server.port)
            start = lsn(c.query("CREATE_REPLICATION_SLOT first_slot LOGICAL pgoutput NOEXPORT_SNAPSHOT")[0][0][1])
            c.close()
            checkpoint(start)
            w.query("INSERT INTO t VALUES (1)")
            w.close()
            server.stop()
            server.start()
            checkpoint(start)

            def read_one(expected, feedback):
                c = Connection(server.port)
                c.start("first_slot")
                found = []
                while True:
                    kind, body = c.message(timeout=10)
                    check(kind, b"d", "streaming a fresh slot")
                    if body[:1] == b"k":
                        continue
                    event = decode(body[25:])
                    if event[0] == "I":
                        found.append(int(event[2][0][1][0]))
                    if event[0] == "C":
                        end = event[3]
                        break
                check(found, [expected], "replayed exactly the expected insert")
                for value in feedback(end):
                    c.status(value)
                c.done()
                c.close()
                return end

            read_one(1, lambda pos: [pos + (1000 << 16)])
            checkpoint(start)
            end = read_one(1, lambda pos: [pos, start, 0, pos + (1000 << 16)])
            checkpoint(end)
            w = Connection(server.port, False)
            w.query("INSERT INTO t VALUES (2)")
            w.close()
            server.stop()
            server.start()
            checkpoint(end)
            checkpoint(read_one(2, lambda pos: [pos]))
        finally:
            if server.process.poll() is None:
                server.stop()


def large_commit(program):
    """A commit of more messages than a span has places (65,535) takes
    two spans: the serial before it is an empty segment, its Begin follows
    the commit before, each of its changes has a place of its own, in
    order, its LSN follows them and the Commit ends the second span. A
    consumer that confirmed the commit before gets the large one whole
    again, across a restart; confirming a place inside either span
    confirms only the commits before it; confirming its end, only what
    follows comes. Twice as many changes, prepared or not, take three
    spans the same way."""
    root = tempfile.mkdtemp(prefix="dsadb-large-")
    server = Server(program, os.path.join(root, "db"), ["--max-prepared-transactions", "2"])
    rows = 70000
    try:
        w = Connection(server.port, replication=False)
        w.query("CREATE TABLE big (id INTEGER PRIMARY KEY)")
        w.query("CREATE PUBLICATION pb FOR TABLE big")
        conn = Connection(server.port)
        made = conn.query("CREATE_REPLICATION_SLOT sb LOGICAL pgoutput")[0][0][1]
        conn.close()
        w.query("INSERT INTO big VALUES (0)")
        w.query("INSERT INTO big SELECT g FROM generate_series(1, %d) AS t(g)" % rows)
        w.query("INSERT INTO big VALUES (%d)" % (rows + 1))
        w.close()
        # The slot's row read back as it was written, whatever lies next
        # to its number in memory: once the store holds the rows.
        check(slot_row(Writer(server.port, random.Random(0)), "sb")["confirmed_flush_lsn"], made,
              "the slot where it was made")

        def stream(count, confirm=None, at="0/0"):
            """count commits from at, each (Begin's start, the places of its
            changes, its ids, Begin's final LSN, the Commit, where the Commit
            was sent); nothing more follows. confirm: the flush position
            reported before the stream ends."""
            c = Connection(server.port)
            c.start("sb", at, "pb")
            got, pending = [], None
            while True:
                try:
                    kind, body = c.message(timeout=60 if len(got) < count else 1)
                except socket.timeout:
                    if len(got) < count:
                        raise AssertionError(("commits missing", len(got), count))
                    break
                check(kind, b"d", "CopyData while streaming")
                if body[:1] == b"k":
                    if body[17]:
                        c.status(confirm or 0)
                    continue
                start = struct.unpack("!Q", body[1:9])[0]
                m = decode(body[25:])
                if m[0] == "B":
                    pending = (start, [], [], m[1])
                elif m[0] == "I":
                    pending[1].append(start)
                    pending[2].append(int(m[2][0][1][0]))
                elif m[0] == "C":
                    got.append(pending + (m, start))
                    pending = None
            check(len(got), count, "the commits streamed and no more")
            if confirm is not None:
                c.status(confirm)
            c.done()
            c.close()
            return got

        def spanned(commit, before, ids, context, spans=2):
            """A commit of spans spans right after the commit before ends."""
            begin, places, got, final, message, sent = commit
            end = message[3]
            check(got, ids, (context, "every row, in order"))
            check(end - before, spans << 16, (context, "its serials: the empty ones and the commit's"))
            check(begin, before + 1, (context, "Begin at the first place past the commit before"))
            check(all(a < b for a, b in zip([begin] + places, places)), True,
                  (context, "every change at a place of its own, in order"))
            check(places[-1] > before + ((spans - 1) << 16), True, (context, "the changes in every span"))
            check(places[-1] < message[2] < end, True, (context, "the commit's LSN past its changes, before its end"))
            check(final, message[2], (context, "Begin's final LSN: the commit's"))
            check(sent, end, (context, "the Commit sent at its end"))
            return begin, places, end

        first = stream(3)
        check([g[2] for g in first], [[0], list(range(1, rows + 1)), [rows + 1]], "every row, in order")
        before = first[0][4][3]
        begin, places, end = spanned(first[1], before, list(range(1, rows + 1)), "the large commit")
        check(first[2][0], end + 1, "the next commit's Begin right past the large one's end")
        stream(3, confirm=before)
        server.stop()
        server.start()
        writer = Writer(server.port, random.Random(0))
        for place, context in ((places[30000], "the first span"), (places[-1], "the second span")):
            again = stream(2, confirm=place)
            check([g[2] for g in again], [list(range(1, rows + 1)), [rows + 1]],
                  ("a place inside", context, "confirms only the commit before, across a restart"))
            check(again[0][1], places, ("at the same places", context))
            confirmed = lsn(slot_row(writer, "sb")["confirmed_flush_lsn"])
            check(before <= confirmed < begin + (65536 if place > before + 65536 else 0), True,
                  ("confirmed: what ends before the place", context, lsn_text(confirmed)))
        whole = stream(2, confirm=end)
        check([g[2] for g in whole], [list(range(1, rows + 1)), [rows + 1]], "the large commit again, whole")
        rest = stream(1, confirm=whole[1][4][3])
        check([g[2] for g in rest], [[rows + 1]], "past its end, only what follows")
        # Twice as many changes take three spans: a prepared transaction's,
        # then a commit's, each after what the store holds when it commits
        # (confirms are commits too).
        w = Connection(server.port, replication=False)
        w.query("BEGIN")
        w.query("INSERT INTO big SELECT g FROM generate_series(%d, %d) AS t(g)" % (rows + 2, 3 * rows + 1))
        w.query("PREPARE TRANSACTION 'large'")
        after = lsn(w.query("SELECT pg_current_wal_lsn()")[0][0][0])
        w.query("COMMIT PREPARED 'large'")
        w.query("INSERT INTO big SELECT g FROM generate_series(%d, %d) AS t(g)" % (3 * rows + 2, 5 * rows + 1))
        w.query("INSERT INTO big VALUES (%d)" % (5 * rows + 2))
        w.close()
        three = stream(3)
        _, _, end = spanned(three[0], after, list(range(rows + 2, 3 * rows + 2)), "the prepared commit", 3)
        _, _, end = spanned(three[1], end, list(range(3 * rows + 2, 5 * rows + 2)), "a commit of three spans", 3)
        check(three[2][0], end + 1, "and the commit after them")
        server.stop()
        server.start()
        again = stream(3)
        check([g[2] for g in again][2], [5 * rows + 2], "the same, after a restart")
        check([g[1] for g in again[:2]], [g[1] for g in three[:2]], "at the same places")
        server.stop()
    except BaseException:
        if server.process.poll() is None:
            server.kill()
        raise
    finally:
        shutil.rmtree(root, ignore_errors=True)


def main():
    program = os.path.abspath(sys.argv[1])
    seed = int(sys.argv[2]) if len(sys.argv) > 2 else 1
    slot_feedback(program)
    slot_feedback(program, perturb=True)
    protocol(program, seed)
    replica_identities(program)
    endpos(program)
    large_commit(program)
    with_postgres(program, seed)
    print("pgoutput: %d checks passed" % CHECKS[0])


if __name__ == "__main__":
    main()
