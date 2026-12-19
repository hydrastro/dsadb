#!/usr/bin/env python3
"""Arrow export (arrow.c, db_arrow.h) against the rows dsadb returns.

Random tables of every exportable type, NULLs included, are read both
ways: Connection.execute's tuples and Connection.arrow's stream through
pyarrow, in random chunk sizes. Each value must be the one the tuples
give, in Arrow's type for the column (decimal128 with the column's
precision and scale, timestamp[us] in UTC for zoned ones, duration[us]
for day-time intervals, month_day_nano for year-month ones, lists for
arrays), for whole tables and for queries that compute columns. polars
and pandas read the same streams. Then the edges: an error in a later
chunk, a decimal whose scale grows after the first chunk, a stream read
twice, a statement released unread, a connection closed while a stream
is open, parameters, and an empty result.

    python3 tests/arrow.py MODULE [SEEDS] [FIRST]
"""
import datetime
import decimal
import importlib.util
import random
import sys

D = decimal.Decimal


def load_module(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def text_value(rng):
    return "".join(rng.choice("abc xyz'\\é€😀\t") for _ in range(rng.randint(0, 12)))


def random_date(rng):
    return datetime.date(1, 1, 1) + datetime.timedelta(days=rng.randint(0, 3652058))


def random_time(rng):
    return datetime.time(rng.randint(0, 23), rng.randint(0, 59), rng.randint(0, 59),
                         rng.choice([0, rng.randint(0, 999999)]))


TYPES = {
    "INTEGER": (lambda rng: rng.randint(-2 ** 31, 2 ** 31 - 1), str, "int32"),
    "SMALLINT": (lambda rng: rng.randint(-32768, 32767), str, "int32"),
    "BIGINT": (lambda rng: rng.randint(-2 ** 63 + 1, 2 ** 63 - 1), str, "int64"),
    "DOUBLE PRECISION": (lambda rng: rng.choice([0.0, -1.5, rng.uniform(-1e12, 1e12), rng.uniform(-1, 1) * 1e-300]),
                         lambda v: "CAST('%r' AS DOUBLE PRECISION)" % v, "double"),
    "DECIMAL(10,2)": (lambda rng: D(rng.randint(-10 ** 10 + 1, 10 ** 10 - 1)).scaleb(-2),
                      lambda v: format(v, "f"), "decimal128(10, 2)"),
    "DECIMAL(38,9)": (lambda rng: D(rng.randint(-10 ** 38 + 1, 10 ** 38 - 1)).scaleb(-9),
                      lambda v: format(v, "f"), "decimal128(38, 9)"),
    "NUMERIC(5,0)": (lambda rng: D(rng.randint(-99999, 99999)), lambda v: format(v, "f"), "decimal128(5, 0)"),
    "TEXT": (text_value, lambda v: "'" + v.replace("'", "''") + "'", "string"),
    "BOOLEAN": (lambda rng: rng.random() < 0.5, lambda v: "TRUE" if v else "FALSE", "bool"),
    "DATE": (random_date, lambda v: "DATE '%s'" % v.isoformat(), "date32[day]"),
    "TIME": (random_time, lambda v: "TIME '%s'" % v.isoformat(), "time64[us]"),
    "TIMESTAMP": (lambda rng: datetime.datetime.combine(random_date(rng), random_time(rng)),
                  lambda v: "TIMESTAMP '%s'" % v.isoformat(" "), "timestamp[us]"),
    "TIMESTAMP WITH TIME ZONE": (
        lambda rng: datetime.datetime.combine(
            datetime.date(1900, 1, 1) + datetime.timedelta(days=rng.randint(0, 80000)), random_time(rng),
            datetime.timezone(datetime.timedelta(minutes=15 * rng.randint(-48, 56)))),
        lambda v: "TIMESTAMP WITH TIME ZONE '%s'" % v.isoformat(" "), "timestamp[us, tz=UTC]"),
    "INTERVAL YEAR TO MONTH": (lambda rng: rng.randint(-120000, 120000),
                               lambda v: "INTERVAL '%s%d-%d' YEAR TO MONTH" % ("-" if v < 0 else "", abs(v) // 12,
                                                                              abs(v) % 12),
                               "month_day_nano_interval"),
    "INTERVAL DAY TO SECOND": (lambda rng: datetime.timedelta(microseconds=rng.randint(-10 ** 15, 10 ** 15)),
                               lambda v: "INTERVAL '%s' DAY TO SECOND" % interval_text(v), "duration[us]"),
    "VARBINARY(16)": (lambda rng: bytes(rng.randint(0, 255) for _ in range(rng.randint(0, 16))),
                      lambda v: "X'%s'" % v.hex(), "binary"),
    "INTEGER ARRAY[4]": (lambda rng: [rng.choice([None, rng.randint(-99, 99)]) for _ in range(rng.randint(0, 4))],
                         lambda v: "ARRAY[%s]" % ", ".join("NULL" if x is None else str(x) for x in v)
                         if v else "CAST(ARRAY[] AS INTEGER ARRAY[4])", "list<item: int32>"),
    "TEXT ARRAY[3]": (lambda rng: [rng.choice([None, text_value(rng)]) for _ in range(rng.randint(1, 3))],
                      lambda v: "ARRAY[%s]" % ", ".join("NULL" if x is None else "'" + x.replace("'", "''") + "'"
                                                       for x in v), "list<item: string>"),
}


def interval_text(v):
    sign = "-" if v < datetime.timedelta(0) else ""
    v = abs(v)
    seconds = v.seconds
    return "%s%d %02d:%02d:%02d.%06d" % (sign, v.days, seconds // 3600, seconds // 60 % 60, seconds % 60,
                                         v.microseconds)


def expected(kind, value):
    """What pyarrow's to_pylist gives for a value execute() gave."""
    if value is None:
        return None
    if kind.startswith("DECIMAL") or kind.startswith("NUMERIC"):
        return D(value)
    if kind == "DATE":
        return datetime.date.fromisoformat(value)
    if kind == "TIME":
        return datetime.time.fromisoformat(value)
    if kind == "TIMESTAMP":
        return datetime.datetime.fromisoformat(value)
    if kind == "TIMESTAMP WITH TIME ZONE":
        return datetime.datetime.fromisoformat(value)
    if kind == "INTERVAL YEAR TO MONTH":
        negative = value.startswith("-")
        years, months = value.lstrip("-").split("-")
        n = int(years) * 12 + int(months)
        return (-n if negative else n, 0, 0)
    if kind == "INTERVAL DAY TO SECOND":
        negative = value.startswith("-")
        text = value.lstrip("-")
        days = 0
        if " " in text:
            d, text = text.split(" ")
            days = int(d)
        h, m, s = text.split(":")
        whole, _, fraction = s.partition(".")
        micros = int((fraction + "000000")[:6]) if fraction else 0
        delta = datetime.timedelta(days=days, hours=int(h), minutes=int(m), seconds=int(whole), microseconds=micros)
        return -delta if negative else delta
    return value


def got(kind, value):
    if kind == "INTERVAL YEAR TO MONTH" and value is not None:
        return (value.months, value.days, value.nanoseconds)
    return value


class Checks:
    def __init__(self):
        self.count = 0

    def eq(self, a, b, what):
        self.count += 1
        if a != b:
            raise AssertionError("%s: got %r, want %r" % (what, a, b))


def compare(dsadb, pa, db, sql, kinds, checks, chunk_rows=0, types=None):
    rows = db.execute(sql)
    table = pa.table(db.arrow(sql, chunk_rows=chunk_rows))
    checks.eq(table.num_rows, len(rows), "rows of " + sql[:60])
    if types:
        checks.eq([str(f.type) for f in table.schema], types, "types of " + sql[:60])
    columns = [table.column(i).to_pylist() for i in range(table.num_columns)]
    for r, row in enumerate(rows):
        for c, kind in enumerate(kinds):
            checks.eq(got(kind, columns[c][r]), expected(kind, row[c]),
                      "%s row %d column %d (%s)" % (sql[:50], r, c, kind))
    return table


def failure(fn):
    try:
        fn()
    except Exception as exc:
        return exc
    return None


def edges(dsadb, pa, pl, checks):
    db = dsadb.connect()
    # An error in a later chunk surfaces as the stream's.
    exc = failure(lambda: pa.table(db.arrow("SELECT 10 / (value - 3000) FROM generate_series(1, 5000)",
                                            chunk_rows=1000)))
    checks.eq(exc is not None and "division by zero" in str(exc), True, "an error in a later chunk: %r" % exc)
    # A decimal scale the first chunk fixes.
    t = pa.table(db.arrow("SELECT x FROM (VALUES (1.5), (2.25)) AS v(x)"))
    checks.eq(str(t.schema[0].type), "decimal128(38, 2)", "the first chunk's scale")
    checks.eq(t.column(0).to_pylist(), [D("1.50"), D("2.25")], "values at that scale")
    values = "SELECT x FROM (VALUES %s, (2.25)) AS v(x)" % ", ".join(["(1.5)"] * 200)
    exc = failure(lambda: pa.table(db.arrow(values, chunk_rows=1)))
    checks.eq(exc is not None and "CAST" in str(exc), True, "a scale that grows: %r" % exc)
    checks.eq(pa.table(db.arrow(values)).column(0).to_pylist()[-2:], [D("1.50"), D("2.25")], "one chunk's scale")
    # Read once.
    r = db.arrow("SELECT 1")
    pa.table(r)
    exc = failure(lambda: pa.table(r))
    checks.eq(getattr(exc, "sqlstate", None), "55000", "a second read")
    # Released unread, and the connection closes.
    r = db.arrow("SELECT value FROM generate_series(1, 10)")
    del r
    # Parameters.
    checks.eq(pa.table(db.arrow("SELECT CAST(? AS INTEGER) + 1 AS n, ? AS s", (41, "x"))).to_pylist(),
              [{"n": 42, "s": "x"}], "parameters")
    # Empty results keep their types.
    db.execute("CREATE TABLE e (d DECIMAL(7,3), t TIMESTAMP, a INTEGER ARRAY[2])")
    t = pa.table(db.arrow("SELECT * FROM e"))
    checks.eq((t.num_rows, [str(f.type) for f in t.schema]),
              (0, ["decimal128(7, 3)", "timestamp[us]", "list<item: int32>"]), "an empty result")
    # A connection closed while a stream is open refuses, then closes.
    reader = pa.RecordBatchReader.from_stream(db.arrow("SELECT value FROM generate_series(1, 100000)"))
    exc = failure(db.close)
    checks.eq(exc is not None, True, "close beside an open stream")
    checks.eq(reader.read_all().num_rows, 100000, "the stream still reads")
    del reader
    db.close()
    # polars and pandas read the same stream.
    db = dsadb.connect(memory_limit=1 << 30)
    db.execute("CREATE TABLE p (k INTEGER, v DOUBLE PRECISION, s TEXT, d DECIMAL(9,3), ts TIMESTAMP)")
    db.execute("INSERT INTO p SELECT value, value * 0.25, 'k' || CAST(value AS TEXT), value / 8.0, "
               "TIMESTAMP '2020-01-01 00:00:00' + value * INTERVAL '1' MINUTE FROM generate_series(1, 70000)")
    frame = pl.DataFrame(db.arrow("SELECT * FROM p ORDER BY k", chunk_rows=8192))
    checks.eq(frame.shape, (70000, 5), "polars' shape")
    checks.eq(frame["k"].cast(pl.Int64).sum(), 70000 * 70001 // 2, "polars' sum")
    checks.eq(str(frame["d"].dtype).startswith("Decimal"), True, "polars' decimal")
    checks.eq(frame["s"][69999], "k70000", "polars' text")
    pandas = pa.table(db.arrow("SELECT * FROM p WHERE k <= 3 ORDER BY k")).to_pandas()
    checks.eq(list(pandas["v"]), [0.25, 0.5, 0.75], "pandas")
    db.close()


def main():
    dsadb = load_module(sys.argv[1])
    seeds = int(sys.argv[2]) if len(sys.argv) > 2 else 12
    first = int(sys.argv[3]) if len(sys.argv) > 3 else 1
    try:
        import pyarrow as pa
        import polars as pl
    except ImportError:
        print("arrow: pyarrow or polars is missing, skipped")
        return
    checks = Checks()
    for seed in range(first, first + seeds):
        rng = random.Random(seed)
        db = dsadb.connect()
        try:
            kinds = rng.sample(sorted(TYPES), rng.randint(3, len(TYPES)))
            columns = ", ".join('"c%d" %s' % (i, kind) for i, kind in enumerate(kinds))
            db.execute("CREATE TABLE t (%s)" % columns)
            rows = rng.randint(0, 300)
            for _ in range(rows):
                values = [("NULL" if rng.random() < 0.2 else TYPES[kind][1](TYPES[kind][0](rng))) for kind in kinds]
                db.execute("INSERT INTO t VALUES (%s)" % ", ".join(values))
            chunk = rng.choice([0, 1, 7, 64, 1000])
            compare(dsadb, pa, db, "SELECT * FROM t", kinds, checks, chunk, [TYPES[k][2] for k in kinds])
            # Columns computed: arithmetic, CASTs, CASE and aggregates.
            numeric = [i for i, k in enumerate(kinds) if k in ("INTEGER", "BIGINT", "DOUBLE PRECISION")]
            if numeric:
                c = numeric[0]
                compare(dsadb, pa, db, 'SELECT "c%d" / 3, CAST("c%d" AS TEXT), CASE WHEN "c%d" > 0 THEN 1 END '
                        'FROM t' % (c, c, c), [kinds[c], "TEXT", "INTEGER"], checks, chunk)
            groups = [i for i, k in enumerate(kinds) if k in ("TEXT", "BOOLEAN", "DATE")]
            if groups:
                g = groups[0]
                compare(dsadb, pa, db, 'SELECT "c%d", COUNT(*) FROM t GROUP BY "c%d" ORDER BY 2, 1' % (g, g),
                        [kinds[g], "BIGINT"], checks, chunk)
        except Exception:
            print("seed %d failed" % seed)
            raise
        finally:
            db.close()
    edges(dsadb, pa, pl, checks)
    print("arrow: %d checks passed" % checks.count)


if __name__ == "__main__":
    main()
