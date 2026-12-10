#!/usr/bin/env python3
"""ROLLUP, CUBE, GROUPING SETS, GROUP BY DISTINCT and GROUPING() against
sqlite3. SQLite has no grouping sets, so the oracle runs the expansion this
script computes: one GROUP BY per grouping set, columns outside the set
replaced by NULL and GROUPING() by its constant, combined with UNION ALL."""
import collections
import decimal
import itertools
import random
import sqlite3
import sys

from windows import Engine

COLUMNS = ["g", "h", "k"]


def normal(rows):
    out = []
    for row in rows:
        items = []
        for v in row:
            if isinstance(v, bool):
                v = int(v)
            elif isinstance(v, (decimal.Decimal, float)):
                v = round(float(v), 6)
            items.append(v)
        out.append(tuple(items))
    return collections.Counter(out)


def rollup(parts):
    return [frozenset().union(*parts[:n]) for n in range(len(parts), -1, -1)]


def cube(parts):
    sets = []
    for mask in range((1 << len(parts)) - 1, -1, -1):
        chosen = [parts[i] for i in range(len(parts)) if (mask >> (len(parts) - 1 - i)) & 1]
        sets.append(frozenset().union(*chosen))
    return sets


def element(rng):
    """Return (sql, list of sets) for one grouping element."""
    kind = rng.choice(["col", "rollup", "cube", "sets", "empty"])
    if kind == "col":
        c = rng.choice(COLUMNS)
        return c, [frozenset([c])]
    if kind == "empty":
        return "()", [frozenset()]
    if kind in ("rollup", "cube"):
        parts, texts = [], []
        for _ in range(rng.randint(1, 3)):
            if rng.random() < 0.25:
                pair = rng.sample(COLUMNS, 2)
                parts.append(frozenset(pair))
                texts.append("(%s, %s)" % tuple(pair))
            else:
                c = rng.choice(COLUMNS)
                parts.append(frozenset([c]))
                texts.append(c)
        sql = "%s(%s)" % (kind.upper(), ", ".join(texts))
        return sql, rollup(parts) if kind == "rollup" else cube(parts)
    items, sets = [], []
    for _ in range(rng.randint(1, 3)):
        if rng.random() < 0.3:
            sub_sql, sub_sets = element(rng)
            if sub_sql.startswith(("ROLLUP", "CUBE", "GROUPING")):
                items.append(sub_sql)
                sets.extend(sub_sets)
                continue
        chosen = rng.sample(COLUMNS, rng.randint(0, 2))
        items.append("(%s)" % ", ".join(chosen))
        sets.append(frozenset(chosen))
    return "GROUPING SETS (%s)" % ", ".join(items), sets


def spec(rng):
    parts, total = [], [frozenset()]
    for _ in range(rng.randint(1, 2)):
        sql, sets = element(rng)
        parts.append(sql)
        total = [a | b for a in total for b in sets]
    distinct = rng.random() < 0.3
    if distinct:
        seen, unique = set(), []
        for s in total:
            if s not in seen:
                seen.add(s)
                unique.append(s)
        total = unique
    return ("DISTINCT " if distinct else "") + ", ".join(parts), total


AGGREGATES = ["COUNT(*)", "SUM(v)", "MIN(h)", "MAX(v)", "COUNT(DISTINCT k)", "SUM(v) FILTER (WHERE k > 2)"]


def query(rng):
    clause, sets = spec(rng)
    used = sorted(set().union(*sets)) if sets else []
    shown = [c for c in COLUMNS if c in used and rng.random() < 0.8]
    aggregates = rng.sample(AGGREGATES, rng.randint(1, 3))
    grouping = rng.sample(used, min(len(used), rng.randint(0, 2))) if used else []
    where = rng.choice(["", " WHERE v > %d" % rng.randint(-5, 40), " WHERE k IS NOT NULL"])
    having = rng.choice(["", "", " HAVING COUNT(*) > %d" % rng.randint(0, 6)])
    select = shown + aggregates + (["GROUPING(%s)" % ", ".join(grouping)] if grouping else [])
    engine_sql = "SELECT %s FROM p%s GROUP BY %s%s" % (", ".join(select), where, clause, having)
    arms = []
    for s in sets:
        items = [c if c in s else "NULL" for c in shown]
        items += [a.replace("SUM(v) FILTER (WHERE k > 2)", "SUM(CASE WHEN k > 2 THEN v END)") for a in aggregates]
        if grouping:
            mask = 0
            for i, c in enumerate(grouping):
                if c not in s:
                    mask |= 1 << (len(grouping) - 1 - i)
            items.append(str(mask))
        group = (" GROUP BY " + ", ".join(sorted(s))) if s else ""
        arms.append("SELECT %s FROM p%s%s%s" % (", ".join(items), where, group, having))
    return engine_sql, " UNION ALL ".join(arms)


def main(path):
    rng = random.Random(20261213)
    words = ["ant", "bee", "cat", None]
    for sort_memory in (0, 1):
        engine = Engine(path, sort_memory)
        oracle = sqlite3.connect(":memory:")
        sql = "CREATE TABLE p(id INTEGER PRIMARY KEY, g TEXT, h TEXT, k INTEGER, v INTEGER)"
        assert engine.run(sql) == []
        oracle.execute(sql)
        rows = []
        for i in range(1, 121):
            g, h = rng.choice(words), rng.choice(words)
            k = None if rng.random() < 0.1 else rng.randint(1, 4)
            v = None if rng.random() < 0.1 else rng.randint(-10, 50)
            rows.append("(%d, %s, %s, %s, %s)" % (i, "NULL" if g is None else "'%s'" % g,
                                                  "NULL" if h is None else "'%s'" % h,
                                                  "NULL" if k is None else k, "NULL" if v is None else v))
        sql = "INSERT INTO p VALUES " + ", ".join(rows)
        assert engine.run(sql) == []
        oracle.execute(sql)
        count = 0
        for _ in range(250):
            engine_sql, oracle_sql = query(rng)
            actual = engine.run(engine_sql)
            if isinstance(actual, tuple):
                raise AssertionError((engine_sql, actual))
            expected = oracle.execute(oracle_sql).fetchall()
            if normal(actual) != normal(expected):
                raise AssertionError("\n".join([engine_sql, oracle_sql, "dsadb:  %r" % (actual,),
                                                "sqlite: %r" % (expected,)]))
            count += 1
        # Ordered output over the whole union, empty input and errors.
        ordered = "SELECT g, h, COUNT(*) AS n FROM p GROUP BY ROLLUP(g, h) ORDER BY n DESC, g, h"
        actual = [tuple(r) for r in engine.run(ordered)]
        assert [r[2] for r in actual] == sorted([r[2] for r in actual], reverse=True), actual
        assert engine.run("SELECT g, COUNT(*) FROM p WHERE FALSE GROUP BY CUBE(g, h)") == [(None, 0)]
        assert engine.run("SELECT COUNT(*) FROM p WHERE FALSE GROUP BY GROUPING SETS ((g), (h))") == []
        for bad, fragment in [
            ("SELECT GROUPING(v) FROM p GROUP BY ROLLUP(g)", "grouped"),
            ("SELECT GROUPING(g) FROM p", "GROUPING"),
            ("SELECT g FROM p GROUP BY ROLLUP(g) UNION SELECT h FROM p", "parenthesize"),
            ("SELECT DISTINCT g FROM p GROUP BY ROLLUP(g)", "DISTINCT"),
            ("SELECT g FROM p GROUP BY CUBE(g, h, k, id, v, g || 'x', h || 'y')", "too many"),
        ]:
            result = engine.run(bad)
            assert isinstance(result, tuple) and fragment in result[2], (bad, result)
        print("grouping set queries compared with SQLite expansions (sort memory %d): %d" % (sort_memory, count))


if __name__ == "__main__":
    main(sys.argv[1])
