#!/usr/bin/env python3
"""Statistics (ANALYZE, pg_stats) and the cost-based join order.

First pg_stats against data whose statistics are known: a table read
whole gives exact ones (NULL fractions, distinct counts, the most common
values and their frequencies, histogram bounds in order, correlation 1
and -1 for ordered columns); default_statistics_target bounds the lists;
the planner analyzes a large table itself, again once it changed enough,
and drops statistics whose columns changed.

Then random schemas and queries: three to six tables of random sizes,
some indexed, joined by inner and comma joins with ON and WHERE
conditions (equalities between two tables, filters on one, comparisons
across two). Each query must give the same answer with join_collapse_limit
1 (the order written) and 8 (the order that costs least): the same
aggregates, and the same rows, columns in the same order, where few
enough to compare. A share of them must have been reordered, which the
plan says (JOIN ORDER BY COST), and fixed cases whose written order is a
trap (a cross join first) must be.

Usage: optimizer.py DSADB_MODULE.so [ROUNDS] [SEED]
"""
import importlib.util
import random
import sys

CHECKS = [0]


def load(path, name="dsadb"):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def check(got, want, context):
    CHECKS[0] += 1
    if got != want:
        raise AssertionError((context, got, want))


def stats_of(db, table):
    rows = db.execute("SELECT attname, null_frac, avg_width, n_distinct, most_common_vals, most_common_freqs, "
                      "histogram_bounds, correlation FROM pg_stats WHERE tablename = ?", (table,))
    return {r[0]: r[1:] for r in rows}


def elements(text):
    return [] if text is None else text.strip("{}").split(",")


def fixed(dsadb):
    db = dsadb.connect(memory_limit=1 << 30)
    db.execute("CREATE TABLE s (id INTEGER PRIMARY KEY, g INTEGER, v INTEGER, t TEXT, r INTEGER)")
    rows = []
    for x in range(1, 1001):
        t = "a" if x % 2 == 0 else "b" if x % 4 == 1 else "x%d" % x
        rows.append((x, x % 7, None if x % 10 == 0 else x % 97, t, 1001 - x))
    db.executemany("INSERT INTO s VALUES (?, ?, ?, ?, ?)", rows)
    check(stats_of(db, "s"), {}, "no statistics before ANALYZE (a small table)")
    db.execute("ANALYZE s")
    st = stats_of(db, "s")
    check(sorted(st), ["g", "id", "r", "t", "v"], "a row per column")
    check(st["id"][2], -1.0, "a unique column: n_distinct -1")
    check(st["id"][6], 1.0, "ids in row order: correlation 1")
    check(st["r"][6], -1.0, "reversed: correlation -1")
    check(st["v"][0], 0.1, "null_frac")
    check(st["g"][2], 7.0, "n_distinct of seven values")
    check(elements(st["g"][3]), ["1", "2", "3", "4", "5", "6", "0"], "the most common values, most common first")
    check([round(float(f), 3) for f in elements(st["g"][4])], [0.143] * 6 + [0.142], "their frequencies")
    check(st["g"][5], None, "no histogram when every value is a common one")
    check(elements(st["t"][3])[:2], ["a", "b"], "skewed text: the common values")
    check([float(f) for f in elements(st["t"][4])[:2]], [0.5, 0.25], "and their frequencies")
    bounds = [int(b) for b in elements(st["r"][5])]
    check((bounds == sorted(bounds), len(bounds), bounds[0], bounds[-1]), (True, 101, 1, 1000),
          "a hundred buckets from the least to the greatest")
    check((len(elements(st["v"][3])), st["v"][5]), (97, None), "97 values read whole: all common, no histogram")
    check(st["id"][1], 4, "avg_width of an INTEGER")
    db.execute("SET default_statistics_target = 10")
    db.execute("ANALYZE")
    st = stats_of(db, "s")
    check(len(elements(st["id"][5])), 11, "ten buckets: eleven bounds")
    check(len(elements(st["t"][3])) <= 10, True, "at most ten common values")
    db.execute("RESET default_statistics_target")
    try:
        db.execute("ANALYZE nosuch")
        got = None
    except dsadb.Error as e:
        got = e.sqlstate
    check(got, "42P01", "ANALYZE of an unknown table")
    db.execute("ALTER TABLE s ADD COLUMN w INTEGER")
    check(stats_of(db, "s"), {}, "statistics of the old columns are dropped")
    # The planner's own: a large table it joins, and again once changed.
    db.execute("CREATE TABLE big (id INTEGER PRIMARY KEY, k INTEGER)")
    db.execute("INSERT INTO big SELECT x, x % 50 FROM generate_series(1, 20000) AS q(x)")
    db.execute("CREATE TABLE small (k INTEGER, name TEXT)")
    db.execute("INSERT INTO small SELECT x, 'n' || x FROM generate_series(0, 49) AS q(x)")
    join = "SELECT count(*) FROM big, small WHERE big.k = small.k"
    check(db.execute(join), [(20000,)], "the join")
    check(stats_of(db, "big")["k"][2], 50.0, "analyzed by the planner")
    db.execute("UPDATE big SET k = id % 500")
    check(db.execute(join + " AND small.k >= 0"), [(2000,)], "the join after a change")
    check(stats_of(db, "big")["k"][2], 500.0, "analyzed again once changed")
    # A sampled table: estimates.
    db.execute("CREATE TABLE huge (id INTEGER PRIMARY KEY, k INTEGER, u INTEGER)")
    db.execute("INSERT INTO huge SELECT x, x % 1000, x FROM generate_series(1, 100000) AS q(x)")
    db.execute("ANALYZE huge")
    st = stats_of(db, "huge")
    check(abs(st["k"][2] - 1000) <= 50, True, "Duj1 estimate of 1000 values (%r)" % st["k"][2])
    check(st["u"][2], -1.0, "every value once in the sample: unique")
    db.close()


def trap(dsadb):
    """Orders the written form makes slow: a cross join first, a filter on
    the last table with indexes to follow; SELECT * keeps the written
    columns, a view of the join too."""
    db = dsadb.connect(memory_limit=1 << 30)
    for name in ("t1", "t2", "t3"):
        db.execute("CREATE TABLE %s (id INTEGER, k INTEGER, k2 INTEGER)" % name)
        db.execute("INSERT INTO %s SELECT x, x, 3001 - x FROM generate_series(1, 3000) AS q(x)" % name)
    whole = "SELECT count(*) FROM t1, t2, t3 WHERE t1.k = t3.k AND t2.k = t3.k2"
    plan = db.execute("EXPLAIN " + whole)[0][0]
    check("JOIN ORDER BY COST (t1, t3, t2)" in plan, True, "the cross join goes: " + plan)
    check(db.execute(whole), [(3000,)], "its count")
    query = "SELECT * FROM t1, t2, t3 WHERE t1.k = t3.k AND t2.k = t3.k2 AND t3.id < 3"
    plan = db.execute("EXPLAIN " + query)[0][0]
    check("JOIN ORDER BY COST (t3, " in plan, True, "the filtered table first: " + plan)
    check(sorted(db.execute(query)), [(1, 1, 3000, 3000, 3000, 1, 1, 1, 3000),
                                       (2, 2, 2999, 2999, 2999, 2, 2, 2, 2999)], "SELECT * as written")
    db.execute("CREATE VIEW v (a1, a2, a3, b1, b2, b3, c1, c2, c3) AS " + query)
    check(sorted(db.execute("SELECT * FROM v")), sorted(db.execute(query)), "a view of the join")
    db.execute("SET join_collapse_limit = 1")
    check("JOIN ORDER BY COST" in db.execute("EXPLAIN " + query + " /* written */")[0][0], False,
          "join_collapse_limit 1 keeps the order")
    db.close()


def make_tables(db, rng, prefix, count):
    sizes = []
    for i in range(count):
        n = rng.choice((300, 1000, 3000, 8000, 20000))
        sizes.append(n)
        db.execute("CREATE TABLE %s%d (id INTEGER PRIMARY KEY, a INTEGER, b INTEGER, c TEXT, d INTEGER)"
                   % (prefix, i))
        rows = []
        skew = rng.random() < 0.5
        for x in range(1, n + 1):
            a = rng.randrange(1, 10001)
            b = int(rng.paretovariate(1.2)) % 10000 + 1 if skew else rng.randrange(1, 10001)
            c = "w%d" % rng.randrange(rng.choice((3, 30, 300)))
            d = None if rng.random() < 0.1 else rng.randrange(1, 10001)
            rows.append((x, a, b, c, d))
        db.executemany("INSERT INTO %s%d VALUES (?, ?, ?, ?, ?)" % (prefix, i), rows)
        for column in ("a", "b", "d"):
            if rng.random() < 0.3:
                db.execute("CREATE INDEX %s%d_%s ON %s%d (%s)" % (prefix, i, column, prefix, i, column))
    return sizes


def condition(rng, x, y):
    left, right = rng.choice(("a", "b", "d", "id")), rng.choice(("a", "b", "d", "id"))
    return "%s.%s = %s.%s" % (x, left, y, right)


def a_filter(rng, x):
    return rng.choice((
        "%s.c = 'w%d'" % (x, rng.randrange(5)),
        "%s.a < %d" % (x, rng.randrange(100, 5000)),
        "%s.b > %d" % (x, rng.randrange(10, 9000)),
        "%s.d IS NULL" % x,
        "%s.d IS NOT NULL" % x,
        "%s.a BETWEEN %d AND %d" % (x, rng.randrange(1000), rng.randrange(1000, 3000)),
        "%s.b IN (1, 2, 3, %d)" % (x, rng.randrange(10000)),
        "%s.id < %d" % (x, rng.randrange(10, 3000)),
        "(%s.a < 50 OR %s.c = 'w1')" % (x, x),
    ))


def subquery(rng, prefix, count, aliases):
    """A subquery of WHERE over one of the tables, correlated or not: the
    joined rows move with it."""
    t = "%s%d" % (prefix, rng.randrange(count))
    x = rng.choice(aliases)
    kind = rng.randrange(4)
    if kind == 0:
        return "EXISTS (SELECT 1 FROM %s s WHERE s.a = %s.b)" % (t, x)
    if kind == 1:
        return "NOT EXISTS (SELECT 1 FROM %s s WHERE s.id = %s.d AND s.c <> %s.c)" % (t, x, x)
    if kind == 2:
        return "%s.a IN (SELECT s.b FROM %s s WHERE s.c = 'w1')" % (x, t)
    return "%s.b < (SELECT max(s.a) FROM %s s WHERE s.d = %s.id)" % (x, t, x)


def random_query(rng, prefix, count):
    """Tables in a random written order, each joined to an earlier one by
    an equality (in its ON, or in WHERE after a comma), with filters and
    cross-table comparisons now and then."""
    names = ["%s%d" % (prefix, i) for i in rng.sample(range(count), count)]
    aliases = ["x%d" % i for i in range(count)]
    sql = "%s %s" % (names[0], aliases[0])
    where = []
    for i in range(1, count):
        other = aliases[rng.randrange(i)]
        link = condition(rng, aliases[i], other)
        extra = ""
        if rng.random() < 0.2:
            extra = " AND %s.a < %s.b + %d" % (aliases[i], other, rng.randrange(5000, 10000))
        if rng.random() < 0.5:
            sql += " JOIN %s %s ON %s%s" % (names[i], aliases[i], link, extra)
        else:
            sql += ", %s %s" % (names[i], aliases[i])
            where.append(link + extra)
    for i in range(count):
        if rng.random() < 0.5:
            where.append(a_filter(rng, aliases[i]))
    if rng.random() < 0.3:
        where.append(subquery(rng, prefix, count, aliases))
    # LEFT JOINs after them now and then, which keep their place; a WHERE
    # condition on one filters after the join.
    lefts = []
    for k in range(rng.choice((0, 0, 1, 2))):
        name = "%s%d" % (prefix, rng.randrange(count))
        alias = "y%d" % k
        sql += " LEFT JOIN %s %s ON %s" % (name, alias, condition(rng, alias, rng.choice(aliases + lefts)))
        lefts.append(alias)
        if rng.random() < 0.4:
            where.append(rng.choice(("%s.d IS NULL" % alias, "%s.id IS NOT NULL" % alias, "%s.a > 5000" % alias)))
    text = " FROM " + sql + (" WHERE " + " AND ".join(where) if where else "")
    return text, aliases + lefts


def compare(db, rng, prefix, count, queries, reordered):
    for _ in range(queries):
        text, aliases = random_query(rng, prefix, count)
        agg = "SELECT count(*), " + ", ".join("min(%s.id), max(%s.a), sum(CAST(%s.b AS BIGINT))" % (a, a, a) for a in aliases) + text
        answers = []
        for limit in (1, 8):
            db.execute("SET join_collapse_limit = %d" % limit)
            mark = " /* %d */" % limit
            answers.append(db.execute(agg + mark))
            if limit == 8 and "JOIN ORDER BY COST" in db.execute("EXPLAIN " + agg + mark)[0][0]:
                reordered[0] += 1
        check(answers[0], answers[1], agg)
        # Grouped rows under a LIMIT: the joins move too.
        grouped = ("SELECT %s.c, count(*), sum(CAST(%s.a AS BIGINT))%s GROUP BY %s.c ORDER BY 2 DESC, 1 LIMIT 3" %
                   (aliases[0], aliases[-1], text, aliases[0]))
        tops = []
        for limit in (1, 8):
            db.execute("SET join_collapse_limit = %d" % limit)
            tops.append(db.execute(grouped + " /* %d */" % limit))
        check(tops[0], tops[1], grouped)
        if answers[0][0][0] <= 3000:
            rows = []
            for limit in (1, 8):
                db.execute("SET join_collapse_limit = %d" % limit)
                rows.append(sorted(db.execute("SELECT *" + text + " /* rows %d */" % limit),
                                   key=lambda r: tuple((v is None, str(v)) for v in r)))
            check(rows[0], rows[1], "SELECT *" + text)
        reordered[1] += 1


def main():
    module = sys.argv[1]
    rounds = int(sys.argv[2]) if len(sys.argv) > 2 else 6
    seed = int(sys.argv[3]) if len(sys.argv) > 3 else 1
    dsadb = load(module)
    fixed(dsadb)
    trap(dsadb)
    rng = random.Random(seed)
    reordered = [0, 0]
    for round_ in range(rounds):
        db = dsadb.connect(memory_limit=1 << 31)
        count = rng.randrange(3, 7)
        make_tables(db, rng, "r", count)
        compare(db, rng, "r", count, 20, reordered)
        check(db.integrity_check(), None, "integrity")
        db.close()
    check(reordered[0] * 10 >= reordered[1], True, "a share reordered (%d of %d)" % tuple(reordered))
    print("optimizer: %d checks passed, %d of %d queries reordered" % (CHECKS[0], reordered[0], reordered[1]))


if __name__ == "__main__":
    main()
