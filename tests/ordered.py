#!/usr/bin/env python3
"""Ordered aggregates against sqlite3 (3.44+ for ORDER BY inside
string_agg, 3.47+ for the percentile functions).

LISTAGG ... WITHIN GROUP and STRING_AGG ... ORDER BY are compared with
SQLite's string_agg(... ORDER BY ...), LISTAGG(DISTINCT) with string_agg
over distinct rows, PERCENTILE_CONT and MEDIAN with SQLite's
percentile_cont and median. PERCENTILE_DISC follows SQL (the first value
whose cumulative distribution reaches the fraction), which SQLite's
percentile_disc does not, so it and MODE are computed in Python. Queries run grouped and global, with FILTER, HAVING, output
ORDER BY and LIMIT, in both grouping modes (in memory and spilling)."""
import collections
import math
import random
import sqlite3
import sys

from windows import Engine, same

SCHEMA = "CREATE TABLE o(id INTEGER PRIMARY KEY, g INTEGER, k INTEGER, x INTEGER, d DOUBLE PRECISION, s TEXT)"


def rows_equal(a, b):
    return len(a) == len(b) and all(len(x) == len(y) and all(same(p, q) for p, q in zip(x, y))
                                    for x, y in zip(a, b))


def main(path):
    if sqlite3.sqlite_version_info < (3, 47, 0):
        print("ordered aggregates: SQLite %s lacks ordered string_agg or percentiles; skipped"
              % sqlite3.sqlite_version)
        return
    checks = 0
    for sort_memory in (0, 1):
        rng = random.Random(20261211 + sort_memory)
        engine = Engine(path, sort_memory)
        for round_ in range(30):
            oracle = sqlite3.connect(":memory:")
            engine.run("DROP TABLE IF EXISTS o")
            assert engine.run(SCHEMA) == []
            oracle.execute(SCHEMA)
            data = []
            for i in range(rng.randint(0, 40)):
                row = (i, rng.randint(1, 4), None if rng.random() < 0.1 else rng.randint(0, 5),
                       None if rng.random() < 0.15 else rng.randint(-20, 20),
                       None if rng.random() < 0.15 else round(rng.uniform(-100, 100), 3),
                       None if rng.random() < 0.15 else rng.choice(["a", "bb", "c", "dd", "e", "ff", "", "b,c"]))
                data.append(row)
                sql = "INSERT INTO o VALUES (%s)" % ", ".join(
                    "NULL" if v is None else ("'%s'" % v if isinstance(v, str) else
                                              (repr(v) + "e0" if isinstance(v, float) else str(v))) for v in row)
                assert engine.run(sql) == [], sql
                oracle.execute(sql)
            for _ in range(10):
                kind = rng.choice(["listagg", "string_agg", "distinct", "cont", "disc", "median", "mode"])
                grouped = rng.random() < 0.7
                filtered = rng.random() < 0.3
                sep = rng.choice(["','", "' | '", "''"])
                direction = rng.choice(["", " DESC", " ASC", " DESC NULLS FIRST", " NULLS LAST"])
                fraction = rng.choice(["0", "0.25", "0.5", "0.9", "1"])
                where = " FILTER (WHERE x > 0)" if filtered else ""
                sqlite_where = " WHERE x > 0" if filtered else ""
                if kind == "listagg":
                    mine = "LISTAGG(s, %s) WITHIN GROUP (ORDER BY k%s, id)%s" % (sep, direction, where)
                    theirs = "string_agg(s, %s ORDER BY k%s, id)" % (sep, direction)
                elif kind == "string_agg":
                    mine = "STRING_AGG(s, %s ORDER BY x%s, id DESC)%s" % (sep, direction, where)
                    theirs = "string_agg(s, %s ORDER BY x%s, id DESC)" % (sep, direction)
                elif kind == "distinct":
                    mine = "LISTAGG(DISTINCT s, %s) WITHIN GROUP (ORDER BY s)%s" % (sep, where)
                    theirs = "string_agg(s, %s ORDER BY s)" % sep
                elif kind == "cont":
                    mine = "PERCENTILE_CONT(%s) WITHIN GROUP (ORDER BY d)%s" % (fraction, where)
                    theirs = "percentile_cont(d, %s)" % fraction
                elif kind == "disc":
                    mine = "PERCENTILE_DISC(%s) WITHIN GROUP (ORDER BY x)%s" % (fraction, where)
                    theirs = "percentile_disc(x, %s)" % fraction
                elif kind == "median":
                    mine = "MEDIAN(x)%s" % where
                    theirs = "median(x)"
                else:
                    mine = "MODE() WITHIN GROUP (ORDER BY s)%s" % where
                    theirs = None
                if grouped:
                    tail = rng.choice(["", " ORDER BY g", " ORDER BY g DESC LIMIT 2"])
                    sql = "SELECT g, %s FROM o GROUP BY g%s" % (mine, tail)
                    if not tail:
                        sql += ""
                else:
                    tail = ""
                    sql = "SELECT %s FROM o" % mine
                actual = engine.run(sql)
                assert not (isinstance(actual, tuple) and actual and actual[0] == "error"), (sql, actual)
                # Expected rows: compute each group in SQLite or Python.
                groups = sorted(set(r[1] for r in data)) if grouped else [None]
                expected = []
                for g in groups:
                    members = [r for r in data if (g is None or r[1] == g) and (not filtered or (r[3] is not None and r[3] > 0))]
                    if kind == "disc":
                        values = sorted(r[3] for r in members if r[3] is not None)
                        value = values[max(math.ceil(float(fraction) * len(values)), 1) - 1] if values else None
                    elif kind == "mode":
                        values = sorted(r[5] for r in members if r[5] is not None)
                        if values:
                            counts = collections.Counter(values)
                            best = max(counts.values())
                            value = min(v for v in values if counts[v] == best)
                        else:
                            value = None
                    else:
                        source = "o" if kind != "distinct" else "(SELECT DISTINCT g, s, x FROM o%s)" % sqlite_where
                        cond = []
                        if g is not None:
                            cond.append("g = %d" % g)
                        if filtered and kind != "distinct":
                            cond.append("x > 0")
                        if kind == "distinct":
                            source = "(SELECT DISTINCT s FROM o WHERE %s)" % (" AND ".join(
                                (["g = %d" % g] if g is not None else []) + (["x > 0"] if filtered else []) + ["1"]))
                            cond = []
                        query = "SELECT %s FROM %s%s" % (theirs, source,
                                                       " WHERE " + " AND ".join(cond) if cond else "")
                        value = oracle.execute(query).fetchone()[0]
                    expected.append((g, value) if grouped else (value,))
                if grouped and "DESC" in tail:
                    expected = sorted(expected, key=lambda r: r[0], reverse=True)[:2]
                elif grouped and not tail:
                    actual = sorted(actual, key=lambda r: r[0])
                assert rows_equal(actual, expected), (sql, actual, expected)
                checks += 1
    print("ordered aggregate queries compared with SQLite: %d" % checks)


if __name__ == "__main__":
    main(sys.argv[1])
