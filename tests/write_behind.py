"""Write-behind (--write-behind, on by default): the commits of one round
of the server's messages share one write of the log's last page, done
before any reply of theirs goes out. Writers through Redis's protocol and
through SQL record each write acknowledged; the server is killed (SIGKILL)
while they run; after a restart every acknowledged write is there, under
appendfsync always and everysec, write-behind on and off. A clean restart
after many concurrent writers finds every key too.

Usage: write_behind.py DSADB_CLI
"""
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

from rediswire import Conn

CHECKS = [0]


def check(got, want, context):
    if got != want:
        raise AssertionError((context, got, want))
    CHECKS[0] += 1


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def start(program, directory, fsync, behind):
    pg, rp = free_port(), free_port()
    args = [program, directory, "--serve", "--port", str(pg), "--redis-port", str(rp), "--no-socket",
            "--redis-appendfsync", fsync, "--write-behind", behind]
    proc = subprocess.Popen(args, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    for _ in range(400):
        try:
            socket.create_connection(("127.0.0.1", rp), timeout=0.2).close()
            return proc, pg, rp
        except OSError:
            if proc.poll() is not None:
                raise AssertionError(("the server stopped", args))
            time.sleep(0.05)
    raise AssertionError("the server did not listen")


def sql_shell(program, pg):
    url = "postgresql://dsadb@127.0.0.1:%d/dsadb" % pg
    return subprocess.Popen([program, url, "--shell"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, text=True, bufsize=1)


def redis_writer(port, tag, acked, stop):
    """SETs and RPUSHes, each recorded once its reply came."""
    try:
        c = Conn(port)
        i = 0
        while not stop.is_set():
            key = "%s:%d" % (tag, i)
            if c.call("SET", key, "v" + key) == "OK":
                acked.append(("set", key))
            if i % 5 == 0 and isinstance(c.call("RPUSH", "list:" + tag, key), int):
                acked.append(("push", key))
            i += 1
    except (OSError, EOFError, AssertionError):
        pass


def sql_writer(program, pg, base, fsync, acked, stop):
    """INSERTs through the dsadb client's shell, each recorded once its
    command tag came back."""
    shell = sql_shell(program, pg)
    try:
        if fsync != "always":
            shell.stdin.write("SET synchronous_commit = off;\n")
            shell.stdout.readline()
        i = 0
        while not stop.is_set():
            ident = base + i
            shell.stdin.write("INSERT INTO acks VALUES (%d, 'x%d');\n" % (ident, ident))
            shell.stdin.flush()
            line = shell.stdout.readline()
            if not line:
                break
            if line.startswith("INSERT 0 1"):
                acked.append(("row", ident))
            i += 1
    except (OSError, ValueError):
        pass
    finally:
        try:
            shell.kill()
            shell.wait()
        except OSError:
            pass


def verify(program, directory, fsync, behind, acked, context):
    proc, pg, rp = start(program, directory, fsync, behind)
    try:
        c = Conn(rp)
        lists = {}
        for kind, key in acked:
            if kind == "set":
                check(c.call("GET", key), ("v" + key).encode(), (context, "an acknowledged SET", key))
            elif kind == "push":
                lists.setdefault(key.rsplit(":", 1)[0], set()).add(key.encode())
        for tag, keys in lists.items():
            have = set(c.call("LRANGE", "list:" + tag, 0, -1))
            check(keys - have, set(), (context, "acknowledged RPUSHes", tag))
        rows = [key for kind, key in acked if kind == "row"]
        if rows:
            shell = sql_shell(program, pg)
            out = shell.communicate("SELECT count(*) FROM acks WHERE id IN (%s);\n" %
                                    ", ".join(str(r) for r in rows), timeout=120)[0]
            check(" %d\n" % len(rows) in out, True, (context, "acknowledged INSERTs", len(rows), out[-200:]))
        c.close()
    finally:
        proc.terminate()
        proc.wait()


def kills(program, root, fsync, behind, rounds, rng):
    """Writers, then a SIGKILL among them; every acknowledged write after
    the restart."""
    directory = os.path.join(root, "kill-%s-%s" % (fsync, behind))
    os.makedirs(directory)
    total = 0
    for r in range(rounds):
        proc, pg, rp = start(program, directory, fsync, behind)
        if r == 0:
            shell = sql_shell(program, pg)
            shell.communicate("CREATE TABLE acks (id BIGINT PRIMARY KEY, v TEXT);\n", timeout=60)
        acked = []
        stop = threading.Event()
        threads = [threading.Thread(target=redis_writer, args=(rp, "r%d.%d" % (r, n), acked, stop))
                   for n in range(5)]
        threads += [threading.Thread(target=sql_writer,
                                     args=(program, pg, (r * 10 + n) * 10 ** 7, fsync, acked, stop))
                    for n in range(2)]
        for t in threads:
            t.start()
        time.sleep(rng.uniform(0.6, 1.4))
        os.kill(proc.pid, signal.SIGKILL)
        proc.wait()
        stop.set()
        for t in threads:
            t.join()
        check(len(acked) > 100, True, ("writes before the kill", fsync, behind, r, len(acked)))
        verify(program, directory, fsync, behind, list(acked), (fsync, behind, r))
        total += len(acked)
    return total


def clean_restart(program, root):
    """Many writers at once, then a clean stop: every key after it."""
    directory = os.path.join(root, "clean")
    os.makedirs(directory)
    proc, pg, rp = start(program, directory, "everysec", "on")
    try:
        c = Conn(rp)
        check(c.call("CONFIG", "GET", "appendfsync"), [b"appendfsync", b"everysec"], "appendfsync")
        shell = sql_shell(program, pg)
        out = shell.communicate("SHOW write_behind;\n", timeout=60)[0]
        check(" on\n" in out, True, ("SHOW write_behind", out))

        def writer(n):
            w = Conn(rp)
            for i in range(1500):
                check(w.call("SET", "k%d:%d" % (n, i), "v"), "OK", "SET")
            w.close()
        threads = [threading.Thread(target=writer, args=(n,)) for n in range(10)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        check(c.call("DBSIZE"), 15000, "the keys written")
        c.close()
    finally:
        proc.terminate()
        proc.wait()
    proc, pg, rp = start(program, directory, "everysec", "on")
    try:
        c = Conn(rp)
        check(c.call("DBSIZE"), 15000, "the keys after a clean restart")
        c.close()
    finally:
        proc.terminate()
        proc.wait()


def main():
    program = os.path.abspath(sys.argv[1])
    rng = random.Random(7)
    root = tempfile.mkdtemp(prefix="dsadb-write-behind-")
    try:
        clean_restart(program, root)
        acknowledged = 0
        for fsync in ("everysec", "always"):
            for behind in ("on", "off"):
                acknowledged += kills(program, root, fsync, behind, 3 if behind == "on" else 1, rng)
    finally:
        shutil.rmtree(root, ignore_errors=True)
    print("write-behind: %d checks, %d acknowledged writes kept across SIGKILLs" % (CHECKS[0], acknowledged))


if __name__ == "__main__":
    main()
