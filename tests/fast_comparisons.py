"""Comparisons WHERE decides without the interpreter: numbers of any
exact or approximate type, dates and timestamps, and booleans, beside
literals, parameters and columns, under NOT, AND, OR and BETWEEN
[SYMMETRIC] with NULL bounds. Each random predicate counts the rows
WHERE passes and the rows a CASE of the select list (the interpreter)
finds true; exact numbers of up to 30 digits and of mixed scales also
compare as Python's decimal compares them, in WHERE and in ORDER BY.

Usage: fast_comparisons.py MODULE [ROUNDS]"""
import datetime
import decimal
import importlib.util
import random
import sys

spec = importlib.util.spec_from_file_location("dsadb", sys.argv[1])
dsadb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dsadb)
CHECKS = [0]
SKIPPED = [0]
COLUMNS = {
    "number": ["i", "b", "n", "m", "f"],
    "datetime": ["d", "s", "z"],
    "boolean": ["g"],
    "text": ["c"],
}
WORDS = ["", "a", "ab", "abc", "b", "B", "ba", "a b", "zz"]


def check(got, want, context):
    CHECKS[0] += 1
    assert got == want, (context, got, want)


def a_decimal(rng, digits, scale):
    """A decimal of up to digits digits, scale of them after the point."""
    if rng.random() < 0.1:
        return decimal.Decimal(0)
    count = rng.randint(1, digits)
    text = "".join(rng.choice("0123456789") for _ in range(count)).rjust(scale + 1, "0")
    value = decimal.Decimal(text[:len(text) - scale] + ("." + text[len(text) - scale:] if scale else ""))
    return -value if rng.random() < 0.4 else value


def a_day(rng):
    return datetime.date(1990, 1, 1) + datetime.timedelta(days=rng.randrange(4000))


def row(rng, key):
    values = [key]
    values.append(None if rng.random() < 0.1 else rng.randint(-50, 50))
    values.append(None if rng.random() < 0.1 else rng.choice([rng.randint(-50, 50), rng.randint(-1 << 40, 1 << 40)]))
    values.append(None if rng.random() < 0.1 else a_decimal(rng, 6, 2))
    values.append(None if rng.random() < 0.1 else a_decimal(rng, rng.choice([4, 18, 25]), 5))
    values.append(None if rng.random() < 0.1 else rng.choice([rng.randint(-50, 50) / 4.0, rng.uniform(-1e6, 1e6)]))
    day = a_day(rng)
    values.append(None if rng.random() < 0.1 else day)
    values.append(None if rng.random() < 0.1 else
                  datetime.datetime.combine(rng.choice([day, a_day(rng)]),
                                            rng.choice([datetime.time(0, 0), datetime.time(rng.randrange(24),
                                                                                           rng.randrange(60))])))
    values.append(None if rng.random() < 0.1 else
                  datetime.datetime.combine(a_day(rng), datetime.time(rng.randrange(24)),
                                            datetime.timezone(datetime.timedelta(hours=rng.randint(-5, 5)))))
    values.append(None if rng.random() < 0.15 else rng.random() < 0.5)
    values.append(None if rng.random() < 0.1 else rng.choice(WORDS))
    return tuple(values)


def literal(rng, kind):
    if rng.random() < 0.08:
        return "NULL"
    if kind == "number":
        return rng.choice([
            str(rng.randint(-50, 50)),
            str(a_decimal(rng, 4, 2)),
            str(a_decimal(rng, 6, rng.choice([0, 1, 3, 5]))),
            str(a_decimal(rng, 24, 4)),
            "%r" % (rng.randint(-50, 50) / 4.0) + "::DOUBLE PRECISION",
            "CAST(%d AS BIGINT)" % rng.randint(-1 << 40, 1 << 40),
        ])
    if kind == "datetime":
        day = a_day(rng)
        return rng.choice([
            "DATE '%s'" % day,
            "TIMESTAMP '%s %02d:%02d:00'" % (day, rng.randrange(24), rng.randrange(60)),
            "TIMESTAMP '%s 00:00:00'" % day,
            "TIMESTAMPTZ '%s 12:00:00+02'" % day,
            "DATE 'infinity'", "DATE '-infinity'",
        ])
    if kind == "text":
        return "'%s'" % rng.choice(WORDS)
    return rng.choice(["TRUE", "FALSE"])


def parameter(rng, kind):
    """A value for ?: the types a driver binds."""
    if rng.random() < 0.08:
        return None
    if kind == "number":
        return rng.choice([rng.randint(-50, 50), a_decimal(rng, 4, 2), a_decimal(rng, 22, 3),
                           rng.randint(-50, 50) / 4.0])
    if kind == "datetime":
        day = a_day(rng)
        return rng.choice([day, datetime.datetime.combine(day, datetime.time(rng.randrange(24)))])
    if kind == "text":
        return rng.choice(WORDS)
    return rng.random() < 0.5


def operand(rng, kind, params):
    r = rng.random()
    if r < 0.3:
        return rng.choice(COLUMNS[kind])
    if r < 0.45:
        params.append(parameter(rng, kind))
        return "?"
    return literal(rng, kind)


def comparison(rng, params):
    kind = rng.choice(["number", "number", "datetime", "datetime", "boolean", "text"])
    column = rng.choice(COLUMNS[kind])
    shape = rng.random()
    if shape < 0.3 and kind != "boolean":
        modifier = rng.choice(["", "NOT "]) if rng.random() < 0.2 else ""
        symmetric = "SYMMETRIC " if rng.random() < 0.3 else ""
        low = operand(rng, kind, params)
        return "%s %sBETWEEN %s%s AND %s" % (column, modifier, symmetric, low, operand(rng, kind, params))
    if shape < 0.4:
        return "%s IS %sNULL" % (column, rng.choice(["", "NOT "]))
    return "%s %s %s" % (column, rng.choice(["=", "<>", "<", "<=", ">", ">="]), operand(rng, kind, params))


def predicate(rng, params, depth=0):
    r = rng.random()
    if depth < 2 and r < 0.25:
        left = predicate(rng, params, depth + 1)
        return "(%s %s %s)" % (left, rng.choice(["AND", "OR"]), predicate(rng, params, depth + 1))
    if depth < 2 and r < 0.35:
        return "NOT (%s)" % predicate(rng, params, depth + 1)
    return comparison(rng, params)


def exact(db, rng):
    """n (scale 2) against m (scale 5, up to 25 digits) and literals: the
    comparisons and the order Python's decimal gives."""
    rows = db.execute("SELECT id, n, m FROM t WHERE n IS NOT NULL AND m IS NOT NULL")
    for op, test in (("<", lambda x, y: x < y), ("=", lambda x, y: x == y), (">=", lambda x, y: x >= y)):
        got = [r[0] for r in db.execute("SELECT id FROM t WHERE n %s m ORDER BY id" % op)]
        check(got, sorted(r[0] for r in rows if test(r[1], r[2])), "n %s m" % op)
        got = [r[0] for r in db.execute("SELECT id FROM t WHERE m %s n ORDER BY id" % op)]
        check(got, sorted(r[0] for r in rows if test(r[2], r[1])), "m %s n" % op)
    for _ in range(40):
        value = a_decimal(rng, rng.choice([3, 8, 20, 26]), rng.choice([0, 1, 2, 5, 7]))
        got = [r[0] for r in db.execute("SELECT id FROM t WHERE m < %s ORDER BY id" % value)]
        want = sorted(r[0] for r in db.execute("SELECT id, m FROM t WHERE m IS NOT NULL") if r[1] < value)
        check(got, want, "m < %s" % value)
        got = [r[0] for r in db.execute("SELECT id FROM t WHERE n BETWEEN %s AND ? ORDER BY id" % value,
                                        (decimal.Decimal(value) + 1,))]
        want = sorted(r[0] for r in db.execute("SELECT id, n FROM t WHERE n IS NOT NULL")
                      if value <= r[1] <= value + 1)
        check(got, want, "n BETWEEN %s AND %s + 1" % (value, value))
    got = [r[1] for r in db.execute("SELECT id, m FROM t WHERE m IS NOT NULL ORDER BY m, id")]
    check(got, sorted(r[1] for r in db.execute("SELECT id, m FROM t WHERE m IS NOT NULL")), "ORDER BY m")


def main():
    rounds = int(sys.argv[2]) if len(sys.argv) > 2 else 4
    rng = random.Random(20261230)
    for _ in range(rounds):
        db = dsadb.connect()
        db.execute("SET TIME ZONE 'Europe/Rome'")
        db.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, i INTEGER, b BIGINT, n DECIMAL(8,2), m DECIMAL(30,5), "
                   "f DOUBLE PRECISION, d DATE, s TIMESTAMP, z TIMESTAMPTZ, g BOOLEAN, c VARCHAR(8))")
        db.executemany("INSERT INTO t VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)", [row(rng, k) for k in range(300)])
        for _ in range(400):
            params = []
            p = predicate(rng, params)
            try:
                slow = db.execute("SELECT sum(CASE WHEN %s THEN 1 ELSE 0 END), sum(CASE WHEN %s THEN id END) "
                                  "FROM t" % (p, p), params + params)
            except dsadb.Error:
                # A parameter of another type than its column's: refused
                # either way.
                SKIPPED[0] += 1
                continue
            fast = db.execute("SELECT count(*), sum(id) FROM t WHERE %s" % p, params)
            check(fast, slow, (p, params))
            fast = db.execute("SELECT count(*) FROM t WHERE NOT (%s)" % p, params)
            slow = db.execute("SELECT sum(CASE WHEN NOT (%s) THEN 1 ELSE 0 END) FROM t" % p, params)
            check(fast, slow, ("NOT (%s)" % p, params))
        exact(db, rng)
        db.close()
    # x BETWEEN y AND NULL is FALSE when x < y, as x >= y AND x <= NULL is.
    db = dsadb.connect()
    db.execute("CREATE TABLE u (a INTEGER, d DATE, n DECIMAL(6,2))")
    db.execute("INSERT INTO u VALUES (10, DATE '2020-05-01', 1.50), (3, DATE '2019-01-01', 0.25)")
    for p, want in (("a BETWEEN NULL AND 5", 1), ("a BETWEEN 5 AND NULL", 1), ("a BETWEEN SYMMETRIC NULL AND 5", 0),
                    ("d BETWEEN NULL AND DATE '2020-01-01'", 1), ("n BETWEEN 1 AND NULL", 1),
                    ("a BETWEEN NULL AND NULL", 0)):
        check(db.execute("SELECT count(*) FROM u WHERE NOT (%s)" % p), [(want,)], "NOT (%s)" % p)
    db.close()
    print("fast comparisons: %d checks passed (%d predicates refused)" % (CHECKS[0], SKIPPED[0]))


if __name__ == "__main__":
    main()
