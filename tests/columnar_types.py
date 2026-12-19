#!/usr/bin/env python3
"""Column mirrors of DOUBLE, DATE, TIME and TIMESTAMP columns.

Random tables of those types (and a TIMESTAMP WITH TIME ZONE, which the
mirror leaves to rows), random writes, and random aggregates (COUNT,
MIN, MAX, SUM, AVG) under random WHEREs of AND, OR, NOT and IS [NOT]
NULL, nested:
comparisons and BETWEEN with
literals and parameters of the column's type, INTEGER constants against
DOUBLEs, and mixed types the mirror must refuse. Every query runs with
columnar_scans on and off; results must be equal, values and types.
DOUBLEs include -0.0, which the mirror has no key for. TEXT: a VARCHAR
(a dictionary keys it), a CHAR(4) and a NOCASE column (left to rows),
equality and ordering (<, <=, >, >=, BETWEEN) with literals, parameters,
absent strings and an explicit COLLATE, and MIN and MAX of strings.

Grouped queries (GROUP BY an INTEGER, an INTEGER modulo a constant, a
DATE, a string, or two or three of these) compare their groups in order, with and without ORDER BY.

Usage: columnar_types.py DSADB_MODULE.so [ROUNDS]
"""
import datetime
import importlib.util
import random
import sys

CHECKS = [0]
CONTEXT = {}


def load(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def same(a, b):
    if isinstance(a, float) and isinstance(b, float):
        return a == b and (a != 0 or str(a) == str(b))
    if isinstance(a, (list, tuple)) and isinstance(b, (list, tuple)):
        return len(a) == len(b) and all(same(x, y) for x, y in zip(a, b))
    return type(a) is type(b) and a == b


def both(db, sql, params=()):
    db.execute("SET columnar_scans = on")
    try:
        on = ("ok", db.execute(sql, params))
    except Exception as e:  # noqa: BLE001
        on = ("error", type(e).__name__)
    db.execute("SET columnar_scans = off")
    try:
        off = ("ok", db.execute(sql, params))
    except Exception as e:  # noqa: BLE001
        off = ("error", type(e).__name__)
    db.execute("SET columnar_scans = on")
    CHECKS[0] += 1
    assert on[0] == off[0] and (on[0] == "error" or same(on[1], off[1])), (CONTEXT, sql, params, on, off)
    return on


BASE = datetime.datetime(2020, 1, 1)
WIDE = [0.0]                       # The share of dates far apart, this round.


def rand_double(rng):
    k = rng.random()
    if k < 0.08:
        return None
    if k < 0.12:
        return rng.choice([0.0, -0.0, 1e300, -1e300, 5e-324])
    if k < 0.5:
        return float(rng.randint(-50, 50))
    return rng.uniform(-1000, 1000)


def rand_date(rng):
    if rng.random() < 0.08:
        return None
    # Mostly a few weeks (dense keys to group by), sometimes centuries.
    days = rng.randint(0, 60) if rng.random() >= WIDE[0] else rng.randint(-40000, 40000)
    return (BASE + datetime.timedelta(days=days)).date()


def rand_ts(rng):
    if rng.random() < 0.08:
        return None
    return BASE + datetime.timedelta(days=rng.randint(-3000, 3000), seconds=rng.randint(0, 86399),
                                     microseconds=rng.choice([0, 0, rng.randint(0, 999999)]))


def rand_time(rng):
    if rng.random() < 0.08:
        return None
    return datetime.time(rng.randint(0, 23), rng.randint(0, 59), rng.randint(0, 59),
                         rng.choice([0, rng.randint(0, 999999)]))


WORDS = ["", "a", "A", "b", "ab", "ab ", "red", "Red", "verde", "\u00e9t\u00e9", "x" * 40]


def rand_word(rng):
    return None if rng.random() < 0.08 else rng.choice(WORDS)


def rand_short(rng):
    return None if rng.random() < 0.08 else rng.choice([w for w in WORDS if len(w) <= 4])


GEN = {"x": rand_double, "d": rand_date, "ts": rand_ts, "t": rand_time, "s": rand_word, "c": rand_short,
       "n": rand_word}


def literal(column, value):
    if column == "x":
        return "%d" % value if isinstance(value, int) else repr(float(value))
    if column == "d":
        return "DATE '%s'" % value.isoformat()
    if column == "ts":
        return "TIMESTAMP '%s'" % value.isoformat(" ")
    return "TIME '%s'" % value.isoformat()


def constant(rng, column):
    gen = GEN[column]
    v = None
    while v is None:
        v = gen(rng)
    if column == "x" and rng.random() < 0.3:
        v = int(v) if abs(v) < 2e9 else 7
    if rng.random() < 0.5:
        return "?", [v]
    return literal(column, v), []


def text_term(rng):
    column = rng.choice(["s", "s", "s", "c", "n"])
    word = rng.choice(WORDS + ["absent"])
    if column == "c" and len(word) > 4:
        word = "ab"
    op = rng.choice(["=", "<>", "<", "<=", ">", ">="])
    if rng.random() < 0.1:
        # An explicit collation: rows decide.
        return "%s %s 'red' COLLATE NOCASE" % (column, op), []
    if rng.random() < 0.15:
        lo, hi = sorted(rng.sample(WORDS + ["absent", "m"], 2))
        return "%s BETWEEN ? AND ?" % column, [lo, hi]
    if rng.random() < 0.5:
        return ("? %s %s" % (op, column) if rng.random() < 0.3 else "%s %s ?" % (column, op)), [word]
    return "%s %s '%s'" % (column, op, word), []


def term(rng):
    if rng.random() < 0.3:
        return text_term(rng)
    column = rng.choice(["x", "d", "ts", "t", "g", "z"])
    if column == "g":
        return "g %s ?" % rng.choice(["=", "<>", "<", ">="]), [rng.randint(0, 6)]
    if column == "z":
        # The zoned column: left to rows, whatever else the WHERE holds.
        return "z > TIMESTAMP WITH TIME ZONE '2020-06-01 00:00:00+02:00'", []
    if rng.random() < 0.05:
        # Mixed types: a DATE against a TIMESTAMP column, and back.
        return ("ts >= DATE '2020-02-01'", []) if rng.random() < 0.5 else ("d < TIMESTAMP '2020-03-01 12:00:00'", [])
    if rng.random() < 0.25:
        lo, p1 = constant(rng, column)
        hi, p2 = constant(rng, column)
        return "%s BETWEEN %s AND %s" % (column, lo, hi), p1 + p2
    text, params = constant(rng, column)
    op = rng.choice(["=", "<>", "<", "<=", ">", ">="])
    if rng.random() < 0.2:
        return "%s %s %s" % (text, op, column), params
    return "%s %s %s" % (column, op, text), params


def condition(rng, depth):
    """Terms joined by AND and OR, nested in parentheses; parameters in
    the order they appear."""
    if rng.random() < 0.12:
        inner, params = condition(rng, depth + 1)
        return "NOT (%s)" % inner, params
    if depth > 2 or rng.random() < 0.45:
        if rng.random() < 0.15:
            return "%s IS %sNULL" % (rng.choice(["x", "d", "ts", "t", "s", "g"]), rng.choice(["", "NOT "])), []
        return term(rng)
    parts = [condition(rng, depth + 1) for _ in range(rng.randint(2, 3))]
    joiner = rng.choice([" AND ", " OR "])
    params = []
    for _, p in parts:
        params += p
    return "(" + joiner.join(t for t, _ in parts) + ")", params


def query(rng):
    parts = []
    for _ in range(rng.randint(1, 4)):
        column = rng.choice(["x", "d", "ts", "t", "x", "g", "s", "c"])
        kinds = ["count", "min", "max"] if column in ("s", "c") else ["count", "min", "max"] + (["sum", "avg"] if column in ("x", "g") else [])
        parts.append("%s(%s)" % (rng.choice(kinds), column))
    if rng.random() < 0.2:
        parts.append("count(*)")
    key = None
    if rng.random() < 0.35:
        # Grouped: by an INTEGER or a DATE, the groups in the row path's
        # order (no ORDER BY) or sorted.
        key = rng.choice(["g", "d", "g % 3", "s", "s", "g, s", "s, d", "d, g", "g, s, d", "s, c"])
        parts = [key] + [p for p in parts if not p.startswith(("sum(x)", "avg(x)"))] + ["count(*)"]
    sql = "SELECT %s FROM m" % ", ".join(parts)
    params = []
    if rng.random() < 0.7:
        text, params = condition(rng, 0)
        sql += " WHERE " + text
    if key:
        sql += " GROUP BY " + key
        if rng.random() < 0.3:
            sql += " HAVING count(*) > 1"
        if rng.random() < 0.4:
            sql += " ORDER BY 1"
    return sql, tuple(params)


def row(rng, i):
    return (i, rng.randint(0, 6), rand_double(rng), rand_date(rng), rand_ts(rng), rand_time(rng), rand_word(rng),
            rand_short(rng), rand_word(rng))


INSERT = "INSERT INTO m (id, g, x, d, ts, t, s, c, n) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?)"


def write(db, rng, state):
    k = rng.random()
    if k < 0.45:
        state["next"] += 1
        db.execute(INSERT, row(rng, state["next"]))
    elif k < 0.65:
        column = rng.choice(["x", "d", "ts", "t", "s", "c"])
        db.execute("UPDATE m SET %s = ? WHERE id = ?" % column, (GEN[column](rng), rng.randint(1, state["next"])))
    elif k < 0.75:
        db.execute("DELETE FROM m WHERE id = ?", (rng.randint(1, state["next"]),))
    elif k < 0.85:
        db.execute("BEGIN")
        state["next"] += 1
        db.execute(INSERT, row(rng, state["next"]))
        both(db, *query(rng))
        db.execute("ROLLBACK")
    else:
        db.execute("UPDATE m SET z = TIMESTAMP WITH TIME ZONE '2020-07-01 10:00:00+05:00' WHERE id = ?",
                   (rng.randint(1, state["next"]),))


# Keys long enough that their text, not their count, passes a budget.
LONG = "a-group-key-long-enough-that-its-text-counts-against-the-budget-"


def scale(dsadb):
    """Groups by a DATE in the scan's order past its 1024th row, where the
    scan presizes its map: tables large enough, with NULL keys, and WHEREs
    that move the 1024th kept row."""
    db = dsadb.connect(memory_limit=1 << 30)
    db.execute("CREATE TABLE e (id INTEGER PRIMARY KEY, g INTEGER, d DATE, x DOUBLE PRECISION, s VARCHAR(8))")
    for rows, days in ((300000, 365), (60000, 700), (5000, 300), (2000, 1500), (40000, 20000)):
        CONTEXT.update(rows=rows, days=days)
        db.execute("DELETE FROM e")
        db.execute("INSERT INTO e SELECT i, i % 16, CASE WHEN i % 97 = 0 THEN NULL "
                   "ELSE DATE '2024-01-01' + ((i % 9973) * 7919 % ?) END, (i % 1000) * 0.5, "
                   "CASE i % 3 WHEN 0 THEN 'a' WHEN 1 THEN 'b' ELSE 'c' END "
                   "FROM generate_series(1, ?) AS s(i)", (days, rows))
        for where in ("", " WHERE x > 400", " WHERE s = 'b' AND g < 3", " WHERE d >= DATE '2024-03-01'"):
            both(db, "SELECT d, count(*), max(x), min(g) FROM e%s GROUP BY d" % where)
            both(db, "SELECT g, d, count(*), max(x) FROM e%s GROUP BY g, d" % where)
            both(db, "SELECT s, g, count(*), min(d) FROM e%s GROUP BY s, g" % where)
            both(db, "SELECT g, count(d), max(d) FROM e%s GROUP BY g" % where)
    db.close()
    # Groups by strings: few and many, with a sort budget that holds them
    # all and one that sends the scan to a sort part way.
    for budget in (1 << 26, 1 << 16):
        db = dsadb.connect(memory_limit=1 << 30, sort_memory=budget)
        db.execute("CREATE TABLE w (id INTEGER PRIMARY KEY, g INTEGER, s VARCHAR(90), x DOUBLE PRECISION)")
        for rows, kinds, prefix in ((200000, 7, "key-"), (30000, 3000, "key-"), (5000, 4000, "key-"),
                                    (8000, 150, LONG), (8000, 170, LONG), (8000, 190, LONG), (8000, 250, LONG),
                                    (8000, 350, LONG), (8000, 500, LONG)):
            CONTEXT.update(rows=rows, kinds=kinds, budget=budget)
            db.execute("DELETE FROM w")
            db.execute("INSERT INTO w SELECT i, i %% 5, CASE WHEN i %% 89 = 0 THEN NULL WHEN i %% 61 = 0 THEN '' "
                       "ELSE '%s' || ((i %% 7919) * 104729 %% ?) END, (i %% 1000) * 0.25 "
                       "FROM generate_series(1, ?) AS s(i)" % prefix, (kinds, rows))
            for where in ("", " WHERE x > 100", " WHERE s <> 'key-3' AND g < 2"):
                both(db, "SELECT s, count(*), max(x), min(g), count(s) FROM w%s GROUP BY s" % where)
                both(db, "SELECT s, count(*) FROM w%s GROUP BY s HAVING count(*) > 2 ORDER BY 2 DESC, 1" % where)
                both(db, "SELECT s, count(*) FROM w%s GROUP BY s" % where)
                both(db, "SELECT g, s, count(*), max(x) FROM w%s GROUP BY g, s" % where)
        db.close()


def main():
    dsadb = load(sys.argv[1])
    rounds = int(sys.argv[2]) if len(sys.argv) > 2 else 6
    for seed in range(rounds):
        rng = random.Random(seed)
        CONTEXT["seed"] = seed
        WIDE[0] = 0.0 if seed % 3 else 0.15
        db = dsadb.connect()
        db.execute("CREATE TABLE m (id INTEGER PRIMARY KEY, g INTEGER, x DOUBLE PRECISION, d DATE, ts TIMESTAMP, "
                   "t TIME, z TIMESTAMP WITH TIME ZONE, s VARCHAR(60), c CHAR(4), n TEXT COLLATE NOCASE)" +
                   (" WITH (storage = column)" if seed % 2 else ""))
        state = {"next": 0}
        for _ in range(rng.choice([80, 300])):
            state["next"] += 1
            db.execute(INSERT, row(rng, state["next"]))
        both(db, "SELECT min(x), max(d), min(ts), max(t), count(s), count(*) FROM m WHERE g >= 0 AND s <> 'q'")
        columns = db.execute("SELECT mirror_columns FROM dsadb_storage WHERE relname = 'm'")[0][0]
        assert columns == 6, ("typed columns mirrored", seed, columns)
        for step in range(250):
            CONTEXT["step"] = step
            if rng.random() < 0.3:
                try:
                    write(db, rng, state)
                except dsadb.Error:
                    try:
                        db.execute("ROLLBACK")
                    except dsadb.Error:
                        pass
            both(db, *query(rng))
        used = db.execute("SELECT mirror_builds + mirror_catch_ups FROM dsadb_storage WHERE relname = 'm'")[0][0]
        assert used > 0, ("the mirror never answered", seed)
        db.close()
    scale(dsadb)
    print("columnar types: %d checks passed" % CHECKS[0])


if __name__ == "__main__":
    main()
