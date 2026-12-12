"""SELECT DISTINCT ON (expressions): the first row of each group of rows
whose expressions are equal (NULLs equal), first by the query's ORDER BY,
then the ORDER BY over the rows kept. Random tables and queries (columns,
expressions, positions and output names in either list, WHERE with
parameters, GROUP BY, LIMIT, derived tables, views and set operations)
are compared with a Python model; then the rules."""
import glob
import importlib.util
import os
import random
import sys


def load_module(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


HERE = os.path.dirname(os.path.abspath(__file__))
dsadb = load_module(sys.argv[1] if len(sys.argv) > 1 else
                    glob.glob(os.path.join(HERE, "..", "build", "python", "dsadb*.so"))[0])
ROUNDS = int(sys.argv[2]) if len(sys.argv) > 2 else 150

checks = 0
rows_compared = 0
COLUMNS = ["a", "b", "s", "v"]


def sort_key(value, descending):
    """dsadb's order: NULL sorts lowest (first ascending, last descending)."""
    if value is None:
        return (0, 0)
    return (1, value)


def ordered(rows, keys):
    """Stable sort by keys [(function, descending)], the last key first."""
    rows = list(rows)
    for function, descending in reversed(keys):
        rows.sort(key=lambda r: sort_key(function(r), descending), reverse=descending)
    return rows


def expression(rng):
    """(SQL, Python function of a row dict) over the table's columns."""
    kind = rng.randint(0, 5)
    if kind <= 2:
        c = rng.choice(COLUMNS)
        return c, (lambda r, c=c: r[c])
    if kind == 3:
        m = rng.randint(2, 4)
        return "a %% %d" % m, (lambda r, m=m: None if r["a"] is None else
                               (abs(r["a"]) % m) * (1 if r["a"] >= 0 else -1))
    if kind == 4:
        return "b + v", (lambda r: None if r["b"] is None or r["v"] is None else r["b"] + r["v"])
    return "COALESCE(s, 'none')", (lambda r: r["s"] if r["s"] is not None else "none")


def check_round(seed):
    global checks, rows_compared
    rng = random.Random(seed)
    db = dsadb.connect()
    db.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER, b INTEGER, s VARCHAR(4), v INTEGER)")
    rows = []
    for i in range(rng.randint(0, 60)):
        rows.append({"id": i, "a": rng.choice([None, -3, -1, 0, 1, 2, 3, 5]),
                     "b": rng.choice([None, 0, 1, 2]), "s": rng.choice([None, "x", "y", "zz", ""]),
                     "v": rng.choice([None] + list(range(-5, 6)))})
    for r in rows:
        db.execute("INSERT INTO t VALUES (?, ?, ?, ?, ?)", (r["id"], r["a"], r["b"], r["s"], r["v"]))
    for _ in range(12):
        on = [expression(rng) for _ in range(rng.randint(1, 3))]
        order = [(expression(rng), rng.random() < 0.4) for _ in range(rng.randint(0, 3))]
        # Leading ORDER BY items are often the DISTINCT ON ones, as PostgreSQL asks.
        if rng.random() < 0.6:
            order = [(e, rng.random() < 0.3) for e in on] + order
        order.append((("id", lambda r: r["id"]), rng.random() < 0.5))
        threshold = rng.randint(-4, 4)
        use_where = rng.random() < 0.5
        items = ["id", "a", "s", "v"]
        sql = "SELECT DISTINCT ON (%s) %s FROM t%s ORDER BY %s" % (
            ", ".join(e[0] for e in on), ", ".join(items), " WHERE v > ?" if use_where else "",
            ", ".join("%s %s" % (e[0], "DESC" if d else "ASC") for e, d in order))
        limit = rng.choice([None, None, 1, 3])
        if limit is not None:
            sql += " LIMIT %d" % limit
        source = [r for r in rows if not use_where or (r["v"] is not None and r["v"] > threshold)]
        keys = [(e[1], d) for e, d in order]
        first = {}
        for r in ordered(source, keys):
            group = tuple(f(r) for _, f in on)
            if group not in first:
                first[group] = r
        want = ordered(first.values(), keys)
        if limit is not None:
            want = want[:limit]
        want = [tuple(r[c] for c in items) for r in want]
        got = db.execute(sql, (threshold,) if use_where else ())
        assert got == want, (sql, threshold, got[:6], want[:6])
        checks += 1
        rows_compared += len(got)
        # The same query from a derived table and a view.
        got = db.execute("SELECT COUNT(*) FROM (%s) AS q" % sql, (threshold,) if use_where else ())
        assert got == [(len(want),)], (sql, got, len(want))
        checks += 1
    # Positions and output names stand for select-list expressions.
    for _ in range(4):
        e, f = expression(rng)
        sql = "SELECT DISTINCT ON (2) id, %s AS k FROM t ORDER BY k DESC, 1" % e
        first = {}
        for r in ordered(rows, [(f, True), (lambda r: r["id"], False)]):
            first.setdefault(f(r), r)
        want = [(r["id"], f(r)) for r in ordered(first.values(), [(f, True), (lambda r: r["id"], False)])]
        got = db.execute(sql)
        assert got == want, (sql, got[:6], want[:6])
        checks += 1
        rows_compared += len(got)


def rules():
    global checks
    db = dsadb.connect()
    db.execute("CREATE TABLE r (id INTEGER PRIMARY KEY, g INTEGER, v INTEGER, s VARCHAR(8))")
    db.execute("INSERT INTO r VALUES (1, 1, 5, 'a'), (2, 1, 7, 'b'), (3, 2, 1, 'c'), (4, 2, 9, 'd'), "
               "(5, NULL, 3, 'e'), (6, NULL, 4, 'f')")

    def same(sql, want, args=()):
        global checks
        got = db.execute(sql, args)
        assert got == want, (sql, got, want)
        checks += 1

    def fails(sql, state, args=()):
        global checks
        try:
            db.execute(sql, args)
        except dsadb.Error as error:
            assert error.sqlstate == state, (sql, error.sqlstate, str(error))
            checks += 1
            return
        raise AssertionError("no error: " + sql)

    same("SELECT DISTINCT ON (g) g, v FROM r ORDER BY g, v DESC", [(None, 4), (1, 7), (2, 9)])
    same("SELECT DISTINCT ON (g) g, v FROM r ORDER BY g, v", [(None, 3), (1, 5), (2, 1)])
    same("SELECT DISTINCT ON (1) g, v FROM r ORDER BY 1, 2 DESC", [(None, 4), (1, 7), (2, 9)])
    same("SELECT DISTINCT ON (k) g AS k, v FROM r ORDER BY k, v DESC", [(None, 4), (1, 7), (2, 9)])
    # The ORDER BY need not start with the DISTINCT ON expressions.
    same("SELECT DISTINCT ON (g) g, v FROM r ORDER BY v DESC", [(2, 9), (1, 7), (None, 4)])
    same("SELECT DISTINCT ON (g) g, s FROM r WHERE v > ? ORDER BY g, s DESC LIMIT 2", [(None, 'f'), (1, 'b')],
         (2,))
    same("SELECT DISTINCT ON (g) * FROM r ORDER BY g, v", [(5, None, 3, 'e'), (1, 1, 5, 'a'), (3, 2, 1, 'c')])
    same("SELECT g, n FROM (SELECT DISTINCT ON (g) g, COUNT(*) AS n FROM r GROUP BY g, s ORDER BY g, n) AS q "
         "ORDER BY g", [(None, 1), (1, 1), (2, 1)])
    same("SELECT DISTINCT ON (g) g, v FROM r ORDER BY g, v LIMIT 1 OFFSET 1", [(1, 5)])
    # Without ORDER BY, one row of each group.
    got = db.execute("SELECT DISTINCT ON (g) g FROM r")
    assert sorted(got, key=lambda x: (x[0] is not None, x[0] or 0)) == [(None,), (1,), (2,)], got
    checks += 1
    # An operand of a set operation keeps one row of each group.
    got = db.execute("SELECT DISTINCT ON (g) g FROM r UNION ALL SELECT DISTINCT ON (g) g FROM r WHERE g > 1 "
                     "ORDER BY 1")
    assert got == [(None,), (1,), (2,), (2,)], got
    checks += 1
    same("(SELECT DISTINCT ON (g) g, v FROM r ORDER BY g, v DESC) UNION ALL (SELECT 9, 9) ORDER BY 1, 2",
         [(None, 4), (1, 7), (2, 9), (9, 9)])
    db.execute("CREATE VIEW best AS SELECT DISTINCT ON (g) g, v, s FROM r ORDER BY g, v DESC")
    same("SELECT s FROM best ORDER BY s", [('b',), ('d',), ('f',)])
    same("SELECT COUNT(*) FROM r WHERE id IN (SELECT DISTINCT ON (g) id FROM r ORDER BY g, v)", [(3,)])
    same("SELECT DISTINCT ON (g) g, v, ROW_NUMBER() OVER (ORDER BY id) AS n FROM r QUALIFY n > 2 "
         "ORDER BY g, v", [(None, 3, 5), (2, 1, 3)])
    fails("SELECT DISTINCT ON (g + ?) g FROM r", "0A000", (1,))
    fails("SELECT DISTINCT ON (g) g FROM r ORDER BY g + ?", "0A000", (1,))
    fails("SELECT DISTINCT ON (3) g, v FROM r", "42P10")
    fails("SELECT DISTINCT ON () g FROM r", "42601")
    fails("SELECT DISTINCT ON (1) * FROM r", "0A000")
    fails("SELECT DISTINCT ON (g) g FROM r ORDER BY nothing", "42703")


def main():
    rules()
    for seed in range(ROUNDS):
        check_round(seed)
    print("DISTINCT ON: %d rows compared with the model, %d checks" % (rows_compared, checks))


main()
