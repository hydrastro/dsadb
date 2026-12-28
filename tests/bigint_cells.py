#!/usr/bin/env python3
"""BIGINT cells, as rows keep them, against Python's integers.

Random values at the ends of the range, around 10^18 (where a copy of one
stops being a plain copy) and NULLs go through INSERT, an upsert, UPDATE
of the keys and of other columns (the same value too, which leaves an
index's entry where it is), copies between columns and DELETE, in a
table whose PRIMARY KEY, UNIQUE key and two indexes (one of two columns,
with its ordered view) are all BIGINTs. After each round every row, each
key's and value's lookup, a range and a prefix's count are compared, and
again from the live directory reopened.

    python3 tests/bigint_cells.py MODULE [SEEDS]
"""
import importlib.util
import random
import sys
import tempfile

EDGES = [0, 1, -1, 99, -99, 100, 10 ** 17, 10 ** 18 - 1, -(10 ** 18 - 1), 10 ** 18, -10 ** 18, 10 ** 18 + 1,
         -(10 ** 18 + 1), 2 ** 31, -2 ** 31 - 1, 2 ** 62, -2 ** 62, 2 ** 63 - 1, -2 ** 63, -2 ** 63 + 1,
         123456789012345678, -987654321098765432]
CHECKS = [0]


def load_module(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def check(got, want, context):
    CHECKS[0] += 1
    if got != want:
        raise AssertionError("%s: got %r, want %r" % (context, got, want))


def value(rng, nulls=True):
    r = rng.random()
    if nulls and r < 0.15:
        return None
    if r < 0.55:
        return rng.choice(EDGES)
    return rng.randrange(-2 ** 63, 2 ** 63)


def fails(dsadb, db, sql, args):
    try:
        db.execute(sql, args)
    except dsadb.Error:
        return True
    return False


def compare(db, model, rng, context):
    rows = sorted((i,) + tuple(r) for i, r in model.items())
    check(db.execute("SELECT id, k, v, w FROM b ORDER BY id"), rows, context + ": rows")
    probes = [rng.choice(rows) for _ in range(min(len(rows), 6))]
    for row in probes:
        i, k, v, w = row
        check(db.execute("SELECT id, k, v, w FROM b WHERE id = ?", (i,)), [row], context + ": id")
        if k is not None:
            check(db.execute("SELECT id FROM b WHERE k = ?", (k,)), [(i,)], context + ": k")
        if v is not None:
            want = sorted((j,) for j, r in model.items() if r[1] == v)
            check(sorted(db.execute("SELECT id FROM b WHERE v = ?", (v,))), want, context + ": v")
            if w is not None:
                n = sum(1 for r in model.values() if r[1] == v and r[2] is not None and r[2] >= w)
                check(db.execute("SELECT count(*) FROM b WHERE v = ? AND w >= ?", (v, w)), [(n,)],
                      context + ": prefix")
    lo, hi = sorted((value(rng, False), value(rng, False)))
    want = sorted((r[1], i) for i, r in model.items() if r[1] is not None and lo <= r[1] <= hi)
    check(db.execute("SELECT v, id FROM b WHERE v BETWEEN ? AND ? ORDER BY v, id", (lo, hi)), want,
          context + ": range")
    want = sum(r[1] for r in model.values() if r[1] is not None)
    got = db.execute("SELECT sum(CAST(v AS DECIMAL(38, 0))) FROM b")[0][0]
    check(int(got) if got is not None else 0, want, context + ": sum")


def round_of(dsadb, db, model, rng, steps):
    for _ in range(steps):
        op = rng.choice(["insert", "insert", "upsert", "copy", "same", "key", "id", "set", "delete"])
        ids = list(model)
        if op == "insert" or not ids:
            i, k, v, w = value(rng, False), value(rng), value(rng), value(rng)
            refused = i in model or (k is not None and any(r[0] == k for r in model.values()))
            check(fails(dsadb, db, "INSERT INTO b VALUES (?, ?, ?, ?)", (i, k, v, w)), refused, "insert")
            if not refused:
                model[i] = [k, v, w]
            continue
        i = rng.choice(ids)
        if op == "upsert":
            w = value(rng)
            db.execute("INSERT INTO b VALUES (?, NULL, NULL, ?) ON CONFLICT (id) DO UPDATE SET w = excluded.w",
                       (i, w))
            model[i][2] = w
        elif op == "copy":
            db.execute("UPDATE b SET w = v WHERE id = ?", (i,))
            model[i][2] = model[i][1]
        elif op == "same":
            db.execute("UPDATE b SET v = v, k = k WHERE id = ?", (i,))
        elif op == "key":
            k = rng.choice([model[i][0], value(rng)])
            refused = k is not None and any(r[0] == k for j, r in model.items() if j != i)
            check(fails(dsadb, db, "UPDATE b SET k = ? WHERE id = ?", (k, i)), refused, "key")
            if not refused:
                model[i][0] = k
        elif op == "id":
            j = rng.choice([i, value(rng, False)])
            refused = j != i and j in model
            check(fails(dsadb, db, "UPDATE b SET id = ? WHERE id = ?", (j, i)), refused, "id")
            if not refused:
                model[j] = model.pop(i)
        elif op == "set":
            v = value(rng)
            db.execute("UPDATE b SET v = ?, w = w WHERE id = ?", (v, i))
            model[i][1] = v
        else:
            db.execute("DELETE FROM b WHERE id = ?", (i,))
            del model[i]


def main(module_path, seeds):
    dsadb = load_module(module_path)
    for seed in range(seeds):
        rng = random.Random(20261228 + seed)
        model = {}
        with tempfile.TemporaryDirectory() as root:
            live = root + "/live"
            with dsadb.connect(live=live) as db:
                db.execute("CREATE TABLE b (id BIGINT PRIMARY KEY, k BIGINT UNIQUE, v BIGINT, w BIGINT)")
                db.execute("CREATE INDEX b_v ON b (v)")
                db.execute("CREATE INDEX b_vw ON b (v, w)")
                for r in range(8):
                    round_of(dsadb, db, model, rng, 100)
                    compare(db, model, rng, "seed %d round %d" % (seed, r))
            with dsadb.connect(live=live) as db:
                compare(db, model, rng, "seed %d reopened" % seed)
                round_of(dsadb, db, model, rng, 40)
                compare(db, model, rng, "seed %d reopened and written" % seed)
    print("BIGINT cells: %d checks passed" % CHECKS[0])


if __name__ == "__main__":
    main(sys.argv[1], int(sys.argv[2]) if len(sys.argv) > 2 else 20)
