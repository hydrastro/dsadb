#!/usr/bin/env python3
"""What the server measures: SHOW server_write_queue and the others.

Over PostgreSQL's protocol, plainly (no driver needed): writes count
their queue, run and wait for the round's sync, one each; a statement
that waits for another transaction's row lock counts that wait; reads
that engine threads answer count their wait, run and reply, and every
copy counts each record's lag and apply; a read that came with an
unsynced commit stays on the server and is counted; pg_stat_reset()
starts every count again; the texts parse, and their quantiles are in
order. Writes an engine thread runs count their queue and sync wait on
the server and their run on the engine. Without engine threads, the
engine counters stay empty.

Usage: server_profile.py DSADB_BINARY
"""
import os
import re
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


class Connection:
    """Simple queries over the protocol; their rows as text."""

    def __init__(self, port):
        self.sock = socket.create_connection(("127.0.0.1", port))
        self.buffer = b""
        body = struct.pack("!I", 196608) + b"user\0tester\0database\0db\0\0"
        self.sock.sendall(struct.pack("!I", len(body) + 4) + body)
        while self.message()[0] != b"Z":
            pass

    def message(self):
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

    def send(self, *queries):
        """Simple queries in one write, their answers not read."""
        self.sock.sendall(b"".join(b"Q" + struct.pack("!I", len(q.encode()) + 5) + q.encode() + b"\0"
                                   for q in queries))

    def answer(self):
        rows, error = [], None
        while True:
            kind, body = self.message()
            if kind == b"D":
                count = struct.unpack("!H", body[:2])[0]
                at, row = 2, []
                for _ in range(count):
                    size = struct.unpack("!i", body[at:at + 4])[0]
                    at += 4
                    row.append(None if size < 0 else body[at:at + size].decode())
                    at += max(size, 0)
                rows.append(tuple(row))
            elif kind == b"E":
                error = body
            elif kind == b"Z":
                if error:
                    raise AssertionError(error)
                return rows

    def query(self, sql):
        self.send(sql)
        return self.answer()

    def close(self):
        self.sock.sendall(b"X\0\0\0\4")
        self.sock.close()


def measured(c, name):
    text = c.query("SHOW " + name)[0][0]
    values = {key: float(value) for key, value in re.findall(r"(\w+)=([\d.]+)", text)}
    check(set(values) in ({"count"}, {"count", "mean_us", "p50_us", "p99_us", "max_us"}), True, (name, text))
    if values["count"]:
        check(values["p50_us"] <= values["p99_us"] <= values["max_us"], True, ("quantiles in order", name, text))
        check(values["mean_us"] <= values["max_us"] + 0.1, True, ("the mean", name, text))
    return values


def reset(c):
    c.query("SELECT pg_stat_reset()")
    # The server's loop starts the counts again at its next round (a SHOW
    # stays on the server's engine).
    c.query("SHOW engine_threads")


def settled(c):
    """The copies have applied every record so far: their count stays."""
    last = None
    for _ in range(600):
        now = measured(c, "engine_copy_lag")["count"]
        if now == last:
            return
        last = now
        time.sleep(0.2)
    raise AssertionError("the copies never settled")


def wait_for(c, name, count):
    for _ in range(600):
        if measured(c, name)["count"] >= count:
            return
        time.sleep(0.05)
    raise AssertionError(("never reached", name, count, measured(c, name)))


def start(program, directory, extra):
    port = free_port()
    proc = subprocess.Popen([program, "--database", directory, "--serve", "--host", "127.0.0.1", "--port",
                             str(port), "--no-socket"] + extra, stdin=subprocess.DEVNULL,
                            stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    for _ in range(400):
        try:
            socket.create_connection(("127.0.0.1", port), timeout=0.2).close()
            return proc, port
        except OSError:
            time.sleep(0.05)
    proc.kill()
    raise AssertionError("the server did not start: " + proc.stderr.read().decode()[-400:])


def stop(proc):
    proc.terminate()
    _, err = proc.communicate(timeout=120)
    check(proc.returncode, 0, ("a clean stop", err.decode()[-400:]))


def engines(program, root):
    # The writes stay on the server's engine here (--engine-writes off).
    proc, port = start(program, os.path.join(root, "engines"),
                       ["--engine-threads", "2", "--engine-min-us", "0", "--engine-writes", "off"])
    try:
        a = Connection(port)
        a.query("CREATE TABLE t (id INTEGER PRIMARY KEY, v INTEGER)")
        a.query("INSERT INTO t SELECT g, 0 FROM generate_series(1, 2000) g")
        settled(a)
        reset(a)
        check(measured(a, "server_write_queue")["count"], 0, "after the reset")
        check(measured(a, "engine_copy_lag")["count"], 0, "the copies' after the reset")
        # Writes: one queue, run and sync wait each.
        for k in range(20):
            a.query("UPDATE t SET v = v + 1 WHERE id = %d" % (k + 1))
        check(measured(a, "server_write_queue")["count"], 20, "writes queued")
        check(measured(a, "server_write_run")["count"], 20, "writes run")
        check(measured(a, "server_sync_wait")["count"], 20, "each commit waits for its round's sync")
        check(measured(a, "server_sync")["count"] >= 1, True, "syncs")
        # Each copy applies each record.
        wait_for(a, "engine_copy_lag", 40)
        check(measured(a, "engine_apply")["count"], measured(a, "engine_copy_lag")["count"], "applies")
        # Reads the engines answer: their waits, runs and replies.
        for k in range(30):
            check(a.query("SELECT count(*), sum(v) FROM t WHERE id <= %d" % (100 + k)), [(str(100 + k), "20")],
                  "a read on an engine")
        for name in ("engine_wait", "engine_catch_up", "engine_run", "engine_reply"):
            check(measured(a, name)["count"] >= 30, True, ("engine reads", name))
        check(measured(a, "engine_catch_up")["mean_us"] <= measured(a, "engine_wait")["mean_us"] + 0.1, True,
              "catch-up is part of the wait")
        check(measured(a, "server_read_queue")["count"] >= 30, True, "reads queued here")
        # A read that comes with an unsynced commit stays here, counted.
        before = int(a.query("SHOW engine_unsynced")[0][0])
        a.send("UPDATE t SET v = v + 1 WHERE id = 1", "SELECT v FROM t WHERE id = 1")
        a.answer()
        check(a.answer(), [("2",)], "the read after the commit sees it")
        check(int(a.query("SHOW engine_unsynced")[0][0]) > before, True, "the read kept by its commit's sync")
        # A row lock held 300 ms: the other statement's wait counts it.
        reset(a)
        b, c = Connection(port), Connection(port)
        b.query("BEGIN")
        b.query("UPDATE t SET v = v + 1 WHERE id = 2")
        c.send("UPDATE t SET v = v + 1 WHERE id = 2")
        time.sleep(0.3)
        b.query("COMMIT")
        c.answer()
        waited = measured(a, "server_lock_wait")
        check(waited["count"] >= 1 and waited["max_us"] >= 250000, True, ("the row lock's wait", waited))
        check(measured(a, "server_write_queue")["max_us"] < waited["max_us"], True, "the queue leaves it out")
        check(a.query("SELECT v FROM t WHERE id = 2"), [("3",)], "both updates")
        reset(a)
        check(measured(a, "server_lock_wait")["count"], 0, "reset again")
        check(measured(a, "engine_wait")["count"], 0, "the engines' too")
        for conn in (a, b, c):
            conn.close()
    finally:
        stop(proc)


def plain(program, root):
    proc, port = start(program, os.path.join(root, "plain"), [])
    try:
        a = Connection(port)
        a.query("CREATE TABLE t (id INTEGER PRIMARY KEY, v INTEGER)")
        reset(a)
        for k in range(5):
            a.query("INSERT INTO t VALUES (%d, %d)" % (k, k))
            a.query("SELECT v FROM t WHERE id = %d" % k)
        check(measured(a, "server_write_queue")["count"], 5, "writes")
        check(measured(a, "server_read_run")["count"] >= 5, True, "reads run here")
        for name in ("engine_copy_lag", "engine_apply", "engine_wait", "engine_catch_up", "engine_run",
                     "engine_reply"):
            check(measured(a, name)["count"], 0, ("no engine threads", name))
        a.close()
    finally:
        stop(proc)


def engine_writes(program, root):
    """Writes on the engine threads: their queue and the round's sync on
    the server, their run on an engine thread."""
    proc, port = start(program, os.path.join(root, "writes"), ["--engine-threads", "2", "--engine-min-us", "0"])
    try:
        a = Connection(port)
        a.query("CREATE TABLE t (id INTEGER PRIMARY KEY, v INTEGER)")
        a.query("INSERT INTO t SELECT g, 0 FROM generate_series(1, 200) g")
        settled(a)
        reset(a)
        for k in range(20):
            a.query("UPDATE t SET v = v + 1 WHERE id = %d" % (k + 1))
        check(int(a.query("SHOW engine_writes_applied")[0][0]) >= 20, True, "applied from the copies")
        check(measured(a, "server_write_queue")["count"], 20, "their queue here")
        check(measured(a, "server_write_run")["count"], 0, "no run here")
        check(measured(a, "server_sync_wait")["count"], 20, "each commit waits for its round's sync")
        check(measured(a, "engine_run")["count"] >= 20, True, "their run on an engine")
        a.close()
    finally:
        stop(proc)


def main():
    program = os.path.abspath(sys.argv[1])
    with tempfile.TemporaryDirectory() as root:
        engines(program, root)
        engine_writes(program, root)
        plain(program, root)
    print("server profile: %d checks passed" % CHECKS[0])


if __name__ == "__main__":
    main()
