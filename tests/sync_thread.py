#!/usr/bin/env python3
"""The log's sync on a thread of its own (--sync-thread, on by default).

The server runs under tests/power_loss.c's library: what it writes to its
log stays in memory until a sync of the log covers it, and each sync is
slow (DSADB_SLOW_SYNC_US), so a kill -9 loses what no sync covered, as a
power loss does. Writers insert keys, on their own and in transaction
blocks, each noting the keys whose commit was acknowledged; readers note
every key a reply showed them, on the server's engine and on the engine
threads' copies. The server is killed at a random moment and started
again: every acknowledged key, and every key a reply showed, must be
there. So with the sync thread and without, with engine threads and
without.

Then, with slow syncs and two engine threads: reads that the copies
answer must not wait for the syncs of other connections' commits with
the thread (the copies hold only synced commits), where without it
they wait for the server's engine. A failing sync stops the server, the
commits waiting for it answered with a PANIC (58030), with and without
the thread; the database then opens again and takes commits.

Usage: sync_thread.py DSADB_BINARY POWER_LOSS_SO
"""

import os
import random
import socket
import subprocess
import sys
import tempfile
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from engine_writes import Client, free_port  # noqa: E402

CHECKS = [0]


def check(got, want, context):
    CHECKS[0] += 1
    assert got == want, (context, got, want)


class Server:
    def __init__(self, program, directory, extra, preload=None, slow_us=0, fail_at=None):
        env = dict(os.environ)
        env.pop("LD_PRELOAD", None)
        if preload:
            env["LD_PRELOAD"] = preload
            env["DSADB_SLOW_SYNC_US"] = str(slow_us)
            if fail_at:
                env["DSADB_FAIL_SYNC"] = str(fail_at)
        self.port = free_port()
        self.proc = subprocess.Popen(
            [program, "--database", directory, "--serve", "--host", "127.0.0.1", "--port", str(self.port),
             "--no-socket"] + extra,
            stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env)
        for _ in range(400):
            try:
                socket.create_connection(("127.0.0.1", self.port), timeout=0.2).close()
                return
            except OSError:
                time.sleep(0.05)
        raise RuntimeError("the server did not start")

    def stop(self):
        self.proc.terminate()
        return self.proc.wait(timeout=60)

    def kill(self):
        self.proc.kill()
        self.proc.wait(timeout=60)


def power_loss(program, shim, root, extra, seed):
    """Killed at a random moment: what was acknowledged, or shown, survives."""
    rng = random.Random(seed)
    directory = os.path.join(root, "loss%d" % seed)
    server = Server(program, directory, extra, shim, 4000)
    setup = Client(server.port)
    check(setup.query("CREATE TABLE pl (k bigint PRIMARY KEY, w int)")[2], None, "the table")
    setup.close()
    acked, seen, stop = set(), set(), [False]

    def writer(w):
        try:
            c = Client(server.port)
            i = 0
            while not stop[0]:
                i += 1
                k = w * 1000000 + i
                if w == 0 and i % 3 == 0:
                    # A block's two keys, acknowledged by its COMMIT.
                    for sql in ("BEGIN", "INSERT INTO pl VALUES (%d, %d)" % (k, w)):
                        c.query(sql)
                    i += 1
                    c.query("INSERT INTO pl VALUES (%d, %d)" % (k + 1, w))
                    rows, tags, error = c.query("COMMIT")
                    if error is None and "COMMIT" in tags:
                        acked.update((k, k + 1))
                    continue
                rows, tags, error = c.query("INSERT INTO pl VALUES (%d, %d)" % (k, w))
                if error is None and tags[:1] == ["INSERT 0 1"]:
                    acked.add(k)
        except (OSError, ValueError, AssertionError, struct_error):
            pass

    def reader(r):
        try:
            c = Client(server.port)
            while not stop[0]:
                w = rng.randrange(3)
                rows, tags, error = c.query("SELECT max(k) FROM pl WHERE w = %d" % w)
                if error is None and rows and rows[0][0] is not None:
                    seen.add(int(rows[0][0]))
        except (OSError, ValueError, AssertionError, struct_error):
            pass

    threads = [threading.Thread(target=writer, args=(w,)) for w in range(3)]
    threads += [threading.Thread(target=reader, args=(r,)) for r in range(2)]
    for t in threads:
        t.start()
    time.sleep(0.6 + rng.random() * 0.8)
    server.kill()
    stop[0] = True
    for t in threads:
        t.join(timeout=60)
    check(len(acked) > 10, True, ("commits acknowledged before the kill", extra, len(acked)))
    server = Server(program, directory, extra)
    c = Client(server.port)
    present = set(int(r[0]) for r in c.query("SELECT k FROM pl")[0])
    c.close()
    check(server.stop(), 0, "a clean stop after the kill")
    check(sorted(acked - present), [], ("every acknowledged commit survived", extra))
    check(sorted(seen - present), [], ("every key a reply showed survived", extra))


def copies_go_on(program, shim, root):
    """Reads on the copies do not wait for others' syncs, with the thread."""
    medians = {}
    for setting in ("on", "off"):
        directory = os.path.join(root, "reads-" + setting)
        server = Server(program, directory, ["--engine-threads", "2", "--engine-min-us", "0", "--engine-writes",
                                             "off", "--sync-thread", setting], shim, 40000)
        setup = Client(server.port)
        check(setup.value("SHOW sync_thread"), setting, "SHOW sync_thread")
        for sql in ("CREATE TABLE big (id int PRIMARY KEY, v int)",
                    "INSERT INTO big SELECT x, x % 7 FROM generate_series(1, 20000) x",
                    "CREATE TABLE log (id int PRIMARY KEY)"):
            check(setup.query(sql)[2], None, sql)
        stop = [False]

        def writer():
            c = Client(server.port)
            i = 0
            while not stop[0]:
                i += 1
                c.query("INSERT INTO log VALUES (%d)" % i)
            c.close()

        t = threading.Thread(target=writer)
        t.start()
        time.sleep(0.2)
        took = []
        for i in range(30):
            started = time.time()
            rows, _, error = setup.query("SELECT count(*), sum(v) FROM big WHERE id > %d" % i)
            took.append(time.time() - started)
            check(error, None, "a read")
        stop[0] = True
        t.join()
        answered = int(setup.value("SHOW engine_statements"))
        check(answered >= 25, True, ("the copies answered the reads", setting, answered))
        setup.close()
        check(server.stop(), 0, "a clean stop")
        medians[setting] = sorted(took)[len(took) // 2]
    # Syncs take 40 ms: without the thread a read waits for one.
    check(medians["on"] < 0.02, True, ("reads on the copies go on during syncs", medians))
    check(medians["off"] > 0.02, True, ("without the thread they wait", medians))


def failing_sync(program, shim, root):
    """A sync that fails: the commits waiting get a PANIC; the server stops."""
    for setting in ("on", "off"):
        directory = os.path.join(root, "fail-" + setting)
        server = Server(program, directory, [], None)
        c = Client(server.port)
        check(c.query("CREATE TABLE f (id int PRIMARY KEY)")[2], None, "the table")
        c.close()
        server.stop()
        server = Server(program, directory, ["--sync-thread", setting], shim, 1000, fail_at=2)
        c = Client(server.port)
        errors = []
        for i in range(5):
            try:
                rows, tags, error = c.query("INSERT INTO f VALUES (%d)" % i)
            except OSError:
                break
            if error:
                errors.append(error)
                break
        check(errors, ["58030"], ("a PANIC for the commit whose sync failed", setting))
        # It stops by itself, and opens again. The commit whose sync failed
        # may be there or not: its outcome is uncertain, as the PANIC says.
        server.proc.wait(timeout=60)
        server = Server(program, directory, [])
        c = Client(server.port)
        check(c.query("SELECT count(*) FROM f")[0] in ([("0",)], [("1",)]), True, ("opened again", setting))
        check(c.query("INSERT INTO f VALUES (100)")[2], None, ("a commit after", setting))
        c.close()
        check(server.stop(), 0, "a clean stop")


struct_error = Exception


def main():
    global struct_error
    import struct
    struct_error = struct.error
    program = os.path.abspath(sys.argv[1])
    shim = os.path.abspath(sys.argv[2])
    with tempfile.TemporaryDirectory() as root:
        seed = 0
        for extra in ([], ["--sync-thread", "off"], ["--engine-threads", "2", "--engine-min-us", "0"],
                      ["--engine-threads", "2", "--engine-min-us", "0", "--sync-thread", "off"]):
            for _ in range(2):
                seed += 1
                power_loss(program, shim, root, extra, seed)
        copies_go_on(program, shim, root)
        failing_sync(program, shim, root)
    print("sync thread: %d checks passed" % CHECKS[0])


if __name__ == "__main__":
    main()
