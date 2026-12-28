#!/usr/bin/env python3
"""Exact keys compared with DOUBLE PRECISION values.

An exact number (INTEGER, BIGINT, DECIMAL) compared with a DOUBLE is read
as a DOUBLE, as PostgreSQL reads it: 3 = 3e0 holds, 3 = 3.5e0 does not,
and from 2^53 on neighbouring integers round to one double, so
9007199254740993 = 9007199254740992e0 holds. Every access path must agree
with that predicate: primary-key lookups by literal and by parameter,
IN lists, counts and sums of the rows a key list, an array (= ANY) or an
OR of keys finds,
an OFFSET past them, UPDATE and DELETE by key, primary-key joins probed by DOUBLE
values, hash joins of an exact column with a DOUBLE one, USING, NATURAL,
LEFT and semi joins. Each query is answered by a model in Python
(float(k) == x rounds as binary64 does) and run on resident tables, on
a live directory reopened, and on an indexed snapshot read in place.

Usage: mixed_keys.py DSADB_MODULE.so [SEED] [QUERIES]
"""
import importlib.util
import os
import random
import shutil
import sys
import tempfile

CHECKS = [0]
LIMIT = 2 ** 53
EDGES = [0, 1, -1, 3, 4, 7, LIMIT - 1, LIMIT, LIMIT + 1, LIMIT + 2, LIMIT + 3, -LIMIT, -LIMIT - 1,
         -LIMIT - 2, 2 ** 62, 2 ** 62 + 1, 2 ** 63 - 1, -2 ** 63, 2 ** 63 - 512, 2 ** 63 - 513,
         2 ** 31 - 1, -2 ** 31, 2 ** 31, 123456789012]


def load(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def check(ok, what):
    CHECKS[0] += 1
    assert ok, what


def literal(x):
    """A DOUBLE literal that reads back as x exactly."""
    text = repr(float(x))
    return text if "e" in text or "inf" in text else text + "e0"


class Model:
    def __init__(self, rng):
        self.rng = rng
        keys = set(rng.sample(EDGES, rng.randint(6, len(EDGES))))
        while len(keys) < 30:
            keys.add(rng.randint(-50, 50))
        self.p = sorted(keys)
        self.q = sorted(k for k in keys if -2 ** 31 <= k < 2 ** 31)
        doubles = [float(k) for k in rng.sample(sorted(keys), 10)]
        doubles += [rng.randint(-50, 50) + rng.choice([0.0, 0.5, 0.25]) for _ in range(10)]
        doubles += [float(LIMIT), float(2 ** 63), -float(2 ** 63), 1e300, -0.0]
        self.d = [(i, x) for i, x in enumerate(doubles, 1)]
        self.e = [(i, k) for i, k in enumerate(rng.sample(sorted(keys), 15), 1)]

    def sql(self):
        out = ["CREATE TABLE p (k BIGINT PRIMARY KEY, v BIGINT)",
               "CREATE TABLE q (k INTEGER PRIMARY KEY, v BIGINT)",
               "CREATE TABLE d (id INTEGER PRIMARY KEY, x DOUBLE PRECISION)",
               "CREATE TABLE e (id INTEGER PRIMARY KEY, k BIGINT)",
               "CREATE TABLE u (k BIGINT, v BIGINT, UNIQUE (k))",
               "CREATE TABLE n (k BIGINT, w DOUBLE PRECISION)"]
        out.append("INSERT INTO p VALUES %s" % ", ".join("(%d, %d)" % (k, i) for i, k in enumerate(self.p)))
        out.append("INSERT INTO q VALUES %s" % ", ".join("(%d, %d)" % (k, i) for i, k in enumerate(self.q)))
        out.append("INSERT INTO u VALUES %s" % ", ".join("(%d, %d)" % (k, i) for i, k in enumerate(self.p)))
        out.append("INSERT INTO d VALUES %s" % ", ".join("(%d, %s)" % (i, literal(x)) for i, x in self.d))
        out.append("INSERT INTO e VALUES %s" % ", ".join("(%d, %d)" % (i, k) for i, k in self.e))
        out.append("INSERT INTO n VALUES %s" % ", ".join("(%d, %s)" % (k, literal(x))
                                                         for (_, k), (_, x) in zip(self.e, self.d)))
        return out


def equal(k, x):
    return float(k) == x


def queries(model, rng):
    """(text, parameters, expected rows) of one random query."""
    xs = [x for _, x in model.d] + [float(k) for k in model.p]
    x = rng.choice(xs)
    kind = rng.choice(["point", "param", "cast", "in", "pjoin", "qjoin", "hash", "using", "natural", "left",
                       "semi", "unique", "anti", "count", "offset"])
    if kind in ("point", "param", "cast"):
        table = rng.choice(["p", "q"])
        keys = model.p if table == "p" else model.q
        want = sorted((i,) for i, k in enumerate(keys) if equal(k, x))
        # Without ORDER BY a key's lookup runs on its single-row executor.
        order = rng.choice([" ORDER BY v", ""])
        if kind == "point":
            return "SELECT v FROM %s WHERE k = %s%s" % (table, literal(x), order), None, want
        if kind == "cast":
            return ("SELECT v FROM %s WHERE CAST('%r' AS DOUBLE PRECISION) = k%s" % (table, x, order), None, want)
        return "SELECT v FROM %s WHERE k = ?%s" % (table, order), (x,), want
    if kind == "in":
        values = [rng.choice(xs) for _ in range(rng.randint(1, 4))]
        want = sorted((i,) for i, k in enumerate(model.p) if any(equal(k, v) for v in values))
        # Some computed, which the key list evaluates once a run.
        items = [rng.choice([literal(v), "CAST('%r' AS DOUBLE PRECISION)" % v, "(%s + 0e0)" % literal(v)])
                 for v in values]
        return ("SELECT v FROM p WHERE k IN (%s) ORDER BY v" % ", ".join(items), None, want)
    if kind in ("count", "offset"):
        # Parameters: a DOUBLE several keys round to makes the probe read
        # every row, which the count and the OFFSET must see too.
        values = [rng.choice(xs) for _ in range(rng.randint(1, 3))]
        form = rng.choice(["eq", "in", "or", "any"]) if kind == "count" else rng.choice(["in", "any"])
        if form == "eq":
            values = values[:1]
        hits = [i for i, k in enumerate(model.p) if any(equal(k, v) for v in values)]
        where = " OR ".join("k = ?" for _ in values) if form == "or" else "k = ANY (?)" if form == "any" else \
            "k IN (%s)" % ", ".join("?" for _ in values)
        # = ANY takes the values as one array of DOUBLEs.
        params = (values,) if form == "any" else tuple(values)
        if kind == "offset":
            return ("SELECT count(*) FROM (SELECT v FROM p WHERE %s OFFSET 1) AS z" % where, params,
                    [(max(0, len(hits) - 1),)])
        return ("SELECT count(*), sum(v), max(v) FROM p WHERE %s" % where, params,
                [(len(hits), sum(hits) if hits else None, max(hits) if hits else None)])
    if kind in ("pjoin", "qjoin"):
        table = "p" if kind == "pjoin" else "q"
        keys = model.p if table == "p" else model.q
        want = sorted((i, v) for i, xv in model.d for v, k in enumerate(keys) if equal(k, xv))
        return ("SELECT d.id, t.v FROM d JOIN %s t ON t.k = d.x ORDER BY 1, 2" % table, None, want)
    if kind == "hash":
        want = sorted((i, j) for i, k in model.e for j, xv in model.d if equal(k, xv))
        return "SELECT e.id, d.id FROM e JOIN d ON e.k = d.x ORDER BY 1, 2", None, want
    if kind == "using":
        want = sorted((i, j) for (i, k), (j, w) in [((i, k), (j, w)) for i, k in model.e
                                                        for j, w in model.d] if equal(k, w))
        return ("SELECT e.id, n2.id FROM e JOIN (SELECT id, x AS k FROM d) AS n2 USING (k) ORDER BY 1, 2",
                None, want)
    if kind == "natural":
        want = sorted((i, j) for i, k in model.e for j, w in model.d if equal(k, w))
        return ("SELECT a.id, b.j FROM (SELECT id, k FROM e) AS a NATURAL JOIN (SELECT id AS j, x AS k FROM d) "
                "AS b ORDER BY 1, 2", None, want)
    if kind == "left":
        want = []
        for i, k in model.e:
            hits = [j for j, w in model.d if equal(k, w)]
            want += [(i, j) for j in hits] or [(i, None)]
        return "SELECT e.id, d.id FROM e LEFT JOIN d ON e.k = d.x ORDER BY 1, 2", None, sorted(
            want, key=lambda r: (r[0], r[1] is None, r[1] or 0))
    if kind == "semi":
        want = sorted((i,) for i, k in model.e if any(equal(k, w) for _, w in model.d))
        return "SELECT id FROM e WHERE k IN (SELECT x FROM d) ORDER BY 1", None, want
    if kind == "anti":
        want = sorted((i,) for i, k in model.e if not any(equal(k, w) for _, w in model.d))
        return ("SELECT id FROM e WHERE NOT EXISTS (SELECT 1 FROM d WHERE d.x = e.k) ORDER BY 1", None, want)
    want = sorted((i, v) for i, w in model.d for v, k in enumerate(model.p) if equal(k, w))
    return "SELECT d.id, u.v FROM d JOIN u ON u.k = d.x ORDER BY 1, 2", None, want


def run(db, model, rng, count, where):
    for _ in range(count):
        text, params, want = queries(model, rng)
        try:
            got = db.execute(text, params) if params else db.execute(text)
        except Exception as ex:
            raise AssertionError((where, text, params, str(ex)))
        if "ORDER BY" not in text:
            got = sorted(got)
        check(got == want, (where, text, params, got[:8], want[:8]))


def writes(dsadb, model, rng):
    """UPDATE and DELETE by a DOUBLE key change exactly the rows = finds."""
    db = dsadb.connect()
    for s in model.sql():
        db.execute(s)
    for _ in range(20):
        x = rng.choice([float(k) for k in model.p] + [x for _, x in model.d])
        hit = [k for k in model.p if equal(k, x)]
        db.execute("BEGIN")
        db.execute("UPDATE p SET v = -1 WHERE k = %s" % literal(x))
        check(sorted(k for k, v in db.execute("SELECT k, v FROM p") if v == -1) == hit, ("UPDATE", x))
        db.execute("DELETE FROM p WHERE k = ?", (x,))
        check(sorted(k for (k,) in db.execute("SELECT k FROM p")) == [k for k in model.p if k not in hit],
              ("DELETE", x))
        db.execute("ROLLBACK")
    db.close()


def main():
    dsadb = load(sys.argv[1])
    seed = int(sys.argv[2]) if len(sys.argv) > 2 else 1
    count = int(sys.argv[3]) if len(sys.argv) > 3 else 120
    rng = random.Random(seed)
    work = tempfile.mkdtemp(prefix="dsadb-mixed-")
    try:
        for round_ in range(4):
            model = Model(rng)
            db = dsadb.connect()
            for s in model.sql():
                db.execute(s)
            run(db, model, rng, count, "resident")
            db.close()
            folder = os.path.join(work, "live%d" % round_)
            db = dsadb.connect(live=folder)
            for s in model.sql():
                db.execute(s)
            db.vacuum_indexed()
            db.close()
            with dsadb.connect(live=folder) as live:
                run(live, model, rng, count // 2, "live")
            with dsadb.connect(live=folder, reader=True) as reader:
                run(reader, model, rng, count // 2, "indexed snapshot")
            with dsadb.connect(live=folder, paged_write=True, write_memory=32) as paged:
                run(paged, model, rng, count // 2, "paged writer")
            writes(dsadb, model, rng)
    finally:
        shutil.rmtree(work, ignore_errors=True)
    print("mixed exact and DOUBLE keys: %d checks" % CHECKS[0])


if __name__ == "__main__":
    main()
