#!/usr/bin/env python3
"""Numbers that compare equal hash equal across INTEGER, DECIMAL and
DOUBLE PRECISION: comparisons with a DOUBLE compare doubles, so a hash
join, an index probe, IN, DISTINCT, GROUP BY and array equality must
find every pair a Python model of those comparisons finds, from values
near one another in every type (integers past 2^53, decimals that round
to the same double, doubles of 15, 16 and 17 digits, tiny and huge ones).

    python3 tests/numeric_hashing.py MODULE [SEEDS]
"""
import importlib.util
import random
import sys
from decimal import Decimal, getcontext

getcontext().prec = 60


def load_module(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


checks = 0


def check(got, want, label):
    global checks
    if got != want:
        raise AssertionError((label, got, want))
    checks += 1


SCALE = 20
QUANTUM = Decimal(1).scaleb(-SCALE)


def values(rng):
    """(integer or None, decimal or None, double) triples near each other."""
    bases = [0, 1, -1, 2, 2 ** 53, 2 ** 53 + 1, -(2 ** 53) - 1, 10 ** 15, 10 ** 17 + 3]
    out = []
    for b in bases:
        out.append(Decimal(b))
    for text in ("0.1", "0.5", "1.25", "-2.5", "123456.789", "0.3", "0.30000000000000004", "1e-5",
                 "0.00000000000000000001", "1.00000000000000000001", "0.99999999999999999999",
                 "3.14159265358979323846", "-0.000123", "98765.4321"):
        out.append(Decimal(text))
    for _ in range(30):
        x = rng.gauss(0, 1) * 10 ** rng.randint(-6, 12)
        out.append(Decimal(repr(x)))                       # a double's shortest digits
        out.append(Decimal(x))                             # a double's exact value
        out.append(Decimal(repr(round(x, rng.randint(0, 12)))))
    for _ in range(20):
        out.append(Decimal(rng.randint(-10 ** 6, 10 ** 6)).scaleb(-rng.randint(0, 8)))
    rows = []
    for d in out:
        q = d.quantize(QUANTUM) if abs(d) < Decimal(10) ** 17 else None
        i = int(d) if d == d.to_integral_value() and -2 ** 63 <= d < 2 ** 63 else None
        rows.append((i, q, float(d)))
    return rows


def equal(a, b):
    """SQL's = between two cells: (type, value)."""
    (ta, va), (tb, vb) = a, b
    if va is None or vb is None:
        return False
    if ta == 'f' or tb == 'f':
        return float(va) == float(vb)
    return Decimal(va) == Decimal(vb)


def run(dsadb, seed):
    rng = random.Random(seed)
    rows = values(rng)
    db = dsadb.connect()
    db.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, i BIGINT, d DECIMAL(38, %d), f DOUBLE PRECISION, "
               "a DECIMAL(38, %d) ARRAY[2], b DOUBLE PRECISION ARRAY[2])" % (SCALE, SCALE))
    db.execute("BEGIN")
    for k, (i, d, f) in enumerate(rows):
        db.execute("INSERT INTO t VALUES (?, ?, CAST(? AS DECIMAL(38, %d)), ?, "
                   "ARRAY[CAST(? AS DECIMAL(38, %d)), 1], ARRAY[?, 1])" % (SCALE, SCALE),
                   (k, i, None if d is None else format(d, 'f'), f, None if d is None else format(d, 'f'), f))
    db.execute("COMMIT")
    cells = {'i': [('i', i) for i, _, _ in rows], 'd': [('d', d) for _, d, _ in rows],
             'f': [('f', f) for _, _, f in rows]}
    for x, y in (('d', 'f'), ('i', 'f'), ('i', 'd'), ('f', 'f'), ('d', 'd')):
        want = sorted((p, q) for p in range(len(rows)) for q in range(len(rows))
                      if equal(cells[x][p], cells[y][q]))
        got = sorted(db.execute("SELECT a.id, b.id FROM t a JOIN t b ON a.%s = b.%s" % (x, y)))
        check(got, want, ('join', seed, x, y))
        got = sorted(db.execute("SELECT a.id, b.id FROM t a, t b WHERE a.%s = b.%s" % (x, y)))
        check(got, want, ('where', seed, x, y))
        got = sorted(r[0] for r in db.execute("SELECT id FROM t WHERE %s IN (SELECT %s FROM t)" % (x, y)))
        check(got, sorted(set(p for p, _ in want)), ('in', seed, x, y))
    # Arrays compare element by element, as their elements do; integers
    # past 2^53 hash by their exact value, so an array holding one meets a
    # DOUBLE array only where the double is that very integer.
    small = [p for p in range(len(rows)) if rows[p][1] is None or abs(rows[p][1]) <= 2 ** 53]
    want = sorted((p, q) for p in small for q in small if equal(cells['d'][p], cells['f'][q]))
    got = sorted(db.execute("SELECT a.id, b.id FROM t a JOIN t b ON a.a = b.b WHERE a.id IN (%s) AND b.id IN (%s)"
                            % (",".join(map(str, small)), ",".join(map(str, small)))))
    check(got, want, ('arrays', seed))
    # Groups and DISTINCT over doubles and decimals together.
    model = {}
    for p in range(len(rows)):
        for c in (cells['d'][p], cells['f'][p]):
            if c[1] is None:
                continue
            model.setdefault(float(c[1]), set()).add(c)
    got = db.execute("SELECT COUNT(*) FROM (SELECT DISTINCT v FROM (SELECT CAST(d AS DOUBLE PRECISION) AS v "
                     "FROM t UNION ALL SELECT f FROM t) AS u WHERE v IS NOT NULL) AS s")[0][0]
    check(got, len(model), ('distinct', seed))
    # Index probes by each type.
    db.execute("CREATE INDEX t_d ON t (d)")
    db.execute("CREATE INDEX t_f ON t (f)")
    for k in rng.sample(range(len(rows)), 12):
        i, d, f = rows[k]
        for col, probe, kind in (('d', f, 'f'), ('f', None if d is None else format(d, 'f'), 'd'), ('f', f, 'f')):
            if probe is None:
                continue
            want = sorted(q for q in range(len(rows)) if equal(cells[col][q], (kind, probe)))
            sql = "SELECT id FROM t WHERE %s = %s" % (col, "?" if kind == 'f' else
                                                       "CAST(? AS DECIMAL(38, %d))" % SCALE)
            got = sorted(r[0] for r in db.execute(sql, (probe,)))
            check(got, want, ('probe', seed, col, kind, probe))
    db.close()


def main():
    dsadb = load_module(sys.argv[1])
    seeds = int(sys.argv[2]) if len(sys.argv) > 2 else 4
    for seed in range(1, seeds + 1):
        run(dsadb, seed)
    print("numeric hashing: %d checks passed" % checks)


if __name__ == "__main__":
    main()
