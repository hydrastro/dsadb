#!/usr/bin/env python3
"""Temporal foreign keys (SQL:2011's and PostgreSQL 18's PERIOD).

FOREIGN KEY (code, n, PERIOD valid) REFERENCES parent (code, n, PERIOD
valid) holds when the periods of the parent rows with a child's key
cover the child's period [vf, vt) without a gap. Random statements change
both tables: inserts, deletes, updates of keys and periods, and UPDATE
and DELETE ... FOR PORTION OF, which split rows. A model in Python applies
each statement with the constraints (both tables' WITHOUT OVERLAPS keys,
the periods, the foreign key) and predicts whether the engine accepts
it; after every statement the tables must match. Some statements run in
transactions, some with the key deferred so that only COMMIT checks it.
The store is a live directory, checkpointed and reopened now and then.
Fixed cases cover ALTER TABLE ... ADD, a self-reference, TIMESTAMP
periods, a dump restored, the constraint's text and the refused forms.

Usage: temporal_fk.py DSADB_MODULE.so [SEED] [STATEMENTS]
"""
import datetime
import importlib.util
import os
import random
import shutil
import sys
import tempfile

CHECKS = [0]
BASE = datetime.date(2020, 1, 1)
CODES = ["a", "b", "c"]


def load(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def check(ok, what):
    CHECKS[0] += 1
    assert ok, what


def lit(d):
    return "DATE '%s'" % (BASE + datetime.timedelta(days=d)).isoformat()


def day(text):
    return (datetime.date.fromisoformat(str(text)) - BASE).days


def quote(v):
    if v is None:
        return "NULL"
    if isinstance(v, str):
        return "'" + v.replace("'", "''") + "'"
    return str(v)


def raises(fn, words):
    try:
        fn()
    except Exception as e:
        text = str(e).lower()
        check(any(w in text for w in words), "wrong error: %s (wanted %s)" % (e, words))
        return
    check(False, "no error, wanted %s" % (words,))


# ---- the model ------------------------------------------------------------------

def overlapping(rows, key):
    """WITHOUT OVERLAPS: rows of one key have disjoint periods."""
    groups = {}
    for r in rows:
        groups.setdefault(key(r), []).append((r[-2], r[-1]))
    for spans in groups.values():
        spans.sort()
        for (a0, a1), (b0, b1) in zip(spans, spans[1:]):
            if b0 < a1:
                return True
    return False


def covered(parents, code, n, vf, vt):
    spans = sorted((p[3], p[4]) for p in parents if p[0] == code and p[1] == n)
    cursor = vf
    for s, e in spans:
        if e <= cursor:
            continue
        if s > cursor:
            return False
        cursor = e
        if cursor >= vt:
            return True
    return cursor >= vt


def fk_holds(parents, children):
    return all(c[1] is None or c[2] is None or covered(parents, c[1], c[2], c[3], c[4]) for c in children)


def immediate_ok(parents, children):
    if any(r[-2] >= r[-1] for r in parents + children):
        return False
    if overlapping(parents, lambda r: (r[0], r[1])) or overlapping(children, lambda r: r[0]):
        return False
    return True


def portion(rows, match, a, b, change):
    """FOR PORTION OF [a, b): a matching row that overlaps it keeps the
    overlap, changed (None deletes it), and leaves its parts outside as
    rows of their own, unchanged."""
    out = []
    for r in rows:
        if not match(r) or r[-1] <= a or r[-2] >= b:
            out.append(r)
            continue
        vf, vt = r[-2], r[-1]
        if vf < a:
            out.append(r[:-2] + (vf, a))
        if b < vt:
            out.append(r[:-2] + (b, vt))
        inner = r[:-2] + (max(vf, a), min(vt, b))
        if change is not None:
            out.append(change(inner))
    return out


class Model:
    def __init__(self, rng):
        self.rng = rng
        self.parents = []      # (code, n, name, vf, vt)
        self.children = []     # (vid, code, n, vf, vt)
        self.names = 0

    def name(self):
        self.names += 1
        return "v%d" % self.names

    def key(self):
        return self.rng.choice(CODES), self.rng.randint(1, 2)

    def span(self):
        a = self.rng.randint(0, 55)
        return a, a + self.rng.randint(1, 20)

    def covered_span(self):
        """Often a span a parent row can cover, so inserts get through."""
        rng = self.rng
        if self.parents and rng.random() < 0.7:
            p = rng.choice(self.parents)
            a = rng.randint(p[3], p[4] - 1)
            b = rng.randint(a + 1, p[4] + rng.choice([0, 0, 5, 12]))
            return (p[0], p[1]), (a, b)
        return self.key(), self.span()

    def pick(self, rows):
        return self.rng.choice(rows) if rows else None

    def statement(self):
        """(sql, new parents, new children); the new state may break rules."""
        rng = self.rng
        P, C = self.parents, self.children
        kind = rng.choice(["pins", "pins", "pins", "pdel", "pdelkey", "pper", "pkey", "pdelpor", "pupdpor",
                           "cins", "cins", "cins", "cdel", "cper", "ckey", "cdelpor", "cupdpor", "pbad"])
        if kind == "pins" or (not P and kind[0] == "p"):
            (code, n), (a, b) = self.key(), self.span()
            if P and rng.random() < 0.5:
                # Next to a row of the same key: periods meet.
                p = rng.choice(P)
                code, n = p[0], p[1]
                a = p[4] if rng.random() < 0.5 else max(0, p[3] - rng.randint(1, 10))
                b = a + rng.randint(1, 15) if a == p[4] else p[3]
                if a >= b:
                    a, b = b - 1, b
            row = (code, n, self.name(), a, b)
            return ("INSERT INTO parent VALUES (%s, %d, %s, %s, %s)" % (quote(code), n, quote(row[2]), lit(a), lit(b)),
                    P + [row], C)
        if kind == "pdel":
            p = self.pick(P)
            return ("DELETE FROM parent WHERE code = %s AND n = %d AND vf = %s" % (quote(p[0]), p[1], lit(p[3])),
                    [r for r in P if r is not p], C)
        if kind == "pdelkey":
            p = self.pick(P)
            return ("DELETE FROM parent WHERE code = %s AND n = %d" % (quote(p[0]), p[1]),
                    [r for r in P if (r[0], r[1]) != (p[0], p[1])], C)
        if kind == "pper":
            p = self.pick(P)
            a = max(0, p[3] + rng.randint(-5, 5))
            b = max(a + 1, p[4] + rng.randint(-8, 8))
            return ("UPDATE parent SET vf = %s, vt = %s WHERE code = %s AND n = %d AND vf = %s"
                    % (lit(a), lit(b), quote(p[0]), p[1], lit(p[3])),
                    [r if r is not p else (p[0], p[1], p[2], a, b) for r in P], C)
        if kind == "pkey":
            p = self.pick(P)
            m = 3 - p[1]
            return ("UPDATE parent SET n = %d WHERE code = %s AND n = %d AND vf = %s" % (m, quote(p[0]), p[1], lit(p[3])),
                    [r if r is not p else (p[0], m, p[2], p[3], p[4]) for r in P], C)
        if kind in ("pdelpor", "pupdpor"):
            p = self.pick(P)
            a = rng.randint(p[3] - 3, p[4])
            b = a + rng.randint(1, 10)
            match = lambda r, p=p: (r[0], r[1]) == (p[0], p[1])
            if kind == "pdelpor":
                return ("DELETE FROM parent FOR PORTION OF valid FROM %s TO %s WHERE code = %s AND n = %d"
                        % (lit(a), lit(b), quote(p[0]), p[1]), portion(P, match, a, b, None), C)
            name = self.name()
            return ("UPDATE parent FOR PORTION OF valid FROM %s TO %s SET name = %s WHERE code = %s AND n = %d"
                    % (lit(a), lit(b), quote(name), quote(p[0]), p[1]),
                    portion(P, match, a, b, lambda r, name=name: (r[0], r[1], name, r[3], r[4])), C)
        if kind == "pbad":
            p = self.pick(P)
            return ("UPDATE parent SET vt = %s WHERE code = %s AND n = %d AND vf = %s"
                    % (lit(p[3]), quote(p[0]), p[1], lit(p[3])),
                    [r if r is not p else (p[0], p[1], p[2], p[3], p[3]) for r in P], C)
        if kind == "cins" or not C:
            (code, n), (a, b) = self.covered_span()
            if rng.random() < 0.1:
                code = None
            vid = rng.randint(1, 6)
            row = (vid, code, n, a, b)
            return ("INSERT INTO child VALUES (%d, %s, %d, %s, %s)" % (vid, quote(code), n, lit(a), lit(b)), P, C + [row])
        c = self.pick(C)
        if kind == "cdel":
            return ("DELETE FROM child WHERE vid = %d AND vf = %s" % (c[0], lit(c[3])), P, [r for r in C if r is not c])
        if kind == "cper":
            a = max(0, c[3] + rng.randint(-6, 6))
            b = max(a + 1, c[4] + rng.randint(-6, 6))
            return ("UPDATE child SET vf = %s, vt = %s WHERE vid = %d AND vf = %s" % (lit(a), lit(b), c[0], lit(c[3])),
                    P, [r if r is not c else (c[0], c[1], c[2], a, b) for r in C])
        if kind == "ckey":
            code, n = self.key()
            return ("UPDATE child SET code = %s, n = %d WHERE vid = %d AND vf = %s" % (quote(code), n, c[0], lit(c[3])),
                    P, [r if r is not c else (c[0], code, n, c[3], c[4]) for r in C])
        a = rng.randint(c[3] - 3, c[4])
        b = a + rng.randint(1, 10)
        match = lambda r, c=c: r[0] == c[0]
        if kind == "cdelpor":
            return ("DELETE FROM child FOR PORTION OF valid FROM %s TO %s WHERE vid = %d" % (lit(a), lit(b), c[0]),
                    P, portion(C, match, a, b, None))
        code, n = self.key()
        return ("UPDATE child FOR PORTION OF valid FROM %s TO %s SET code = %s, n = %d WHERE vid = %d"
                % (lit(a), lit(b), quote(code), n, c[0]),
                P, portion(C, match, a, b, lambda r, code=code, n=n: (r[0], code, n, r[3], r[4])))


SCHEMA = [
    "CREATE TABLE parent (code TEXT, n INTEGER, name TEXT, vf DATE, vt DATE, PERIOD FOR valid (vf, vt), "
    "PRIMARY KEY (code, n, valid WITHOUT OVERLAPS))",
    "CREATE TABLE child (vid INTEGER, code TEXT, n INTEGER, vf DATE, vt DATE, PERIOD FOR valid (vf, vt), "
    "PRIMARY KEY (vid, valid WITHOUT OVERLAPS), "
    "CONSTRAINT child_fk FOREIGN KEY (code, n, PERIOD valid) REFERENCES parent (code, n, PERIOD valid) DEFERRABLE)",
]


def same_tables(db, model, what):
    key = lambda r: tuple((x is None, x if x is not None else 0) for x in r)
    parents = sorted(((r[0], r[1], r[2], day(r[3]), day(r[4])) for r in db.execute("SELECT * FROM parent")), key=key)
    children = sorted(((r[0], r[1], r[2], day(r[3]), day(r[4])) for r in db.execute("SELECT * FROM child")), key=key)
    check(parents == sorted(model.parents, key=key), "%s: parent %s != model %s" % (what, parents, sorted(model.parents, key=key)))
    check(children == sorted(model.children, key=key),
          "%s: child %s != model %s" % (what, children, sorted(model.children, key=key)))


def attempt(db, sql):
    try:
        db.execute(sql)
        return True, None
    except Exception as e:
        return False, e


def random_run(dsadb, seed, statements, work):
    rng = random.Random(seed)
    model = Model(rng)
    path = os.path.join(work, "live-%d" % seed)
    db = dsadb.connect(live=path)
    for sql in SCHEMA:
        db.execute(sql)
    accepted = refused = 0
    i = 0
    while i < statements:
        i += 1
        roll = rng.random()
        if roll < 0.08:
            # A transaction, its foreign key deferred to COMMIT half the time.
            deferred = rng.random() < 0.5
            before = (list(model.parents), list(model.children))
            db.execute("BEGIN")
            if deferred:
                db.execute("SET CONSTRAINTS ALL DEFERRED")
            for _ in range(rng.randint(2, 4)):
                sql, P, C = model.statement()
                expect = immediate_ok(P, C) and (deferred or fk_holds(P, C))
                ok, error = attempt(db, sql)
                check(ok == expect, "seed %d in transaction: %s -> %s, expected %s; state %s %s"
                      % (seed, sql, error, expect, model.parents, model.children))
                if ok:
                    model.parents, model.children = P, C
            if rng.random() < 0.2:
                db.execute("ROLLBACK")
                model.parents, model.children = before
            else:
                expect = fk_holds(model.parents, model.children)
                ok, error = attempt(db, "COMMIT")
                check(ok == expect, "seed %d: COMMIT -> %s, expected %s" % (seed, error, expect))
                if not ok:
                    model.parents, model.children = before
                    check(not db.in_transaction, "a failed COMMIT ends the transaction")
            same_tables(db, model, "seed %d after a transaction" % seed)
            continue
        if roll < 0.11:
            if rng.random() < 0.5:
                db.execute("CHECKPOINT")
            db.close()
            db = dsadb.connect(live=path)
            same_tables(db, model, "seed %d reopened" % seed)
            continue
        sql, P, C = model.statement()
        expect = immediate_ok(P, C) and fk_holds(P, C)
        ok, error = attempt(db, sql)
        check(ok == expect, "seed %d: %s -> %s, expected %s; state %s %s"
              % (seed, sql, error, expect, model.parents, model.children))
        if ok:
            model.parents, model.children = P, C
            accepted += 1
        else:
            refused += 1
        same_tables(db, model, "seed %d after %s" % (seed, sql))
    db.close()
    return accepted, refused


def fixed_cases(dsadb, work):
    db = dsadb.connect()
    q = db.execute
    q("CREATE TABLE p (id INTEGER, vf DATE, vt DATE, PERIOD FOR valid (vf, vt), PRIMARY KEY (id, valid WITHOUT OVERLAPS))")
    q("INSERT INTO p VALUES (1, %s, %s), (1, %s, %s), (2, %s, %s)" % (lit(0), lit(10), lit(10), lit(20), lit(5), lit(8)))
    q("CREATE TABLE c (cid INTEGER, pid INTEGER, vf DATE, vt DATE, PERIOD FOR valid (vf, vt))")
    q("INSERT INTO c VALUES (1, 1, %s, %s), (2, 2, %s, %s)" % (lit(3), lit(15), lit(5), lit(8)))
    # ALTER TABLE ... ADD checks the rows there.
    q("ALTER TABLE c ADD CONSTRAINT c_fk FOREIGN KEY (pid, PERIOD valid) REFERENCES p (id, PERIOD valid)")
    raises(lambda: q("INSERT INTO c VALUES (3, 2, %s, %s)" % (lit(4), lit(8))), ("foreign key",))
    q("ALTER TABLE c DROP CONSTRAINT c_fk")
    q("INSERT INTO c VALUES (3, 2, %s, %s)" % (lit(4), lit(8)))
    raises(lambda: q("ALTER TABLE c ADD CONSTRAINT c_fk FOREIGN KEY (pid, PERIOD valid) REFERENCES p (id, PERIOD valid)"),
           ("foreign key",))
    q("DELETE FROM c WHERE cid = 3")
    # Referencing the primary key without naming its columns.
    q("ALTER TABLE c ADD CONSTRAINT c_fk FOREIGN KEY (pid, PERIOD valid) REFERENCES p")
    texts = dict(q("SELECT conname, pg_get_constraintdef(oid) FROM pg_constraint WHERE conname IN ('c_fk', 'p_pkey')"))
    check(texts.get("c_fk") == "FOREIGN KEY (pid, PERIOD valid) REFERENCES p(id, PERIOD valid)", texts)
    check(texts.get("p_pkey") == "PRIMARY KEY (id, valid WITHOUT OVERLAPS)", texts)
    # The referenced key cannot go while the constraint uses it.
    raises(lambda: q("ALTER TABLE p DROP CONSTRAINT p_pkey"), ("referenced", "foreign key", "depend"))
    # A gap in the parent fails its delete; the deleted part of a parent
    # used by no child does not.
    raises(lambda: q("DELETE FROM p FOR PORTION OF valid FROM %s TO %s WHERE id = 1" % (lit(9), lit(11))),
           ("violates foreign key constraint",))
    q("DELETE FROM p FOR PORTION OF valid FROM %s TO %s WHERE id = 1" % (lit(16), lit(20)))
    check(sorted(q("SELECT vf, vt FROM p WHERE id = 1")) == [(str(BASE), "2020-01-11"), ("2020-01-11", "2020-01-17")],
          q("SELECT vf, vt FROM p WHERE id = 1"))
    # Refused forms.
    for sql, words in [
        ("CREATE TABLE r1 (x INTEGER, f DATE, t DATE, PERIOD FOR v (f, t), "
         "FOREIGN KEY (x, PERIOD v) REFERENCES p (id, PERIOD valid) ON DELETE CASCADE)", ("only no action",)),
        ("CREATE TABLE r2 (x INTEGER, f DATE, t DATE, PERIOD FOR v (f, t), "
         "FOREIGN KEY (x, PERIOD v) REFERENCES p (id))", ("both column lists",)),
        ("CREATE TABLE r3 (x INTEGER, f DATE, t DATE, PERIOD FOR v (f, t), "
         "FOREIGN KEY (x, PERIOD w) REFERENCES p (id, PERIOD valid))", ("table's period",)),
        ("CREATE TABLE r4 (x INTEGER, f DATE, t DATE, PERIOD FOR v (f, t), "
         "FOREIGN KEY (x, PERIOD v) REFERENCES p (id, PERIOD other))", ("referenced table's period",)),
        ("CREATE TABLE r5 (x INTEGER, f DATE, t DATE, PERIOD FOR v (f, t), "
         "FOREIGN KEY (PERIOD v) REFERENCES p (PERIOD valid))", ("another key column",)),
        ("CREATE TABLE r6 (x INTEGER, FOREIGN KEY (x, PERIOD v) REFERENCES p (id, PERIOD valid))", ("table's period",)),
        ("CREATE TABLE r7 (x INTEGER, f DATE, t DATE, PERIOD FOR v (f, t), "
         "FOREIGN KEY (x, PERIOD v) REFERENCES c (cid, PERIOD valid))", ("without overlaps",)),
        ("CREATE TABLE r8 (x INTEGER, f DATE, t DATE, PERIOD FOR v (f, t), "
         "FOREIGN KEY (x) REFERENCES p (id))", ("primary key or unique",)),
        ("CREATE TABLE r9 (x INTEGER, f DATE, t DATE, PERIOD FOR v (f, t), "
         "FOREIGN KEY (x, PERIOD v) REFERENCES p (id, PERIOD valid) ON UPDATE SET NULL)", ("only no action",)),
    ]:
        raises(lambda sql=sql: q(sql), words)
    # A column called period is still a column.
    q("CREATE TABLE plain (id INTEGER PRIMARY KEY, period INTEGER)")
    q("CREATE TABLE plain_ref (x INTEGER, period INTEGER, FOREIGN KEY (period) REFERENCES plain (id))")
    raises(lambda: q("INSERT INTO plain_ref VALUES (1, 5)"), ("foreign key",))
    # MATCH FULL: a key partly NULL is refused.
    q("CREATE TABLE p2 (a INTEGER, b INTEGER, vf DATE, vt DATE, PERIOD FOR valid (vf, vt), "
      "PRIMARY KEY (a, b, valid WITHOUT OVERLAPS))")
    q("CREATE TABLE c2 (a INTEGER, b INTEGER, vf DATE, vt DATE, PERIOD FOR valid (vf, vt), "
      "FOREIGN KEY (a, b, PERIOD valid) REFERENCES p2 (a, b, PERIOD valid) MATCH FULL)")
    raises(lambda: q("INSERT INTO c2 VALUES (1, NULL, %s, %s)" % (lit(0), lit(1))), ("match full",))
    q("INSERT INTO c2 VALUES (NULL, NULL, %s, %s)" % (lit(0), lit(1)))
    # A self-reference: a manager must be employed for the whole stint.
    q("CREATE TABLE emp (id INTEGER, mgr INTEGER, vf DATE, vt DATE, PERIOD FOR valid (vf, vt), "
      "PRIMARY KEY (id, valid WITHOUT OVERLAPS), FOREIGN KEY (mgr, PERIOD valid) REFERENCES emp (id, PERIOD valid))")
    q("INSERT INTO emp VALUES (1, NULL, %s, %s)" % (lit(0), lit(100)))
    q("INSERT INTO emp VALUES (2, 1, %s, %s)" % (lit(10), lit(50)))
    raises(lambda: q("INSERT INTO emp VALUES (3, 2, %s, %s)" % (lit(40), lit(60))), ("foreign key",))
    raises(lambda: q("UPDATE emp SET vt = %s WHERE id = 1" % lit(30)), ("violates foreign key constraint",))
    q("INSERT INTO emp VALUES (3, 2, %s, %s), (2, 1, %s, %s)" % (lit(40), lit(60), lit(50), lit(70)))
    # TIMESTAMP periods.
    q("CREATE TABLE tp (id INTEGER, s TIMESTAMP, e TIMESTAMP, PERIOD FOR t (s, e), PRIMARY KEY (id, t WITHOUT OVERLAPS))")
    q("CREATE TABLE tc (id INTEGER, s TIMESTAMP, e TIMESTAMP, PERIOD FOR t (s, e), "
      "FOREIGN KEY (id, PERIOD t) REFERENCES tp (id, PERIOD t))")
    q("INSERT INTO tp VALUES (1, TIMESTAMP '2020-01-01 00:00:00', TIMESTAMP '2020-01-01 12:00:00'), "
      "(1, TIMESTAMP '2020-01-01 12:00:00', TIMESTAMP '2020-01-02 00:00:00')")
    q("INSERT INTO tc VALUES (1, TIMESTAMP '2020-01-01 06:00:00', TIMESTAMP '2020-01-01 18:00:00')")
    raises(lambda: q("INSERT INTO tc VALUES (1, TIMESTAMP '2020-01-01 18:00:00', TIMESTAMP '2020-01-02 00:00:01')"),
           ("foreign key",))
    # A dump makes the constraint again, and it still holds.
    text = db.dump()
    check("FOREIGN KEY (\"pid\", PERIOD \"valid\") REFERENCES \"p\" (\"id\", PERIOD \"valid\")" in text, text[-1500:])
    db2 = dsadb.connect()
    for statement in text.split(";\n"):
        statement = "\n".join(line for line in statement.split("\n") if not line.startswith("--"))
        if statement.strip():
            db2.execute(statement)
    raises(lambda: db2.execute("INSERT INTO c VALUES (9, 2, %s, %s)" % (lit(4), lit(8))), ("foreign key",))
    raises(lambda: db2.execute("DELETE FROM emp WHERE id = 1"), ("violates foreign key constraint",))
    db2.close()
    db.close()


def evicted_rows(dsadb):
    """Rows the buffer pool moved out of memory are checked like the rest."""
    mb = 1 << 20
    db = dsadb.connect(memory_limit=16 * mb, buffer_pool=1 * mb)
    q = db.execute
    q("CREATE TABLE ep (id INTEGER, pad TEXT, vf DATE, vt DATE, PERIOD FOR valid (vf, vt), "
      "PRIMARY KEY (id, valid WITHOUT OVERLAPS))")
    q("CREATE TABLE ec (cid INTEGER, pid INTEGER, pad TEXT, vf DATE, vt DATE, PERIOD FOR valid (vf, vt))")
    # Each key: two parent rows meeting at day 10; each child spans both.
    for lo in range(1, 3001, 500):
        q("INSERT INTO ep SELECT value, repeat('p', 2000), %s, %s FROM generate_series(?, ?)" % (lit(0), lit(10)),
          (lo, lo + 499))
        q("INSERT INTO ep SELECT value, repeat('q', 2000), %s, %s FROM generate_series(?, ?)" % (lit(10), lit(30)),
          (lo, lo + 499))
        q("INSERT INTO ec SELECT value, value, repeat('c', 2000), %s, %s FROM generate_series(?, ?)" % (lit(5), lit(20)),
          (lo, lo + 499))
    evicted = q("SELECT rows_evicted FROM dsadb_buffer_pool")[0][0]
    check(evicted > 0, "rows left memory while loading")
    q("ALTER TABLE ec ADD CONSTRAINT ec_fk FOREIGN KEY (pid, PERIOD valid) REFERENCES ep (id, PERIOD valid)")
    raises(lambda: q("DELETE FROM ep WHERE id = 1234 AND vf = %s" % lit(10)), ("violates foreign key constraint",))
    raises(lambda: q("UPDATE ep SET vt = %s WHERE id = 77 AND vf = %s" % (lit(15), lit(10))),
           ("violates foreign key constraint",))
    q("UPDATE ep SET vt = %s WHERE id = 77 AND vf = %s" % (lit(25), lit(10)))
    raises(lambda: q("INSERT INTO ec VALUES (9001, 2999, 'x', %s, %s)" % (lit(25), lit(31))), ("foreign key",))
    q("INSERT INTO ec VALUES (9001, 2999, 'x', %s, %s)" % (lit(25), lit(30)))
    q("DELETE FROM ec WHERE cid = 1234")
    q("DELETE FROM ep WHERE id = 1234")
    check(q("SELECT count(*) FROM ep")[0][0] == 5998, "rows kept")
    db.close()


def main():
    dsadb = load(sys.argv[1])
    seed = int(sys.argv[2]) if len(sys.argv) > 2 else 1
    statements = int(sys.argv[3]) if len(sys.argv) > 3 else 400
    work = tempfile.mkdtemp(prefix="temporal-fk-")
    try:
        fixed_cases(dsadb, work)
        evicted_rows(dsadb)
        totals = [0, 0]
        for s in range(seed, seed + 3):
            a, r = random_run(dsadb, s, statements, work)
            totals[0] += a
            totals[1] += r
        check(totals[0] > statements // 3 and totals[1] > statements // 10, "too few of one kind: %s" % totals)
    finally:
        shutil.rmtree(work, ignore_errors=True)
    print("temporal foreign keys: %d checks, %d accepted and %d refused statements" % (CHECKS[0], totals[0], totals[1]))


if __name__ == "__main__":
    main()
