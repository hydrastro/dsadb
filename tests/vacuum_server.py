"""VACUUM in the server: the store compacts in the background (as VACUUM
(BACKGROUND) and compact_ratio do) while the other connections commit,
and the statement returns once the new generation is published.

- connections committing their own keys, in transactions too, through
  VACUUMs: commits go on during each one, every row as committed, served
  and reopened; VACUUM FULL compacts the ordinary way;
- two VACUUMs at once wait for one compaction; a VACUUM while one runs
  waits for it;
- a schema change while a VACUUM waits gives its compaction up: the
  VACUUM compacts the ordinary way; a cancelled one fails (57014);
- engine threads answering reads through the switch;
- the server stopped at each step of the compaction a VACUUM started
  (DSADB_TEST_BACKGROUND_KILL 1 to 4, the publication's
  DSADB_TEST_COMPACTION_KILL 2 to 4): started again, it holds every
  acknowledged commit, the one in flight or not.

Needs psycopg; without it the test is skipped.

Usage: python3 tests/vacuum_server.py MODULE PROGRAM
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
    print("VACUUM in the server: skipped (no psycopg)")
    sys.exit(0)

spec = importlib.util.spec_from_file_location("dsadb", sys.argv[1])
dsadb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dsadb)
PROGRAM = sys.argv[2]
CHECKS = [0]


def check(got, want, what):
    CHECKS[0] += 1
    if got != want:
        raise AssertionError((what, got if not isinstance(got, (list, dict)) or len(got) < 8 else len(got),
                              want if not isinstance(want, (list, dict)) or len(want) < 8 else len(want)))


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
             "--no-socket", "--set", "compact_ratio=0"] + list(extra),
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

    def connect(self):
        return psycopg.connect("host=127.0.0.1 port=%d user=dsadb dbname=db" % self.port, autocommit=True)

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
    return dict(zip(names, c.execute("SELECT %s FROM dsadb_store" % ", ".join(names)).fetchone()))


def seed(path, rows):
    with dsadb.connect(live=str(path), memory_limit=1 << 30) as db:
        db.execute("CREATE TABLE t(k INT PRIMARY KEY, v INT, s TEXT)")
        db.execute("INSERT INTO t SELECT value, value, 'row ' || CAST(value AS TEXT) "
                   "FROM generate_series(0, %d)" % (rows - 1))
        db.execute("DELETE FROM t WHERE k % 5 = 0")
    return {k: (k, "row %d" % k) for k in range(rows) if k % 5}


def rows_of(c):
    return {r[0]: (r[1], r[2]) for r in c.execute("SELECT k, v, s FROM t").fetchall()}


class Writer(threading.Thread):
    """A connection writing keys of its own, in transactions too, its reads
    checked against what it committed. The statement in flight when the
    server stops may or may not have committed."""

    def __init__(self, server, base, span, seeded, index, reads=False):
        threading.Thread.__init__(self)
        self.c = server.connect()
        self.model = {k: v for k, v in seeded.items() if base <= k < base + span}
        self.base, self.span = base, span
        self.rng = random.Random(index)
        self.stop = threading.Event()
        self.reads = reads
        self.error = None
        self.units = 0
        self.pending = None

    def statement(self, model):
        rng = self.rng
        k = self.base + rng.randrange(self.span)
        op = rng.random()
        if op < 0.5 and k in model:
            return ("UPDATE t SET v = v + 1 WHERE k = %s", (k,),
                    lambda: model.__setitem__(k, (model[k][0] + 1, model[k][1])))
        if op < 0.7 and k not in model:
            s = "n%d" % rng.randrange(10 ** 6)
            return ("INSERT INTO t VALUES (%s, %s, %s)", (k, k, s), lambda: model.__setitem__(k, (k, s)))
        if op < 0.85:
            return ("DELETE FROM t WHERE k = %s", (k,), lambda: model.pop(k, None))
        lo = self.base + rng.randrange(self.span)
        hi = min(lo + 200, self.base + self.span - 1)

        def bump():
            for key in model:
                if lo <= key <= hi:
                    model[key] = (model[key][0] + 1, model[key][1])
        return ("UPDATE t SET v = v + 1 WHERE k BETWEEN %s AND %s", (lo, hi), bump)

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
            if not self.stop.is_set():
                self.error = "gone"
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


def writers_of(server, seeded, count, reads=False):
    span = 60000
    ws = [Writer(server, i * span, span, seeded, i + 1, reads) for i in range(count)]
    for w in ws:
        w.start()
    return ws


def stop_writers(ws, gone_ok=False):
    for w in ws:
        w.stop.set()
    for w in ws:
        w.join()
    for w in ws:
        if w.error and not (gone_ok and w.error == "gone"):
            raise w.error if isinstance(w.error, BaseException) else AssertionError(w.error)
    model = {}
    for w in ws:
        model.update(w.model)
    return model


def commits_go_on(root):
    path = os.path.join(root, "on")
    seeded = seed(path, 120000)
    server = Server(path)
    try:
        c = server.connect()
        counts = "SELECT vacuum_count, autovacuum_count FROM pg_stat_user_tables WHERE relname = 't'"
        counted = c.execute(counts).fetchone()
        ws = writers_of(server, seeded, 2)
        time.sleep(0.3)
        for round_ in range(3):
            before = store(c)
            units = [w.units for w in ws]
            began = time.time()
            c.execute("VACUUM")
            took = time.time() - began
            after = store(c)
            during = sum(w.units for w in ws) - sum(units)
            check((after["background_started"] - before["background_started"],
                   after["background_finished"] - before["background_finished"],
                   after["background_abandoned"] - before["background_abandoned"]), (1, 1, 0),
                  ("a VACUUM's compaction in the background", round_, after))
            check(after["generation"] > before["generation"], True, ("its generation published", after))
            check(during > 0, True, ("commits went on during the VACUUM", round_, during, took))
            time.sleep(0.2)
        got = c.execute(counts).fetchone()
        check((got[0] - counted[0], got[1] - counted[1]), (3, 0), ("counted as manual VACUUMs", counted, got))
        # VACUUM FULL: the ordinary compaction, none in the background.
        before = store(c)
        c.execute("VACUUM FULL")
        check(store(c)["background_started"], before["background_started"], "VACUUM FULL compacts the ordinary way")
        c.execute("VACUUM (FULL, ANALYZE)")
        check(store(c)["background_started"], before["background_started"], "and among the options")
        model = stop_writers(ws)
        check(rows_of(c), model, "the rows as the connections committed them")
        c.close()
    finally:
        out = server.stop()
    check("engine thread" in out, False, out[-400:])
    server = Server(path)
    try:
        c = server.connect()
        check(rows_of(c), model, "the rows served again")
    finally:
        server.stop()
    with dsadb.connect(live=path, memory_limit=1 << 30) as db:
        got = {r[0]: (r[1], r[2]) for r in db.execute("SELECT k, v, s FROM t")}
    check(got, model, "the rows reopened")


def vacuum_in(server, results, index):
    try:
        c = server.connect()
        c.execute("VACUUM")
        results[index] = "done"
        c.close()
    except Exception as e:
        results[index] = e


def together(root):
    path = os.path.join(root, "together")
    seeded = seed(path, 30000)
    server = Server(path, env={"DSADB_TEST_BACKGROUND_CHILD": "delay:1500"})
    try:
        c = server.connect()
        ws = writers_of(server, seeded, 1)
        results = [None, None]
        first = threading.Thread(target=vacuum_in, args=(server, results, 0))
        first.start()
        deadline = time.time() + 30
        while not store(c)["background_running"]:
            if time.time() > deadline:
                raise AssertionError(("no compaction", store(c)))
            time.sleep(0.02)
        second = threading.Thread(target=vacuum_in, args=(server, results, 1))
        second.start()
        first.join()
        second.join()
        check(results, ["done", "done"], "two VACUUMs, both done")
        s = store(c)
        check((s["background_started"], s["background_finished"]), (1, 1), ("one compaction for both", s))
        # A VACUUM while one runs (VACUUM (BACKGROUND)): it waits for that one.
        c.execute("VACUUM (BACKGROUND)")
        check(store(c)["background_running"] > 0, True, "one runs")
        c.execute("VACUUM")
        s = store(c)
        check((s["background_started"], s["background_finished"], s["background_running"]), (2, 2, 0),
              ("the VACUUM waited for the one running", s))
        model = stop_writers(ws)
        check(rows_of(c), model, "the rows after both")
    finally:
        server.stop()


def given_up_and_cancelled(root):
    path = os.path.join(root, "given_up")
    seed(path, 30000)
    server = Server(path, env={"DSADB_TEST_BACKGROUND_CHILD": "delay:1500"})
    try:
        c = server.connect()
        results = [None]
        t = threading.Thread(target=vacuum_in, args=(server, results, 0))
        t.start()
        deadline = time.time() + 30
        while not store(c)["background_running"]:
            if time.time() > deadline:
                raise AssertionError(("no compaction", store(c)))
            time.sleep(0.02)
        c.execute("CREATE TABLE x (a INT)")
        c.execute("INSERT INTO x VALUES (1)")
        t.join()
        check(results, ["done"], "the VACUUM done the ordinary way")
        s = store(c)
        check((s["background_finished"], s["background_abandoned"]), (0, 1), ("its compaction given up", s))
        check("schema" in s["background_abandoned_why"], True, s["background_abandoned_why"])
        # Cancelled while it waits: 57014, the connection usable after.
        v = server.connect()
        failed = []

        def run():
            try:
                v.execute("VACUUM")
            except psycopg.errors.QueryCanceled:
                failed.append("cancelled")
            except Exception as e:
                failed.append(e)
        t = threading.Thread(target=run)
        t.start()
        deadline = time.time() + 30
        while not store(c)["background_running"]:
            if time.time() > deadline:
                raise AssertionError(("no compaction", store(c)))
            time.sleep(0.02)
        time.sleep(0.2)
        (v.cancel_safe if hasattr(v, "cancel_safe") else v.cancel)()
        t.join()
        check(failed, ["cancelled"], "a cancelled VACUUM")
        check(v.execute("SELECT count(*) FROM x").fetchone(), (1,), "its connection goes on")
        v.close()
    finally:
        server.stop()


def engines(root):
    path = os.path.join(root, "engines")
    seeded = seed(path, 60000)
    server = Server(path, ["--engine-threads", "2", "--engine-min-us", "0"])
    try:
        c = server.connect()
        ws = writers_of(server, seeded, 2, reads=True)
        for _ in range(2):
            c.execute("VACUUM")
            time.sleep(0.2)
        model = stop_writers(ws)
        check(rows_of(c), model, "the rows with engine threads")
        for k in random.Random(9).sample(sorted(model), 200):
            check(c.execute("SELECT v, s FROM t WHERE k = %s", (k,)).fetchall(), [model[k]], "a copy's row")
        check(store(c)["background_finished"], 2, "both in the background")
    finally:
        out = server.stop()
    check("stops" in out, False, out[-400:])


def kills(root):
    path = os.path.join(root, "kills")
    model = seed(path, 60000)
    steps = [("DSADB_TEST_BACKGROUND_KILL", p, False) for p in (1, 2, 3)]
    steps += [("DSADB_TEST_BACKGROUND_KILL", 4, None), ("DSADB_TEST_COMPACTION_KILL", 2, False)]
    steps += [("DSADB_TEST_COMPACTION_KILL", p, True) for p in (3, 4)]
    for name, value, published in steps:
        server = Server(path, env={name: str(value)})
        ws = []
        try:
            c = server.connect()
            before = store(c)["generation"]
            ws = [Writer(server, i * 60000, 60000, model, i + 1, True) for i in range(2)]
            for w in ws:
                w.start()
            time.sleep(0.2)
            try:
                c.execute("VACUUM")
            except psycopg.OperationalError:
                pass
            deadline = time.time() + 60
            while server.proc.poll() is None:
                if time.time() > deadline:
                    raise AssertionError(("the server did not stop at", name, value))
                time.sleep(0.02)
        finally:
            for w in ws:
                w.stop.set()
            for w in ws:
                w.join()
            if server.proc.poll() is None:
                server.proc.kill()
            server.proc.wait(timeout=60)
        for w in ws:
            if w.error and w.error != "gone":
                raise w.error
        check(server.proc.returncode, 86, ("the server stopped at", name, value, server.output()[-300:]))
        server = Server(path)
        try:
            c = server.connect()
            rows = rows_of(c)
            after = store(c)["generation"]
            c.close()
        finally:
            out = server.stop()
        check("stops" in out, False, out[-400:])
        if published is not None:
            check(after > before, published, ("the generation published", name, value, before, after))
        model = {}
        for w in ws:
            mine = {k: v for k, v in rows.items() if w.base <= k < w.base + w.span}
            check(mine in w.candidates(), True, ("every acknowledged commit, and the one in flight or not",
                                                 name, value))
            model.update(mine)
        check(len(rows), len(model), ("no rows of no writer", name, value))
    with dsadb.connect(live=path, memory_limit=1 << 30) as db:
        got = {r[0]: (r[1], r[2]) for r in db.execute("SELECT k, v, s FROM t")}
    check(got, model, "the rows reopened after the kills")


with tempfile.TemporaryDirectory(dir=os.environ.get("TMPDIR")) as work:
    commits_go_on(work)
    together(work)
    given_up_and_cancelled(work)
    engines(work)
    kills(work)
print("VACUUM in the server: %d checks passed" % CHECKS[0])
