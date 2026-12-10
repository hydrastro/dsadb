#!/usr/bin/env python3
"""Binary set functions (SQL:2023 T621) against two-pass formulas in Python.

CORR, COVAR_POP, COVAR_SAMP and the REGR_ functions are compared, grouped
and as window functions over random frames, on INTEGER, DECIMAL and
DOUBLE PRECISION inputs with NULLs, in both grouping modes."""
from decimal import Decimal
import math
import random
import sys

from windows import Engine

FUNCTIONS = ["corr", "covar_pop", "covar_samp", "regr_slope", "regr_intercept", "regr_count",
             "regr_r2", "regr_avgx", "regr_avgy", "regr_sxx", "regr_syy", "regr_sxy"]


def reference(name, pairs):
    pairs = [(float(y), float(x)) for y, x in pairs if y is not None and x is not None]
    n = len(pairs)
    if name == "regr_count":
        return n
    if not n or (name == "covar_samp" and n < 2):
        return None
    mx = math.fsum(x for _, x in pairs) / n
    my = math.fsum(y for y, _ in pairs) / n
    sxx = math.fsum((x - mx) ** 2 for _, x in pairs)
    syy = math.fsum((y - my) ** 2 for y, _ in pairs)
    sxy = math.fsum((x - mx) * (y - my) for y, x in pairs)
    # Exactly constant inputs have zero spread; tiny float residue is noise.
    if all(x == pairs[0][1] for _, x in pairs):
        sxx = 0.0
    if all(y == pairs[0][0] for y, _ in pairs):
        syy = 0.0
    if name == "covar_pop":
        return sxy / n
    if name == "covar_samp":
        return sxy / (n - 1)
    if name == "corr":
        return None if sxx == 0 or syy == 0 else sxy / math.sqrt(sxx * syy)
    if name == "regr_slope":
        return None if sxx == 0 else sxy / sxx
    if name == "regr_intercept":
        return None if sxx == 0 else my - sxy / sxx * mx
    if name == "regr_r2":
        if sxx == 0:
            return None
        return 1.0 if syy == 0 else sxy * sxy / (sxx * syy)
    return {"regr_avgx": mx, "regr_avgy": my, "regr_sxx": sxx, "regr_syy": syy, "regr_sxy": sxy}[name]


def close(actual, expected, scale):
    if expected is None or actual is None:
        return actual is expected
    if isinstance(expected, int):
        return actual == expected
    return abs(float(actual) - expected) <= 1e-9 * max(1.0, abs(expected), scale)


def main(path):
    checks = 0
    for sort_memory in (0, 1):
        rng = random.Random(20261210 + sort_memory)
        engine = Engine(path, sort_memory)
        for round_ in range(40):
            engine.run("DROP TABLE IF EXISTS s")
            assert engine.run("CREATE TABLE s(id INTEGER PRIMARY KEY, g INTEGER, a INTEGER, "
                              "b DECIMAL(8,2), c DOUBLE PRECISION)") == []
            rows = []
            for i in range(rng.randint(0, 30)):
                g = rng.randint(1, 4)
                a = None if rng.random() < 0.15 else rng.randint(-50, 50)
                b = None if rng.random() < 0.15 else Decimal(rng.randint(-9999, 9999)).scaleb(-2)
                c = None if rng.random() < 0.15 else rng.uniform(-1e3, 1e3)
                if rng.random() < 0.2 and rows:
                    a = rows[-1][2]          # Repeat values: zero-spread groups.
                rows.append((i, g, a, b, c))
                values = ", ".join("NULL" if v is None else repr(float(v)) + "e0" if isinstance(v, float)
                                   else str(v) for v in (i, g, a, b, c))
                assert engine.run("INSERT INTO s VALUES (%s)" % values) == []
            columns = {"a": 2, "b": 3, "c": 4}
            for _ in range(6):
                y, x = rng.choice(list(columns)), rng.choice(list(columns))
                name = rng.choice(FUNCTIONS)
                scale = max([abs(float(r[columns[y]] or 0)) * abs(float(r[columns[x]] or 0)) for r in rows] + [1.0]) * 64
                # Grouped, with and without FILTER.
                filtered = rng.random() < 0.3
                sql = "SELECT g, %s(%s, %s)%s FROM s GROUP BY g ORDER BY g" % (
                    name, y, x, " FILTER (WHERE id % 2 = 0)" if filtered else "")
                actual = engine.run(sql)
                groups = sorted(set(r[1] for r in rows))
                assert [r[0] for r in actual] == groups, (sql, actual)
                for g, value in actual:
                    pairs = [(r[columns[y]], r[columns[x]]) for r in rows
                             if r[1] == g and (not filtered or r[0] % 2 == 0)]
                    expected = reference(name, pairs)
                    assert close(value, expected, scale), (sql, g, value, expected)
                    checks += 1
                # Window over a random ROWS frame ordered by id.
                lo, hi = rng.randint(0, 4), rng.randint(0, 4)
                sql = ("SELECT id, %s(%s, %s) OVER (PARTITION BY g ORDER BY id ROWS BETWEEN %d PRECEDING "
                       "AND %d FOLLOWING) FROM s ORDER BY id") % (name, y, x, lo, hi)
                actual = engine.run(sql)
                assert len(actual) == len(rows), (sql, actual)
                for (rid, value), row in zip(actual, rows):
                    part = [r for r in rows if r[1] == row[1]]
                    k = part.index(row)
                    window = part[max(0, k - lo): k + hi + 1]
                    expected = reference(name, [(r[columns[y]], r[columns[x]]) for r in window])
                    assert close(value, expected, scale), (sql, rid, value, expected)
                    checks += 1
    print("binary set function checks passed: %d" % checks)


if __name__ == "__main__":
    main(sys.argv[1])
