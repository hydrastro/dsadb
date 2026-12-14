"""Row locks: SELECT ... FOR UPDATE, NO KEY UPDATE, SHARE, KEY SHARE (concurrency.c).

Fixed cases first: a row read FOR UPDATE cannot be locked or written by
another transaction until the first ends (no lost update: the second
reads the committed value after waiting); SKIP LOCKED hands each worker
its own job, before ORDER BY and LIMIT; NOWAIT fails at once (55P03, not
a wait); FOR SHARE beside FOR SHARE, FOR KEY SHARE beside an UPDATE that
keeps the key but not beside a DELETE; ROLLBACK TO SAVEPOINT releases the
locks taken after it; REPEATABLE READ fails to lock a row a later commit
changed (40001); joins lock the rows of every table or of OF's; the job
queue idioms (UPDATE ... WHERE id = (SELECT ... FOR UPDATE SKIP LOCKED),
WITH ... UPDATE ... FROM) run their subquery once; and the errors
PostgreSQL gives (GROUP BY, an unknown OF name, an outer join's nullable
side).

Then random rounds: sessions lock rows in random modes (waiting, NOWAIT
or SKIP LOCKED), update them, take savepoints and roll back to them,
commit and roll back, against a model of who holds what: every wait,
NOWAIT failure and skip must be the one PostgreSQL's conflict table
predicts (two modes conflict when their ranks sum past 4; a written row
is held FOR UPDATE), and the integrity check must pass.

Usage: row_locks.py LIBDSADB.so [rounds] [seed]
"""
import os
import random
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from concurrency import Database, Engine, Failure  # noqa: E402

CHECKS = [0]
MODES = {1: "FOR KEY SHARE", 2: "FOR SHARE", 3: "FOR NO KEY UPDATE", 4: "FOR UPDATE"}


def check(got, want, context):
    CHECKS[0] += 1
    if got != want:
        raise AssertionError((context, got, want))


class Runner:
    def __init__(self, db):
        self.db = db

    def q(self, s, sql):
        self.db.use(s)
        return self.db.run(sql)

    def outcome(self, s, sql):
        """'ok' with the rows, 'wait' (DB_BUSY), or the SQLSTATE."""
        try:
            return ("ok", self.q(s, sql))
        except Failure as f:
            return ("wait", None) if f.code == -9 else (f.state, None)


def fixed(engine):
    db = Database(engine)
    r = Runner(db)
    db.run("CREATE TABLE acct (id INTEGER PRIMARY KEY, v INTEGER NOT NULL)")
    db.run("INSERT INTO acct SELECT x, 0 FROM generate_series(1, 10) AS g(x)")
    db.run("CREATE TABLE jobs (id INTEGER PRIMARY KEY, state TEXT NOT NULL)")
    db.run("INSERT INTO jobs SELECT x, 'q' FROM generate_series(1, 6) AS g(x)")
    a, b, c = db.session(), db.session(), db.session()
    # No lost update: b waits for a, then reads a's committed value.
    r.q(a, "BEGIN")
    check(r.q(a, "SELECT v FROM acct WHERE id = 1 FOR UPDATE"), [(0,)], "a locks")
    r.q(b, "BEGIN")
    check(r.outcome(b, "SELECT v FROM acct WHERE id = 1 FOR UPDATE"), ("wait", None), "b waits")
    check(r.outcome(b, "UPDATE acct SET v = 7 WHERE id = 1"), ("wait", None), "a write waits too")
    check(r.q(b, "SELECT v FROM acct WHERE id = 1"), [(0,)], "a plain read does not")
    r.q(a, "UPDATE acct SET v = v + 1 WHERE id = 1")
    r.q(a, "COMMIT")
    check(r.q(b, "SELECT v FROM acct WHERE id = 1 FOR UPDATE"), [(1,)], "after a's commit")
    r.q(b, "UPDATE acct SET v = v + 1 WHERE id = 1")
    r.q(b, "COMMIT")
    check(r.q(a, "SELECT v FROM acct WHERE id = 1"), [(2,)], "no increment lost")
    # SKIP LOCKED: each worker its own job, NOWAIT fails at once.
    for s in (a, b, c):
        r.q(s, "BEGIN")
    got = [r.q(s, "SELECT id FROM jobs WHERE state = 'q' ORDER BY id LIMIT 1 FOR UPDATE SKIP LOCKED") for s in (a, b, c)]
    check(got, [[(1,)], [(2,)], [(3,)]], "SKIP LOCKED")
    check(r.q(c, "SELECT id FROM jobs ORDER BY id DESC LIMIT 2 FOR UPDATE SKIP LOCKED"), [(6,), (5,)], "from the end")
    check(r.outcome(c, "SELECT id FROM jobs WHERE id = 1 FOR UPDATE NOWAIT"), ("55P03", None), "NOWAIT")
    check(r.q(c, "SELECT count(*) FROM jobs WHERE id <= 3"), [(3,)], "reads see them")
    for s in (a, b, c):
        r.q(s, "ROLLBACK")
    # Shared modes.
    for s in (a, b, c):
        r.q(s, "BEGIN")
    check(r.q(a, "SELECT id FROM acct WHERE id = 2 FOR SHARE"), [(2,)], "a shares")
    check(r.q(b, "SELECT id FROM acct WHERE id = 2 FOR SHARE"), [(2,)], "b shares too")
    check(r.outcome(c, "SELECT id FROM acct WHERE id = 2 FOR NO KEY UPDATE NOWAIT"), ("55P03", None), "not NO KEY UPDATE")
    check(r.outcome(c, "UPDATE acct SET v = 5 WHERE id = 2"), ("wait", None), "nor a write")
    check(r.q(a, "SELECT id FROM acct WHERE id = 3 FOR KEY SHARE"), [(3,)], "a key share")
    check(r.outcome(c, "UPDATE acct SET v = v + 1 WHERE id = 3"), ("ok", []), "an update keeping the key goes")
    check(r.outcome(b, "SELECT id FROM acct WHERE id = 4 FOR KEY SHARE"), ("ok", [(4,)]), "b key share 4")
    check(r.outcome(c, "DELETE FROM acct WHERE id = 4"), ("wait", None), "a delete waits")
    check(r.outcome(c, "SELECT id FROM acct WHERE id = 4 FOR UPDATE NOWAIT"), ("55P03", None), "and FOR UPDATE")
    for s in (a, b, c):
        r.q(s, "ROLLBACK")
    # ROLLBACK TO SAVEPOINT releases the later locks.
    r.q(a, "BEGIN")
    r.q(a, "SELECT id FROM acct WHERE id = 5 FOR UPDATE")
    r.q(a, "SAVEPOINT s")
    r.q(a, "SELECT id FROM acct WHERE id = 6 FOR UPDATE")
    r.q(a, "ROLLBACK TO s")
    r.q(b, "BEGIN")
    check(r.outcome(b, "SELECT id FROM acct WHERE id = 6 FOR UPDATE NOWAIT"), ("ok", [(6,)]), "released")
    check(r.outcome(b, "SELECT id FROM acct WHERE id = 5 FOR UPDATE NOWAIT"), ("55P03", None), "kept")
    r.q(b, "ROLLBACK")
    r.q(a, "ROLLBACK")
    # REPEATABLE READ: a row a later commit changed cannot be locked.
    r.q(a, "BEGIN ISOLATION LEVEL REPEATABLE READ")
    r.q(a, "SELECT count(*) FROM acct")
    r.q(b, "UPDATE acct SET v = 9 WHERE id = 7")
    check(r.outcome(a, "SELECT v FROM acct WHERE id = 7 FOR UPDATE"), ("40001", None), "a snapshot's lock")
    check(r.outcome(a, "SELECT v FROM acct WHERE id = 8 FOR UPDATE"), ("ok", [(0,)]), "an unchanged row")
    r.q(a, "ROLLBACK")
    # Joins: every table's rows, or OF's.
    r.q(a, "BEGIN")
    check(r.q(a, "SELECT acct.id, jobs.state FROM acct JOIN jobs ON jobs.id = acct.id WHERE acct.id <= 3 "
                 "ORDER BY acct.id DESC FOR UPDATE"), [(3, "q"), (2, "q"), (1, "q")], "a join")
    r.q(b, "BEGIN")
    check(r.outcome(b, "SELECT id FROM jobs WHERE id = 2 FOR UPDATE NOWAIT"), ("55P03", None), "its jobs row")
    check(r.outcome(b, "SELECT id FROM acct WHERE id = 2 FOR UPDATE NOWAIT"), ("55P03", None), "its acct row")
    r.q(a, "ROLLBACK")
    r.q(a, "BEGIN")
    r.q(a, "SELECT acct.id FROM acct JOIN jobs j ON j.id = acct.id WHERE acct.id = 4 FOR UPDATE OF j")
    check(r.outcome(b, "SELECT id FROM acct WHERE id = 4 FOR UPDATE NOWAIT"), ("ok", [(4,)]), "OF j only")
    check(r.outcome(b, "SELECT id FROM jobs WHERE id = 4 FOR UPDATE NOWAIT"), ("55P03", None), "j's row")
    r.q(a, "ROLLBACK")
    r.q(b, "ROLLBACK")
    # The job queue idioms: the subquery runs once, each worker its job.
    r.q(a, "BEGIN")
    r.q(b, "BEGIN")
    check(r.q(a, "UPDATE jobs SET state = 'r' WHERE id = (SELECT id FROM jobs WHERE state = 'q' ORDER BY id "
                 "LIMIT 1 FOR UPDATE SKIP LOCKED) RETURNING id"), [(1,)], "UPDATE ... = (SELECT ... SKIP LOCKED)")
    check(r.q(b, "WITH j AS (SELECT id FROM jobs WHERE state = 'q' ORDER BY id LIMIT 1 FOR UPDATE SKIP LOCKED) "
                 "UPDATE jobs SET state = 'r' FROM j WHERE jobs.id = j.id RETURNING jobs.id"), [(2,)], "WITH ... UPDATE")
    check(r.outcome(c, "SELECT id FROM jobs WHERE id = 3 FOR UPDATE NOWAIT"), ("ok", [(3,)]), "the subquery ran once")
    r.q(a, "COMMIT")
    r.q(b, "COMMIT")
    check(r.q(a, "SELECT id FROM jobs WHERE state = 'r' ORDER BY id"), [(1,), (2,)], "two jobs taken")
    r.q(a, "WITH gone AS (SELECT id FROM jobs WHERE state = 'r') DELETE FROM jobs WHERE id IN (SELECT id FROM gone)")
    check(r.q(a, "SELECT count(*) FROM jobs"), [(4,)], "WITH ... DELETE")
    r.q(a, "WITH n AS (SELECT 10 AS id) INSERT INTO jobs SELECT id, 'q' FROM n")
    check(r.q(a, "SELECT state FROM jobs WHERE id = 10"), [("q",)], "WITH ... INSERT")
    # PostgreSQL's errors.
    check(r.outcome(a, "SELECT v, count(*) FROM acct GROUP BY v FOR UPDATE"), ("0A000", None), "GROUP BY")
    check(r.outcome(a, "SELECT DISTINCT v FROM acct FOR SHARE"), ("0A000", None), "DISTINCT")
    check(r.outcome(a, "SELECT * FROM acct FOR UPDATE OF nope"), ("42P01", None), "an unknown OF")
    check(r.outcome(a, "SELECT * FROM acct LEFT JOIN jobs ON jobs.id = acct.id FOR UPDATE"), ("0A000", None),
          "the nullable side")
    check(r.outcome(a, "SELECT acct.id FROM acct LEFT JOIN jobs ON jobs.id = acct.id WHERE acct.id = 1 "
                       "FOR UPDATE OF acct"), ("ok", [(1,)]), "the other side")
    check(r.outcome(a, "SELECT 1 FOR UPDATE"), ("ok", [(1,)]), "no table")
    check(r.outcome(a, "SELECT id FROM acct WHERE id = 1 LOCK IN SHARE MODE"), ("ok", [(1,)]), "MySQL's")
    db.check()
    db.use(None)
    for s in (a, b, c):
        db.free(s)
    db.close()


def random_round(engine, rng):
    db = Database(engine)
    rows = rng.randrange(3, 7)
    db.run("CREATE TABLE t (id INTEGER PRIMARY KEY, v INTEGER NOT NULL)")
    db.run("INSERT INTO t SELECT x, 0 FROM generate_series(1, %d) AS g(x)" % rows)
    sessions = [db.session() for _ in range(rng.randrange(2, 5))]
    # The model: per session, the rows it locked (mode) and wrote, by savepoint level.
    state = [{"open": False, "locks": [], "writes": []} for _ in sessions]
    stats = {"locks": 0, "waits": 0, "nowait": 0, "skips": 0, "writes": 0}

    def held(i, row):
        """The strongest conflict-relevant holds of others on row: (max lock mode, written)."""
        modes, written = [], False
        for j, st in enumerate(state):
            if j == i or not st["open"]:
                continue
            modes += [m for (rr, m) in st["locks"] if rr == row]
            written = written or row in [rr for rr, _ in st["writes"]]
        return modes, written

    def conflicts(i, row, mode):
        modes, written = held(i, row)
        return written or any(m + mode > 4 for m in modes)

    for step in range(rng.randrange(60, 140)):
        i = rng.randrange(len(sessions))
        s = sessions[i]
        st = state[i]
        db.use(s)
        if not st["open"]:
            db.run("BEGIN")
            st.update(open=True, locks=[], writes=[], saves=[])
            continue
        action = rng.random()
        row = rng.randrange(1, rows + 1)
        if action < 0.45:
            mode = rng.choice([1, 2, 3, 4])
            wait = rng.choice(["", " NOWAIT", " SKIP LOCKED"])
            sql = "SELECT id FROM t WHERE id = %d %s%s" % (row, MODES[mode], wait)
            expect_conflict = conflicts(i, row, mode)
            try:
                got = db.run(sql)
                if expect_conflict:
                    check((wait, got), (" SKIP LOCKED", []), "a skip: " + sql)
                    stats["skips"] += 1
                else:
                    check(got, [(row,)], "a lock: " + sql)
                    st["locks"].append((row, mode))
                    stats["locks"] += 1
            except Failure as f:
                check(expect_conflict, True, "an unexpected failure: %s %s" % (sql, f))
                if wait == " NOWAIT":
                    check((f.code, f.state), (-10, "55P03"), "NOWAIT fails")
                    stats["nowait"] += 1
                else:
                    check((wait, f.code, f.state), ("", -9, "55P03"), "a wait")
                    stats["waits"] += 1
        elif action < 0.65:
            sql = "UPDATE t SET v = v + 1 WHERE id = %d" % row
            expect_conflict = conflicts(i, row, 3)
            try:
                db.run(sql)
                check(expect_conflict, False, "a write: " + sql)
                st["writes"].append((row, len(st["writes"])))
                stats["writes"] += 1
            except Failure as f:
                check((expect_conflict, f.code), (True, -9), "a write waits: %s %s" % (sql, f))
                stats["waits"] += 1
        elif action < 0.73:
            db.run("SAVEPOINT p%d" % len(st["saves"]))
            st["saves"].append((len(st["locks"]), len(st["writes"])))
        elif action < 0.8 and st["saves"]:
            k = rng.randrange(len(st["saves"]))
            db.run("ROLLBACK TO p%d" % k)
            locks, writes = st["saves"][k]
            del st["locks"][locks:]
            del st["writes"][writes:]
            del st["saves"][k + 1:]
        elif action < 0.92:
            db.run("COMMIT")
            st["open"] = False
        else:
            db.run("ROLLBACK")
            st["open"] = False
    for s in sessions:
        db.use(s)
        try:
            db.run("ROLLBACK")
        except Failure:
            pass
    db.use(None)
    db.check()
    for s in sessions:
        db.free(s)
    db.close()
    return stats


def main():
    engine = Engine(sys.argv[1])
    rounds = int(sys.argv[2]) if len(sys.argv) > 2 else 20
    seed = int(sys.argv[3]) if len(sys.argv) > 3 else 5
    fixed(engine)
    rng = random.Random(seed)
    totals = {"locks": 0, "waits": 0, "nowait": 0, "skips": 0, "writes": 0}
    for _ in range(rounds):
        stats = random_round(engine, rng)
        for key in totals:
            totals[key] += stats[key]
    print("row locks: %d checks passed (%d locks, %d writes, %d waits, %d NOWAIT failures, %d skips)"
          % (CHECKS[0], totals["locks"], totals["writes"], totals["waits"], totals["nowait"], totals["skips"]))


if __name__ == "__main__":
    main()
