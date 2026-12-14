"""Advisory locks: pg_advisory_lock and the others (advisory.c).

Fixed cases first: a session's locks stack and never conflict with its own;
another session's exclusive lock makes pg_advisory_lock wait (DB_BUSY with
the holder) and pg_try_advisory_lock answer false; shared locks go beside
shared ones; pg_advisory_unlock answers true while the session holds the
lock at session level and false after; the transaction-level locks go at
COMMIT and ROLLBACK, and with ROLLBACK TO SAVEPOINT when taken after the
savepoint, while session-level ones outlive both; outside a transaction a
transaction-level lock is taken and let go with its statement (a try of
one answers whether it could be had); the bigint and two-integer keys are
two spaces; a statement that waits takes back what it changed before the
wait, so it runs again with nothing counted twice; a freed session lets go
of everything; pg_locks lists them all.

Then random rounds: sessions lock, try, unlock (one key, several keys in
one statement, all), begin, commit, roll back, take savepoints and roll
back to them, against a model of every session's counts: each wait must
name a session the model says holds a conflicting lock, each try and
unlock must answer as the model says, and pg_locks must list exactly the
model's holds after every step.

Usage: advisory_locks.py LIBDSADB.so [rounds] [seed]
"""
import os
import random
import sys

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

    def q(self, s, sql):
        self.db.use(s)
        return self.db.run(sql)

    def outcome(self, s, sql):
        """('ok', rows), ('wait', holder) for DB_BUSY, or (SQLSTATE, None)."""
        try:
            return ("ok", self.q(s, sql))
        except Failure as f:
            return ("wait", f.holder) if f.code == -9 else (f.state, None)

    def locks(self, s):
        return sorted(self.q(s, "SELECT classid, objid, objsubid, pid, mode FROM pg_locks "
                                "WHERE locktype = 'advisory'"))


def fixed(engine):
    db = Database(engine)
    r = Runner(db)
    a, b, c = db.session(), db.session(), db.session()
    pa = r.q(a, "SELECT pg_backend_pid()")[0][0]
    pb = r.q(b, "SELECT pg_backend_pid()")[0][0]
    check(pa != pb and pa > 0 and pb > 0, True, "sessions have pids")
    # Exclusive: the other waits, a try answers false; stacking.
    check(r.q(a, "SELECT pg_advisory_lock(42)"), [(None,)], "a locks 42")
    check(r.q(a, "SELECT pg_advisory_lock(42)"), [(None,)], "again: its own never conflicts")
    check(r.outcome(b, "SELECT pg_advisory_lock(42)"), ("wait", a.value), "b waits for a")
    check(r.q(b, "SELECT pg_try_advisory_lock(42)"), [(0,)], "a try answers false")
    check(r.q(b, "SELECT pg_try_advisory_lock_shared(42)"), [(0,)], "shared beside exclusive: false")
    check(r.locks(c), [("0", "42", 1, pa, "ExclusiveLock")], "pg_locks lists it once")
    check(r.q(a, "SELECT pg_advisory_unlock(42)"), [(1,)], "first unlock")
    check(r.q(b, "SELECT pg_try_advisory_lock(42)"), [(0,)], "still held: it was taken twice")
    check(r.q(a, "SELECT pg_advisory_unlock(42)"), [(1,)], "second unlock")
    check(r.q(a, "SELECT pg_advisory_unlock(42)"), [(0,)], "a third answers false")
    check(r.q(b, "SELECT pg_try_advisory_lock(42)"), [(1,)], "now b has it")
    check(r.q(b, "SELECT pg_advisory_unlock_shared(42)"), [(0,)], "unlock of the wrong mode: false")
    check(r.q(b, "SELECT pg_advisory_unlock(42)"), [(1,)], "b lets go")
    # Shared beside shared, not beside exclusive.
    r.q(a, "SELECT pg_advisory_lock_shared(7)")
    check(r.q(b, "SELECT pg_try_advisory_lock_shared(7)"), [(1,)], "shared beside shared")
    check(r.outcome(c, "SELECT pg_advisory_lock(7)")[0], "wait", "exclusive waits for shared")
    check(r.q(c, "SELECT count(*) FROM pg_locks WHERE objid = '7' AND mode = 'ShareLock'"), [(2,)],
          "two shared holds")
    r.q(a, "SELECT pg_advisory_unlock_shared(7)")
    check(r.outcome(c, "SELECT pg_advisory_lock(7)"), ("wait", b.value), "then waits for b alone")
    r.q(b, "SELECT pg_advisory_unlock_shared(7)")
    check(r.q(c, "SELECT pg_advisory_lock(7)"), [(None,)], "then c has it")
    r.q(c, "SELECT pg_advisory_unlock(7)")
    # Two spaces: (1, 2) is not 4294967298.
    r.q(a, "SELECT pg_advisory_lock(1, 2)")
    check(r.q(b, "SELECT pg_try_advisory_lock(4294967298)"), [(1,)], "the bigint space is another")
    check(r.q(b, "SELECT pg_try_advisory_lock(1, 2)"), [(0,)], "the same two integers conflict")
    check(r.locks(c), [("1", "2", 1, pb, "ExclusiveLock"), ("1", "2", 2, pa, "ExclusiveLock")],
          "pg_locks: a bigint's high and low halves, two integers as they are")
    r.q(a, "SELECT pg_advisory_unlock_all()")
    r.q(b, "SELECT pg_advisory_unlock_all()")
    check(r.locks(c), [], "unlock_all")
    # Transaction level: COMMIT and ROLLBACK let go; session level outlives ROLLBACK.
    r.q(a, "BEGIN")
    r.q(a, "SELECT pg_advisory_xact_lock(5)")
    r.q(a, "SELECT pg_advisory_lock(6)")
    check(r.q(a, "SELECT pg_advisory_unlock(5)"), [(0,)], "unlock does not reach a transaction's lock")
    r.q(a, "ROLLBACK")
    check(r.q(b, "SELECT pg_try_advisory_lock(5)"), [(1,)], "the transaction's lock went with ROLLBACK")
    check(r.q(b, "SELECT pg_try_advisory_lock(6)"), [(0,)], "the session's outlived it")
    r.q(b, "SELECT pg_advisory_unlock(5)")
    r.q(a, "SELECT pg_advisory_unlock(6)")
    r.q(a, "BEGIN")
    r.q(a, "SELECT pg_advisory_xact_lock(5)")
    r.q(a, "COMMIT")
    check(r.q(b, "SELECT pg_try_advisory_xact_lock(5)"), [(1,)], "and with COMMIT")
    check(r.locks(c), [], "a try of a transaction-level lock outside a transaction holds nothing after")
    # Outside a transaction: a transaction-level lock still waits for a holder.
    r.q(a, "SELECT pg_advisory_lock(8)")
    check(r.outcome(b, "SELECT pg_advisory_xact_lock(8)"), ("wait", a.value), "autocommit xact lock waits")
    check(r.q(b, "SELECT pg_try_advisory_xact_lock(8)"), [(0,)], "and its try answers false")
    r.q(a, "SELECT pg_advisory_unlock(8)")
    # ROLLBACK TO SAVEPOINT: the transaction-level locks taken after it go.
    r.q(a, "BEGIN")
    r.q(a, "SELECT pg_advisory_xact_lock(20)")
    r.q(a, "SAVEPOINT s")
    r.q(a, "SELECT pg_advisory_xact_lock(21)")
    r.q(a, "SELECT pg_advisory_xact_lock(20)")
    r.q(a, "SELECT pg_advisory_lock(22)")
    r.q(a, "ROLLBACK TO SAVEPOINT s")
    check([row[1] for row in r.locks(c)], ["20", "22"], "21 went, 20 and 22 stay")
    r.q(a, "SELECT pg_advisory_xact_lock(21)")
    r.q(a, "RELEASE SAVEPOINT s")
    check([row[1] for row in r.locks(c)], ["20", "21", "22"], "RELEASE keeps them")
    r.q(a, "COMMIT")
    check([row[1] for row in r.locks(c)], ["22"], "COMMIT: the session's stays")
    r.q(a, "SELECT pg_advisory_unlock(22)")
    # A statement that waits takes back what it did before the wait.
    r.q(a, "CREATE TABLE jobs (id INTEGER PRIMARY KEY)")
    r.q(a, "INSERT INTO jobs VALUES (1), (2), (3)")
    r.q(b, "SELECT pg_advisory_lock(2)")
    check(r.outcome(a, "SELECT pg_advisory_lock(id) FROM jobs ORDER BY id"), ("wait", b.value), "waits at 2")
    check([row[1] for row in r.locks(c)], ["2"], "1 was taken back")
    r.q(b, "SELECT pg_advisory_unlock(2)")
    check(len(r.q(a, "SELECT pg_advisory_lock(id) FROM jobs ORDER BY id")), 3, "runs again")
    check(r.q(a, "SELECT pg_advisory_unlock(id) FROM jobs ORDER BY id"), [(1,), (1,), (1,)], "each once")
    check(r.q(a, "SELECT pg_advisory_unlock(1)"), [(0,)], "not twice")
    r.q(a, "SELECT pg_advisory_lock(30)")
    r.q(b, "SELECT pg_advisory_lock(31)")
    check(r.outcome(a, "SELECT pg_advisory_unlock(30), pg_advisory_lock(31)")[0], "wait", "unlock, then wait")
    check(r.q(b, "SELECT pg_try_advisory_lock(30)"), [(0,)], "the unlock was taken back")
    r.q(b, "SELECT pg_advisory_unlock(31)")
    check(r.q(a, "SELECT pg_advisory_unlock(30), pg_advisory_lock(31)"), [(1, None)], "runs again")
    check(r.q(a, "SELECT pg_advisory_unlock(30)"), [(0,)], "unlocked once")
    r.q(a, "SELECT pg_advisory_unlock(31)")
    # In a transaction, a waiting statement keeps the transaction's earlier locks.
    r.q(a, "BEGIN")
    r.q(a, "SELECT pg_advisory_xact_lock(40)")
    r.q(b, "SELECT pg_advisory_lock(41)")
    check(r.outcome(a, "SELECT pg_advisory_xact_lock(42), pg_advisory_xact_lock(41)")[0], "wait", "waits")
    check([row[1] for row in r.locks(c)], ["40", "41"], "42 taken back, 40 kept")
    r.q(b, "SELECT pg_advisory_unlock(41)")
    r.q(a, "SELECT pg_advisory_xact_lock(42), pg_advisory_xact_lock(41)")
    r.q(a, "COMMIT")
    check(r.locks(c), [], "COMMIT let go of all")
    # Errors and NULL.
    check(r.q(a, "SELECT pg_advisory_lock(NULL)"), [(None,)], "a NULL key locks nothing")
    check(r.outcome(a, "SELECT pg_advisory_lock(1, 2, 3)")[0] != "ok", True, "three keys")
    check(r.outcome(a, "SELECT pg_advisory_lock('x')")[0] != "ok", True, "a text key")
    check(r.locks(c), [], "nothing held")
    # A freed session lets go of everything.
    r.q(c, "SELECT pg_advisory_lock(13)")
    r.q(c, "BEGIN")
    r.q(c, "SELECT pg_advisory_xact_lock(14)")
    db.use(None)
    db.free(c)
    check(r.q(a, "SELECT pg_try_advisory_lock(13), pg_try_advisory_lock(14)"), [(1, 1)], "freed: let go")
    check(r.q(b, "SELECT count(*) FROM pg_locks"), [(2,)], "a holds 13 and 14")
    r.q(a, "SELECT pg_advisory_unlock_all()")
    check(r.q(b, "SELECT pg_cancel_backend(pg_backend_pid())"), [(0,)], "embedded: no backend to signal")
    check(r.q(b, "SELECT count(*), max(state) FROM pg_stat_activity"), [(1, "active")], "embedded activity")
    db.check()
    db.use(None)
    db.free(a)
    db.free(b)
    db.close()


class Session:
    def __init__(self, handle):
        self.handle = handle
        self.counts = {}           # (key, shared) -> [session_count, xact_count]
        self.open = False
        self.saves = []            # savepoint stack: xact counts at the time

    def held(self, key, shared):
        c = self.counts.get((key, shared))
        return c is not None and (c[0] or c[1])

    def add(self, key, shared, xact, n=1):
        c = self.counts.setdefault((key, shared), [0, 0])
        c[1 if xact else 0] += n

    def end_transaction(self):
        for c in self.counts.values():
            c[1] = 0
        self.open = False
        self.saves = []


def key_sql(key):
    space, k = key
    return str(k) if space == 1 else "3, %d" % k


def random_round(engine, rng):
    db = Database(engine)
    r = Runner(db)
    sessions = [Session(db.session()) for _ in range(rng.randrange(2, 5))]
    pids = {}
    for s in sessions:
        pids[r.q(s.handle, "SELECT pg_backend_pid()")[0][0]] = s
    keys = [(1, k) for k in range(1, 5)] + [(2, k) for k in range(1, 3)]
    stats = {"waits": 0, "takes": 0, "tries": 0, "unlocks": 0, "rollbacks_to": 0}

    def conflict_holders(me, key, shared):
        return [s for s in sessions if s is not me and
                (s.held(key, False) or (not shared and s.held(key, True)))]

    def expect_locks():
        want = []
        for pid, s in pids.items():
            for (key, shared), c in s.counts.items():
                if c[0] or c[1]:
                    space, k = key
                    want.append(("0" if space == 1 else "3", str(k), space, pid,
                                 "ShareLock" if shared else "ExclusiveLock"))
        check(r.locks(sessions[0].handle), sorted(want), "pg_locks against the model")

    for step in range(rng.randrange(60, 150)):
        me = rng.choice(sessions)
        s = me.handle
        action = rng.random()
        key = rng.choice(keys)
        shared = rng.random() < 0.3
        suffix = "_shared" if shared else ""
        if action < 0.3:
            xact = rng.random() < 0.4
            fn = "pg_advisory_xact_lock" if xact else "pg_advisory_lock"
            got = r.outcome(s, "SELECT %s%s(%s)" % (fn, suffix, key_sql(key)))
            holders = conflict_holders(me, key, shared)
            if holders:
                check(got[0], "wait", ("lock waits", step))
                check(got[1] in [h.handle.value for h in holders], True, ("the holder conflicts", step))
                stats["waits"] += 1
            else:
                check(got, ("ok", [(None,)]), ("lock taken", step))
                if not xact or me.open:
                    me.add(key, shared, xact)
                stats["takes"] += 1
        elif action < 0.45:
            xact = rng.random() < 0.4
            fn = "pg_try_advisory_xact_lock" if xact else "pg_try_advisory_lock"
            got = r.q(s, "SELECT %s%s(%s)" % (fn, suffix, key_sql(key)))
            free = not conflict_holders(me, key, shared)
            check(got, [(1 if free else 0,)], ("try", step))
            if free and (not xact or me.open):
                me.add(key, shared, xact)
            stats["tries"] += 1
        elif action < 0.6:
            got = r.q(s, "SELECT pg_advisory_unlock%s(%s)" % (suffix, key_sql(key)))
            c = me.counts.get((key, shared))
            had = c is not None and c[0] > 0
            check(got, [(1 if had else 0,)], ("unlock", step))
            if had:
                c[0] -= 1
            stats["unlocks"] += 1
        elif action < 0.68:
            # Several keys in one statement: all of them, or a wait and none.
            chosen = [rng.choice([k for k in keys if k[0] == 1]) for _ in range(rng.randrange(2, 4))]
            got = r.outcome(s, "SELECT pg_advisory_lock%s(x) FROM (VALUES %s) AS v(x)" %
                            (suffix, ", ".join("(%d)" % k[1] for k in chosen)))
            blocked = [h for k in chosen for h in conflict_holders(me, k, shared)]
            if blocked:
                check(got[0], "wait", ("several wait", step))
                check(got[1] in [h.handle.value for h in blocked], True, ("several: a holder", step))
                stats["waits"] += 1
            else:
                check(got[0], "ok", ("several taken", step))
                for k in chosen:
                    me.add(k, shared, False)
                stats["takes"] += 1
        elif action < 0.72:
            r.q(s, "SELECT pg_advisory_unlock_all()")
            for c in me.counts.values():
                c[0] = 0
        elif not me.open:
            r.q(s, "BEGIN")
            me.open = True
        elif action < 0.8:
            r.q(s, "SAVEPOINT p%d" % len(me.saves))
            me.saves.append({k: c[1] for k, c in me.counts.items()})
        elif action < 0.86 and me.saves:
            n = rng.randrange(len(me.saves))
            r.q(s, "ROLLBACK TO SAVEPOINT p%d" % n)
            snap = me.saves[n]
            del me.saves[n + 1:]
            for k, c in me.counts.items():
                c[1] = snap.get(k, 0)
            stats["rollbacks_to"] += 1
        elif action < 0.93:
            r.q(s, "COMMIT")
            me.end_transaction()
        else:
            r.q(s, "ROLLBACK")
            me.end_transaction()
        expect_locks()
    db.check()
    db.use(None)
    for s in sessions:
        db.free(s.handle)
    db.close()
    return stats


def main():
    engine = Engine(sys.argv[1])
    rounds = int(sys.argv[2]) if len(sys.argv) > 2 else 20
    seed = int(sys.argv[3]) if len(sys.argv) > 3 else 11
    fixed(engine)
    rng = random.Random(seed)
    totals = {}
    for _ in range(rounds):
        for k, v in random_round(engine, rng).items():
            totals[k] = totals.get(k, 0) + v
    print("advisory locks: %d checks passed (%s)" % (
        CHECKS[0], ", ".join("%s %d" % kv for kv in sorted(totals.items()))))


if __name__ == "__main__":
    main()
