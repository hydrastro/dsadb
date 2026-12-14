#!/usr/bin/env python3
"""Concurrent transactions in sessions (concurrency.c), against a model.

Three sessions of one database run random statements in random order:
BEGIN, COMMIT, ROLLBACK, inserts, updates by key and by range, key
changes, deletes, and reads compared with what the model says each
session sees (the committed rows, with its own changes over them: READ
COMMITTED). A statement that writes a row another session's open
transaction wrote, or a key one of its rows holds, must fail with
DB_BUSY naming that session, and change nothing; the session waits until
that transaction ends and runs the statement again. Duplicate keys must
fail as the model predicts. On a live database the rounds close and
reopen it whenever no transaction is open: the log must give back the
same rows in the same slot order, also after transactions that inserted
rows overlapped and committed out of order or rolled back.

Usage: concurrency.py LIBDSADB.so [rounds]
"""
import ctypes
import os
import random
import sys
import tempfile

DB_OK, DB_ROW, DB_DONE = 0, 1, 2


class Text(ctypes.Structure):
    _fields_ = [("data", ctypes.c_void_p), ("size", ctypes.c_size_t)]


class Vector(ctypes.Structure):
    _fields_ = [("type", ctypes.c_int), ("valid", ctypes.POINTER(ctypes.c_ubyte)),
                ("integers", ctypes.POINTER(ctypes.c_long)), ("texts", ctypes.POINTER(Text)),
                ("reals", ctypes.POINTER(ctypes.c_double))]


class Batch(ctypes.Structure):
    _fields_ = [("row_count", ctypes.c_size_t), ("column_count", ctypes.c_size_t),
                ("columns", ctypes.POINTER(Vector))]


class Error(ctypes.Structure):
    _fields_ = [("code", ctypes.c_int), ("offset", ctypes.c_size_t), ("message", ctypes.c_char * 192),
                ("sqlstate", ctypes.c_char * 6)]


class Engine:
    def __init__(self, path):
        lib = ctypes.CDLL(path)
        vp = ctypes.c_void_p
        for name, args, res in (
                ("db_open", [vp, ctypes.POINTER(vp)], ctypes.c_int),
                ("db_open_live", [vp, ctypes.c_char_p, ctypes.POINTER(vp)], ctypes.c_int),
                ("db_close", [vp], ctypes.c_int),
                ("db_prepare", [vp, ctypes.c_char_p, ctypes.POINTER(vp)], ctypes.c_int),
                ("db_execute", [vp], ctypes.c_int),
                ("db_next", [vp, ctypes.POINTER(ctypes.POINTER(Batch))], ctypes.c_int),
                ("db_finalize", [vp], None),
                ("db_session_new", [vp, ctypes.POINTER(vp)], ctypes.c_int),
                ("db_session_use", [vp, vp], ctypes.c_int),
                ("db_session_free", [vp, vp], ctypes.c_int),
                ("db_lock_holder", [vp], vp),
                ("db_last_error", [vp], ctypes.POINTER(Error)),
                ("db_integrity_check", [vp], ctypes.c_int)):
            f = getattr(lib, name)
            f.argtypes = args
            f.restype = res
        self.lib = lib


class Failure(Exception):
    def __init__(self, code, state, message, holder):
        Exception.__init__(self, "%s %s %s" % (code, state, message))
        self.code, self.state, self.message, self.holder = code, state, message, holder


class Database:
    def __init__(self, engine, live=None):
        self.e = engine
        self.handle = ctypes.c_void_p()
        status = (engine.lib.db_open_live(None, live.encode(), ctypes.byref(self.handle)) if live
                  else engine.lib.db_open(None, ctypes.byref(self.handle)))
        assert status == DB_OK, status

    def run(self, sql):
        lib = self.e.lib
        stmt = ctypes.c_void_p()
        if lib.db_prepare(self.handle, sql.encode(), ctypes.byref(stmt)) != DB_OK:
            raise self.failure()
        try:
            if lib.db_execute(stmt) != DB_OK:
                raise self.failure()
            rows = []
            batch = ctypes.POINTER(Batch)()
            while True:
                status = lib.db_next(stmt, ctypes.byref(batch))
                if status == DB_DONE:
                    break
                if status != DB_ROW:
                    raise self.failure()
                b = batch.contents
                for r in range(b.row_count):
                    row = []
                    for c in range(b.column_count):
                        v = b.columns[c]
                        if not v.valid[r]:
                            row.append(None)
                        elif v.integers:
                            row.append(v.integers[r])
                        else:
                            row.append(ctypes.string_at(v.texts[r].data, v.texts[r].size).decode())
                    rows.append(tuple(row))
            return rows
        finally:
            lib.db_finalize(stmt)

    def failure(self):
        err = self.e.lib.db_last_error(self.handle).contents
        holder = self.e.lib.db_lock_holder(self.handle)
        return Failure(err.code, err.sqlstate.decode(), err.message.decode(), holder)

    def session(self):
        s = ctypes.c_void_p()
        assert self.e.lib.db_session_new(self.handle, ctypes.byref(s)) == DB_OK
        return s

    def use(self, s):
        if self.e.lib.db_session_use(self.handle, s) != DB_OK:
            raise self.failure()

    def free(self, s):
        assert self.e.lib.db_session_free(self.handle, s) == DB_OK

    def check(self):
        assert self.e.lib.db_integrity_check(self.handle) == DB_OK, self.failure()

    def close(self):
        assert self.e.lib.db_close(self.handle) == DB_OK


CHECKS = [0]
KEYS = 40


class Model:
    """Committed rows by row identity; each session's pending changes."""

    def __init__(self):
        self.committed = {}            # rid -> (key, v, w)
        self.next_rid = 1
        self.pending = {}              # session -> {"rows": {rid: row or None}, "inserted": set()}

    def begin(self, s):
        self.pending[s] = {"rows": {}, "inserted": set(), "written": set()}

    def visible(self, s):
        rows = dict(self.committed)
        p = self.pending.get(s)
        if p:
            for rid, row in p["rows"].items():
                if row is None:
                    rows.pop(rid, None)
                else:
                    rows[rid] = row
        return rows

    def locks(self, s):
        """rid -> session, for committed rows other sessions changed."""
        out = {}
        for other, p in self.pending.items():
            if other == s:
                continue
            for rid in p["rows"]:
                if rid not in p["inserted"]:
                    out[rid] = other
        return out

    def holds(self, s):
        """key -> sessions that wrote a row with it (an inserted row or a new
        version, kept or not): unparking puts every version back."""
        out = {}
        for other, p in self.pending.items():
            if other == s:
                continue
            for key in p["written"]:
                out.setdefault(key, set()).add(other)
        return out

    def write(self, s, rid, row, inserted=False):
        p = self.pending[s]
        p["rows"][rid] = row
        if inserted:
            p["inserted"].add(rid)
        if row is not None:
            p["written"].add(row[0])

    def savepoint(self, s):
        p = self.pending[s]
        p.setdefault("marks", []).append((dict(p["rows"]), set(p["inserted"]), set(p["written"])))

    def rollback_to(self, s):
        """To the last savepoint, which stays. Keys the undone part wrote
        no longer hold: the parked transaction keeps only its journal."""
        p = self.pending[s]
        rows, inserted, written = p["marks"][-1]
        p["rows"], p["inserted"], p["written"] = dict(rows), set(inserted), set(written)

    def commit(self, s):
        p = self.pending.pop(s, None)
        if not p:
            return
        for rid, row in p["rows"].items():
            if row is None:
                self.committed.pop(rid, None)
            else:
                self.committed[rid] = row

    def rollback(self, s):
        self.pending.pop(s, None)


def predict(model, s, op):
    """('busy', holders) | ('dup',) | ('ok', writes) where writes is a list of (rid, row, inserted)."""
    vis = model.visible(s)
    by_key = {row[0]: rid for rid, row in vis.items()}
    locks = model.locks(s)
    holds = model.holds(s)
    kind = op[0]
    writes = []
    if kind == "insert":
        _, k, v, w = op
        if k in by_key:
            return ("dup",)
        writes.append((None, (k, v, w), True))
    elif kind in ("update_key", "delete_key", "move_key"):
        k = op[1]
        rid = by_key.get(k)
        if rid is not None:
            old = vis[rid]
            if kind == "update_key":
                writes.append((rid, (old[0], old[1] + op[2], old[2]), False))
            elif kind == "delete_key":
                writes.append((rid, None, False))
            else:
                target = op[2]
                if target in by_key and by_key[target] != rid:
                    return ("dup",)
                writes.append((rid, (target, old[1], old[2]), False))
    elif kind == "upsert":
        _, k, v, w = op
        rid = by_key.get(k)
        if rid is None:
            writes.append((None, (k, v, w), True))
        else:
            old = vis[rid]
            writes.append((rid, (old[0], old[1] + 1, old[2]), False))
    elif kind == "update_range":
        _, lo, hi, d = op
        for rid in sorted(vis, key=lambda r: vis[r][0]):
            row = vis[rid]
            if lo <= row[2] <= hi:
                writes.append((rid, (row[0], row[1] + d, row[2]), False))
    elif kind == "delete_range":
        _, lo, hi = op
        for rid, row in vis.items():
            if lo <= row[2] <= hi:
                writes.append((rid, None, False))
    blockers = set()
    for rid, row, inserted in writes:
        if rid is not None and rid in locks:
            blockers.add(locks[rid])
        if row is not None and row[0] in holds:
            blockers |= holds[row[0]]
    if blockers:
        return ("busy", blockers)
    return ("ok", writes)


def sql_of(op):
    kind = op[0]
    if kind == "insert":
        return "INSERT INTO t VALUES (%d, %d, %d)" % op[1:]
    if kind == "upsert":
        return "INSERT INTO t VALUES (%d, %d, %d) ON CONFLICT (id) DO UPDATE SET v = t.v + 1" % op[1:]
    if kind == "update_key":
        return "UPDATE t SET v = v + %d WHERE id = %d" % (op[2], op[1])
    if kind == "delete_key":
        return "DELETE FROM t WHERE id = %d" % op[1]
    if kind == "move_key":
        return "UPDATE t SET id = %d WHERE id = %d" % (op[2], op[1])
    if kind == "update_range":
        return "UPDATE t SET v = v + %d WHERE w BETWEEN %d AND %d" % (op[3], op[1], op[2])
    if kind == "delete_range":
        return "DELETE FROM t WHERE w BETWEEN %d AND %d" % (op[1], op[2])
    raise ValueError(op)


def random_op(rng):
    roll = rng.random()
    k = rng.randrange(KEYS)
    if roll < 0.28:
        return ("insert", k, rng.randint(0, 99), rng.randint(0, 9))
    if roll < 0.35:
        return ("upsert", k, rng.randint(0, 99), rng.randint(0, 9))
    if roll < 0.6:
        return ("update_key", k, rng.randint(1, 5))
    if roll < 0.7:
        return ("delete_key", k)
    if roll < 0.78:
        return ("move_key", k, rng.randrange(KEYS))
    if roll < 0.92:
        lo = rng.randint(0, 9)
        return ("update_range", lo, lo + rng.randint(0, 2), rng.randint(1, 3))
    lo = rng.randint(0, 9)
    return ("delete_range", lo, lo)


def expect_rows(db, model, s):
    got = db.run("SELECT id, v, w FROM t ORDER BY id")
    want = sorted(model.visible(s).values())
    CHECKS[0] += 1
    assert got == [tuple(r) for r in want], (got, want)


def run_round(engine, seed, live_dir):
    rng = random.Random(seed)
    db = Database(engine, live_dir)
    db.run("CREATE TABLE t (id INTEGER PRIMARY KEY, v INTEGER, w INTEGER)")
    model = Model()
    for k in range(0, KEYS, 2):
        db.run("INSERT INTO t VALUES (%d, %d, %d)" % (k, k, k % 10))
        model.committed[model.next_rid] = (k, k, k % 10)
        model.next_rid += 1
    names = ["a", "b", "c"]
    sessions = {n: db.session() for n in names}
    by_handle = {sessions[n].value: n for n in names}
    in_txn = {n: False for n in names}
    waiting = {n: None for n in names}
    steps = 0
    while steps < 600:
        steps += 1
        ready = [n for n in names if waiting[n] is None]
        cycle = None
        for n in names:
            seen, m = set(), n
            while m is not None and m not in seen:
                seen.add(m)
                m = waiting[m]
            if m == n:
                cycle = n
                break
        if not ready or cycle:
            # Sessions that wait for each other: a deadlock; one rolls back.
            victim = cycle or names[0]
            db.use(sessions[victim])
            db.run("ROLLBACK")
            model.rollback(victim)
            in_txn[victim] = False
            waiting[victim] = None
            for n in names:
                if waiting[n] == victim:
                    waiting[n] = None
            continue
        n = rng.choice(ready)
        db.use(sessions[n])
        if not in_txn[n] and rng.random() < 0.5:
            db.run("BEGIN")
            in_txn[n] = True
            model.begin(n)
            continue
        roll = rng.random()
        if in_txn[n] and roll < 0.12:
            db.run("COMMIT")
            model.commit(n)
            in_txn[n] = False
            for m in names:
                if waiting[m] == n:
                    waiting[m] = None
            continue
        if in_txn[n] and roll < 0.21 and model.pending[n].get("marks") and roll >= 0.18:
            db.run("ROLLBACK TO s")
            model.rollback_to(n)
            for m in names:
                if waiting[m] == n:
                    waiting[m] = None
            continue
        if in_txn[n] and roll < 0.24 and roll >= 0.21:
            db.run("SAVEPOINT s")
            model.savepoint(n)
            continue
        if in_txn[n] and roll < 0.18:
            db.run("ROLLBACK")
            model.rollback(n)
            in_txn[n] = False
            for m in names:
                if waiting[m] == n:
                    waiting[m] = None
            continue
        if roll < 0.33 and roll >= 0.24:
            expect_rows(db, model, n)
            continue
        op = random_op(rng)
        autocommit = not in_txn[n]
        if autocommit:
            model.begin(n)
        outcome = predict(model, n, op)
        try:
            db.run(sql_of(op))
            got = ("ok",)
        except Failure as f:
            if f.code == 10 or f.state == "55P03":
                got = ("busy", by_handle.get(f.holder))
            elif f.state == "23505" or "duplicate" in f.message:
                got = ("dup",)
            else:
                raise
        CHECKS[0] += 1
        if outcome[0] == "busy":
            assert got[0] == "busy" and got[1] in outcome[1], (op, outcome, got)
            waiting[n] = got[1]
        elif outcome[0] == "dup":
            assert got == ("dup",), (op, outcome, got)
        else:
            assert got == ("ok",), (op, outcome, got)
            for rid, row, inserted in outcome[1]:
                if inserted:
                    rid = model.next_rid
                    model.next_rid += 1
                model.write(n, rid, row, inserted)
        if autocommit:
            if outcome[0] == "ok":
                model.commit(n)
            else:
                model.rollback(n)
        if rng.random() < 0.05:
            db.check()
        if live_dir and not any(in_txn.values()) and rng.random() < 0.08:
            order = db.run("SELECT id, v, w FROM t")
            db.use(None)
            for s in sessions.values():
                db.free(s)
            db.close()
            db = Database(engine, live_dir)
            CHECKS[0] += 1
            assert db.run("SELECT id, v, w FROM t") == order, "slot order after replay"
            sessions = {m: db.session() for m in names}
            by_handle = {sessions[m].value: m for m in names}
    for m in names:
        if in_txn[m]:
            db.use(sessions[m])
            db.run("COMMIT")
            model.commit(m)
    db.use(None)
    expect_rows(db, model, None)
    db.check()
    if live_dir:
        order = db.run("SELECT id, v, w FROM t")
        for s in sessions.values():
            db.free(s)
        db.close()
        db = Database(engine, live_dir)
        CHECKS[0] += 1
        assert db.run("SELECT id, v, w FROM t") == order
        db.check()
        db.close()
    else:
        for s in sessions.values():
            db.free(s)
        db.close()


def main():
    engine = Engine(sys.argv[1])
    rounds = int(sys.argv[2]) if len(sys.argv) > 2 else 8
    with tempfile.TemporaryDirectory() as root:
        for seed in range(rounds):
            live = os.path.join(root, "c%d" % seed) if seed % 2 else None
            run_round(engine, seed, live)
    print("concurrency checks passed: %d over %d rounds" % (CHECKS[0], rounds))


if __name__ == "__main__":
    main()
