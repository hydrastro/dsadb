"""Maps of every value type with expiry, against a model.

Random map calls (single and batched), plain SQL on the same table and
clock moves run in transactions with savepoints, commit or roll back, and
the store is closed and opened again between rounds, resident and paged.
The model keeps every physical row with its deadline, so expired rows,
sweeps and the SQL view of the table are checked too.
"""
import datetime
import importlib.util
import json
import math
import random
import sys
import tempfile
from pathlib import Path

spec = importlib.util.spec_from_file_location("dsadb", sys.argv[1])
dsadb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dsadb)
missing = dsadb.MISSING

BASE = datetime.datetime(2040, 1, 1)
SECOND = 1000000
KEYS = list(range(-6, 7)) + [-2147483648, 2147483647]


def clock_text(us):
    t = BASE + datetime.timedelta(microseconds=us)
    text = t.strftime("%Y-%m-%d %H:%M:%S")
    if t.microsecond:
        text += (".%06d" % t.microsecond).rstrip("0")
    return text


def error(kind, fn, *args, **kwargs):
    try:
        fn(*args, **kwargs)
    except kind as exc:
        return exc
    raise AssertionError((fn, args, kwargs))


def json_value(rng, depth=0):
    choice = rng.randrange(7 if depth < 2 else 4)
    if choice == 0:
        return rng.randrange(-1000, 1000)
    if choice == 1:
        return rng.choice(["", "x", "caf\u00e9", "\u65e5\u672c", "a\"b", "back\\slash"])
    if choice == 2:
        return rng.choice([True, False])
    if choice == 3:
        return None
    if choice == 4:
        return [json_value(rng, depth + 1) for _ in range(rng.randrange(3))]
    keys = rng.sample(["a", "b", "c", "long key", "\u00e9"], rng.randrange(4))
    return {k: json_value(rng, depth + 1) for k in keys}


class Kind:
    """One value type: how to make values, and their comparable form."""

    def __init__(self, sql, make, canon=lambda v: v, bad=()):
        self.sql = sql
        self.make = make
        self.canon = canon
        self.bad = bad


def json_canon(v):
    obj = json.loads(v) if isinstance(v, str) else v
    return json.dumps(obj, sort_keys=True)


def json_make(rng):
    """JSON text, or a value json.dumps writes (a str would be read as
    JSON text, so strings and null always come as text)."""
    obj = json_value(rng)
    return json.dumps(obj) if obj is None or isinstance(obj, str) or rng.randrange(2) else obj


def bytes_make(rng):
    data = bytes(rng.randrange(256) for _ in range(rng.randrange(5)))
    return rng.choice([data, bytearray(data), memoryview(data), b"\x00", b""])


KINDS = [
    Kind("INTEGER", lambda r: r.choice([0, 7, -1, 2147483647, -2147483648, r.randrange(-99, 99)]),
         bad=[("RANGE", 2147483648), (TypeError, "1"), (TypeError, 1.5)]),
    Kind("BIGINT", lambda r: r.choice([0, -1, 2**63 - 1, -2**63, 2**53 + 1, r.randrange(-2**63, 2**63)]),
         bad=[(OverflowError, 2**63), (TypeError, "1")]),
    Kind("DOUBLE PRECISION", lambda r: r.choice([0.0, -0.0, 1.5, -2.25, 1e308, 5e-324, 3, r.uniform(-1e6, 1e6)]),
         canon=float, bad=[(TypeError, "1.0")]),
    Kind("BOOLEAN", lambda r: r.choice([True, False]), bad=[(TypeError, 1)]),
    Kind("TEXT", lambda r: r.choice(["", "a", "caf\u00e9", "\u65e5\u672c\u8a9e", "x" * r.randrange(40), "a\x00b"]),
         bad=[(TypeError, b"a")]),
    Kind("VARCHAR(6)", lambda r: r.choice(["", "abc", "abcdef", "\u00e9\u00e9"]),
         bad=[("CONSTRAINT", "abcdefg"), (TypeError, 5)]),
    Kind("BYTEA", bytes_make, canon=bytes, bad=[(TypeError, "text")]),
    Kind("JSONB", json_make, canon=json_canon, bad=[("TYPE", "{not json")]),
]


class Model:
    """Physical rows: key -> (canonical value or None, deadline or None)."""

    def __init__(self, kind):
        self.kind = kind
        self.rows = {}
        self.now = 0

    def canon(self, v):
        return None if v is None else self.kind.canon(v)

    def visible(self, k):
        row = self.rows.get(k)
        return row is not None and (row[1] is None or row[1] > self.now)

    def get(self, k):
        return self.rows[k][0] if self.visible(k) else missing

    def same(self, k, expected):
        if expected is missing:
            return not self.visible(k)
        if not self.visible(k):
            return False
        have = self.rows[k][0]
        if expected is None or have is None:
            return expected is None and have is None
        return have == self.canon(expected)

    def exchange(self, k, expected, desired):
        if expected is missing:
            row = self.rows.get(k)
            if row is None or (row[1] is not None and row[1] <= self.now):
                self.rows[k] = (self.canon(desired), None)
                return True
            return False
        if not self.same(k, expected):
            return False
        if desired is missing:
            del self.rows[k]
        else:
            self.rows[k] = (self.canon(desired), None)
        return True

    def delete(self, k):
        if not self.visible(k):
            return False
        del self.rows[k]
        return True

    def expire(self, k, seconds):
        if not self.visible(k):
            return False
        self.rows[k] = (self.rows[k][0], self.now + seconds * SECOND)
        return True

    def persist(self, k):
        row = self.rows.get(k)
        if row is None or row[1] is None or row[1] <= self.now:
            return False
        self.rows[k] = (row[0], None)
        return True

    def purge(self, k):
        row = self.rows.get(k)
        if row is None or row[1] is None or row[1] > self.now:
            return False
        del self.rows[k]
        return True

    def sweep(self, limit, low=None, high=None):
        due = sorted((row[1], k) for k, row in self.rows.items()
                     if row[1] is not None and row[1] <= self.now and
                     (low is None or low <= k <= high))
        for _, k in due[:limit]:
            del self.rows[k]
        return len(due[:limit])

    def ttl(self, k):
        if not self.visible(k):
            return missing
        due = self.rows[k][1]
        return None if due is None else math.ceil((due - self.now) / SECOND)

    def deadline(self, k):
        if not self.visible(k):
            return missing
        due = self.rows[k][1]
        return None if due is None else clock_text(due)

    def scan(self, low, high, limit, reverse):
        keys = sorted((k for k in self.rows if low <= k <= high and self.visible(k)), reverse=reverse)
        return [(k, self.rows[k][0]) for k in keys[:limit]]

    def table(self):
        return [(k, v, None if d is None else clock_text(d)) for k, (v, d) in sorted(self.rows.items())]


def check_error(exc, status):
    if isinstance(status, str):
        assert isinstance(exc, dsadb.Error), exc
        assert exc.status == status, (exc.status, status)


class Run:
    def __init__(self, db, m, model, rng):
        self.db, self.m, self.model, self.rng = db, m, model, rng
        self.checks = 0

    def value(self):
        v = self.model.kind.make(self.rng)
        return None if self.rng.randrange(9) == 0 else v

    def state(self, k):
        """An expectation: often the key's own state, sometimes another."""
        if self.rng.randrange(3):
            row = self.model.rows.get(k)
            if not self.model.visible(k):
                return missing
            return row[0]
        return self.rng.choice([missing, None, self.model.kind.make(self.rng)])

    def out(self, v):
        if v is missing or v is None:
            return v
        return self.model.kind.canon(v)

    def same_table(self):
        rows = self.db.execute("SELECT k, v, e FROM t ORDER BY k")
        got = [(k, None if v is None else self.model.kind.canon(v), e) for k, v, e in rows]
        assert got == self.model.table(), (got, self.model.table())

    def step(self):
        rng, m, model, db = self.rng, self.m, self.model, self.db
        k = rng.choice(KEYS)
        op = rng.randrange(20)
        if op <= 2:
            v = self.value()
            if op == 2:
                seconds = rng.randrange(1, 7)
                m.put(k, v, ttl=seconds)
                model.rows[k] = (model.canon(v), model.now + seconds * SECOND)
            else:
                m.put(k, v)
                model.rows[k] = (model.canon(v), None)
        elif op == 3:
            assert self.out(m.get(k)) == model.get(k)
        elif op == 4:
            probe = [rng.choice(KEYS) for _ in range(rng.randrange(6))]
            probe += probe[:2]
            assert [self.out(v) for v in m.get_many(probe)] == [model.get(x) for x in probe]
        elif op == 5:
            assert m.delete(k) == model.delete(k)
        elif op in (6, 7):
            expected = self.state(k)
            desired = missing if expected is not missing and rng.randrange(4) == 0 else self.value()
            want = model.exchange(k, expected, desired) if (expected, desired) != (missing, missing) else None
            assert m.compare_exchange(k, expected, desired) == want
        elif op == 8:
            seconds = rng.randrange(1, 9)
            assert m.expire(k, seconds) == model.expire(k, seconds)
        elif op == 9:
            assert m.persist(k) == model.persist(k)
        elif op == 10:
            assert m.ttl(k) == model.ttl(k)
            assert m.deadline(k) == model.deadline(k)
        elif op == 11:
            low, high = sorted(rng.sample(KEYS, 2))
            limit, reverse = rng.randrange(6), bool(rng.randrange(2))
            got = [(key, self.out(v)) for key, v in m.scan(low, high, limit=limit, reverse=reverse)]
            assert got == model.scan(low, high, limit, reverse)
        elif op == 12:
            limit = rng.randrange(4)
            if rng.randrange(2):
                assert m.sweep(limit=limit) == model.sweep(limit)
            else:
                low, high = sorted(rng.sample(KEYS, 2))
                assert m.sweep_range(low, high, limit=limit) == model.sweep(limit, low, high)
        elif op == 13:
            v = self.value()
            db.execute("UPDATE t SET v=? WHERE k=?", (v, k))
            if k in model.rows:
                model.rows[k] = (model.canon(v), model.rows[k][1])
        elif op == 14:
            if rng.randrange(2):
                db.execute("DELETE FROM t WHERE k=?", (k,))
                model.rows.pop(k, None)
            else:
                v = self.value()
                db.execute("INSERT INTO t(k,v,e) VALUES(?,?,NULL) ON CONFLICT(k) DO NOTHING", (k, v))
                if k not in model.rows:
                    model.rows[k] = (model.canon(v), None)
        elif op <= 16:
            self.batch()
        elif op == 17:
            model.now += rng.choice([0, 1, SECOND - 1, SECOND, 2 * SECOND + 500000, 6 * SECOND])
            db.set_clock(clock_text(model.now))
        elif op == 18:
            status, v = rng.choice(model.kind.bad)
            check_error(error(dsadb.Error if isinstance(status, str) else status, m.put, k, v), status)
        else:
            self.same_table()
        self.checks += 1

    def batch(self):
        rng, m, model = self.rng, self.m, self.model
        saved = dict(model.rows)
        ops, want = [], []
        failure = None
        for i in range(rng.randrange(1, 6)):
            k = rng.choice(KEYS)
            kind = rng.randrange(9)
            if kind == 0:
                ops.append(("get", k))
                want.append(model.get(k))
            elif kind == 1:
                v = self.value()
                ops.append(("put", k, v))
                model.rows[k] = (model.canon(v), None)
                want.append(None)
            elif kind == 2:
                v, seconds = self.value(), rng.randrange(1, 5)
                ops.append(("put", k, v, seconds))
                model.rows[k] = (model.canon(v), model.now + seconds * SECOND)
                want.append(None)
            elif kind == 3:
                ops.append(("delete", k))
                want.append(model.delete(k))
            elif kind == 4:
                expected = self.state(k)
                ops.append(("check", k, expected))
                want.append(None)
                if failure is None and not model.same(k, expected):
                    failure = i
            elif kind == 5:
                expected = self.state(k)
                desired = self.value()
                ops.append(("compare_exchange", k, expected, desired))
                want.append(model.exchange(k, expected, desired))
            elif kind == 6:
                seconds = rng.randrange(1, 5)
                ops.append(("expire", k, seconds))
                want.append(model.expire(k, seconds))
            elif kind == 7:
                ops.append(("persist", k))
                want.append(model.persist(k))
            else:
                ops.append(("delete_expired", k))
                want.append(model.purge(k))
            if failure is not None:
                break
        if failure is not None:
            exc = error(dsadb.Error, m.apply, ops)
            assert exc.batch_index == failure, (exc.batch_index, failure, ops)
            model.rows = saved
            return
        got = m.apply(ops)
        got = [self.out(v) if op[0] == "get" else v for op, v in zip(ops, got)]
        assert got == want, (got, want, ops)


def history(folder, kind, paged, seed):
    path = str(folder / (kind.sql.split("(")[0].replace(" ", "_") + ("-paged" if paged else "")))
    with dsadb.connect(live=path) as db:
        db.execute("CREATE TABLE t(k INT PRIMARY KEY, v %s, e TIMESTAMP(6))" % kind.sql)
        db.vacuum_indexed()
    model = Model(kind)
    rng = random.Random(seed)
    checks = 0
    for epoch in range(5):
        with dsadb.connect(live=path, paged_write=paged) as db:
            db.set_clock(clock_text(model.now))
            m = db.kv("t", "k", "v", "e")
            run = Run(db, m, model, rng)
            run.same_table()
            explicit = epoch % 2 == 0
            if explicit:
                db.execute("BEGIN")
            start = (dict(model.rows), model.now)
            for j in range(90):
                if explicit and j == 30:
                    db.execute("SAVEPOINT s")
                    saved = dict(model.rows)
                if explicit and j == 60:
                    db.execute("ROLLBACK TO s")
                    db.execute("RELEASE s")
                    model.rows = saved
                run.step()
            if explicit:
                commit = epoch != 2
                db.execute("COMMIT" if commit else "ROLLBACK")
                if not commit:
                    model.rows = start[0]
            run.same_table()
            db.execute("CHECKPOINT")
            db.integrity_check()
            checks += run.checks
    with dsadb.connect(live=path, reader=True) as db:
        db.set_clock(clock_text(model.now))
        Run(db, db.kv("t", "k", "v", "e"), model, rng).same_table()
        m = db.kv("t", "k", "v", "e")
        assert [Run.out(Run(db, m, model, rng), v) for v in m.get_many(KEYS)] == [model.get(k) for k in KEYS]
    return checks


def deadline_index(folder):
    """Sweeps walk an index on the deadline column when there is one."""
    with dsadb.connect() as db:
        db.execute("CREATE TABLE t(k INT PRIMARY KEY, v TEXT, e TIMESTAMP(6))")
        db.execute("CREATE INDEX t_e ON t(e)")
        db.set_clock("2040-01-01 00:00:00")
        m = db.kv("t", "k", "v", "e")
        for k in range(200, 0, -1):
            m.put(k, "v%d" % k, ttl=1 + k % 3)
        plan = db.execute("EXPLAIN SELECT k FROM t WHERE e <= TIMESTAMP '2040-01-01 00:00:02' "
                          "ORDER BY e, k LIMIT 5")[0][0]
        assert "USING INDEX t_e" in plan and "TOP-N IN INDEX ORDER" in plan, plan
        db.set_clock("2040-01-01 00:00:02.5")
        assert m.sweep(limit=5) == 5
        gone = sorted(set(range(1, 201)) - {k for (k,) in db.execute("SELECT k FROM t")})
        assert gone == [3, 6, 9, 12, 15], gone
        assert m.sweep(limit=1000) == 128 and m.sweep() == 0
    print("Sweeps read the deadline index in deadline and key order")


def paged_deadline_index(folder):
    """A paged map's sweep reads the deadline column's typed postings
    (paged_secondary): only the expired rows, then in deadline order."""
    path = str(folder / "deadlines")
    ttl = {k: (1 + k % 3 if k % 10 == 0 else 3600) for k in range(1, 2001)}
    with dsadb.connect(live=path) as db:
        db.execute("SET paged_secondary = on")
        db.execute("CREATE TABLE t(k INT PRIMARY KEY, v TEXT, e TIMESTAMP(6))")
        db.execute("CREATE INDEX t_e ON t(e)")
        db.set_clock("2040-01-01 00:00:00")
        m = db.kv("t", "k", "v", "e")
        for k in range(2000, 0, -1):
            m.put(k, "v%d" % k, ttl=ttl[k])
        db.vacuum_indexed()
    due = sorted((t, k) for k, t in ttl.items() if t <= 2)
    with dsadb.connect(live=path, paged_write=True) as db:
        db.execute("SET paged_secondary = on")
        db.set_clock("2040-01-01 00:00:02.5")
        m = db.kv("t", "k", "v", "e")
        plan = " ".join(r[0] for r in db.execute("EXPLAIN SELECT k FROM t WHERE e <= TIMESTAMP "
                                                 "'2040-01-01 00:00:02' ORDER BY e, k LIMIT 5"))
        assert "PAGED B+ TREE SECONDARY KEY RANGE" in plan, plan
        assert m.sweep(limit=5) == 5
        gone = sorted(set(ttl) - {k for (k,) in db.execute("SELECT k FROM t")})
        assert gone == sorted(k for _, k in due[:5]), gone
        assert m.sweep(limit=1000) == len(due) - 5 and m.sweep() == 0
        assert db.execute("SELECT COUNT(*) FROM t") == [(2000 - len(due),)]
        db.integrity_check()
    print("Paged sweeps read the deadline column's postings")


with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    deadline_index(root)
    paged_deadline_index(root)
    total = 0
    for paged in (False, True):
        for i, kind in enumerate(KINDS):
            total += history(root, kind, paged, 900 + i + 20 * paged)
    print("Maps of %d value types with expiry, SQL, batches and reopen, resident and paged: %d checks passed"
          % (len(KINDS), total))
