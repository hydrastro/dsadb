#!/usr/bin/env python3
"""A standby's own log: a synchronous standby confirms a commit as flushed
once it holds the record in its log, before it applies it, as
PostgreSQL's walreceiver writes WAL before replay.

A transaction open on the standby holds its applying back (with
max_standby_streaming_delay -1, for good): a commit on the primary under
synchronous_commit on still returns at once, pg_stat_replication showing
the standby's flush ahead of its replay, while one under remote_apply
waits. A standby killed with records received and not applied applies
them from its log once it starts again; a standby's store started as a
primary applies them first; and the log goes once all is applied.

Without psycopg the test is skipped.

Usage: standby_log.py DSADB_CLI
"""
import os
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
import importlib.util

# Optional, as the other tests that need a PostgreSQL client: without
# psycopg (a plain Python, as the flake's check has) the test is skipped.
if importlib.util.find_spec("psycopg") is None:
    print("standby log: skipped (no psycopg)")
    sys.exit(0)

import psycopg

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
    def __init__(self, program, directory, extra=()):
        self.port = free_port()
        self.log = tempfile.TemporaryFile(mode="w+t")
        self.process = subprocess.Popen([program, "--database", directory, "--serve", "--host", "127.0.0.1",
                                         "--port", str(self.port), "--no-socket"] + list(extra),
                                        stdout=self.log, stderr=self.log)
        deadline = time.time() + 60
        while time.time() < deadline:
            if self.process.poll() is not None:
                raise RuntimeError("the server exited: " + self.output())
            try:
                socket.create_connection(("127.0.0.1", self.port), timeout=0.2).close()
                return
            except OSError:
                time.sleep(0.05)
        raise RuntimeError("the server did not start")

    def output(self):
        self.log.seek(0)
        return self.log.read()

    def connect(self, autocommit=True):
        return psycopg.connect("host=127.0.0.1 port=%d user=dsadb dbname=db" % self.port, autocommit=autocommit)

    def stop(self):
        self.process.terminate()
        self.process.wait(timeout=30)

    def kill(self):
        self.process.send_signal(signal.SIGKILL)
        self.process.wait(timeout=30)


def eventually(fn, want, context, seconds=30):
    deadline = time.time() + seconds
    while True:
        try:
            got = fn()
        except psycopg.Error:
            got = None
        if got == want or time.time() > deadline:
            check(got, want, context)
            return
        time.sleep(0.05)


def rows(server):
    with server.connect() as c:
        return c.execute("SELECT id, v FROM t ORDER BY id").fetchall()


def lsn(text):
    high, low = text.split("/")
    return (int(high, 16) << 32) | int(low, 16)


def main():
    program = os.path.abspath(sys.argv[1])
    root = tempfile.mkdtemp(prefix="dsadb-standby-log-")
    primary_dir, standby_dir = os.path.join(root, "primary"), os.path.join(root, "standby")
    primary = Server(program, primary_dir)
    standby = None
    try:
        p = primary.connect()
        p.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)")
        p.execute("INSERT INTO t SELECT g, 'row ' || CAST(g AS TEXT) FROM generate_series(1, 10) AS g")
        conninfo = "host=127.0.0.1 port=%d user=dsadb application_name=standby1" % primary.port
        replica = ["--replica-of", conninfo, "--max-standby-streaming-delay", "-1"]
        standby = Server(program, standby_dir, replica)
        eventually(lambda: p.execute("SELECT application_name FROM pg_stat_replication").fetchall(),
                   [("standby1",)], "the standby streams")
        # Synchronous once it streams (commits before would wait for it).
        p.execute("ALTER SYSTEM SET synchronous_standby_names = 'standby1'")
        p.execute("SELECT pg_reload_conf()")
        eventually(lambda: p.execute("SELECT application_name, sync_state FROM pg_stat_replication").fetchall(),
                   [("standby1", "sync")], "a synchronous standby streams")
        eventually(lambda: len(rows(standby)), 10, "the standby has the rows")
        check(os.path.isdir(os.path.join(standby_dir, "dsadb.received")), True, "the standby keeps its log")

        # A transaction open on the standby holds its applying back.
        holder = standby.connect(autocommit=False)
        holder.execute("SELECT count(*) FROM t").fetchall()
        began = time.time()
        p.execute("INSERT INTO t VALUES (11, 'flushed, not applied')")
        check(time.time() - began < 5, True, ("synchronous_commit on returns once the standby holds it",
                                                time.time() - began))
        state = p.execute("SELECT flush_lsn, replay_lsn FROM pg_stat_replication").fetchone()
        check(lsn(state[0]) > lsn(state[1]), True, ("flushed ahead of replayed", state))
        check(len(rows(standby)), 10, "not applied while the transaction is open")

        # remote_apply waits for the applying.
        done = threading.Event()
        failure = []

        def apply_commit():
            try:
                with primary.connect() as c:
                    c.execute("SET synchronous_commit = remote_apply")
                    c.execute("INSERT INTO t VALUES (12, 'applied')")
            except psycopg.Error as e:
                failure.append(e)
            done.set()
        waiter = threading.Thread(target=apply_commit)
        waiter.start()
        time.sleep(1.0)
        check(done.is_set(), False, "remote_apply waits for the standby's transaction")

        # The standby dies with both received and not applied; it comes
        # back, applies them from its log, and remote_apply's wait ends.
        standby.kill()
        holder.close()
        standby = Server(program, standby_dir, replica)
        waiter.join(timeout=60)
        check((done.is_set(), failure), (True, []), "remote_apply's commit after the standby's restart")
        eventually(lambda: rows(standby), rows(primary), "the standby applied what its log held")
        check([r[0] for r in rows(standby)], list(range(1, 13)), "rows 1 to 12")

        # Killed again with a record received and not applied, its store
        # served as a primary: the record is applied first.
        holder = standby.connect(autocommit=False)
        holder.execute("SELECT count(*) FROM t").fetchall()
        p.execute("INSERT INTO t VALUES (13, 'received before the end')")
        eventually(lambda: lsn(p.execute("SELECT flush_lsn FROM pg_stat_replication").fetchone()[0]) >
                   lsn(p.execute("SELECT replay_lsn FROM pg_stat_replication").fetchone()[0]), True,
                   "13 flushed on the standby, not applied")
        standby.kill()
        holder.close()
        p.close()
        primary.kill()
        standby = Server(program, standby_dir)
        check([r[0] for r in rows(standby)], list(range(1, 14)), "a standby's store started as a primary applies it")
        check("applied what the standby had received" in standby.output(), True, "it says so")
        check(os.path.isdir(os.path.join(standby_dir, "dsadb.received")), False, "then the log goes")
        with standby.connect() as c:
            c.execute("INSERT INTO t VALUES (14, 'a primary now')")
        check(len(rows(standby)), 14, "it takes writes")
        standby.stop()
        standby = None
        print("standby log: %d checks passed" % CHECKS[0])
    except BaseException:
        for server in (primary, standby):
            if server is not None:
                if server.process.poll() is None:
                    server.kill()
                print(server.output()[-3000:])
        raise
    finally:
        for server in (primary, standby):
            if server is not None and server.process.poll() is None:
                server.kill()
        shutil.rmtree(root, ignore_errors=True)


if __name__ == "__main__":
    main()
