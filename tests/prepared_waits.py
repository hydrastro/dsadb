#!/usr/bin/env python3
"""A prepared statement that waits for a row lock while others log in.

Over PostgreSQL's protocol, plainly: a named statement's Execute waits
for another transaction's row lock; meanwhile connections log in, as the
owner and as a role of their own; when the lock goes, the statement runs
with the names it began with (no "prepare again" error), and binds and
runs again afterwards; the new connections read.

Usage: prepared_waits.py DSADB_BINARY
"""
import os
import socket
import struct
import subprocess
import sys
import tempfile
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


def message(kind, body):
    return kind + struct.pack("!I", len(body) + 4) + body


class Connection:
    def __init__(self, port, user="dsadb"):
        self.sock = socket.create_connection(("127.0.0.1", port))
        self.buffer = b""
        body = struct.pack("!I", 196608) + b"user\0" + user.encode() + b"\0database\0db\0\0"
        self.sock.sendall(struct.pack("!I", len(body) + 4) + body)
        self.read_until_ready()

    def next(self):
        while True:
            if len(self.buffer) >= 5:
                size = struct.unpack("!I", self.buffer[1:5])[0]
                if len(self.buffer) >= 1 + size:
                    kind, body = self.buffer[:1], self.buffer[5:1 + size]
                    self.buffer = self.buffer[1 + size:]
                    return kind, body
            self.sock.settimeout(60)
            data = self.sock.recv(1 << 16)
            if not data:
                raise EOFError("the server closed the connection")
            self.buffer += data

    def read_until_ready(self):
        """The messages up to ReadyForQuery: their kinds, the command tags,
        the rows' first values and the errors."""
        kinds, tags, values, errors = [], [], [], []
        while True:
            kind, body = self.next()
            kinds.append(kind)
            if kind == b"C":
                tags.append(body[:-1].decode())
            elif kind == b"D":
                size = struct.unpack("!i", body[2:6])[0]
                values.append(None if size < 0 else body[6:6 + size].decode())
            elif kind == b"E":
                errors.append(dict((chr(p[0]), p[1:].decode()) for p in body.split(b"\0") if p))
            elif kind == b"Z":
                return kinds, tags, values, errors

    def query(self, sql):
        self.sock.sendall(message(b"Q", sql.encode() + b"\0"))
        kinds, tags, values, errors = self.read_until_ready()
        check(errors, [], ("no error", sql))
        return values

    def prepare(self, name, sql):
        self.sock.sendall(message(b"P", name.encode() + b"\0" + sql.encode() + b"\0" + struct.pack("!H", 0)) +
                          message(b"S", b""))
        kinds, _, _, errors = self.read_until_ready()
        check(errors, [], ("Parse", sql))

    def run(self, name, values):
        """Bind, Execute and Sync of a named statement, sent (read with
        read_until_ready)."""
        body = b"\0" + name.encode() + b"\0" + struct.pack("!H", 0) + struct.pack("!H", len(values))
        for v in values:
            body += struct.pack("!i", len(v)) + v.encode()
        body += struct.pack("!H", 0)
        self.sock.sendall(message(b"B", body) + message(b"E", b"\0" + struct.pack("!i", 0)) + message(b"S", b""))


def main():
    program = os.path.abspath(sys.argv[1])
    with tempfile.TemporaryDirectory() as root:
        port = free_port()
        proc = subprocess.Popen([program, "--database", os.path.join(root, "db"), "--serve", "--host", "127.0.0.1",
                                 "--port", str(port), "--no-socket"], stdin=subprocess.DEVNULL,
                                stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        try:
            for _ in range(400):
                try:
                    socket.create_connection(("127.0.0.1", port), timeout=0.2).close()
                    break
                except OSError:
                    time.sleep(0.05)
            a = Connection(port)
            a.query("CREATE TABLE t (id INTEGER PRIMARY KEY, v INTEGER)")
            a.query("INSERT INTO t SELECT g, 0 FROM generate_series(1, 10) g")
            a.query("CREATE ROLE bob LOGIN")
            a.query("GRANT SELECT, UPDATE ON t TO bob")
            a.prepare("bump", "UPDATE t SET v = v + 1 WHERE id = $1")
            for user in ("dsadb", "bob"):
                b = Connection(port)
                b.query("BEGIN")
                b.query("UPDATE t SET v = v + 1 WHERE id = 1")
                a.run("bump", ["1"])
                time.sleep(0.2)
                # Logins while a's statement waits for b's row.
                others = [Connection(port, user) for _ in range(3)]
                time.sleep(0.1)
                b.query("COMMIT")
                kinds, tags, _, errors = a.read_until_ready()
                check(errors, [], ("the statement that waited runs on", user))
                check(tags, ["UPDATE 1"], ("its update", user))
                # And again, without a wait.
                a.run("bump", ["2"])
                kinds, tags, _, errors = a.read_until_ready()
                check((errors, tags), ([], ["UPDATE 1"]), ("bound and run again", user))
                for o in others:
                    check(o.query("SELECT count(*) FROM t"), ["10"], ("the new connection reads", user))
                b.sock.close()
                for o in others:
                    o.sock.close()
            check(a.query("SELECT v FROM t WHERE id = 1"), ["4"], "both waits' updates and b's")
            check(a.query("SELECT v FROM t WHERE id = 2"), ["2"], "the updates after them")
            a.sock.close()
        finally:
            proc.terminate()
            _, err = proc.communicate(timeout=120)
        check(proc.returncode, 0, ("a clean stop", err.decode()[-400:]))
    print("prepared waits: %d checks passed" % CHECKS[0])


if __name__ == "__main__":
    main()
