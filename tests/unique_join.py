#!/usr/bin/env python3
"""Joins that probe a composite UNIQUE key's map.

An equality on every column of a table's composite primary key or UNIQUE
constraint makes the join probe that key's map per row before it
("JOIN USING UNIQUE KEY") instead of hashing the table. For random tables
and random inputs (NULLs, other numeric types, case under a NOCASE key,
computed keys, extra ON conditions), every INNER, LEFT, EXISTS, NOT
EXISTS and MERGE must give what the same statement gives against a copy
of the table without the key, which hashes or scans.

Usage: unique_join.py DSADB_MODULE.so [SEED]
"""
import importlib.util
import random
import sys

CHECKS = [0]


def load(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def check(ok, what):
    CHECKS[0] += 1
    assert ok, what


def literal(v):
    if v is None:
        return "NULL"
    if isinstance(v, str):
        return "'" + v.replace("'", "''") + "'"
    return str(v)


def main():
    dsadb = load(sys.argv[1])
    seed = int(sys.argv[2]) if len(sys.argv) > 2 else 7
    rng = random.Random(seed)
    db = dsadb.connect()
    db.execute("CREATE TABLE r (a INTEGER, b VARCHAR(10), x INTEGER, PRIMARY KEY (a, b))")
    db.execute("CREATE TABLE r_plain (a INTEGER, b VARCHAR(10), x INTEGER)")
    db.execute("CREATE TABLE q (a BIGINT, b VARCHAR(10) COLLATE NOCASE, x INTEGER, UNIQUE (b, a))")
    db.execute("CREATE TABLE q_plain (a BIGINT, b VARCHAR(10) COLLATE NOCASE, x INTEGER)")
    db.execute("CREATE TABLE n (a INTEGER, b INTEGER, x INTEGER, PRIMARY KEY (b, a))")
    db.execute("CREATE TABLE n_plain (a INTEGER, b INTEGER, x INTEGER)")
    seen = set()
    for _ in range(150):
        a, b, x = rng.randint(0, 9), rng.randint(0, 9), rng.randint(0, 9)
        if (a, b) in seen:
            continue
        seen.add((a, b))
        db.execute("INSERT INTO n VALUES (?, ?, ?)", (a, b, x))
        db.execute("INSERT INTO n_plain VALUES (?, ?, ?)", (a, b, x))
    words = ["ab", "AB", "cd", "Cd", "e", "", "zz"]
    seen = set()
    for _ in range(300):
        a, b, x = rng.randint(-5, 20), rng.choice(words), rng.randint(0, 9)
        if (a, b) in seen:
            continue
        seen.add((a, b))
        db.execute("INSERT INTO r VALUES (?, ?, ?)", (a, b, x))
        db.execute("INSERT INTO r_plain VALUES (?, ?, ?)", (a, b, x))
    seen = set()
    for _ in range(200):
        a, b, x = rng.randint(-5, 20), rng.choice(words), rng.randint(0, 9)
        if (a, b.lower()) in seen:
            continue
        seen.add((a, b.lower()))
        db.execute("INSERT INTO q VALUES (?, ?, ?)", (a, b, x))
        db.execute("INSERT INTO q_plain VALUES (?, ?, ?)", (a, b, x))
    for name, kind in (("r", "INNER"), ("r", "LEFT"), ("q", "INNER"), ("q", "LEFT")):
        plan = db.execute("EXPLAIN SELECT * FROM (VALUES (1, 'ab')) AS s(a, b) %s JOIN %s ON %s.a = s.a AND "
                          "%s.b = s.b" % (kind, name, name, name))[0][0]
        check("USING UNIQUE KEY" in plan, ("the probe is planned", name, kind, plan))
    # The probe reads one row: a scan would read them all.
    for name, values in (("r", "(1, 'ab')"), ("q", "(1, 'ab')"), ("n", "(1, 2)")):
        got = db.execute("EXPLAIN ANALYZE SELECT * FROM (VALUES %s) AS s(a, b) JOIN %s ON %s.a = s.a AND %s.b = s.b"
                         % (values, name, name, name))
        check(got and got[0][7] <= 1, ("one candidate per probe", name, got))
    # Two INTEGER columns: values in the wrong order would find other rows.
    for trial in range(150):
        rows = [(rng.randint(-1, 10), rng.randint(-1, 10)) for _ in range(rng.randint(1, 6))]
        values = ", ".join("(%d, %d)" % r for r in rows)
        for kind in ("INNER", "LEFT"):
            outs = [sorted(db.execute("SELECT s.a, s.b, {t}.x FROM (VALUES %s) AS s(a, b) %s JOIN {t} ON {t}.a = s.a "
                                      "AND {t}.b = s.b".format(t=t) % (values, kind)), key=repr)
                    for t in ("n", "n_plain")]
            check(outs[0] == outs[1], ("integer key", kind, values, outs))
    numbers = [lambda v: str(v), lambda v: "CAST(%d AS BIGINT)" % v, lambda v: "%d.0" % v,
               lambda v: "CAST(%d AS DOUBLE PRECISION)" % v, lambda v: "%d.5" % v]
    for trial in range(250):
        rows = []
        for _ in range(rng.randint(0, 6)):
            a = None if rng.random() < 0.1 else rng.randint(-6, 21)
            b = None if rng.random() < 0.1 else rng.choice(words + ["AB", "x"])
            rows.append((a, b))
        if not rows:
            rows = [(1, "ab")]
        spell = rng.choice(numbers)
        values = ", ".join("(%s, %s)" % ("NULL" if a is None else spell(a), literal(b)) for a, b in rows)
        source = "(VALUES %s) AS s(a, b)" % values
        target = rng.choice(["r", "q"])
        key_a = rng.choice(["s.a", "s.a + 0", "s.a * 1"])
        extra = rng.choice(["", " AND {t}.x > 4", " AND {t}.x <> s.a"])
        for kind in ("INNER", "LEFT"):
            outs = []
            for t in (target, target + "_plain"):
                q = ("SELECT s.a, s.b, {t}.a, {t}.b, {t}.x FROM %s %s JOIN {t} ON {t}.a = %s AND {t}.b = s.b%s"
                     % (source, kind, key_a, extra)).format(t=t)
                outs.append(sorted(db.execute(q), key=repr))
            check(outs[0] == outs[1], ("join", kind, target, values, key_a, extra, outs))
        for negate in ("", "NOT "):
            outs = []
            for t in (target, target + "_plain"):
                q = ("SELECT s.a, s.b FROM %s WHERE %sEXISTS (SELECT 1 FROM {t} WHERE {t}.a = %s AND {t}.b = s.b%s)"
                     % (source, negate, key_a, extra)).format(t=t)
                outs.append(sorted(db.execute(q), key=repr))
            check(outs[0] == outs[1], ("exists", negate, target, values, outs))
    # MERGE matches by the key's map, row for row as without it.
    for trial in range(60):
        rows = {}
        for _ in range(rng.randint(1, 5)):
            rows[(rng.randint(-6, 21), rng.choice(words))] = rng.randint(0, 9)
        values = ", ".join("(%d, %s, %d)" % (a, literal(b), x) for (a, b), x in rows.items())
        for t in ("r", "r_plain"):
            if t == "r":
                db.execute("MERGE INTO r USING (VALUES %s) AS s(a, b, x) ON r.a = s.a AND r.b = s.b WHEN MATCHED "
                           "THEN UPDATE SET x = r.x + s.x WHEN NOT MATCHED THEN INSERT VALUES (s.a, s.b, s.x)" % values)
            else:
                # The same by hand: update the matches, insert the rest.
                for (a, b), x in rows.items():
                    got = db.execute("SELECT count(*) FROM r_plain WHERE a = ? AND b = ?", (a, b))[0][0]
                    if got:
                        db.execute("UPDATE r_plain SET x = x + ? WHERE a = ? AND b = ?", (x, a, b))
                    else:
                        db.execute("INSERT INTO r_plain VALUES (?, ?, ?)", (a, b, x))
        check(db.execute("SELECT a, b, x FROM r ORDER BY a, b") == db.execute("SELECT a, b, x FROM r_plain ORDER BY a, b"),
              ("merge", values))
    db.close()
    print("unique-key joins: %d checks passed" % CHECKS[0])


if __name__ == "__main__":
    main()
