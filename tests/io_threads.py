#!/usr/bin/env python3
"""The server with I/O threads (--io-threads, --io-min-ready 1: every
round's reads and writes shared with them): many connections at once,
each checking its own answers; large results that fill the sockets;
NOTIFY between connections; connections that come and go mid-stream;
and a clean stop. The same work runs without I/O threads too, and both
must give the same answers.

Usage: io_threads.py DSADB_BINARY
"""

import os
import random
import socket
import subprocess
import sys
import tempfile
import threading
import time

CHECKS = [0]
LOCK = threading.Lock()


def check(got, want, context):
    with LOCK:
        CHECKS[0] += 1
    assert got == want, (context, got, want)


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


class Server:
    def __init__(self, program, root, extra):
        self.port = free_port()
        self.proc = subprocess.Popen(
            [program, "--database", os.path.join(root, "db"), "--serve", "--host", "127.0.0.1",
             "--port", str(self.port), "--no-socket"] + extra,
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


def workload(psycopg, server, seed):
    """Everything the run does; the answers it saw, to compare."""
    seen = {}
    errors = []
    with psycopg.connect(server.dsn(), autocommit=True) as c:
        c.execute("CREATE TABLE kv (id INTEGER PRIMARY KEY, v INTEGER NOT NULL, t TEXT)")
        c.execute("CREATE TABLE big (id INTEGER PRIMARY KEY, payload TEXT)")
        c.execute("INSERT INTO big SELECT x, repeat('x', x % 97) || x FROM generate_series(1, 20000) AS g(x)")
        c.execute("INSERT INTO kv SELECT x, 0, 'row ' || x FROM generate_series(1, 1600) AS g(x)")
        want_big = c.execute("SELECT count(*), sum(length(payload)) FROM big").fetchone()
    check(want_big, (20000, sum(len("x" * (x % 97) + str(x)) for x in range(1, 20001))), "the big table")

    def point_worker(k):
        # Its own 100 rows: prepared reads and writes, text and binary.
        rnd = random.Random(seed * 100 + k)
        rows = list(range(k * 100 + 1, k * 100 + 101))
        values = {r: 0 for r in rows}
        try:
            with psycopg.connect(server.dsn(), autocommit=True, prepare_threshold=0) as c:
                for i in range(150):
                    r = rnd.choice(rows)
                    if rnd.random() < 0.4:
                        values[r] += 1
                        c.execute("UPDATE kv SET v = v + 1 WHERE id = %s", (r,))
                    cur = c.cursor(binary=rnd.random() < 0.5)
                    cur.execute("SELECT v, t FROM kv WHERE id = %s", (r,))
                    check(cur.fetchone(), (values[r], "row %d" % r), ("a point read", k, i))
                    if i % 50 == 49:
                        # A batch of statements in one round trip.
                        with c.pipeline():
                            curs = [c.execute("SELECT v FROM kv WHERE id = %s", (q,)) for q in rows[:10]]
                        check([cu.fetchone()[0] for cu in curs], [values[q] for q in rows[:10]], ("pipeline", k))
            seen[("points", k)] = sorted(values.items())
        except Exception as e:  # noqa: BLE001 - reported below
            errors.append(("point", k, repr(e)))

    def big_worker(k):
        try:
            with psycopg.connect(server.dsn(), autocommit=True) as c:
                for i in range(3):
                    total = 0
                    count = 0
                    cur = c.cursor(binary=(k + i) % 2 == 1)
                    cur.execute("SELECT id, payload FROM big ORDER BY id")
                    for row in cur:
                        count += 1
                        total += len(row[1])
                    check((count, total), want_big, ("a large result", k, i))
            seen[("big", k)] = want_big
        except Exception as e:  # noqa: BLE001
            errors.append(("big", k, repr(e)))

    def come_and_go(k):
        # Connections that close at once, or in the middle of a result.
        try:
            for i in range(20):
                c = psycopg.connect(server.dsn(), autocommit=True)
                if i % 3 == 0:
                    cur = c.cursor()
                    cur.execute("SELECT payload FROM big")
                    cur.fetchmany(5)
                c.close()
            seen[("come and go", k)] = True
        except Exception as e:  # noqa: BLE001
            errors.append(("come and go", k, repr(e)))

    def listener():
        try:
            with psycopg.connect(server.dsn(), autocommit=True) as c:
                c.execute("LISTEN io_jobs")
                got = []
                for n in c.notifies(timeout=30, stop_after=40):
                    got.append(n.payload)
                seen["notifications"] = sorted(got, key=int)
        except Exception as e:  # noqa: BLE001
            errors.append(("listener", repr(e)))

    listen = threading.Thread(target=listener)
    listen.start()
    time.sleep(0.5)
    workers = [threading.Thread(target=point_worker, args=(k,)) for k in range(16)]
    workers += [threading.Thread(target=big_worker, args=(k,)) for k in range(3)]
    workers += [threading.Thread(target=come_and_go, args=(k,)) for k in range(2)]
    for w in workers:
        w.start()
    with psycopg.connect(server.dsn(), autocommit=True) as c:
        for i in range(40):
            c.execute("NOTIFY io_jobs, '%d'" % i)
    for w in workers:
        w.join(300)
    listen.join(60)
    check(errors, [], "no connection failed")
    check(seen.get("notifications"), [str(i) for i in range(40)], "every notification, once")
    with psycopg.connect(server.dsn(), autocommit=True) as c:
        seen["sum"] = c.execute("SELECT sum(v), count(*) FROM kv").fetchone()
        deadline = time.time() + 10
        while True:
            seen["activity"] = c.execute("SELECT count(*) FROM pg_stat_activity").fetchone()
            if seen["activity"] == (1,) or time.time() > deadline:
                break
            time.sleep(0.05)
    check(seen["activity"], (1,), "the connections that went are gone")
    return seen


def main():
    program = os.path.abspath(sys.argv[1])
    try:
        import psycopg
    except ImportError:
        print("io threads: psycopg missing, not run")
        return
    runs = {}
    for name, extra in (("2 threads", ["--io-threads", "2", "--io-min-ready", "1"]),
                        ("none", ["--io-threads", "0"])):
        with tempfile.TemporaryDirectory() as root:
            server = Server(program, root, extra)
            try:
                with psycopg.connect(server.dsn(), autocommit=True) as c:
                    check(c.execute("SHOW io_threads").fetchone(), ("2" if name == "2 threads" else "0",),
                          ("io_threads", name))
                runs[name] = workload(psycopg, server, 7)
            finally:
                code, err = server.stop()
            check(code, 0, ("a clean stop", name, err[-400:]))
    check(runs["2 threads"], runs["none"], "the same answers with I/O threads and without")
    print("io threads: %d checks passed" % CHECKS[0])


if __name__ == "__main__":
    main()
