#!/usr/bin/env python3
"""Time series: DATE_BIN, TIME_BUCKET, and gap filling with LOCF and
INTERPOLATE, against a Python model.

  - DATE_BIN (stride, source, origin) on random timestamps, with and
    without time zones, strides from a microsecond to weeks (odd ones
    too) and sources before and after the origin: PostgreSQL's floor;
  - TIME_BUCKET on timestamps and dates with TimescaleDB's origins (Monday
    2000-01-03; 2000-01-01 for months), with given origins, by months and
    years, and on integers with and without an offset;
  - stride and width text ('15 minutes'), and the refusals;
  - LOCF and INTERPOLATE over random partitions with gaps, by row and by
    a position (numbers and timestamps), and a gap-filled hourly series:
    generate_series LEFT JOIN time_bucket's groups;
  - a function named like them is still called without OVER.

Usage: time_series.py DSADB_MODULE.so [SEED] [ROUNDS]
"""
import datetime
import importlib.util
import random
import sys

CHECKS = [0]
EPOCH = datetime.datetime(1, 1, 1)
UTC = datetime.timezone.utc


def load(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def check(ok, what):
    CHECKS[0] += 1
    assert ok, what


def micros(t):
    return (t.replace(tzinfo=None) - EPOCH) // datetime.timedelta(microseconds=1)


def at(us):
    return EPOCH + datetime.timedelta(microseconds=us)


def text(t):
    return t.strftime("%Y-%m-%d %H:%M:%S.%f")


def parsed(value):
    return datetime.datetime.fromisoformat(value)


def random_time(rng):
    grain = rng.choice([1, 1000, 1000000, 60000000])
    return at(rng.randint(micros(datetime.datetime(1900, 1, 1)), micros(datetime.datetime(2100, 1, 1))) // grain * grain)


def random_stride(rng):
    """Microseconds, and the interval's text."""
    unit = rng.choice([(1, "microseconds"), (1000, "milliseconds"), (1000000, "seconds"), (60000000, "minutes"),
                       (3600000000, "hours"), (86400000000, "days"), (604800000000, "weeks")])
    n = rng.randint(1, 40) if unit[0] < 86400000000 else rng.randint(1, 5)
    return n * unit[0], "%d %s" % (n, unit[1])


def date_bin(stride, source, origin):
    return at(micros(origin) + (micros(source) - micros(origin)) // stride * stride)


def add_months(t, months):
    total = t.year * 12 + t.month - 1 + months
    y, m = total // 12, total % 12 + 1
    last = [31, 29 if y % 4 == 0 and (y % 100 or y % 400 == 0) else 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31][m - 1]
    return t.replace(year=y, month=m, day=min(t.day, last))


def bucket_months(width, source, origin):
    q = ((source.year * 12 + source.month) - (origin.year * 12 + origin.month)) // width
    while add_months(origin, q * width) > source:
        q -= 1
    return add_months(origin, q * width)


def run_bins(db, rng, rounds):
    for _ in range(rounds):
        stride, spelled = random_stride(rng)
        source, origin = random_time(rng), random_time(rng)
        want = date_bin(stride, source, origin)
        got = db.execute("SELECT date_bin(CAST(? AS INTERVAL DAY TO SECOND(6)), CAST(? AS TIMESTAMP(6)), "
                         "CAST(? AS TIMESTAMP(6)))", (spelled, text(source), text(origin)))
        check(parsed(got[0][0]) == want, ("date_bin", spelled, source, origin, got, want))
        got = db.execute("SELECT date_bin('%s', TIMESTAMP '%s', TIMESTAMP '%s')" % (spelled, text(source), text(origin)))
        check(parsed(got[0][0]) == want, ("date_bin of literals", spelled, got, want))
        # With time zones: the instants are binned, shown in the source's zone.
        zone = rng.choice([0, 60, -300, 330])
        shift = datetime.timedelta(minutes=zone)
        sign = "+" if zone >= 0 else "-"
        offset = "%s%02d:%02d" % (sign, abs(zone) // 60, abs(zone) % 60)
        got = db.execute("SELECT date_bin('%s', TIMESTAMP WITH TIME ZONE '%s%s', TIMESTAMP WITH TIME ZONE '%s+00:00')"
                         % (spelled, text(source + shift), offset, text(origin)))
        value = parsed(got[0][0])
        check(value.utcoffset() == shift and value.astimezone(UTC).replace(tzinfo=None) == want,
              ("date_bin with zones", spelled, zone, got, want))
        # TIME_BUCKET: TimescaleDB's Monday origin, or the given one.
        want = date_bin(stride, source, datetime.datetime(2000, 1, 3))
        got = db.execute("SELECT time_bucket('%s', TIMESTAMP '%s')" % (spelled, text(source)))
        check(parsed(got[0][0]) == want, ("time_bucket", spelled, source, got, want))
        got = db.execute("SELECT time_bucket('%s', TIMESTAMP '%s', TIMESTAMP '%s')" % (spelled, text(source),
                                                                                      text(origin)))
        check(parsed(got[0][0]) == date_bin(stride, source, origin), ("time_bucket from an origin", got))
        # By months and years, from 2000-01-01 or a given first of a month.
        width = rng.choice([1, 2, 3, 6, 12, 24, 5])
        want = bucket_months(width, source, datetime.datetime(2000, 1, 1))
        got = db.execute("SELECT time_bucket(INTERVAL '%d' MONTH, TIMESTAMP '%s'), time_bucket('%d months', DATE '%s')"
                         % (width, text(source), width, source.date().isoformat()))
        check(parsed(got[0][0]) == want and got[0][1] == want.date().isoformat(),
              ("time_bucket by months", width, source, got, want))
        start = datetime.datetime(rng.randint(1950, 2050), rng.randint(1, 12), 1)
        got = db.execute("SELECT time_bucket(INTERVAL '%d' MONTH, TIMESTAMP '%s', TIMESTAMP '%s')"
                         % (width, text(source), text(start)))
        check(parsed(got[0][0]) == bucket_months(width, source, start), ("months from an origin", got))
        # Days by a date, as TimescaleDB gives dates.
        days = rng.randint(1, 30)
        want = date_bin(days * 86400000000, datetime.datetime.combine(source.date(), datetime.time()),
                        datetime.datetime(2000, 1, 3)).date()
        got = db.execute("SELECT time_bucket(INTERVAL '%d' DAY, DATE '%s')" % (days, source.date().isoformat()))
        check(got[0][0] == want.isoformat(), ("time_bucket of a date", days, source, got, want))
        # Integers.
        x, w, off = rng.randint(-10 ** 6, 10 ** 6), rng.randint(1, 1000), rng.randint(-50, 50)
        got = db.execute("SELECT time_bucket(?, ?), time_bucket(?, ?, ?), time_bucket(CAST(? AS BIGINT), "
                         "CAST(? AS BIGINT))", (w, x, w, x, off, w, x * 10 ** 9))
        check(got[0] == (x // w * w, (x - off) // w * w + off, x * 10 ** 9 // w * w),
              ("integer buckets", x, w, off, got))
    # DATE_BIN of a date is a timestamp, as in PostgreSQL.
    check(db.execute("SELECT date_bin(INTERVAL '7' DAY, DATE '2026-12-19', TIMESTAMP '2000-01-03')") ==
          [("2026-12-14 00:00:00",)], "date_bin of a date")
    check(db.execute("SELECT date_bin(NULL, TIMESTAMP '2026-01-01', TIMESTAMP '2000-01-01'), "
                     "time_bucket('1 hour', CAST(NULL AS TIMESTAMP))") == [(None, None)], "NULLs")
    for sql, fragment in (("SELECT date_bin(INTERVAL '1' MONTH, TIMESTAMP '2026-01-01', TIMESTAMP '2000-01-01')",
                           "months or years"),
                          ("SELECT date_bin(INTERVAL '0' SECOND, TIMESTAMP '2026-01-01', TIMESTAMP '2000-01-01')",
                           "greater than zero"),
                          ("SELECT date_bin('-5 minutes', TIMESTAMP '2026-01-01', TIMESTAMP '2000-01-01')",
                           "greater than zero"),
                          ("SELECT time_bucket(0, 5)", "greater than zero"),
                          ("SELECT time_bucket('5 fortnights', TIMESTAMP '2026-01-01')", "invalid interval"),
                          ("SELECT time_bucket(INTERVAL '1' DAY, 5)", "")):
        try:
            db.execute(sql)
            check(False, ("expected an error", sql))
        except Exception as e:
            check(fragment.lower() in str(e).lower(), ("the error", sql, str(e)))


def locf(values):
    out, last = [], None
    for v in values:
        if v is not None:
            last = v
        out.append(last)
    return out


def interpolate(values, positions):
    out = []
    for j, v in enumerate(values):
        if v is not None:
            out.append(float(v))
            continue
        before = next((i for i in range(j - 1, -1, -1) if values[i] is not None), None)
        after = next((i for i in range(j + 1, len(values)) if values[i] is not None), None)
        if before is None or after is None or positions[after] == positions[before]:
            out.append(None)
            continue
        y0, y1 = float(values[before]), float(values[after])
        x0, x1, x = positions[before], positions[after], positions[j]
        out.append(y0 + (y1 - y0) * (x - x0) / (x1 - x0))
    return out


def close(a, b):
    return a is None and b is None or a is not None and b is not None and abs(a - b) <= 1e-9 * max(1, abs(b))


def run_gaps(db, rng, rounds):
    db.execute("CREATE TABLE series (p INTEGER, t INTEGER, at TIMESTAMP, x INTEGER, PRIMARY KEY (p, t))")
    for r in range(rounds):
        db.execute("DELETE FROM series")
        rows = {}
        for p in range(rng.randint(1, 4)):
            t = 0
            for _ in range(rng.randint(1, 12)):
                t += rng.randint(1, 5)
                x = rng.randint(-100, 100) if rng.random() < 0.5 else None
                stamp = datetime.datetime(2026, 1, 1) + datetime.timedelta(minutes=t * rng.randint(1, 3))
                rows.setdefault(p, []).append((t, stamp, x))
        stamps = {}
        for p, items in rows.items():
            last = None
            fixed = []
            for t, stamp, x in items:
                # Positions increase with t.
                stamp = max(stamp, last + datetime.timedelta(seconds=1)) if last else stamp
                last = stamp
                fixed.append((t, stamp, x))
                db.execute("INSERT INTO series VALUES (?, ?, CAST(? AS TIMESTAMP), ?)", (p, t, text(stamp), x))
            stamps[p] = fixed
        got = db.execute("SELECT p, t, LOCF(x) OVER w, INTERPOLATE(x) OVER w, INTERPOLATE(x, t) OVER w, "
                         "INTERPOLATE(x, at) OVER w FROM series WINDOW w AS (PARTITION BY p ORDER BY t) "
                         "ORDER BY p, t")
        want = []
        for p in sorted(stamps):
            items = stamps[p]
            xs = [x for _, _, x in items]
            carried = locf(xs)
            by_row = interpolate(xs, list(range(len(xs))))
            by_t = interpolate(xs, [t for t, _, _ in items])
            by_at = interpolate(xs, [micros(s) / 1e6 for _, s, _ in items])
            for k, (t, _, _) in enumerate(items):
                want.append((p, t, carried[k], by_row[k], by_t[k], by_at[k]))
        check(len(got) == len(want), ("rows", len(got), len(want)))
        for g, w in zip(got, want):
            check(g[:3] == w[:3] and all(close(a, b) for a, b in zip(g[3:], w[3:])), ("gap filling", r, g, w))
    # An hourly series with its gaps filled: the buckets from generate_series,
    # the groups from time_bucket.
    db.execute("CREATE TABLE readings (at TIMESTAMP, v DOUBLE PRECISION)")
    hours = {}
    for _ in range(40):
        stamp = datetime.datetime(2026, 1, 1) + datetime.timedelta(seconds=rng.randint(0, 24 * 3600 - 1))
        if stamp.hour % 3 == 1:
            continue
        v = rng.randint(0, 1000) / 4
        db.execute("INSERT INTO readings VALUES (CAST(? AS TIMESTAMP), ?)", (text(stamp), v))
        hours.setdefault(stamp.hour, []).append(v)
    got = db.execute(
        "SELECT g.value, a.avg_v, LOCF(a.avg_v) OVER (ORDER BY g.value), "
        "INTERPOLATE(a.avg_v, g.value) OVER (ORDER BY g.value) "
        "FROM generate_series(TIMESTAMP '2026-01-01 00:00:00', TIMESTAMP '2026-01-01 23:00:00', INTERVAL '1' HOUR) AS g "
        "LEFT JOIN (SELECT time_bucket('1 hour', at) AS hour, AVG(v) AS avg_v FROM readings GROUP BY 1) AS a "
        "ON a.hour = g.value ORDER BY g.value")
    avg = [sum(hours[h]) / len(hours[h]) if h in hours else None for h in range(24)]
    carried, line = locf(avg), interpolate(avg, list(range(24)))
    check(len(got) == 24, ("24 hours", len(got)))
    for h, row in enumerate(got):
        check(parsed(row[0]) == datetime.datetime(2026, 1, 1, h) and close(row[1], avg[h]) and
              close(row[2], carried[h]) and close(row[3], line[h]), ("the filled hour", h, row))
    for sql, fragment in (("SELECT INTERPOLATE('a') OVER (ORDER BY 1)", "requires a number"),
                          ("SELECT INTERPOLATE(1, 'a') OVER (ORDER BY 1)", "position"),
                          ("SELECT LOCF(x IGNORE NULLS) OVER (ORDER BY t) FROM series", "")):
        try:
            db.execute(sql)
            check(False, ("expected an error", sql))
        except Exception as e:
            check(fragment.lower() in str(e).lower(), ("the error", sql, str(e)))
    db.execute("CREATE FUNCTION locf(x INTEGER) RETURNS INTEGER RETURN x * 2")
    check(db.execute("SELECT locf(21)") == [(42,)], "a function named locf, called without OVER")


def main():
    dsadb = load(sys.argv[1])
    seed = int(sys.argv[2]) if len(sys.argv) > 2 else 7
    rounds = int(sys.argv[3]) if len(sys.argv) > 3 else 300
    rng = random.Random(seed)
    db = dsadb.connect()
    run_bins(db, rng, rounds)
    run_gaps(db, rng, max(rounds // 5, 20))
    print("time series: %d checks passed" % CHECKS[0])


if __name__ == "__main__":
    main()
