#!/usr/bin/env python3
"""Foreign keys between concurrent transactions (concurrency.c, reference.c).

A transaction that writes tables foreign keys involve parks like any
other, and the keys hold as PostgreSQL's locks make them hold:

- A row's check of its parent locks the parent FOR KEY SHARE: deleting
  the parent, or changing its key, waits for the transaction; an UPDATE
  that keeps the parent's keys does not.
- A check that meets a parent another transaction deleted, or gave a new
  key, waits for that transaction; one updated without its keys does not.
- Removing a parent waits for a referencing row another transaction is
  deleting before it fails; a cascade waits for the rows it must change.
- A statement's own row locks come before its foreign key checks: a
  parent delete that meets a lock waits, whatever its check would say.
- Deferred keys are checked at COMMIT, which waits as a statement does;
  SET CONSTRAINTS belongs to its transaction (other sessions keep their
  own modes) and ROLLBACK TO SAVEPOINT takes it back.
- Under the optimistic scheduler, no lock is kept: the first committer
  wins, and a transaction whose keys no longer hold when it comes back is
  doomed (40001); a row it wrote is still held FOR UPDATE.

Then random rounds: sessions insert, update and delete parents and
children of every action (NO ACTION, CASCADE, SET NULL, RESTRICT,
deferred), in transactions with savepoints, under each scheduler; waits
are followed (a session waits until its holder ends, and a cycle rolls
one back). The committed rows never orphan a child, the integrity check
passes, and the pessimistic scheduler never dooms a transaction.

With psycopg, the same through the server: lock_timeout, and a COMMIT
whose wait gives up rolls back as PostgreSQL's does. With a PostgreSQL of
its own (initdb on PATH or under /usr/lib/postgresql, not run as root) or
DSADB_PG_ORACLE set to a conninfo, random sessions run the same
statements on both servers under lock_timeout, and every statement's
outcome (its row count or SQLSTATE) and the final rows must match.

Usage: fk_concurrency.py LIBDSADB.so DSADB_CLI [rounds] [seed]
"""
import glob
import os
import random
import shutil
import socket
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from concurrency import Database, Engine, Failure  # noqa: E402

LIB = sys.argv[1]
CLI = sys.argv[2]
ROUNDS = int(sys.argv[3]) if len(sys.argv) > 3 else 12
SEED = int(sys.argv[4]) if len(sys.argv) > 4 else 1
CHECKS = [0]
STATS = {"waits": 0, "doomed": 0, "deadlocks": 0, "violations": 0, "commits": 0}
CHILDREN = ["c1", "c2", "c3", "c4", "d"]
SCHEMA = [
    "CREATE TABLE p (id INTEGER PRIMARY KEY, v INTEGER NOT NULL)",
    "CREATE TABLE c1 (id INTEGER PRIMARY KEY, pid INTEGER REFERENCES p(id))",
    "CREATE TABLE c2 (id INTEGER PRIMARY KEY, pid INTEGER REFERENCES p(id) ON DELETE CASCADE ON UPDATE CASCADE)",
    "CREATE TABLE c3 (id INTEGER PRIMARY KEY, pid INTEGER REFERENCES p(id) ON DELETE SET NULL ON UPDATE SET NULL)",
    "CREATE TABLE c4 (id INTEGER PRIMARY KEY, pid INTEGER REFERENCES p(id) ON DELETE RESTRICT ON UPDATE RESTRICT)",
    "CREATE TABLE d (id INTEGER PRIMARY KEY, pid INTEGER REFERENCES p(id) DEFERRABLE INITIALLY DEFERRED)",
]


def check(got, want, context):
    CHECKS[0] += 1
    if got != want:
        raise AssertionError((context, got, want))


def orphans_sql(t):
    return ("SELECT count(*) FROM %s LEFT JOIN p ON p.id = %s.pid WHERE %s.pid IS NOT NULL AND p.id IS NULL"
            % (t, t, t))


class Runner:
    def __init__(self, db):
        self.db = db

    def q(self, s, sql):
        self.db.use(s)
        return self.db.run(sql)

    def outcome(self, s, sql):
        """'ok', 'wait' (DB_BUSY), or the SQLSTATE."""
        try:
            self.q(s, sql)
            return "ok"
        except Failure as f:
            return "wait" if f.code == -9 else f.state


def fixed(engine):
    db = Database(engine)
    r = Runner(db)
    for sql in SCHEMA:
        db.run(sql)
    db.run("CREATE TABLE u (id INTEGER PRIMARY KEY, code TEXT UNIQUE, v INTEGER)")
    db.run("CREATE TABLE uc (id INTEGER PRIMARY KEY, code TEXT REFERENCES u(code))")
    db.run("INSERT INTO p SELECT x, 0 FROM generate_series(1, 30) AS g(x)")
    db.run("INSERT INTO u VALUES (1, 'a', 0), (2, 'b', 0)")
    a, b, c = db.session(), db.session(), db.session()
    o = r.outcome

    # A child's KEY SHARE on its parent: deletes and key changes wait.
    check(o(a, "BEGIN"), "ok", "begin")
    check(o(a, "INSERT INTO c1 VALUES (1, 1)"), "ok", "a child")
    check(o(b, "DELETE FROM p WHERE id = 1"), "wait", "a parent delete waits")
    check(o(b, "UPDATE p SET id = 100 WHERE id = 1"), "wait", "a key change waits")
    check(o(b, "UPDATE p SET v = 5 WHERE id = 1"), "ok", "an update keeping the key goes")
    check(o(b, "UPDATE p SET id = id WHERE id = 1"), "ok", "so does one setting the key to itself")
    check(o(c, "BEGIN"), "ok", "c begins")
    check(o(c, "INSERT INTO c1 VALUES (2, 1)"), "ok", "two KEY SHARE locks share")
    check(o(c, "COMMIT"), "ok", "c commits")
    check(o(a, "COMMIT"), "ok", "a commits")
    check(o(b, "DELETE FROM p WHERE id = 1"), "23503", "then the delete fails: referenced")

    # A parent another transaction deleted: the child's check waits.
    check(o(a, "BEGIN"), "ok", "begin")
    check(o(a, "DELETE FROM p WHERE id = 2"), "ok", "a deletes a parent")
    check(o(b, "INSERT INTO c1 VALUES (3, 2)"), "wait", "its child waits")
    check(o(b, "INSERT INTO c1 VALUES (3, 3)"), "ok", "another parent's does not")
    check(o(a, "ROLLBACK"), "ok", "a rolls back")
    check(o(b, "INSERT INTO c1 VALUES (4, 2)"), "ok", "the parent is back")
    check(o(a, "BEGIN"), "ok", "begin")
    check(o(a, "DELETE FROM p WHERE id = 5"), "ok", "a deletes another")
    check(o(b, "INSERT INTO c1 VALUES (5, 5)"), "wait", "waits again")
    check(o(a, "COMMIT"), "ok", "a commits")
    check(o(b, "INSERT INTO c1 VALUES (5, 5)"), "23503", "the parent is gone")

    # A parent updated without its key, or with it.
    check(o(a, "BEGIN"), "ok", "begin")
    check(o(a, "UPDATE p SET v = 9 WHERE id = 6"), "ok", "a updates a payload")
    check(o(b, "INSERT INTO c1 VALUES (6, 6)"), "ok", "its child does not wait")
    check(o(a, "UPDATE p SET id = 106 WHERE id = 7"), "ok", "a changes a key")
    check(o(b, "INSERT INTO c1 VALUES (7, 7)"), "wait", "the old key's child waits")
    check(o(a, "COMMIT"), "ok", "a commits")
    check(o(b, "INSERT INTO c1 VALUES (7, 7)"), "23503", "the old key is gone")
    check(o(b, "INSERT INTO c1 VALUES (7, 106)"), "ok", "the new key is there")

    # Another unique key is a key too: its change waits, as PostgreSQL's
    # FOR UPDATE does.
    check(o(a, "BEGIN"), "ok", "begin")
    check(o(a, "INSERT INTO uc VALUES (1, 'a')"), "ok", "a references a UNIQUE key")
    check(o(b, "UPDATE u SET code = 'z' WHERE id = 1"), "wait", "changing that key waits")
    check(o(b, "UPDATE u SET v = 1 WHERE id = 1"), "ok", "a payload does not")
    check(o(a, "COMMIT"), "ok", "a commits")

    # A referencing row being deleted: the parent's removal waits for it.
    check(o(a, "BEGIN"), "ok", "begin")
    check(o(a, "DELETE FROM c1 WHERE id = 3"), "ok", "a deletes the only child of 3")
    check(o(b, "DELETE FROM p WHERE id = 3"), "wait", "the parent's delete waits")
    check(o(a, "COMMIT"), "ok", "a commits")
    check(o(b, "DELETE FROM p WHERE id = 3"), "ok", "then goes")
    # ... but not for one being updated without its keys (PostgreSQL's FOR
    # NO KEY UPDATE), even off this parent: the check fails at once.
    check(o(a, "BEGIN"), "ok", "begin")
    check(o(a, "UPDATE c1 SET pid = 9 WHERE id = 4"), "ok", "a moves 4's reference")
    check(o(b, "DELETE FROM p WHERE id = 2"), "23503", "the delete sees the committed child")
    check(o(a, "ROLLBACK"), "ok", "a rolls back")

    # The statement's row lock first: a delete that meets a KEY SHARE waits,
    # though its check would fail.
    check(o(a, "BEGIN"), "ok", "begin")
    check(o(a, "INSERT INTO c2 VALUES (8, 8)"), "ok", "a cascading child")
    check(o(c, "INSERT INTO c1 VALUES (8, 8)"), "ok", "and a committed plain one")
    check(o(b, "DELETE FROM p WHERE id = 8"), "wait", "the delete waits before its check")
    check(o(a, "COMMIT"), "ok", "a commits")
    check(o(b, "DELETE FROM p WHERE id = 8"), "23503", "then fails")
    # A cascade that reaches a row another transaction holds waits.
    check(o(c, "DELETE FROM c1 WHERE id = 8"), "ok", "the plain child goes")
    check(o(a, "BEGIN"), "ok", "begin")
    check(o(a, "UPDATE c2 SET id = 9 WHERE id = 8"), "ok", "a holds the cascading child")
    check(o(b, "DELETE FROM p WHERE id = 8"), "wait", "the cascade waits")
    check(o(a, "COMMIT"), "ok", "a commits")
    check(o(b, "DELETE FROM p WHERE id = 8"), "ok", "then cascades")
    check(r.q(b, "SELECT count(*) FROM c2 WHERE pid = 8"), [(0,)], "nothing left")

    # Deferred keys: checked at COMMIT, which waits like a statement.
    check(o(a, "BEGIN"), "ok", "begin")
    check(o(a, "INSERT INTO d VALUES (1, 10)"), "ok", "a deferred child")
    check(o(b, "DELETE FROM p WHERE id = 10"), "ok", "no lock: the parent goes")
    check(o(a, "COMMIT"), "23503", "a's COMMIT fails")
    check(o(a, "BEGIN"), "ok", "begin")
    check(o(a, "INSERT INTO d VALUES (2, 11)"), "ok", "another deferred child")
    check(o(b, "BEGIN"), "ok", "b begins")
    check(o(b, "DELETE FROM p WHERE id = 11"), "ok", "b deletes its parent")
    check(o(a, "COMMIT"), "wait", "a's COMMIT waits for b")
    check(o(b, "ROLLBACK"), "ok", "b rolls back")
    check(o(a, "COMMIT"), "ok", "a commits")

    # SET CONSTRAINTS is the transaction's, and a savepoint takes it back.
    check(o(a, "BEGIN"), "ok", "begin")
    check(o(a, "SET CONSTRAINTS ALL IMMEDIATE"), "ok", "a: immediate")
    check(o(b, "BEGIN"), "ok", "b begins")
    check(o(b, "INSERT INTO d VALUES (3, 500)"), "ok", "b's mode is its own: deferred")
    check(o(a, "INSERT INTO d VALUES (4, 501)"), "23503", "a's is immediate")
    check(o(a, "ROLLBACK"), "ok", "a rolls back")
    check(o(b, "ROLLBACK"), "ok", "b rolls back")
    check(o(a, "BEGIN"), "ok", "begin")
    check(o(a, "SET CONSTRAINTS d_pid_fkey IMMEDIATE"), "ok", "named")
    check(o(a, "SAVEPOINT s"), "ok", "savepoint")
    check(o(a, "SET CONSTRAINTS ALL DEFERRED"), "ok", "all deferred")
    check(o(a, "INSERT INTO d VALUES (5, 502)"), "ok", "deferred")
    check(o(a, "ROLLBACK TO s"), "ok", "back")
    check(o(a, "INSERT INTO d VALUES (6, 503)"), "23503", "immediate again")
    check(o(a, "ROLLBACK"), "ok", "a rolls back")

    # Optimistic: no lock, the first committer wins, the other is doomed.
    r.q(a, "SET concurrency_control = optimistic")
    check(o(a, "BEGIN"), "ok", "begin")
    check(o(a, "INSERT INTO c1 VALUES (20, 20)"), "ok", "a child, unlocked")
    check(o(b, "DELETE FROM p WHERE id = 20"), "ok", "the parent goes")
    check(o(a, "SELECT 1"), "40001", "a is doomed when it returns")
    check(o(a, "ROLLBACK"), "ok", "a rolls back")
    # A row it wrote is held FOR UPDATE all the same: the check waits.
    check(o(a, "BEGIN"), "ok", "begin")
    check(o(a, "DELETE FROM p WHERE id = 21"), "ok", "a deletes a parent, unlocked")
    check(o(b, "INSERT INTO c1 VALUES (21, 21)"), "wait", "a child of it waits")
    check(o(a, "COMMIT"), "ok", "a commits")
    check(o(b, "INSERT INTO c1 VALUES (21, 21)"), "23503", "the parent is gone")
    r.q(a, "SET concurrency_control = pessimistic")
    for t in CHILDREN:
        check(r.q(c, orphans_sql(t)), [(0,)], "no orphan in " + t)
    db.check()
    db.close()


class Session:
    def __init__(self, handle, name):
        self.handle = handle
        self.name = name
        self.open = False
        self.blocked_on = None
        self.pending = None


def random_round(engine, seed, scheduler):
    rng = random.Random(seed)
    db = Database(engine)
    r = Runner(db)
    for sql in SCHEMA:
        db.run(sql)
    nparents = rng.randint(4, 12)
    db.run("INSERT INTO p SELECT x, 0 FROM generate_series(1, %d) AS g(x)" % nparents)
    sessions = [Session(db.session(), i) for i in range(rng.randint(2, 4))]
    observer = db.session()
    by_handle = {s.handle.value: s for s in sessions}
    for s in sessions:
        r.q(s.handle, "SET concurrency_control = " + scheduler)
    counters = {"child": 1000, "parent": 100000}

    def rollback(s):
        try:
            r.q(s.handle, "ROLLBACK")
        except Failure as f:
            check(f.state, "25P01", "a ROLLBACK fails only outside a transaction")

    def chain_reaches(s, target):
        seen = 0
        while s is not None and seen <= len(sessions):
            if s is target:
                return True
            s = s.blocked_on
            seen += 1
        return False

    def ended(s):
        s.open = False
        for w in sessions:
            if w.blocked_on is s:
                w.blocked_on = None

    def statement(s):
        if s.pending:
            return s.pending
        x = rng.random()
        if not s.open and x < 0.4:
            return "BEGIN"
        if s.open and x < 0.08:
            return "COMMIT"
        if s.open and x < 0.12:
            return "ROLLBACK"
        if s.open and x < 0.15:
            return rng.choice(["SAVEPOINT s", "ROLLBACK TO s", "SET CONSTRAINTS ALL IMMEDIATE",
                               "SET CONSTRAINTS ALL DEFERRED"])
        pid = rng.randint(1, nparents + 2)
        k = rng.random()
        if k < 0.4:
            counters["child"] += 1
            ref = "NULL" if rng.random() < 0.05 else str(pid)
            return "INSERT INTO %s VALUES (%d, %s)" % (rng.choice(CHILDREN), counters["child"], ref)
        if k < 0.5:
            return "UPDATE %s SET pid = %d WHERE id = %d" % (rng.choice(CHILDREN), pid,
                                                            rng.randint(1001, counters["child"] + 1))
        if k < 0.6:
            return "DELETE FROM %s WHERE id = %d" % (rng.choice(CHILDREN), rng.randint(1001, counters["child"] + 1))
        if k < 0.72:
            return "DELETE FROM p WHERE id = %d" % pid
        if k < 0.84:
            return "UPDATE p SET v = v + 1 WHERE id = %d" % pid
        if k < 0.92:
            return "UPDATE p SET id = id + 1000 WHERE id = %d" % pid
        counters["parent"] += 1
        return "INSERT INTO p VALUES (%d, 0)" % counters["parent"]

    for _ in range(rng.randint(80, 200)):
        ready = [s for s in sessions if s.blocked_on is None]
        s = rng.choice(ready)
        sql = statement(s)
        s.pending = None
        try:
            r.q(s.handle, sql)
            failure = None
        except Failure as f:
            failure = f
        if failure is None:
            if sql == "BEGIN":
                s.open = True
            elif sql in ("COMMIT", "ROLLBACK"):
                if sql == "COMMIT":
                    STATS["commits"] += 1
                ended(s)
        elif failure.code == -9:
            holder = by_handle.get(failure.holder)
            check(holder is not None and holder is not s, True, ("a wait names another session", sql))
            STATS["waits"] += 1
            if chain_reaches(holder, s):
                # A cycle: this one gives up, as a deadlock fails it.
                STATS["deadlocks"] += 1
                rollback(s)
                ended(s)
            else:
                s.blocked_on = holder
                s.pending = sql
        else:
            if failure.state == "40001":
                STATS["doomed"] += 1
                check(scheduler != "pessimistic", True, ("the pessimistic scheduler dooms none", sql))
            elif failure.state in ("23503", "23505"):
                STATS["violations"] += 1
            elif not (failure.state == "3B001" and sql.startswith("ROLLBACK TO")):
                raise AssertionError((sql, failure.state, failure.message))
            if s.open or sql == "COMMIT":
                rollback(s)
                ended(s)
        if rng.random() < 0.2:
            for t in CHILDREN:
                check(r.q(observer, orphans_sql(t)), [(0,)], ("committed rows keep their parents", t))
    for s in sessions:
        rollback(s)
    for t in CHILDREN:
        check(r.q(observer, orphans_sql(t)), [(0,)], ("no orphan at the end", t))
    db.check()
    db.use(None)
    for s in sessions:
        db.free(s.handle)
    db.free(observer)
    db.close()


# ---- through the server ------------------------------------------------

def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


class Server:
    def __init__(self, directory):
        self.port = free_port()
        self.log = tempfile.TemporaryFile(mode="w+t")
        self.process = subprocess.Popen([CLI, "--database", directory, "--serve", "--host", "127.0.0.1",
                                         "--port", str(self.port), "--no-socket"], stdout=self.log, stderr=self.log)
        deadline = time.time() + 60
        while True:
            try:
                socket.create_connection(("127.0.0.1", self.port), timeout=0.2).close()
                return
            except OSError:
                if time.time() > deadline or self.process.poll() is not None:
                    self.log.seek(0)
                    raise RuntimeError("the server did not start: " + self.log.read())
                time.sleep(0.05)

    def connect(self, psycopg):
        return psycopg.connect("host=127.0.0.1 port=%d user=dsadb dbname=db" % self.port, autocommit=True)

    def stop(self):
        self.process.terminate()
        self.process.wait(timeout=60)


def statement_outcome(psycopg, conn, sql):
    try:
        cur = conn.execute(sql)
        return ("ok", cur.rowcount)
    except psycopg.Error as e:
        return (e.sqlstate or "?",)


def server_fixed(psycopg, server):
    a, b = server.connect(psycopg), server.connect(psycopg)
    for sql in SCHEMA:
        a.execute(sql)
    a.execute("INSERT INTO p SELECT x, 0 FROM generate_series(1, 5) AS g(x)")
    b.execute("SET lock_timeout = 150")
    a.execute("BEGIN")
    a.execute("INSERT INTO c1 VALUES (1, 1)")
    started = time.time()
    check(statement_outcome(psycopg, b, "DELETE FROM p WHERE id = 1"), ("55P03",), "the delete gives up")
    check(time.time() - started >= 0.1, True, "after lock_timeout")
    check(statement_outcome(psycopg, b, "UPDATE p SET v = 1 WHERE id = 1"), ("ok", 1), "a payload update goes")
    a.execute("COMMIT")
    # A COMMIT whose deferred check waits, and gives up: rolled back.
    b.execute("BEGIN")
    b.execute("INSERT INTO d VALUES (1, 2)")
    a.execute("BEGIN")
    a.execute("DELETE FROM p WHERE id = 2")
    check(statement_outcome(psycopg, b, "COMMIT"), ("55P03",), "the COMMIT gives up")
    check(b.info.transaction_status == psycopg.pq.TransactionStatus.IDLE, True, "and rolled back")
    a.execute("ROLLBACK")
    check(b.execute("SELECT count(*) FROM d").fetchone(), (0,), "nothing of it stays")
    # The COMMIT that waits completes once the holder ends.
    b.execute("SET lock_timeout = 0")
    b.execute("BEGIN")
    b.execute("INSERT INTO d VALUES (2, 3)")
    a.execute("BEGIN")
    a.execute("DELETE FROM p WHERE id = 3")
    import threading
    done = []

    def commit():
        done.append(statement_outcome(psycopg, b, "COMMIT"))
    t = threading.Thread(target=commit)
    t.start()
    time.sleep(0.3)
    check(done, [], "the COMMIT waits")
    a.execute("COMMIT")
    t.join(30)
    check(done, [("23503",)], "then fails: the parent is gone")
    check(b.execute("SELECT count(*) FROM d").fetchone(), (0,), "rolled back")
    a.close()
    b.close()


def end_block(psycopg, conn):
    """ROLLBACK, whether or not a transaction is open."""
    try:
        conn.execute("ROLLBACK")
    except psycopg.errors.NoActiveSqlTransaction:
        pass


def differential(psycopg, server, conninfo, seed):
    """The same random statements on dsadb's server and on PostgreSQL."""
    rng = random.Random(seed)
    tables = ["p"] + CHILDREN
    pg = psycopg.connect(conninfo, autocommit=True)
    ds = server.connect(psycopg)
    for t in reversed(tables):
        pg.execute("DROP TABLE IF EXISTS %s CASCADE" % t)
        ds.execute("DROP TABLE IF EXISTS %s" % t)
    nparents = rng.randint(5, 12)
    for conn in (pg, ds):
        for sql in SCHEMA:
            conn.execute(sql)
        conn.execute("INSERT INTO p SELECT x, 0 FROM generate_series(1, %d) AS g(x)" % nparents)
    sessions = []
    for _ in range(rng.randint(2, 4)):
        pair = {"pg": psycopg.connect(conninfo, autocommit=True), "ds": server.connect(psycopg), "open": False}
        for conn in (pair["pg"], pair["ds"]):
            conn.execute("SET lock_timeout = 120")
        sessions.append(pair)
    counters = {"child": 1000, "parent": 100000}
    for _ in range(rng.randint(60, 140)):
        s = rng.choice(sessions)
        x = rng.random()
        pid = rng.randint(1, nparents + 2)
        if not s["open"] and x < 0.45:
            sql = "BEGIN"
        elif s["open"] and x < 0.10:
            sql = "COMMIT"
        elif s["open"] and x < 0.15:
            sql = "ROLLBACK"
        else:
            k = rng.random()
            if k < 0.40:
                counters["child"] += 1
                ref = "NULL" if rng.random() < 0.05 else str(pid)
                sql = "INSERT INTO %s VALUES (%d, %s)" % (rng.choice(CHILDREN), counters["child"], ref)
            elif k < 0.50:
                sql = "UPDATE %s SET pid = %d WHERE id = %d" % (rng.choice(CHILDREN), pid,
                                                               rng.randint(1001, counters["child"] + 1))
            elif k < 0.58:
                sql = "DELETE FROM %s WHERE id = %d" % (rng.choice(CHILDREN), rng.randint(1001, counters["child"] + 1))
            elif k < 0.68:
                sql = "DELETE FROM p WHERE id = %d" % pid
            elif k < 0.78:
                sql = "UPDATE p SET v = v + 1 WHERE id = %d" % pid
            elif k < 0.85:
                sql = "UPDATE p SET id = id + 1000 WHERE id = %d" % pid
            elif k < 0.88:
                sql = "UPDATE p SET id = id WHERE id = %d" % pid
            elif k < 0.91:
                sql = "SELECT id FROM p WHERE id = %d FOR %s" % (pid, rng.choice(["KEY SHARE", "SHARE",
                                                                                  "NO KEY UPDATE", "UPDATE"]))
            elif k < 0.94:
                sql = "UPDATE %s SET pid = %d WHERE pid = %d" % (rng.choice(CHILDREN), pid,
                                                                rng.randint(1, nparents + 2))
            elif k < 0.97:
                sql = "DELETE FROM p WHERE id IN (%d, %d)" % (pid, rng.randint(1, nparents + 2))
            else:
                counters["parent"] += 1
                sql = "INSERT INTO p VALUES (%d, 0)" % counters["parent"]
        want = statement_outcome(psycopg, s["pg"], sql)
        got = statement_outcome(psycopg, s["ds"], sql)
        check(got, want, ("as PostgreSQL", seed, sql))
        if sql == "BEGIN":
            s["open"] = True
        elif sql in ("COMMIT", "ROLLBACK") or want[0] != "ok":
            for conn in (s["pg"], s["ds"]):
                end_block(psycopg, conn)
            s["open"] = False
    for s in sessions:
        for conn in (s["pg"], s["ds"]):
            end_block(psycopg, conn)
            conn.close()
    for t in tables:
        check(ds.execute("SELECT * FROM %s ORDER BY id" % t).fetchall(),
              pg.execute("SELECT * FROM %s ORDER BY id" % t).fetchall(), ("the same rows", seed, t))
    for t in reversed(tables):
        pg.execute("DROP TABLE %s" % t)
        ds.execute("DROP TABLE %s" % t)
    pg.close()
    ds.close()


def own_postgres():
    """A PostgreSQL of this test's own: (conninfo, stop) or None."""
    if os.geteuid() == 0:
        return None
    initdb = shutil.which("initdb") or next(iter(sorted(glob.glob("/usr/lib/postgresql/*/bin/initdb"))[::-1]), None)
    if not initdb:
        return None
    bindir = os.path.dirname(initdb)
    root = tempfile.mkdtemp(prefix="dsadb-fkpg-")
    data = os.path.join(root, "pg")
    port = free_port()
    subprocess.run([initdb, "-D", data, "-U", "postgres", "-A", "trust", "--no-sync"], check=True,
                   capture_output=True)
    with open(os.path.join(data, "postgresql.conf"), "a") as f:
        f.write("port = %d\nunix_socket_directories = '%s'\nlisten_addresses = ''\n" % (port, root))
    subprocess.run([os.path.join(bindir, "pg_ctl"), "-D", data, "-l", os.path.join(root, "log"), "-w", "start"],
                   check=True, capture_output=True)

    def stop():
        subprocess.run([os.path.join(bindir, "pg_ctl"), "-D", data, "-m", "immediate", "stop"], capture_output=True)
        shutil.rmtree(root, ignore_errors=True)
    return "host=%s port=%d user=postgres dbname=postgres" % (root, port), stop


def through_server():
    try:
        import psycopg
    except ImportError:
        return "server part skipped (psycopg missing)"
    work = tempfile.mkdtemp(prefix="dsadb-fk-")
    server = Server(os.path.join(work, "db"))
    try:
        server_fixed(psycopg, server)
        oracle = os.environ.get("DSADB_PG_ORACLE")
        stop = None
        if not oracle:
            own = own_postgres()
            if own:
                oracle, stop = own
        if not oracle:
            return "server checked; no PostgreSQL to compare with (initdb, not root, or DSADB_PG_ORACLE)"
        try:
            for k in range(ROUNDS):
                differential(psycopg, server, oracle, SEED + k)
        finally:
            if stop:
                stop()
        return "the same outcomes as PostgreSQL over %d random rounds" % ROUNDS
    finally:
        server.stop()
        shutil.rmtree(work, ignore_errors=True)


def main():
    engine = Engine(LIB)
    fixed(engine)
    for k in range(ROUNDS):
        for scheduler in ("pessimistic", "optimistic", "adaptive"):
            random_round(engine, SEED * 1000 + k, scheduler)
    note = through_server()
    print("foreign key concurrency: %d checks passed (%d commits, %d waits, %d deadlocks, %d doomed, "
          "%d violations); %s" % (CHECKS[0], STATS["commits"], STATS["waits"], STATS["deadlocks"], STATS["doomed"],
                                  STATS["violations"], note))


if __name__ == "__main__":
    main()
