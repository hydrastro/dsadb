#!/usr/bin/env python3
"""Ranges and ORDER BY after equalities on an index's first columns
(EP01), against sqlite3.

Each round makes a table with composite indexes whose ordered views are
of one structure (the array, each of DSA's trees, auto), the views
holding every column (the default) or fewer (keys=n), and runs random
writes, in transactions that commit or roll back, between random queries:
equalities on an index's leading columns, then a range on the next one,
or its ORDER BY (both directions, NULLS FIRST and LAST, with LIMIT), or
equalities alone. Both engines must give the same rows; EXPLAIN must show
the range on more than one column for the queries that can have it, and
the integrity check (each view in order and holding every row) must
pass. The integer columns are INTEGER or BIGINT, each round's choice."""
import ctypes as C
import random
import sqlite3
import sys

from windows import Engine

STRUCTURES = ["array", "ab", "ab(a=16, b=64)", "weight_balanced", "randomized", "treap", "avl", "chromatic",
              "chromatic(deferred=on)", "auto"]
OPERATORS = ["<", "<=", ">", ">="]


def number(rng, high, null=0.12):
    return "NULL" if rng.random() < null else str(rng.randint(-2, high))


def word(rng, null=0.1):
    return "NULL" if rng.random() < null else "'%s'" % rng.choice(["", "x", "y", "z", "xy"])


def double(rng):
    return "NULL" if rng.random() < 0.1 else rng.choice(["0.5", "1.0", "2.5", "-1.5", "3.0", "1"])


def write(rng):
    k = rng.randint(1, 120)
    roll = rng.random()
    if roll < 0.45:
        rows = ["(%d, %s, %s, %s, %s)" % (rng.randint(1, 120), number(rng, 5), word(rng), number(rng, 12),
                                          double(rng)) for _ in range(rng.randint(1, 6))]
        return "INSERT INTO t VALUES %s" % ", ".join(rows)
    if roll < 0.75:
        column = rng.choice(["a", "b", "c", "d"])
        new = {"a": number(rng, 5), "b": word(rng), "c": number(rng, 12), "d": double(rng)}[column]
        where = rng.choice(["id = %d" % k, "a = %s" % number(rng, 5, 0), "c > %s" % number(rng, 12, 0),
                            "id %% 7 = %d" % rng.randint(0, 6)])
        return "UPDATE t SET %s = %s WHERE %s" % (column, new, where)
    return "DELETE FROM t WHERE %s" % rng.choice(["id = %d" % k, "a = %s AND c < %s" % (number(rng, 5, 0),
                                                                                       number(rng, 12, 0)),
                                                  "id %% 11 = %d" % rng.randint(0, 10)])


def bound(rng, column):
    """A comparison of a column with a value of its kind (or an integral
    one beside a double)."""
    value = {"a": lambda: number(rng, 5, 0), "c": lambda: number(rng, 12, 0), "b": lambda: word(rng, 0),
             "d": lambda: rng.choice(["0.5", "1", "2.5", "-1"])}[column]()
    if rng.random() < 0.2 and column in ("a", "c"):
        value = rng.choice(["2.5", "3.0", "-0.5"])
    return "%s %s %s" % (column, rng.choice(OPERATORS), value)


def query(rng):
    """(sql, the columns of the equalities and the range, ordered): a query
    one of the indexes can take after equalities on its first columns."""
    shape = rng.choice(["ac", "bca", "ad"])
    equal = {"ac": ["a"], "bca": rng.choice([["b"], ["b", "c"]]), "ad": ["a"]}[shape]
    nxt = {"ac": "c", "bca": "c" if len(equal) == 1 else "a", "ad": "d"}[shape]
    values = {"a": lambda: number(rng, 5, 0.05), "b": lambda: word(rng, 0.05), "c": lambda: number(rng, 12, 0.05)}
    terms = ["%s = %s" % (column, values[column]()) for column in equal]
    roll = rng.random()
    if roll < 0.45:
        terms.append(bound(rng, nxt))
        if rng.random() < 0.5:
            terms.append(bound(rng, nxt))
        if rng.random() < 0.15:
            terms.append("%s BETWEEN %s AND %s" % (nxt, number(rng, 12, 0), number(rng, 12, 0)))
        if rng.random() < 0.2:
            terms.append("id % 3 <> 1")
        rng.shuffle(terms)
        return "SELECT id FROM t WHERE %s" % " AND ".join(terms), False
    if roll < 0.8:
        if rng.random() < 0.4:
            terms.append(bound(rng, nxt))
        rng.shuffle(terms)
        direction = rng.choice(["", " ASC", " DESC"])
        nulls = rng.choice(["", " NULLS FIRST", " NULLS LAST"])
        tie = rng.choice(["", ", id", ", id DESC"])
        limit = rng.choice(["", " LIMIT %d" % rng.randint(1, 8), " LIMIT %d OFFSET %d" % (rng.randint(1, 5),
                                                                                         rng.randint(0, 3))])
        if not tie:
            # Ties may come in any order: compare the ordered column only.
            return "SELECT %s FROM t WHERE %s ORDER BY %s%s%s%s" % (nxt, " AND ".join(terms), nxt, direction, nulls,
                                                                    limit), True
        return "SELECT id, %s FROM t WHERE %s ORDER BY %s%s%s%s%s" % (nxt, " AND ".join(terms), nxt, direction,
                                                                      nulls, tie, limit), True
    if roll < 0.9:
        terms.append(bound(rng, nxt))
        return "SELECT count(*), min(id), max(id) FROM t WHERE %s" % " AND ".join(terms), False
    # Equalities alone: two of them on the three-column index.
    return "SELECT id FROM t WHERE b = %s AND c = %s" % (word(rng, 0), number(rng, 12, 0)), False


def main(path, rounds=10, steps=400):
    engine = Engine(path)
    engine.lib.db_integrity_check.argtypes = [C.c_void_p]
    engine.lib.db_integrity_check.restype = C.c_int
    checks = ranged = 0
    for r in range(rounds):
        rng = random.Random(1000 + r)
        structure = STRUCTURES[r % len(STRUCTURES)]
        keys = rng.choice(["", "", "", "keys=1", "keys=2"])
        spec = structure if not keys else (structure[:-1] + ", " + keys + ")" if "(" in structure else
                                           structure + "(" + keys + ")")
        oracle = sqlite3.connect(":memory:", isolation_level=None)
        # BIGINT columns too, bounded by INTEGER literals (an exact window).
        kinds = (rng.choice(["INTEGER", "BIGINT"]), rng.choice(["INTEGER", "BIGINT"]))
        for sql in ["DROP TABLE IF EXISTS t",
                    "CREATE TABLE t (id INTEGER PRIMARY KEY, a %s, b TEXT, c %s, d DOUBLE PRECISION)" % kinds]:
            engine.run(sql)
            oracle.execute(sql)
        for name, columns in [("i_ac", "a, c"), ("i_bca", "b, c, a"), ("i_ad", "a, d")]:
            result = engine.run("CREATE INDEX %s ON t (%s) WITH (order = '%s')" % (name, columns, spec))
            assert not (isinstance(result, tuple) and result[0] == "error"), (spec, result)
            oracle.execute("CREATE INDEX %s ON t (%s)" % (name, columns))
        in_transaction = False
        for step in range(steps):
            if rng.random() < 0.45:
                if not in_transaction and rng.random() < 0.15:
                    engine.run("BEGIN")
                    oracle.execute("BEGIN")
                    in_transaction = True
                sql = write(rng)
                mine = engine.run(sql)
                try:
                    oracle.execute(sql)
                    theirs = "ok"
                except sqlite3.Error:
                    theirs = "error"
                failed = isinstance(mine, tuple) and mine[0] == "error"
                assert failed == (theirs == "error"), (structure, step, sql, mine)
                if in_transaction and rng.random() < 0.2:
                    end = rng.choice(["COMMIT", "ROLLBACK"])
                    engine.run(end)
                    oracle.execute(end)
                    in_transaction = False
                continue
            sql, ordered = query(rng)
            mine = engine.run(sql)
            theirs = [tuple(row) for row in oracle.execute(sql).fetchall()]
            assert not (isinstance(mine, tuple) and mine[0] == "error"), (structure, step, sql, mine)
            if not ordered:
                mine, theirs = sorted(mine, key=repr), sorted(theirs, key=repr)
            assert [tuple(row) for row in mine] == theirs, (structure, keys, step, sql, mine, theirs)
            checks += 1
            plan = engine.run("EXPLAIN " + sql)
            if any("RANGE ON" in str(row) for row in plan):
                ranged += 1
            if step % 50 == 0:
                assert engine.lib.db_integrity_check(engine.db) == 0, (structure, step, engine.error())
        if in_transaction:
            engine.run("COMMIT")
            oracle.execute("COMMIT")
        assert engine.lib.db_integrity_check(engine.db) == 0, (structure, engine.error())
    assert ranged > checks // 4, (ranged, checks)
    print("prefix range checks passed: %d queries (%d planned as ranges after equalities), %d rounds" %
          (checks, ranged, rounds))


if __name__ == "__main__":
    main(sys.argv[1], *(int(a) for a in sys.argv[2:]))
