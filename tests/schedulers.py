#!/usr/bin/env python3
"""The schedulers concurrency_control chooses (concurrency.c).

First fixed cases: under optimistic, the first of two transactions that
wrote a row to commit wins and the other is doomed (40001) at its next
statement; a row written unlocked and then locked by a pessimistic
transaction dooms the optimistic one when it returns; locks are honoured
whatever the scheduler; a key taken meanwhile dooms; adaptive turns a row
that met `hot` conflicts into a locked one, and the row cools after its
window of commits. Then random rounds: sessions whose schedulers are
drawn from all three (and change between transactions) move amounts
between accounts and count their commits in counters, waiting on locks
(a cycle of waits rolls one back), rolling back when doomed, committing
or rolling back at random. The committed rows must keep the accounts'
sum at zero at every step, every counter must equal the commits that
incremented it (no update lost), the integrity check must pass, and a
live database reopened from its log must give back the same rows.

Usage: schedulers.py LIBDSADB.so [rounds] [seed]
"""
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
        """The statement fails with state; returns the holder's name for 55P03."""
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
    db.run("INSERT INTO acct SELECT x, 0 FROM generate_series(1, 10) AS g(x)")
    a, b = r.session("a"), r.session("b")
    for s in (a, b):
        r.q(s, "SET concurrency_control = optimistic")
    check(r.q(a, "SHOW concurrency_control"), [("optimistic",)], "SHOW")
    # The first committer wins.
    r.q(a, "BEGIN")
    r.q(a, "UPDATE acct SET v = v + 1 WHERE id = 1")
    r.q(b, "BEGIN")
    r.q(b, "UPDATE acct SET v = v + 10 WHERE id = 1")
    r.q(b, "COMMIT")
    r.fails(a, "SELECT 1", "40001")
    r.fails(a, "COMMIT", "40001")
    check(r.q(b, "SELECT v FROM acct WHERE id = 1"), [(10,)], "first committer")
    # Rows apart: both commit.
    r.q(a, "BEGIN")
    r.q(a, "UPDATE acct SET v = v + 1 WHERE id = 2")
    r.q(b, "BEGIN")
    r.q(b, "UPDATE acct SET v = v + 1 WHERE id = 3")
    r.q(b, "COMMIT")
    r.q(a, "COMMIT")
    check(r.q(a, "SELECT v FROM acct WHERE id IN (2, 3) ORDER BY id"), [(1,), (1,)], "apart")
    # The later committer of the same row, its earlier one rolled back.
    r.q(a, "BEGIN")
    r.q(a, "UPDATE acct SET v = v + 1 WHERE id = 4")
    r.q(b, "BEGIN")
    r.q(b, "UPDATE acct SET v = v + 5 WHERE id = 4")
    r.q(b, "ROLLBACK")
    r.q(a, "COMMIT")
    check(r.q(b, "SELECT v FROM acct WHERE id = 4"), [(1,)], "after a rollback")
    # Written unlocked, then locked by a pessimistic transaction.
    r.q(b, "SET concurrency_control = pessimistic")
    r.q(a, "BEGIN")
    r.q(a, "UPDATE acct SET v = 100 WHERE id = 5")
    r.q(b, "BEGIN")
    r.q(b, "UPDATE acct SET v = 200 WHERE id = 5")
    r.fails(a, "SELECT 1", "40001")
    r.q(a, "ROLLBACK")
    r.q(b, "COMMIT")
    check(r.q(a, "SELECT v FROM acct WHERE id = 5"), [(200,)], "the locker")
    # Locks are honoured: an optimistic writer waits for a pessimistic one.
    r.q(b, "BEGIN")
    r.q(b, "UPDATE acct SET v = 7 WHERE id = 6")
    r.q(a, "BEGIN")
    check(r.fails(a, "UPDATE acct SET v = 8 WHERE id = 6", "55P03"), "b", "waits for b")
    r.q(b, "COMMIT")
    r.q(a, "UPDATE acct SET v = v + 1 WHERE id = 6")
    r.q(a, "COMMIT")
    check(r.q(a, "SELECT v FROM acct WHERE id = 6"), [(8,)], "after the wait")
    # A key taken meanwhile.
    r.q(b, "SET concurrency_control = optimistic")
    r.q(a, "BEGIN")
    r.q(a, "INSERT INTO acct VALUES (100, 1)")
    r.q(b, "INSERT INTO acct VALUES (100, 2)")
    r.fails(a, "SELECT 1", "40001")
    r.q(a, "ROLLBACK")
    check(r.q(a, "SELECT v FROM acct WHERE id = 100"), [(2,)], "the key")
    db.check()
    # adaptive: a row turns hot after `hot` conflicts, and cools.
    for s in (a, b):
        r.q(s, "SET concurrency_control = 'adaptive(hot=2, window=1)'")
    check(r.q(a, "SHOW concurrency_control"), [("adaptive(hot=2,window=1)",)], "SHOW adaptive")
    outcomes = []
    for k in range(4):
        r.q(a, "BEGIN")
        r.q(a, "UPDATE acct SET v = v + 1 WHERE id = 7")
        r.q(b, "BEGIN")
        try:
            r.q(b, "UPDATE acct SET v = v + 1 WHERE id = 7")
            r.q(b, "COMMIT")
            r.fails(a, "SELECT 1", "40001")
            r.q(a, "ROLLBACK")
            outcomes.append("optimistic")
        except Failure as f:
            check(f.state, "55P03", "hot row")
            r.q(b, "ROLLBACK")
            r.q(a, "COMMIT")
            outcomes.append("locked")
    check(outcomes, ["optimistic", "optimistic", "locked", "locked"], "turns hot")
    # 256 commits (window=1) halve the heat: two windows cool it below 2.
    for k in range(600):
        r.q(b, "BEGIN")
        r.q(b, "UPDATE acct SET v = v WHERE id = 8")
        r.q(b, "COMMIT")
    r.q(a, "BEGIN")
    r.q(a, "UPDATE acct SET v = v + 1 WHERE id = 7")
    r.q(b, "BEGIN")
    r.q(b, "UPDATE acct SET v = v + 1 WHERE id = 7")
    r.q(b, "COMMIT")
    r.fails(a, "SELECT 1", "40001")
    r.q(a, "ROLLBACK")
    db.check()
    # Many rows beside many key holds: the holds are looked up by hash.
    r.q(a, "SET concurrency_control = pessimistic")
    r.q(b, "SET concurrency_control = pessimistic")
    r.q(a, "CREATE TABLE bulk (id INTEGER PRIMARY KEY, k TEXT UNIQUE, n INTEGER)")
    r.q(a, "BEGIN")
    r.q(a, "INSERT INTO bulk SELECT x, 'k' || CAST(x AS TEXT), x FROM generate_series(1, 300) AS g(x)")
    r.q(b, "BEGIN")
    check(r.fails(b, "INSERT INTO bulk SELECT x, 'b' || CAST(x AS TEXT), x FROM generate_series(250, 400) AS g(x)",
                  "55P03"), "a", "a primary key among many holds")
    check(r.fails(b, "INSERT INTO bulk SELECT x + 1000, 'k' || CAST(x AS TEXT), x FROM generate_series(290, 400) "
                     "AS g(x)", "55P03"), "a", "a UNIQUE key among many holds")
    r.q(b, "INSERT INTO bulk SELECT x, 'b' || CAST(x AS TEXT), x FROM generate_series(301, 600) AS g(x)")
    r.q(b, "UPDATE bulk SET k = 'z' || k WHERE id > 500")
    check(r.fails(b, "UPDATE bulk SET k = 'k7' WHERE id = 600", "55P03"), "a", "a key an update gives")
    r.q(a, "COMMIT")
    r.q(b, "COMMIT")
    check(r.q(a, "SELECT count(*), count(DISTINCT k) FROM bulk"), [(600, 600)], "both bulks")
    db.check()
    # The specs: invalid ones refused, dsadb_structures lists them.
    for bad in ("'nope'", "'adaptive(hot=0)'", "'adaptive(window=121)'", "'optimistic(hot=2)'"):
        r.fails(a, "SET concurrency_control = " + bad, "22023")
    for bad in ("'detect(x=1)'", "'wait'", "'kill'"):
        r.fails(a, "SET deadlock_policy = " + bad, "22023")
    check(r.q(a, "SELECT family, name FROM dsadb_structures WHERE family IN ('scheduler', 'deadlock') "
                 "ORDER BY family, name"),
          [("deadlock", "detect"), ("deadlock", "no_wait"), ("deadlock", "wait_die"), ("deadlock", "wound_wait"),
           ("scheduler", "adaptive"), ("scheduler", "optimistic"), ("scheduler", "pessimistic")], "structures")
    db.use(None)
    db.free(a)
    db.free(b)
    db.close()


ACCOUNTS = 12
COUNTERS = 4
SCHEDULERS = ["pessimistic", "optimistic", "adaptive", "adaptive(hot=1)", "adaptive(hot=3,window=2)"]


def committed(r, reader):
    rows = r.q(reader, "SELECT id, v FROM acct ORDER BY id")
    counts = r.q(reader, "SELECT id, n FROM counter ORDER BY id")
    return rows, counts


def random_round(engine, rng, live):
    db = Database(engine, live)
    r = Runner(db)
    db.run("CREATE TABLE acct (id INTEGER PRIMARY KEY, v INTEGER NOT NULL)")
    db.run("INSERT INTO acct SELECT x, 0 FROM generate_series(1, %d) AS g(x)" % ACCOUNTS)
    db.run("CREATE TABLE counter (id INTEGER PRIMARY KEY, n INTEGER NOT NULL)")
    db.run("INSERT INTO counter SELECT x, 0 FROM generate_series(1, %d) AS g(x)" % COUNTERS)
    reader = r.session("reader")
    sessions = [r.session("s%d" % i) for i in range(rng.randint(2, 4))]
    state = {s.value: {"open": False, "waits": None, "pending": None, "incs": []} for s in sessions}
    expected = [0] * (COUNTERS + 1)
    stats = {"commits": 0, "doomed": 0, "waits": 0, "rollbacks": 0}
    for step in range(rng.randint(200, 500)):
        s = rng.choice(sessions)
        st = state[s.value]
        sql = counter = None
        if st["waits"] is not None:
            holder = state[st["waits"]]
            if holder["open"]:
                if holder["waits"] == s.value:
                    # A cycle of waits: this one is the victim.
                    r.q(s, "ROLLBACK")
                    st.update(open=False, waits=None, pending=None, incs=[])
                    stats["rollbacks"] += 1
                continue
            # The holder ended: the statement that waited runs again.
            st["waits"] = None
            sql, counter = st["pending"]
            st["pending"] = None
        elif not st["open"]:
            r.q(s, "SET concurrency_control = '%s'" % rng.choice(SCHEDULERS))
            r.q(s, "BEGIN")
            st.update(open=True, incs=[])
            continue
        else:
            p = rng.random()
            if p < 0.55:
                # A transfer in one statement: a wait undoes all of it.
                a, b = rng.sample(range(1, ACCOUNTS + 1), 2)
                k = rng.randint(1, 9)
                sql = ("UPDATE acct SET v = v + CASE WHEN id = %d THEN %d ELSE %d END WHERE id IN (%d, %d)"
                       % (a, -k, k, a, b))
            elif p < 0.75:
                counter = rng.randint(1, COUNTERS)
                sql = "UPDATE counter SET n = n + 1 WHERE id = %d" % counter
            elif p < 0.80:
                sql = "SELECT sum(v) FROM acct"
            elif p < 0.93:
                sql = "COMMIT"
            else:
                sql = "ROLLBACK"
        try:
            r.q(s, sql)
            if counter is not None:
                st["incs"].append(counter)
            if sql == "COMMIT":
                for c in st["incs"]:
                    expected[c] += 1
                st.update(open=False, incs=[])
                stats["commits"] += 1
            elif sql == "ROLLBACK":
                st.update(open=False, incs=[])
                stats["rollbacks"] += 1
        except Failure as f:
            if f.state == "55P03":
                check(f.holder in state and f.holder != s.value, True, "a known holder")
                st["waits"] = f.holder
                st["pending"] = (sql, counter)
                stats["waits"] += 1
            elif f.state == "40001":
                # A doomed COMMIT ends the transaction as a rollback.
                if sql != "COMMIT":
                    r.q(s, "ROLLBACK")
                st.update(open=False, incs=[])
                stats["doomed"] += 1
            else:
                raise
        if step % 10 == 0:
            rows, counts = committed(r, reader)
            check(sum(v for _, v in rows), 0, ("sum", step))
            check([n for _, n in counts], expected[1:], ("counters", step))
    for s in sessions:
        if state[s.value]["open"]:
            r.q(s, "ROLLBACK")
    rows, counts = committed(r, reader)
    check(sum(v for _, v in rows), 0, "final sum")
    check([n for _, n in counts], expected[1:], "final counters")
    db.check()
    db.use(None)
    for s in sessions + [reader]:
        db.free(s)
    db.close()
    if live:
        again = Database(engine, live)
        check(again.run("SELECT id, v FROM acct ORDER BY id"), rows, "reopened accounts")
        check(again.run("SELECT id, n FROM counter ORDER BY id"), counts, "reopened counters")
        again.check()
        again.close()
    return stats


def main():
    engine = Engine(sys.argv[1])
    rounds = int(sys.argv[2]) if len(sys.argv) > 2 else 30
    seed = int(sys.argv[3]) if len(sys.argv) > 3 else 19
    rng = random.Random(seed)
    fixed(engine)
    totals = {"commits": 0, "doomed": 0, "waits": 0, "rollbacks": 0}
    with tempfile.TemporaryDirectory() as work:
        for k in range(rounds):
            live = os.path.join(work, "live%d" % k) if k % 3 == 0 else None
            stats = random_round(engine, rng, live)
            for name in totals:
                totals[name] += stats[name]
    print("schedulers checks passed: %d (%d commits, %d doomed, %d waits over %d rounds)" %
          (CHECKS[0], totals["commits"], totals["doomed"], totals["waits"], rounds))


if __name__ == "__main__":
    main()
