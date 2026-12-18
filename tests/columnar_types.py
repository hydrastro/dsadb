#!/usr/bin/env python3
"""Column mirrors of DOUBLE, DATE, TIME and TIMESTAMP columns.

Random tables of those types (and a TIMESTAMP WITH TIME ZONE, which the
mirror leaves to rows), random writes, and random aggregates (COUNT,
MIN, MAX, SUM, AVG) under random WHEREs: comparisons and BETWEEN with
literals and parameters of the column's type, INTEGER constants against
DOUBLEs, and mixed types the mirror must refuse. Every query runs with
columnar_scans on and off; results must be equal, values and types.
DOUBLEs include -0.0, which the mirror has no key for.

Grouped queries (GROUP BY an INTEGER, an INTEGER modulo a constant, or
a DATE) compare their groups in order, with and without ORDER BY.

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


GEN = {"x": rand_double, "d": rand_date, "ts": rand_ts, "t": rand_time}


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


def term(rng):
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


def query(rng):
    parts = []
    for _ in range(rng.randint(1, 4)):
        column = rng.choice(["x", "d", "ts", "t", "x", "g"])
        kinds = ["count", "min", "max"] + (["sum", "avg"] if column in ("x", "g") else [])
        parts.append("%s(%s)" % (rng.choice(kinds), column))
    if rng.random() < 0.2:
        parts.append("count(*)")
    key = None
    if rng.random() < 0.35:
        # Grouped: by an INTEGER or a DATE, the groups in the row path's
        # order (no ORDER BY) or sorted.
        key = rng.choice(["g", "d", "g % 3"])
        parts = [key] + [p for p in parts if not p.startswith(("sum(x)", "avg(x)"))] + ["count(*)"]
    sql = "SELECT %s FROM m" % ", ".join(parts)
    params = []
    if rng.random() < 0.7:
        terms = [term(rng) for _ in range(rng.randint(1, 3))]
        sql += " WHERE " + " AND ".join(t for t, _ in terms)
        for _, p in terms:
            params += p
    if key:
        sql += " GROUP BY " + key
        if rng.random() < 0.3:
            sql += " HAVING count(*) > 1"
        if rng.random() < 0.4:
            sql += " ORDER BY 1"
    return sql, tuple(params)


def row(rng, i):
    return (i, rng.randint(0, 6), rand_double(rng), rand_date(rng), rand_ts(rng), rand_time(rng))


def write(db, rng, state):
    k = rng.random()
    if k < 0.45:
        state["next"] += 1
        db.execute("INSERT INTO m (id, g, x, d, ts, t) VALUES (?, ?, ?, ?, ?, ?)", row(rng, state["next"]))
    elif k < 0.65:
        column = rng.choice(["x", "d", "ts", "t"])
        db.execute("UPDATE m SET %s = ? WHERE id = ?" % column, (GEN[column](rng), rng.randint(1, state["next"])))
    elif k < 0.75:
        db.execute("DELETE FROM m WHERE id = ?", (rng.randint(1, state["next"]),))
    elif k < 0.85:
        db.execute("BEGIN")
        state["next"] += 1
        db.execute("INSERT INTO m (id, g, x, d, ts, t) VALUES (?, ?, ?, ?, ?, ?)", row(rng, state["next"]))
        both(db, *query(rng))
        db.execute("ROLLBACK")
    else:
        db.execute("UPDATE m SET z = TIMESTAMP WITH TIME ZONE '2020-07-01 10:00:00+05:00' WHERE id = ?",
                   (rng.randint(1, state["next"]),))


def main():
    dsadb = load(sys.argv[1])
    rounds = int(sys.argv[2]) if len(sys.argv) > 2 else 6
    for seed in range(rounds):
        rng = random.Random(seed)
        CONTEXT["seed"] = seed
        WIDE[0] = 0.0 if seed % 3 else 0.15
        db = dsadb.connect()
        db.execute("CREATE TABLE m (id INTEGER PRIMARY KEY, g INTEGER, x DOUBLE PRECISION, d DATE, ts TIMESTAMP, "
                   "t TIME, z TIMESTAMP WITH TIME ZONE)" + (" WITH (storage = column)" if seed % 2 else ""))
        state = {"next": 0}
        for _ in range(rng.choice([80, 300])):
            state["next"] += 1
            db.execute("INSERT INTO m (id, g, x, d, ts, t) VALUES (?, ?, ?, ?, ?, ?)", row(rng, state["next"]))
        both(db, "SELECT min(x), max(d), min(ts), max(t), count(*) FROM m WHERE g >= 0")
        columns = db.execute("SELECT mirror_columns FROM dsadb_storage WHERE relname = 'm'")[0][0]
        assert columns == 5, ("typed columns mirrored", seed, columns)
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
    print("columnar types: %d checks passed" % CHECKS[0])


if __name__ == "__main__":
    main()
