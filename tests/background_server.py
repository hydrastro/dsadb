"""Background compaction in the server: compact_ratio starts it at a moment
with no transaction open, and the connections go on committing while the
child writes the image; the switch needs no such moment (the rows in
memory keep their slots).

- connections writing their own keys, in transactions too, through
  automatic background compactions: every row as committed, served and
  reopened;
- engine threads (--engine-threads) answering reads through the switch:
  the change stream's renumbering record ('R') renumbers their copies;
- a streaming replica: the primary compacts in the background all the
  same, and the replica follows (the renumbering comes with the stream;
  its store keeps it and opens with it), restarted and streaming on;
- a base backup while one runs: given up, the backup whole; a replica
  made from a backup taken before one follows it once it streams;
- I/O and engine threads on, the server stopped at each step of a
  background compaction (DSADB_TEST_BACKGROUND_KILL 1 to 4, the
  publication's DSADB_TEST_COMPACTION_KILL 2 to 4) and killed while its
  child works: started again, it holds every acknowledged commit, the
  one in flight or not, and the generation is published only past the
  publication.

Needs psycopg; without it the test is skipped.

Usage: python3 tests/background_server.py MODULE PROGRAM
"""

import importlib.util
import os
import random
import socket
import subprocess
import sys
import tempfile
import threading
import time

try:
    import psycopg
except ImportError:
    print("background compaction in the server: skipped (no psycopg)")
    sys.exit(0)

spec = importlib.util.spec_from_file_location("dsadb", sys.argv[1])
dsadb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dsadb)
PROGRAM = sys.argv[2]
CHECKS = [0]


def check(got, want, what):
    CHECKS[0] += 1
    if got != want:
        raise AssertionError((what, got if not isinstance(got, list) or len(got) < 8 else len(got),
                              want if not isinstance(want, list) or len(want) < 8 else len(want)))


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


class Server:
    def __init__(self, directory, extra=(), env=None):
        self.port = free_port()
        self.log = tempfile.TemporaryFile()
        self.proc = subprocess.Popen(
            [PROGRAM, "--database", directory, "--serve", "--host", "127.0.0.1", "--port", str(self.port),
             "--no-socket"] + list(extra),
            stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=self.log,
            env=dict(os.environ, **(env or {})))
        for _ in range(600):
            try:
                socket.create_connection(("127.0.0.1", self.port), timeout=0.2).close()
                return
            except OSError:
                if self.proc.poll() is not None:
                    raise RuntimeError("the server did not start: " + self.output())
                time.sleep(0.05)
        raise RuntimeError("the server did not start")

    def dsn(self):
        return "host=127.0.0.1 port=%d user=dsadb dbname=db" % self.port

    def connect(self):
        return psycopg.connect(self.dsn(), autocommit=True)

    def output(self):
        self.log.seek(0)
        return self.log.read().decode(errors="replace")

    def stop(self):
        if self.proc.poll() is None:
            self.proc.terminate()
            self.proc.wait(timeout=60)
        return self.output()


def store(c):
    names = ("generation", "background_started", "background_finished", "background_abandoned",
             "background_running", "background_abandoned_why")
    row = c.execute("SELECT %s FROM dsadb_store" % ", ".join(names)).fetchone()
    return dict(zip(names, row))


def seed(path, rows=20000):
    model = {}
    with dsadb.connect(live=str(path), memory_limit=1 << 30) as db:
        db.execute("CREATE TABLE t(k INT PRIMARY KEY, v INT, s TEXT)")
        db.execute("INSERT INTO t SELECT value, value, 'row ' || CAST(value AS TEXT) "
                   "FROM generate_series(0, %d)" % (rows - 1))
        db.execute("DELETE FROM t WHERE k % 3 = 0")
    for k in range(rows):
        if k % 3:
            model[k] = (k, "row %d" % k)
    return model


def rows_of(c):
    return {r[0]: (r[1], r[2]) for r in c.execute("SELECT k, v, s FROM t").fetchall()}


class Writer(threading.Thread):
    """A connection writing keys of its own (base + 0 .. span), the seeded
    ones below 20000 included when base is 0, with reads checked against
    what it committed."""

    def __init__(self, server, base, span, seed_rows, index, reads=False):
        threading.Thread.__init__(self)
        self.c = server.connect()
        self.model = {k: v for k, v in seed_rows.items() if base <= k < base + span}
        self.base, self.span = base, span
        self.rng = random.Random(index)
        self.stop = threading.Event()
        self.reads = reads
        self.error = None
        self.units = 0

    def statement(self, model):
        rng = self.rng
        k = self.base + rng.randrange(self.span)
        op = rng.random()
        if op < 0.3:
            if k in model:
                return ("UPDATE t SET v = v + 1 WHERE k = %s", (k,), lambda: model.__setitem__(k, (model[k][0] + 1,
                                                                                                    model[k][1])))
            s = "n%d" % rng.randrange(10 ** 6)
            return ("INSERT INTO t VALUES (%s, %s, %s)", (k, k, s), lambda: model.__setitem__(k, (k, s)))
        if op < 0.6:
            if k not in model:
                return ("SELECT 1", (), lambda: None)
            return ("UPDATE t SET v = v + 1 WHERE k = %s", (k,), lambda: model.__setitem__(k, (model[k][0] + 1,
                                                                                                model[k][1])))
        if op < 0.75:
            return ("DELETE FROM t WHERE k = %s", (k,), lambda: model.pop(k, None))
        lo = self.base + rng.randrange(self.span)
        hi = min(lo + 400, self.base + self.span - 1)

        def bump():
            for key in model:
                if lo <= key <= hi:
                    model[key] = (model[key][0] + 1, model[key][1])
        return ("UPDATE t SET v = v + 1 WHERE k BETWEEN %s AND %s", (lo, hi), bump)

    def run(self):
        try:
            while not self.stop.is_set():
                if self.rng.random() < 0.15:
                    scratch = dict(self.model)
                    done = []
                    self.c.execute("BEGIN")
                    for _ in range(self.rng.randrange(2, 5)):
                        sql, args, apply_ = self.statement(scratch)
                        self.c.execute(sql, args)
                        done.append(apply_)
                        apply_()
                    self.c.execute("COMMIT")
                    self.model = scratch
                else:
                    sql, args, apply_ = self.statement(self.model)
                    self.c.execute(sql, args)
                    apply_()
                self.units += 1
                if self.reads and self.units % 5 == 0:
                    k = self.base + self.rng.randrange(self.span)
                    got = self.c.execute("SELECT v, s FROM t WHERE k = %s", (k,)).fetchall()
                    want = [self.model[k]] if k in self.model else []
                    if got != want:
                        raise AssertionError(("read after a commit", k, got, want))
        except BaseException as e:
            self.error = e


def run_writers(server, seeded, count, until, reads=False, limit=120.0):
    writers = [Writer(server, i * 100000, 100000 if i else 30000, seeded, i + 1, reads) for i in range(count)]
    for w in writers:
        w.start()
    c = server.connect()
    start = time.time()
    try:
        while not until(c):
            if any(w.error for w in writers):
                break
            if time.time() - start > limit:
                raise AssertionError(("not done", store(c)))
            time.sleep(0.05)
    finally:
        for w in writers:
            w.stop.set()
        for w in writers:
            w.join()
    for w in writers:
        if w.error:
            raise w.error
    model = {}
    for w in writers:
        model.update(w.model)
    return model, c


def concurrent(root):
    path = os.path.join(root, "concurrent")
    seeded = seed(path)
    server = Server(path, ["--set", "compact_ratio=1"])
    try:
        model, c = run_writers(server, seeded, 3, lambda c: store(c)["background_finished"] >= 2)
        s = store(c)
        check(s["background_abandoned"], 0, ("nothing given up", s))
        check(s["generation"] >= 2, True, ("the store's next generations", s))
        check(rows_of(c), model, "the rows as the connections committed them")
    finally:
        out = server.stop()
    check("engine thread" in out, False, out[-400:])
    with dsadb.connect(live=path) as db:
        got = {r[0]: (r[1], r[2]) for r in db.execute("SELECT k, v, s FROM t")}
    check(got, model, "the rows reopened")


def engines(root):
    path = os.path.join(root, "engines")
    seeded = seed(path)
    server = Server(path, ["--set", "compact_ratio=1", "--engine-threads", "2", "--engine-min-us", "0"])
    try:
        model, c = run_writers(server, seeded, 2, lambda c: store(c)["background_finished"] >= 2, reads=True)
        check(rows_of(c), model, "the rows with engine threads")
        # Reads the copies answer, after the switches.
        for k in random.Random(9).sample(sorted(model), 300):
            check(c.execute("SELECT v, s FROM t WHERE k = %s", (k,)).fetchall(), [model[k]], "a copy's row")
        check(int(c.execute("SHOW engine_statements").fetchone()[0]) > 0, True, "the copies answered")
    finally:
        out = server.stop()
    check("stops" in out, False, out[-400:])


class Tolerant(Writer):
    """A writer whose server may stop under it: the statement or COMMIT
    in flight then may or may not have committed."""

    def __init__(self, *args, **kwargs):
        Writer.__init__(self, *args, **kwargs)
        self.pending = None

    def run(self):
        try:
            while not self.stop.is_set():
                self.pending = None
                if self.rng.random() < 0.15:
                    scratch = dict(self.model)
                    self.c.execute("BEGIN")
                    for _ in range(self.rng.randrange(2, 5)):
                        sql, args, apply_ = self.statement(scratch)
                        self.c.execute(sql, args)
                        apply_()
                    self.pending = ("commit", scratch)
                    self.c.execute("COMMIT")
                    self.model = scratch
                else:
                    sql, args, apply_ = self.statement(self.model)
                    self.pending = ("one", apply_)
                    self.c.execute(sql, args)
                    apply_()
                self.pending = None
                self.units += 1
                if self.reads and self.units % 5 == 0:
                    k = self.base + self.rng.randrange(self.span)
                    got = self.c.execute("SELECT v, s FROM t WHERE k = %s", (k,)).fetchall()
                    want = [self.model[k]] if k in self.model else []
                    if got != want:
                        raise AssertionError(("read after a commit", k, got, want))
        except psycopg.OperationalError:
            pass
        except BaseException as e:
            self.error = e

    def candidates(self):
        """The states the store may hold of this writer's keys."""
        if not self.pending:
            return [self.model]
        kind, x = self.pending
        if kind == "commit":
            return [self.model, x]
        without = dict(self.model)
        x()
        return [without, self.model]


def kill_points(root):
    path = os.path.join(root, "points")
    model = seed(path)
    extra = ["--set", "compact_ratio=1", "--io-threads", "2", "--engine-threads", "2", "--engine-min-us", "0"]
    # Where the server stops: a step of the background compaction (the
    # writer's, then the publication's), or a SIGKILL while its child
    # sleeps; and whether the generation it started may be published.
    steps = [("DSADB_TEST_BACKGROUND_KILL", p, False) for p in (1, 2, 3)]
    steps += [("DSADB_TEST_BACKGROUND_KILL", 4, None), ("DSADB_TEST_COMPACTION_KILL", 2, False)]
    steps += [("DSADB_TEST_COMPACTION_KILL", p, True) for p in (3, 4)]
    steps += [("DSADB_TEST_BACKGROUND_CHILD", "delay:4000", False)]
    for name, value, published in steps:
        server = Server(path, extra, env={name: str(value)})
        writers = []
        try:
            c = server.connect()
            before = store(c)["generation"]
            writers = [Tolerant(server, i * 100000, 100000 if i else 30000, model, i + 1, True) for i in range(2)]
            for w in writers:
                w.start()
            deadline = time.time() + 120
            while server.proc.poll() is None:
                if time.time() > deadline:
                    raise AssertionError(("the server did not stop at", name, value, store(c)))
                if any(w.error for w in writers):
                    break
                if name == "DSADB_TEST_BACKGROUND_CHILD" and store(c)["background_running"]:
                    server.proc.kill()
                time.sleep(0.02)
        finally:
            for w in writers:
                w.stop.set()
            for w in writers:
                w.join()
            if server.proc.poll() is None:
                server.proc.kill()
            server.proc.wait(timeout=60)
        for w in writers:
            if w.error:
                raise w.error
        want = 86 if name != "DSADB_TEST_BACKGROUND_CHILD" else -9
        check(server.proc.returncode, want, ("the server stopped at", name, value, server.output()[-300:]))
        server = Server(path, extra)
        try:
            c = server.connect()
            rows = rows_of(c)
            after = store(c)["generation"]
            c.close()
        finally:
            out = server.stop()
        check("stops" in out or "engine thread" in out, False, out[-400:])
        if published is not None:
            check(after > before, published, ("the generation published", name, value, before, after))
        model = {}
        for w in writers:
            mine = {k: v for k, v in rows.items() if w.base <= k < w.base + w.span}
            options = w.candidates()
            check(mine in options, True, ("every acknowledged commit, and the one in flight or not", name, value))
            model.update(mine)
        check(len(rows), len(model), ("no rows of no writer", name, value))
    with dsadb.connect(live=path) as db:
        got = {r[0]: (r[1], r[2]) for r in db.execute("SELECT k, v, s FROM t")}
    check(got, model, "the rows reopened after the kills")


def caught_up(c, r, what):
    deadline = time.time() + 30
    want = c.execute("SELECT pg_current_wal_lsn()").fetchone()[0]
    while r.execute("SELECT pg_last_wal_replay_lsn()").fetchone()[0] != want:
        if time.time() > deadline:
            raise AssertionError(("the replica did not catch up", what))
        time.sleep(0.05)


def with_replica(root):
    path = os.path.join(root, "primary")
    seeded = seed(path, rows=8000)
    primary = Server(path, ["--set", "compact_ratio=1"])
    replica = None
    replica_path = os.path.join(root, "replica")
    try:
        conninfo = "host=127.0.0.1 port=%d user=dsadb application_name=r1" % primary.port
        replica = Server(replica_path, ["--replica-of", conninfo])
        r = replica.connect()
        model, c = run_writers(primary, seeded, 2, lambda c: store(c)["background_finished"] >= 2, limit=90)
        s = store(c)
        check(s["background_abandoned"], 0, ("with a replica streaming: nothing given up", s))
        caught_up(c, r, "two background compactions")
        check(rows_of(r), model, "the replica's rows past two background compactions")
        r.close()
        out = replica.stop()
        check("applying serial" in out, False, out[-400:])
        # Its store keeps the renumberings: it opens with the rows so, and
        # streams on through the next one.
        replica = Server(replica_path, ["--replica-of", conninfo])
        r = replica.connect()
        caught_up(c, r, "reopened")
        check(rows_of(r), model, "the replica reopened")
        finished = s["background_finished"]
        model, c = run_writers(primary, model, 2, lambda c: store(c)["background_finished"] > finished, limit=90)
        caught_up(c, r, "a third background compaction")
        check(rows_of(r), model, "the replica's rows past a third")
    finally:
        if replica:
            replica.stop()
        primary.stop()


def backups(root):
    path = os.path.join(root, "backups")
    seed(path, rows=30000)
    # A base backup while one runs gives it up.
    server = Server(path, env={"DSADB_TEST_BACKGROUND_CHILD": "delay:1500"})
    try:
        c = server.connect()
        c.execute("VACUUM (BACKGROUND)")
        check(store(c)["background_running"], 1, "the child works")
        backup = os.path.join(root, "backup1")
        done = subprocess.run([PROGRAM, "--base-backup", backup, "--replica-of",
                               "host=127.0.0.1 port=%d user=dsadb" % server.port], capture_output=True, text=True,
                              stdin=subprocess.DEVNULL)
        check(done.returncode, 0, ("--base-backup", done.stderr))
        s = store(c)
        check((s["background_running"], s["background_abandoned"]), (0, 1), ("given up for the backup", s))
        check("base backup" in s["background_abandoned_why"], True, s["background_abandoned_why"])
        want = rows_of(c)
    finally:
        server.stop()
    with dsadb.connect(live=backup) as db:
        got = {r[0]: (r[1], r[2]) for r in db.execute("SELECT k, v, s FROM t")}
    check(got, want, "the backup whole")
    # A replica from a backup taken before a background compaction follows it.
    server = Server(path)
    try:
        c = server.connect()
        backup = os.path.join(root, "backup2")
        conninfo = "host=127.0.0.1 port=%d user=dsadb" % server.port
        done = subprocess.run([PROGRAM, "--base-backup", backup, "--replica-of", conninfo], capture_output=True,
                              text=True, stdin=subprocess.DEVNULL)
        check(done.returncode, 0, ("--base-backup", done.stderr))
        c.execute("VACUUM (BACKGROUND)")
        deadline = time.time() + 30
        while store(c)["background_finished"] < 1:
            c.execute("UPDATE t SET v = v + 1 WHERE k = 1")
            if time.time() > deadline:
                raise AssertionError(("not finished", store(c)))
            time.sleep(0.02)
        replica = Server(backup, ["--replica-of", conninfo])
        try:
            r = replica.connect()
            caught_up(c, r, "from a backup taken before a background compaction")
            check(rows_of(r), rows_of(c), "the replica made from it, past the compaction")
        finally:
            replica.stop()
    finally:
        server.stop()


with tempfile.TemporaryDirectory(dir=os.environ.get("TMPDIR")) as work:
    concurrent(work)
    engines(work)
    with_replica(work)
    backups(work)
    kill_points(work)
print("background compaction in the server: %d checks passed" % CHECKS[0])
