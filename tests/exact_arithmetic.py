"""Sums, differences and products of exact numbers (INTEGER, BIGINT and
DECIMAL of any scale, small ones computed as machine words and the rest
as decimal digits) give Python's decimal results, digit for digit and
scale for scale; BIGINT results past its range fail as out of range, and
DECIMAL results past 38 digits as an overflow. Aggregates over them
(SUM, AVG) agree too.

Usage: exact_arithmetic.py MODULE [ROUNDS]"""
import decimal
import importlib.util
import random
import sys

spec = importlib.util.spec_from_file_location("dsadb", sys.argv[1])
dsadb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dsadb)
CHECKS = [0]
decimal.getcontext().prec = 120
BIGINT = (-(1 << 63), (1 << 63) - 1)


def check(got, want, context):
    CHECKS[0] += 1
    assert got == want, (context, got, want)


def number(rng):
    """A literal and its value: an INTEGER, a BIGINT or a DECIMAL."""
    kind = rng.random()
    if kind < 0.25:
        v = rng.choice([0, 1, -1, rng.randint(-1000, 1000), rng.randint(-(1 << 31) + 1, (1 << 31) - 1)])
        return str(v), decimal.Decimal(v), "INTEGER"
    if kind < 0.45:
        v = rng.choice([rng.randint(-(1 << 40), 1 << 40), rng.randint(BIGINT[0], BIGINT[1]),
                        rng.choice([BIGINT[0], BIGINT[1], 10 ** 18, -10 ** 18, 10 ** 18 - 1])])
        return "CAST(%d AS BIGINT)" % v, decimal.Decimal(v), "BIGINT"
    digits = rng.choice([1, 2, 5, 9, 12, 17, 18, 19, 20, 25, 30, 37])
    scale = rng.randint(0, min(digits, 20))
    text = "".join(rng.choice("0123456789") for _ in range(digits))
    if rng.random() < 0.1:
        text = "0" * digits
    elif rng.random() < 0.1:
        text = "9" * digits
    v = decimal.Decimal(("-" if rng.random() < 0.4 else "") + text[:digits - scale] + "." + text[digits - scale:]
                        if scale else ("-" if rng.random() < 0.4 else "") + text)
    return "CAST(%s AS DECIMAL(38,%d))" % (v, scale), v, "DECIMAL"


def expected(op, x, y, kx, ky):
    """The result's text, or the error's class."""
    r = x + y if op == "+" else x - y if op == "-" else x * y
    if kx in ("INTEGER", "BIGINT") and ky in ("INTEGER", "BIGINT"):
        if kx == ky == "INTEGER":
            return "integer" if not -(1 << 31) <= r < (1 << 31) else str(int(r))
        return "bigint" if not BIGINT[0] <= r <= BIGINT[1] else str(int(r))
    scale = max(-x.as_tuple().exponent, -y.as_tuple().exponent) if op != "*" else \
        -x.as_tuple().exponent - y.as_tuple().exponent
    coefficient = int(r.scaleb(scale))
    # A result wider than a decimal holds drops the zeros that end it, as
    # far as its scale allows.
    while scale and (len(str(abs(coefficient))) > 38 or scale > 38) and coefficient % 10 == 0:
        coefficient //= 10
        scale -= 1
    if (coefficient and len(str(abs(coefficient))) > 38) or scale > 38:
        return "overflow"
    text = "{:f}".format(decimal.Decimal(coefficient).scaleb(-scale))
    if text.startswith("-") and coefficient == 0:
        text = text[1:]
    return text


def main():
    rounds = int(sys.argv[2]) if len(sys.argv) > 2 else 3
    rng = random.Random(20261230)
    db = dsadb.connect()
    for _ in range(rounds * 1000):
        (a, x, kx), (b, y, ky) = number(rng), number(rng)
        op = rng.choice("+-*")
        want = expected(op, x, y, kx, ky)
        sql = "SELECT CAST(%s %s %s AS TEXT)" % (a, op, b)
        try:
            got = db.execute(sql)[0][0]
        except dsadb.Error as e:
            message = str(e)
            got = ("bigint" if "bigint out of range" in message else "integer" if "integer out of range" in message
                   else "overflow" if "overflow" in message else message)
        if got not in ("bigint", "integer", "overflow") and want not in ("bigint", "integer", "overflow") and \
                "e" in got.lower():
            got = str(decimal.Decimal(got))
        check(got, want, sql)
    # Aggregates over a column of mixed scales and sizes.
    for _ in range(rounds):
        db.execute("CREATE TABLE t (g INTEGER, v DECIMAL(30,4), w DECIMAL(10,2))")
        rows = []
        for i in range(500):
            v = decimal.Decimal(rng.randint(-10 ** rng.choice([3, 8, 15, 22]), 10 ** rng.choice([3, 8, 15, 22]))) \
                .scaleb(-4)
            w = decimal.Decimal(rng.randint(-10 ** 7, 10 ** 7)).scaleb(-2)
            rows.append((i % 7, v, w))
        db.executemany("INSERT INTO t VALUES (?, ?, ?)", rows)
        got = db.execute("SELECT g, sum(v), sum(w), sum(v * w), sum(w * (1 - w)), avg(w), min(v - w), max(v + w) "
                         "FROM t GROUP BY g ORDER BY g")
        for g, sv, sw, svw, sww, aw, mn, mx in got:
            mine = [r for r in rows if r[0] == g]
            check(sv, sum(r[1] for r in mine), "sum(v) %d" % g)
            check(sw, sum(r[2] for r in mine), "sum(w) %d" % g)
            check(svw, sum(r[1] * r[2] for r in mine), "sum(v * w) %d" % g)
            check(sww, sum(r[2] * (1 - r[2]) for r in mine), "sum(w * (1 - w)) %d" % g)
            mean = sum(r[2] for r in mine) / len(mine)
            # PostgreSQL's AVG: at least 16 significant digits.
            check(abs(aw - mean) <= abs(mean) * decimal.Decimal("1e-15") + decimal.Decimal("1e-16"), True,
                  ("avg(w)", g, aw, mean))
            check(mn, min(r[1] - r[2] for r in mine), "min(v - w) %d" % g)
            check(mx, max(r[1] + r[2] for r in mine), "max(v + w) %d" % g)
        db.execute("DROP TABLE t")
    db.close()
    print("exact arithmetic: %d checks passed" % CHECKS[0])


if __name__ == "__main__":
    main()
