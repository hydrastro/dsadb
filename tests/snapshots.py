"""REPEATABLE READ beside other sessions: snapshot isolation (concurrency.c).

Fixed cases first: a REPEATABLE READ transaction reads the same rows,
the same sums and no phantoms while other sessions update, insert and
delete and commit, and sees their commits after it ends (READ COMMITTED
beside it sees them at once). First updater wins: updating or deleting a
row another transaction committed after the snapshot fails with 40001,
also after waiting for its lock; rows apart commit; a key another
inserted after the snapshot fails the COMMIT (40001, rolled back);
ROLLBACK leaves the later commits in place; two snapshots of different
ages each see their own; a session freed with its snapshot open; a
schema change waits for the snapshot's transaction; SERIALIZABLE runs
beside the others, or keeps the database under serializable_isolation =
exclusive; a reference to a parent removed since the
snapshot fails with 40001; an exported snapshot is imported by SET
TRANSACTION SNAPSHOT, with PostgreSQL's errors, until it is released.
See snapshot_fk.py for unrelated writes.

Then random rounds: sessions under REPEATABLE READ or READ COMMITTED
move amounts between accounts and count their commits. A REPEATABLE READ
transaction reads the accounts at several points: the same rows every
time, summing to zero. The committed rows must keep the sum at zero, the
counters must equal the commits that incremented them, the integrity
check must pass, and a live database reopened from its log must give
back the same rows.

Usage: snapshots.py LIBDSADB.so [rounds] [seed]
"""
import ctypes
import os
import random
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from concurrency import Database, Engine, Failure  # noqa: E402

CHECKS = [0]


def check(got, want, context):
    CHECKS[0] += 1
    if got != want:
        raise AssertionError((context, got, want))


class Runner:
    def __init__(self, db):
        self.db = db
        self.names = {}

    def session(self, name):
        s = self.db.session()
        self.names[s.value] = name
        return s

    def q(self, s, sql):
        self.db.use(s)
        return self.db.run(sql)

    def fails(self, s, sql, state):
        try:
            self.q(s, sql)
        except Failure as f:
            check(f.state, state, sql)
            return self.names.get(f.holder)
        raise AssertionError(("succeeded", sql))


def fixed(engine):
    db = Database(engine)
    r = Runner(db)
    db.run("CREATE TABLE acct (id INTEGER PRIMARY KEY, v INTEGER NOT NULL)")
    db.run("INSERT INTO acct SELECT x, x FROM generate_series(1, 10) AS g(x)")
    a, b, c = r.session("a"), r.session("b"), r.session("c")
    everything = "SELECT id, v FROM acct ORDER BY id"
    # Repeatable reads: no change, no phantom, until the transaction ends.
    r.q(a, "BEGIN ISOLATION LEVEL REPEATABLE READ")
    before = r.q(a, everything)
    r.q(c, "BEGIN")                      # READ COMMITTED beside it
    r.q(b, "UPDATE acct SET v = v + 100 WHERE id = 1")
    r.q(b, "INSERT INTO acct VALUES (11, 11)")
    r.q(b, "DELETE FROM acct WHERE id = 2")
    check(r.q(a, everything), before, "the snapshot's rows")
    check(r.q(a, "SELECT sum(v), count(*) FROM acct"), [(55, 10)], "its sum and count")
    check(r.q(a, "SELECT v FROM acct WHERE id = 2"), [(2,)], "a row deleted since")
    check(r.q(a, "SELECT v FROM acct WHERE id = 11"), [], "no phantom")
    check(r.q(c, "SELECT sum(v), count(*) FROM acct"), [(164, 10)], "READ COMMITTED sees the commits")
    r.q(c, "COMMIT")
    r.q(a, "COMMIT")
    check(r.q(a, "SELECT sum(v), count(*) FROM acct"), [(164, 10)], "after its end, the commits")
    # The snapshot is the database as of the first query, not BEGIN
    # (PostgreSQL's): a commit between them is seen, later ones are not.
    for level in ("REPEATABLE READ", "SERIALIZABLE"):
        r.q(a, "BEGIN ISOLATION LEVEL " + level)
        r.q(a, "SET CONSTRAINTS ALL IMMEDIATE")
        r.q(b, "UPDATE acct SET v = v + 1000 WHERE id = 9")
        check(r.q(a, "SELECT v FROM acct WHERE id = 9"), [(1009,)], (level, "a commit before the first query"))
        r.q(b, "UPDATE acct SET v = v - 1000 WHERE id = 9")
        check(r.q(a, "SELECT v FROM acct WHERE id = 9"), [(1009,)], (level, "not one after it"))
        r.q(a, "COMMIT")
    check(r.q(a, "SELECT v FROM acct WHERE id = 9"), [(9,)], "after both")
    # First updater wins.
    r.q(a, "BEGIN TRANSACTION ISOLATION LEVEL REPEATABLE READ")
    r.q(a, "SELECT v FROM acct WHERE id = 3")
    r.q(b, "UPDATE acct SET v = 30 WHERE id = 3")
    r.fails(a, "UPDATE acct SET v = v + 1 WHERE id = 3", "40001")
    r.fails(a, "DELETE FROM acct WHERE id = 3", "40001")
    r.q(a, "UPDATE acct SET v = v + 1 WHERE id = 4")
    r.q(a, "COMMIT")
    check(r.q(b, "SELECT id, v FROM acct WHERE id IN (3, 4) ORDER BY id"), [(3, 30), (4, 5)], "rows apart commit")
    # After waiting for the lock: the holder committed, so 40001.
    r.q(a, "BEGIN ISOLATION LEVEL REPEATABLE READ")
    r.q(a, "SELECT count(*) FROM acct")
    r.q(b, "BEGIN")
    r.q(b, "UPDATE acct SET v = 50 WHERE id = 5")
    check(r.fails(a, "UPDATE acct SET v = 51 WHERE id = 5", "55P03"), "b", "waits for b")
    r.q(b, "COMMIT")
    r.fails(a, "UPDATE acct SET v = 51 WHERE id = 5", "40001")
    r.q(a, "ROLLBACK")
    # The holder rolled back instead: the update goes on.
    r.q(a, "BEGIN ISOLATION LEVEL REPEATABLE READ")
    r.q(a, "SELECT count(*) FROM acct")
    r.q(b, "BEGIN")
    r.q(b, "UPDATE acct SET v = 60 WHERE id = 6")
    r.fails(a, "UPDATE acct SET v = 61 WHERE id = 6", "55P03")
    r.q(b, "ROLLBACK")
    r.q(a, "UPDATE acct SET v = 61 WHERE id = 6")
    r.q(a, "COMMIT")
    check(r.q(b, "SELECT v FROM acct WHERE id = 6"), [(61,)], "after the holder's rollback")
    # A key another inserted after the snapshot: the COMMIT fails.
    r.q(a, "BEGIN ISOLATION LEVEL REPEATABLE READ")
    r.q(a, "SELECT count(*) FROM acct")
    r.q(b, "INSERT INTO acct VALUES (100, 1)")
    check(r.q(a, "SELECT v FROM acct WHERE id = 100"), [], "not in the snapshot")
    r.q(a, "INSERT INTO acct VALUES (100, 2)")
    r.fails(a, "COMMIT", "40001")
    check(r.q(a, "SELECT v FROM acct WHERE id = 100"), [(1,)], "the first insert stays")
    # ROLLBACK leaves the later commits.
    r.q(a, "BEGIN ISOLATION LEVEL REPEATABLE READ")
    r.q(a, "UPDATE acct SET v = 0 WHERE id = 7")
    r.q(b, "UPDATE acct SET v = 70 WHERE id = 8")
    r.q(a, "ROLLBACK")
    check(r.q(a, "SELECT id, v FROM acct WHERE id IN (7, 8) ORDER BY id"), [(7, 7), (8, 70)], "after ROLLBACK")
    # Two snapshots of different ages.
    r.q(a, "BEGIN ISOLATION LEVEL REPEATABLE READ")
    r.q(a, "SELECT 1")
    r.q(b, "UPDATE acct SET v = 1000 WHERE id = 9")
    r.q(c, "BEGIN ISOLATION LEVEL REPEATABLE READ")
    r.q(c, "SELECT 1")
    r.q(b, "UPDATE acct SET v = 2000 WHERE id = 10")
    check(r.q(a, "SELECT v FROM acct WHERE id IN (9, 10) ORDER BY id"), [(9,), (10,)], "the older snapshot")
    check(r.q(c, "SELECT v FROM acct WHERE id IN (9, 10) ORDER BY id"), [(1000,), (10,)], "the younger")
    r.q(a, "COMMIT")
    check(r.q(c, "SELECT v FROM acct WHERE id IN (9, 10) ORDER BY id"), [(1000,), (10,)], "the younger, still")
    r.q(c, "COMMIT")
    # SET TRANSACTION before the first statement.
    r.q(a, "BEGIN")
    r.q(a, "SET TRANSACTION ISOLATION LEVEL REPEATABLE READ")
    snap = r.q(a, "SELECT v FROM acct WHERE id = 9")
    r.q(b, "UPDATE acct SET v = 1 WHERE id = 9")
    check(r.q(a, "SELECT v FROM acct WHERE id = 9"), snap, "SET TRANSACTION's snapshot")
    r.q(a, "COMMIT")
    # A session freed with its snapshot open.
    d = r.session("d")
    r.q(d, "BEGIN ISOLATION LEVEL REPEATABLE READ")
    r.q(d, "SELECT count(*) FROM acct")
    r.q(b, "UPDATE acct SET v = v + 1 WHERE id = 10")
    db.use(None)
    db.free(d)
    r.q(b, "UPDATE acct SET v = v + 1 WHERE id = 10")
    check(r.q(b, "SELECT v FROM acct WHERE id = 10"), [(2002,)], "after the free")
    # A schema change waits for the snapshot's transaction.
    r.q(a, "BEGIN ISOLATION LEVEL REPEATABLE READ")
    r.q(a, "SELECT 1")
    check(r.fails(b, "ALTER TABLE acct ADD COLUMN w INTEGER", "55P03"), "a", "DDL waits")
    r.q(a, "COMMIT")
    # SERIALIZABLE runs beside the others (serializable.py), or under
    # serializable_isolation = exclusive keeps the database.
    r.q(a, "BEGIN ISOLATION LEVEL SERIALIZABLE")
    r.q(a, "SELECT 1")
    r.q(b, "UPDATE acct SET v = v WHERE id = 1")
    r.q(a, "COMMIT")
    r.q(a, "SET serializable_isolation = exclusive")
    r.q(a, "BEGIN ISOLATION LEVEL SERIALIZABLE")
    r.q(a, "SELECT 1")
    r.fails(b, "UPDATE acct SET v = 0 WHERE id = 1", "55P03")      # exclusive holds the database
    r.q(a, "COMMIT")
    r.q(a, "RESET serializable_isolation")
    # Foreign keys: the parent disappeared after this snapshot.
    db.use(None)
    db.run("CREATE TABLE parent (id INTEGER PRIMARY KEY)")
    db.run("CREATE TABLE child (id INTEGER PRIMARY KEY, p INTEGER REFERENCES parent (id))")
    db.run("INSERT INTO parent VALUES (1), (2)")
    r.q(a, "BEGIN ISOLATION LEVEL REPEATABLE READ")
    r.q(a, "SELECT count(*) FROM parent")
    r.q(b, "DELETE FROM parent WHERE id = 2")
    r.fails(a, "INSERT INTO child VALUES (1, 2)", "40001")
    r.q(a, "ROLLBACK")
    check(r.q(b, "SELECT count(*) FROM child"), [(0,)], "no orphan")
    # An exported snapshot: another session's transaction reads as of it
    # after SET TRANSACTION SNAPSHOT, until it is released.
    lib = engine.lib
    db.use(None)
    name = ctypes.create_string_buffer(48)
    check(lib.db_snapshot_export(db.handle, name), 0, "db_snapshot_export")
    exported = name.value.decode()
    r.q(b, "INSERT INTO parent VALUES (3)")
    r.q(a, "BEGIN ISOLATION LEVEL REPEATABLE READ")
    r.q(a, "SET TRANSACTION SNAPSHOT '%s'" % exported)
    check(r.q(a, "SELECT id FROM parent ORDER BY id"), [(1,)], "the rows as of the export")
    check(r.q(c, "SELECT id FROM parent ORDER BY id"), [(1,), (3,)], "beside it, now")
    r.q(a, "COMMIT")
    r.q(a, "BEGIN ISOLATION LEVEL SERIALIZABLE")
    r.q(a, "SET TRANSACTION SNAPSHOT '%s'" % exported)
    check(r.q(a, "SELECT count(*) FROM parent"), [(1,)], "SERIALIZABLE imports it too")
    r.q(a, "ROLLBACK")
    r.fails(a, "SET TRANSACTION SNAPSHOT '%s'" % exported, "25P01")
    r.q(a, "BEGIN")
    r.fails(a, "SET TRANSACTION SNAPSHOT '%s'" % exported, "0A000")
    r.q(a, "ROLLBACK")
    r.q(a, "BEGIN ISOLATION LEVEL REPEATABLE READ")
    r.q(a, "SELECT 1")
    r.fails(a, "SET TRANSACTION SNAPSHOT '%s'" % exported, "25001")
    r.q(a, "ROLLBACK")
    db.use(None)
    lib.db_snapshot_unexport(db.handle, exported.encode())
    for gone in (exported, "00000000-00000001-999", "not one"):
        r.q(a, "BEGIN ISOLATION LEVEL REPEATABLE READ")
        r.fails(a, "SET TRANSACTION SNAPSHOT '%s'" % gone, "22023")
        r.q(a, "ROLLBACK")
    db.check()
    db.use(None)
    for s in (a, b, c):
        db.free(s)
    db.close()


def random_round(engine, rng, live):
    db = Database(engine, live)
    accounts = 12
    db.run("CREATE TABLE acct (id INTEGER PRIMARY KEY, v INTEGER NOT NULL)")
    db.run("CREATE TABLE counter (id INTEGER PRIMARY KEY, n INTEGER NOT NULL)")
    db.run("INSERT INTO acct SELECT x, 0 FROM generate_series(1, %d) AS g(x)" % accounts)
    sessions = [db.session() for _ in range(rng.randrange(2, 5))]
    db.run("INSERT INTO counter SELECT x, 0 FROM generate_series(1, %d) AS g(x)" % len(sessions))
    state = {}
    for i, s in enumerate(sessions):
        state[i] = {"open": False, "rr": False, "seen": None, "pending": 0}
    committed = [0] * len(sessions)
    stats = {"checks": 0, "commits": 0, "serialization": 0, "waits": 0}
    for step in range(rng.randrange(80, 160)):
        i = rng.randrange(len(sessions))
        s = sessions[i]
        st = state[i]
        db.use(s)
        try:
            if not st["open"]:
                st["rr"] = rng.random() < 0.5
                db.run("BEGIN ISOLATION LEVEL %s" % ("REPEATABLE READ" if st["rr"] else "READ COMMITTED"))
                st.update(open=True, seen=None, pending=0)
                continue
            action = rng.random()
            if action < 0.3:
                rows = db.run("SELECT id, v FROM acct ORDER BY id")
                check(sum(v for _, v in rows), 0, "a consistent sum")
                if st["rr"]:
                    if st["seen"] is None:
                        st["seen"] = rows
                    else:
                        check(rows, st["seen"], "repeatable rows")
                stats["checks"] += 1
            elif action < 0.65:
                x, y = rng.sample(range(1, accounts + 1), 2)
                amount = rng.randrange(1, 50)
                db.run("UPDATE acct SET v = CASE WHEN id = %d THEN v - %d ELSE v + %d END WHERE id IN (%d, %d)"
                       % (x, amount, amount, x, y))
                db.run("UPDATE counter SET n = n + 1 WHERE id = %d" % (i + 1))
                st["pending"] += 1
                st["seen"] = None
            elif action < 0.85:
                db.run("COMMIT")
                committed[i] += st["pending"]
                stats["commits"] += 1
                st["open"] = False
            else:
                db.run("ROLLBACK")
                st["open"] = False
        except Failure as f:
            if f.state == "55P03":
                stats["waits"] += 1
                db.run("ROLLBACK")
                st["open"] = False
            elif f.state in ("40001", "40P01"):
                stats["serialization"] += 1
                try:
                    db.run("ROLLBACK")
                except Failure:
                    pass
                st["open"] = False
            else:
                raise
    for i, s in enumerate(sessions):
        db.use(s)
        if state[i]["open"]:
            try:
                db.run("ROLLBACK")
            except Failure:
                pass
    db.use(None)
    rows = db.run("SELECT id, v FROM acct ORDER BY id")
    check(sum(v for _, v in rows), 0, "the committed sum")
    check([n for _, n in db.run("SELECT id, n FROM counter ORDER BY id")], committed, "no increment lost")
    db.check()
    for s in sessions:
        db.free(s)
    if live:
        db.close()
        again = Database(engine, live)
        check(again.run("SELECT id, v FROM acct ORDER BY id"), rows, "reopened")
        again.close()
    else:
        db.close()
    return stats


def main():
    engine = Engine(sys.argv[1])
    rounds = int(sys.argv[2]) if len(sys.argv) > 2 else 20
    seed = int(sys.argv[3]) if len(sys.argv) > 3 else 7
    fixed(engine)
    rng = random.Random(seed)
    totals = {"checks": 0, "commits": 0, "serialization": 0, "waits": 0}
    with tempfile.TemporaryDirectory() as work:
        for k in range(rounds):
            live = os.path.join(work, "r%d" % k) if k % 3 == 0 else None
            stats = random_round(engine, rng, live)
            for key in totals:
                totals[key] += stats[key]
    print("snapshots: %d checks passed (%d consistent reads, %d commits, %d serialization failures, %d waits)"
          % (CHECKS[0], totals["checks"], totals["commits"], totals["serialization"], totals["waits"]))


if __name__ == "__main__":
    main()
