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

Connection.import_arrow takes each random table's stream into another
connection, whose stream must give the same values, and tables of every
Arrow type it reads (dictionaries, views, every unit and width), polars'
and pandas' frames, streams of many chunks, appends by name, and the
refusals: an unknown column, a NaN, a struct, a bad name, a stream read
twice, a duplicate key and the same connection's own stream, each
leaving nothing behind (inside a transaction, the work before it).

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
    # PostgreSQL's interval is month_day_nano, in lists too.
    db = dsadb.connect()
    t = pa.table(db.arrow("SELECT CAST(x AS pg_catalog.interval) AS i, ARRAY[CAST(x AS pg_catalog.interval)] AS l "
                          "FROM (VALUES ('1 year 2 mons 3 days 04:05:06.000007'), ('-1 mons -2 days -00:00:00.5'), "
                          "(NULL)) AS v(x)"))
    checks.eq([str(f.type) for f in t.schema], ["month_day_nano_interval", "list<item: month_day_nano_interval>"],
              "PostgreSQL's interval's type")
    checks.eq([None if v is None else (v.months, v.days, v.nanoseconds) for v in t.column(0).to_pylist()],
              [(14, 3, 14706000007000), (-1, -2, -500000000), None], "PostgreSQL's intervals")
    checks.eq([(v.months, v.days, v.nanoseconds) for v in t.column(1).to_pylist()[0]], [(14, 3, 14706000007000)],
              "in a list")
    # An array's decimals: at its type's scale, or the first chunk's.
    db.execute("CREATE TABLE da (d DECIMAL(5,2) ARRAY)")
    db.execute("INSERT INTO da VALUES (ARRAY[1.5, NULL, -0.25]), (NULL), (CAST(ARRAY[] AS DECIMAL(5,2) ARRAY))")
    t = pa.table(db.arrow("SELECT d, ARRAY[1.5, 22.25] AS c FROM da"))
    checks.eq([str(f.type) for f in t.schema], ["list<item: decimal128(5, 2)>", "list<item: decimal128(38, 2)>"],
              "decimal lists' types")
    checks.eq(t.column(0).to_pylist(), [[D("1.50"), None, D("-0.25")], None, []], "a decimal list")
    checks.eq(t.column(1).to_pylist()[0], [D("1.50"), D("22.25")], "a constructor's decimals")
    db.close()


def imported(db, table):
    return db.execute('SELECT * FROM "%s"' % table)


def imports(dsadb, pa, pl, checks):
    """Connection.import_arrow: every Arrow type it reads, frames, chunks,
    appends and refusals."""
    db = dsadb.connect(memory_limit=1 << 29)
    utc = datetime.timezone.utc
    mdn = pa.month_day_nano_interval()
    table = pa.table({
        "i8": pa.array([1, -128, None], pa.int8()), "u8": pa.array([255, 0, 1], pa.uint8()),
        "i16": pa.array([-32768, 32767, 0], pa.int16()), "u16": pa.array([65535, 0, None], pa.uint16()),
        "i32": pa.array([-2 ** 31, 2 ** 31 - 1, 5], pa.int32()), "u32": pa.array([2 ** 32 - 1, 0, 3], pa.uint32()),
        "i64": pa.array([-2 ** 63, 2 ** 63 - 1, None], pa.int64()),
        "u64": pa.array([2 ** 64 - 1, 0, 9], pa.uint64()),
        "f16": pa.array([1.5, -0.0009765625, None], pa.float16()), "f32": pa.array([0.25, -3.5, 1e30], pa.float32()),
        "f64": pa.array([1e-300, None, -2.5]), "b": pa.array([True, None, False]),
        "s": pa.array(["a", "é€😀", None]), "ls": pa.array(["", "long " * 9, "x"], pa.large_string()),
        "vs": pa.array(["short", "a string longer than twelve", None], pa.string_view()),
        "bin": pa.array([b"\x00\xff", b"", None]), "lbin": pa.array([b"ab", None, b"c"], pa.large_binary()),
        "vbin": pa.array([b"0123456789abcdef", b"x", None], pa.binary_view()),
        "fbin": pa.array([b"abc", b"\x00\x00\x01", None], pa.binary(3)),
        "d32": pa.array([D("12.34"), D("-0.05"), None], pa.decimal32(4, 2)),
        "d64": pa.array([D("123456789.012"), None, D("0.000")], pa.decimal64(12, 3)),
        "d128": pa.array([D("9" * 38), D("-" + "9" * 38), None], pa.decimal128(38, 0)),
        "d256": pa.array([D("1.5"), D("-12345678901234567890.25"), None], pa.decimal256(40, 2)),
        "dneg": pa.array([D("1.2E+3"), D("-5E+2"), None], pa.decimal128(5, -2)),
        "d32d": pa.array([datetime.date(1, 1, 1), datetime.date(9999, 12, 31), None], pa.date32()),
        "d64d": pa.array([datetime.date(1970, 1, 1), None, datetime.date(2024, 2, 29)], pa.date64()),
        "ts": pa.array([0, None, 1], pa.time32("s")).cast(pa.time32("s")),
        "tms": pa.array([datetime.time(1, 2, 3, 4000), None, datetime.time(0)], pa.time32("ms")),
        "tus": pa.array([datetime.time(23, 59, 59, 999999), None, datetime.time(12)], pa.time64("us")),
        "tns": pa.array([1234567891, None, 0], pa.time64("ns")),
        "tss": pa.array([datetime.datetime(1, 1, 1), datetime.datetime(9999, 12, 31, 23, 59, 59), None],
                        pa.timestamp("s")),
        "tsm": pa.array([datetime.datetime(2020, 2, 29, 12, 30, 1, 500000), None, datetime.datetime(1969, 12, 31)],
                        pa.timestamp("ms")),
        "tsn": pa.array([-1, 1999, None], pa.timestamp("ns")),
        "tsu": pa.array([datetime.datetime(2020, 1, 1, 0, 0, 0, 1, tzinfo=utc), None, None], pa.timestamp("us", "UTC")),
        "tso": pa.array([datetime.datetime(2020, 6, 1, 12, tzinfo=utc), None, None], pa.timestamp("us", "+02:00")),
        "tsz": pa.array([datetime.datetime(2020, 6, 1, 12, tzinfo=utc), None, None],
                        pa.timestamp("ms", "Europe/Rome")),
        "dus": pa.array([datetime.timedelta(days=-3, microseconds=5), None, datetime.timedelta(0)], pa.duration("us")),
        "dss": pa.array([90061, -1, None], pa.duration("s")),
        "dns": pa.array([-1500, 2 ** 62, None], pa.duration("ns")),
        "mdn": pa.array([(1, 2, 3000), None, (-14, 0, -1000)], mdn),
        "l": pa.array([[1, None, 3], [], None], pa.list_(pa.int32())),
        "ll": pa.array([["a"], None, ["b", None]], pa.large_list(pa.string())),
        "fl": pa.array([[D("1.10"), D("2.20")], None, [None, D("0.01")]], pa.list_(pa.decimal128(5, 2), 2)),
        "dict": pa.array(["p", "q", "p"]).dictionary_encode(),
        "dictn": pa.DictionaryArray.from_arrays(pa.array([1, None, 0], pa.int8()), pa.array(["x", "y"])),
        "nul": pa.nulls(3),
    })
    checks.eq(db.import_arrow("all", table, create=True), 3, "rows of every type")
    want_types = {
        "i8": "smallint", "u8": "smallint", "i16": "smallint", "u16": "integer", "i32": "integer", "u32": "bigint",
        "i64": "bigint", "u64": "decimal", "f16": "double precision", "s": "text", "vs": "text",
        "bin": "binary large object",
        "fbin": "binary large object", "d256": "decimal", "dneg": "decimal", "d64d": "date",
        "tns": "time without time zone", "tsn": "timestamp without time zone", "tsz": "timestamp with time zone",
        "dns": "interval", "mdn": "interval", "fl": "ARRAY", "dictn": "text", "nul": "text"}
    got_types = dict(db.execute("SELECT column_name, data_type FROM information_schema.columns "
                                "WHERE table_name = 'all'"))
    for name, kind in want_types.items():
        checks.eq(got_types.get(name), kind, "the type of " + name)
    rows = imported(db, "all")
    names = table.column_names
    col = {name: [r[i] for r in rows] for i, name in enumerate(names)}
    checks.eq(col["i8"], [1, -128, None], "int8")
    checks.eq(col["u64"], [D(2 ** 64 - 1), D(0), D(9)], "uint64")
    checks.eq(col["i64"], [-2 ** 63, 2 ** 63 - 1, None], "int64")
    checks.eq(col["f16"], [1.5, -0.0009765625, None], "float16")
    checks.eq(col["f32"], [0.25, -3.5, float(pa.scalar(1e30, pa.float32()).as_py())], "float32")
    checks.eq(col["s"], ["a", "é€😀", None], "utf8")
    checks.eq(col["vs"], ["short", "a string longer than twelve", None], "utf8 views")
    checks.eq(col["vbin"], [b"0123456789abcdef", b"x", None], "binary views")
    checks.eq(col["fbin"], [b"abc", b"\x00\x00\x01", None], "fixed-size binary")
    checks.eq(col["d32"], [D("12.34"), D("-0.05"), None], "decimal32")
    checks.eq(col["d128"], [D("9" * 38), D("-" + "9" * 38), None], "decimal128 at 38 digits")
    checks.eq(col["d256"], [D("1.50"), D("-12345678901234567890.25"), None], "decimal256")
    checks.eq(col["dneg"], [D(1200), D(-500), None], "a negative scale")
    checks.eq(col["d32d"], ["0001-01-01", "9999-12-31", None], "date32")
    checks.eq(col["d64d"], ["1970-01-01", None, "2024-02-29"], "date64")
    checks.eq(col["ts"], ["00:00:00", None, "00:00:01"], "time32[s]")
    checks.eq(col["tms"], ["01:02:03.004", None, "00:00:00"], "time32[ms]")
    checks.eq(col["tns"], ["00:00:01.234567", None, "00:00:00"], "time64[ns], cut to microseconds")
    checks.eq(col["tss"], ["0001-01-01 00:00:00", "9999-12-31 23:59:59", None], "timestamp[s]")
    checks.eq(col["tsm"], ["2020-02-29 12:30:01.5", None, "1969-12-31 00:00:00"], "timestamp[ms]")
    checks.eq(col["tsn"], ["1969-12-31 23:59:59.999999", "1970-01-01 00:00:00.000001", None],
              "timestamp[ns], cut down to microseconds")
    checks.eq(col["tsu"], ["2020-01-01 00:00:00.000001+00:00", None, None], "timestamp[us, UTC]")
    checks.eq(col["tso"], ["2020-06-01 14:00:00+02:00", None, None], "a fixed zone's offset")
    checks.eq(col["tsz"], ["2020-06-01 12:00:00+00:00", None, None], "a named zone's instant in UTC")
    checks.eq(col["dus"], ["-2 23:59:59.999995", None, "00:00:00"], "duration[us]")
    checks.eq(col["dss"], ["1 01:01:01", "-00:00:01", None], "duration[s]")
    checks.eq(col["dns"][0], "-00:00:00.000001", "duration[ns], cut toward zero")
    checks.eq(col["mdn"], ["1 mon 2 days 00:00:00.000003", None, "-1 years -2 mons -00:00:00.000001"],
              "month_day_nano")
    checks.eq(col["l"], [[1, None, 3], [], None], "list")
    checks.eq(col["ll"], [["a"], None, ["b", None]], "large_list")
    checks.eq(col["fl"], [[D("1.10"), D("2.20")], None, [None, D("0.01")]], "fixed_size_list")
    checks.eq(col["dict"], ["p", "q", "p"], "a dictionary")
    checks.eq(col["dictn"], ["y", None, "x"], "a dictionary of int8 indexes with a null")
    checks.eq(col["nul"], [None, None, None], "null")
    # Back out again: the same values where the types keep them.
    back = pa.table(db.arrow('SELECT "i64", "d256", "tsm", "tsu", "mdn", "l" FROM "all"'))
    checks.eq(back.column("i64").to_pylist(), table.column("i64").to_pylist(), "int64 back")
    checks.eq(back.column("tsm").to_pylist(), table.column("tsm").to_pylist(), "timestamps back")
    checks.eq(back.column("mdn").to_pylist(), table.column("mdn").to_pylist(), "month_day_nano back")
    # Frames: polars' (string views) and pandas' (through pyarrow).
    frame = pl.DataFrame({"k": [1, 2, 3], "name": ["a", None, "ccc" * 10], "x": [0.5, None, 1.5],
                          "when": [datetime.datetime(2020, 1, 1), None, datetime.datetime(2021, 5, 6, 7, 8, 9)]})
    checks.eq(db.import_arrow("frame", frame, create=True), 3, "a polars frame")
    checks.eq(imported(db, "frame"), [(1, "a", 0.5, "2020-01-01 00:00:00"), (2, None, None, None),
                                      (3, "ccc" * 10, 1.5, "2021-05-06 07:08:09")], "the polars frame's rows")
    pandas = pa.table({"a": [1, 2], "b": ["x", "y"]}).to_pandas()
    checks.eq(db.import_arrow("pandas", pa.Table.from_pandas(pandas, preserve_index=False), create=True), 2,
              "a pandas frame")
    # Many chunks, more rows than an INSERT takes at a time.
    big = pa.table({"n": pa.array(range(120000), pa.int64()), "s": pa.array(["v%d" % i for i in range(120000)])})
    reader = pa.RecordBatchReader.from_batches(big.schema, big.to_batches(max_chunksize=7777))
    checks.eq(db.import_arrow("big", reader, create=True), 120000, "many chunks")
    checks.eq(db.execute('SELECT count(*), sum("n"), max("s") FROM "big"'), [(120000, 119999 * 120000 // 2, "v99999")],
              "the chunks' rows")
    # Appends by name: other orders, defaults for the rest, conversions.
    db.execute("CREATE TABLE app (id INTEGER PRIMARY KEY, note TEXT DEFAULT 'none', amount DECIMAL(8,2))")
    checks.eq(db.import_arrow("app", pa.table({"amount": [1.25, None], "id": pa.array([2, 1], pa.int64())})), 2,
              "an append")
    checks.eq(db.execute("SELECT * FROM app ORDER BY id"), [(1, "none", None), (2, "none", D("1.25"))],
              "the appended rows")
    # Refusals leave nothing behind.
    for table_name, source, state, create in [
            ("app", pa.table({"nope": [1]}), "42703", False),
            ("nan", pa.table({"f": [1.0, float("nan")]}), "22003", True),
            ("struct", pa.table({"s": pa.array([{"x": 1}])}), "0A000", True),
            ("nested", pa.table({"l": pa.array([[[1]]])}), "0A000", True),
            ("bad; DROP TABLE app", pa.table({"x": [1]}), "42602", True),
            ("app", pa.table({"id": pa.array([3, 2], pa.int32())}), "23505", False),
            ("app", pa.table({"id": pa.array([4, 2 ** 40], pa.int64())}), "22003", False)]:
        exc = failure(lambda: db.import_arrow(table_name, source, create=create))
        checks.eq(getattr(exc, "sqlstate", None), state, "refused import into %s: %r" % (table_name, exc))
    checks.eq(db.execute("SELECT count(*) FROM information_schema.tables WHERE table_name IN ('nan', 'struct')"),
              [(0,)], "no table made by a failed import")
    checks.eq(db.execute("SELECT count(*) FROM app"), [(2,)], "no row of a failed append")
    stream = db.arrow("SELECT 1 AS x")
    capsule = stream.__arrow_c_stream__()
    other = dsadb.connect()
    checks.eq(other.import_arrow("once", capsule, create=True), 1, "a capsule")
    checks.eq(getattr(failure(lambda: other.import_arrow("once", capsule)), "sqlstate", None), "55000",
              "a capsule read already")
    other.close()
    # The connection's own stream, while its cursor reads, blocks the writes.
    exc = failure(lambda: db.import_arrow("self", db.arrow('SELECT * FROM "big"', chunk_rows=10), create=True))
    checks.eq(getattr(exc, "sqlstate", None), "55006", "the connection's own stream: %r" % exc)
    checks.eq(type(failure(lambda: db.import_arrow("x", [1, 2]))), TypeError, "not a stream")
    # Inside a transaction: a failed import keeps the work before it.
    db.execute("BEGIN")
    db.execute("INSERT INTO app (id) VALUES (10)")
    exc = failure(lambda: db.import_arrow("app", pa.table({"id": [11, 10]})))
    checks.eq(getattr(exc, "sqlstate", None), "23505", "a duplicate inside a transaction")
    checks.eq(db.import_arrow("app", pa.table({"id": [12]})), 1, "an import inside a transaction")
    db.execute("COMMIT")
    checks.eq([r[0] for r in db.execute("SELECT id FROM app ORDER BY id")], [1, 2, 10, 12], "the transaction's rows")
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
            # The stream into another connection gives the same values again.
            other = dsadb.connect()
            try:
                checks.eq(other.import_arrow("t", db.arrow("SELECT * FROM t", chunk_rows=chunk), create=True), rows,
                          "rows imported")
                first = pa.table(db.arrow("SELECT * FROM t"))
                again = pa.table(other.arrow("SELECT * FROM t"))
                checks.eq([str(f.type) for f in again.schema], [str(f.type) for f in first.schema], "types again")
                checks.eq(again.to_pylist(), first.to_pylist(), "values again")
            finally:
                other.close()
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
    imports(dsadb, pa, pl, checks)
    print("arrow: %d checks passed" % checks.count)


if __name__ == "__main__":
    main()
