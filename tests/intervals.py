#!/usr/bin/env python3
"""INTERVAL YEAR TO MONTH and INTERVAL DAY TO SECOND against an exact
Python model: months and microseconds as integers, Fractions for scaling.

Random literals in every qualifier's format and with units; arithmetic
between intervals, with numbers and with DATE, TIME and TIMESTAMP values
(month arithmetic keeps the day within the month); datetime differences;
comparisons; EXTRACT; CAST between qualifiers, to text and from text and
numbers; and a table of intervals for ORDER BY, GROUP BY, SUM, AVG, MIN
and MAX, including NULLs."""
import calendar
import datetime
import random
import sys
from fractions import Fraction

from windows import Engine

YM_QUALIFIERS = ["YEAR", "YEAR TO MONTH", "MONTH"]
DT_QUALIFIERS = ["DAY", "DAY TO HOUR", "DAY TO MINUTE", "DAY TO SECOND", "HOUR", "HOUR TO MINUTE",
                 "HOUR TO SECOND", "MINUTE", "MINUTE TO SECOND", "SECOND"]
UNIT = {"DAY": 86400 * 10**6, "HOUR": 3600 * 10**6, "MINUTE": 60 * 10**6, "SECOND": 10**6}


def fmt_ym(months):
    sign = "-" if months < 0 else ""
    return "%s%d-%d" % (sign, abs(months) // 12, abs(months) % 12)


def fmt_dt(us):
    sign = "-" if us < 0 else ""
    secs, micro = divmod(abs(us), 10**6)
    days, rest = divmod(secs, 86400)
    hours, rest = divmod(rest, 3600)
    minutes, seconds = divmod(rest, 60)
    text = sign + ("%d " % days if days else "") + "%02d:%02d:%02d" % (hours, minutes, seconds)
    if micro:
        text += (".%06d" % micro).rstrip("0")
    return text


def trunc(fraction):
    return int(fraction)            # toward zero


def round_away(fraction):
    sign = -1 if fraction < 0 else 1
    return sign * int(abs(fraction) + Fraction(1, 2))


def truncate_to(us, qualifier, places=6):
    last = qualifier.split()[-1]
    if last in ("DAY", "HOUR", "MINUTE"):
        unit = UNIT[last]
        return (abs(us) // unit) * unit * (-1 if us < 0 else 1)
    q = 10 ** (6 - places)
    sign = -1 if us < 0 else 1
    return sign * ((abs(us) + q // 2) // q * q)


def ym_literal(rng):
    q = rng.choice(YM_QUALIFIERS)
    sign = rng.choice(["", "-", "+"]) if rng.random() < 0.4 else ""
    if q == "YEAR":
        y = rng.randint(0, 300)
        months = 12 * y
        text = "%s%d" % (sign, y)
    elif q == "YEAR TO MONTH":
        y, m = rng.randint(0, 300), rng.randint(0, 11)
        months = 12 * y + m
        text = "%s%d-%d" % (sign, y, m)
    else:
        months = rng.randint(0, 5000)
        text = "%s%d" % (sign, months)
    if sign == "-":
        months = -months
    return "INTERVAL '%s' %s" % (text, q), months


def dt_literal(rng):
    q = rng.choice(DT_QUALIFIERS)
    sign = rng.choice(["", "-"]) if rng.random() < 0.4 else ""
    fields = q.replace(" TO ", " ").split()
    order = ["DAY", "HOUR", "MINUTE", "SECOND"]
    names = order[order.index(fields[0]):order.index(fields[-1]) + 1]
    parts = []
    us = 0
    for i, name in enumerate(names):
        if i == 0:
            value = rng.randint(0, {"DAY": 400, "HOUR": 9000, "MINUTE": 500000, "SECOND": 9000000}[name])
        else:
            value = rng.randint(0, {"HOUR": 23, "MINUTE": 59, "SECOND": 59}[name])
        text = str(value) if i == 0 else "%02d" % value
        us += value * UNIT[name]
        if name == "SECOND" and rng.random() < 0.5:
            places = rng.randint(1, 6)
            frac = rng.randint(0, 10**places - 1)
            text += ".%0*d" % (places, frac)
            us += frac * 10 ** (6 - places)
        parts.append(text)
    text = parts[0]
    for name, part in zip(names[1:], parts[1:]):
        text += (" " if name == "HOUR" else ":") + part
    if sign == "-":
        us = -us
    return "INTERVAL '%s%s' %s" % (sign, text, q), us


def units_literal(rng):
    if rng.random() < 0.3:
        y, m = rng.randint(0, 50), rng.randint(0, 30)
        sign = rng.choice([1, -1])
        return "INTERVAL '%s%d years %d months'" % ("-" if sign < 0 else "", y, m), None, \
            sign * 12 * y + m
    d, h, mi, s = rng.randint(0, 40), rng.randint(0, 50), rng.randint(0, 200), rng.randint(0, 100)
    ms = rng.randint(0, 999)
    us = d * UNIT["DAY"] + h * UNIT["HOUR"] + mi * UNIT["MINUTE"] + s * UNIT["SECOND"] + ms * 1000
    return "INTERVAL '%d days %d hours %d mins %d secs %d ms'" % (d, h, mi, s, ms), us, None


def add_months(day, months):
    total = day.year * 12 + day.month - 1 + months
    year, month = divmod(total, 12)
    month += 1
    last = calendar.monthrange(year, month)[1]
    return day.replace(year=year, month=month, day=min(day.day, last))


def fmt_timestamp(t):
    text = t.strftime("%Y-%m-%d %H:%M:%S")
    if t.microsecond:
        text += (".%06d" % t.microsecond).rstrip("0")
    return text


def fmt_time(t):
    text = t.strftime("%H:%M:%S")
    if t.microsecond:
        text += (".%06d" % t.microsecond).rstrip("0")
    return text


def compare(engine, pairs):
    sql = "SELECT " + ", ".join(e for e, _ in pairs)
    actual = engine.run(sql)
    assert isinstance(actual, list), (sql, actual)
    for (expr, expected), got in zip(pairs, actual[0]):
        assert got == expected, (expr, got, expected)
    return len(pairs)


def main(path):
    rng = random.Random(20261214)
    engine = Engine(path)
    checks = 0
    for _ in range(250):
        pairs = []
        a_sql, a = ym_literal(rng)
        b_sql, b = ym_literal(rng)
        c_sql, c = dt_literal(rng)
        d_sql, d = dt_literal(rng)
        pairs += [(a_sql, fmt_ym(a)), (c_sql, fmt_dt(c)),
                  ("%s + %s" % (a_sql, b_sql), fmt_ym(a + b)), ("%s - %s" % (a_sql, b_sql), fmt_ym(a - b)),
                  ("%s + %s" % (c_sql, d_sql), fmt_dt(c + d)), ("%s - %s" % (c_sql, d_sql), fmt_dt(c - d)),
                  ("-(%s)" % a_sql, fmt_ym(-a)), ("-(%s)" % c_sql, fmt_dt(-c)),
                  ("%s < %s" % (a_sql, b_sql), a < b), ("%s = %s" % (c_sql, d_sql), c == d),
                  ("%s >= %s" % (c_sql, d_sql), c >= d)]
        factor = rng.choice([Fraction(rng.randint(-5, 5)), Fraction(rng.randint(-300, 300), 100)])
        ftext = str(factor.numerator) if factor.denominator == 1 else "%.2f" % float(factor)
        pairs += [("%s * %s" % (a_sql, ftext), fmt_ym(trunc(a * factor))),
                  ("%s * %s" % (ftext, c_sql), fmt_dt(round_away(c * factor)))]
        if factor:
            pairs += [("%s / %s" % (a_sql, ftext), fmt_ym(trunc(Fraction(a) / factor))),
                      ("%s / %s" % (c_sql, ftext), fmt_dt(round_away(Fraction(c) / factor)))]
        u_sql, u_dt, u_ym = units_literal(rng)
        pairs.append((u_sql, fmt_dt(u_dt) if u_dt is not None else fmt_ym(u_ym)))
        # EXTRACT keeps the interval's sign in every field.
        sign = -1 if a < 0 else 1
        pairs += [("EXTRACT(YEAR FROM %s)" % a_sql, sign * (abs(a) // 12)),
                  ("EXTRACT(MONTH FROM %s)" % a_sql, sign * (abs(a) % 12))]
        sign = -1 if c < 0 else 1
        secs = abs(c) // 10**6
        pairs += [("EXTRACT(DAY FROM %s)" % c_sql, sign * (secs // 86400)),
                  ("EXTRACT(HOUR FROM %s)" % c_sql, sign * (secs % 86400 // 3600)),
                  ("EXTRACT(MINUTE FROM %s)" % c_sql, sign * (secs % 3600 // 60))]
        # CAST between qualifiers truncates trailing fields; seconds round.
        q = rng.choice(DT_QUALIFIERS)
        places = rng.randint(0, 6)
        target = q + ("(%d)" % places if q.endswith("SECOND") and q != "SECOND" and rng.random() < 0.5 else "")
        if not target.endswith(")"):
            places = 6
        if q == "SECOND" and rng.random() < 0.5:
            places = rng.randint(0, 6)
            target = "SECOND(2, %d)" % places
        pairs.append(("CAST(%s AS INTERVAL %s)" % (c_sql, target), fmt_dt(truncate_to(c, q, places))))
        pairs.append(("CAST(%s AS TEXT)" % c_sql, fmt_dt(c)))
        pairs.append(("CAST(%s AS INTERVAL YEAR)" % a_sql, fmt_ym((abs(a) // 12) * 12 * (-1 if a < 0 else 1))))
        pairs.append(("CAST('%s' AS INTERVAL DAY TO SECOND)" % fmt_dt(c), fmt_dt(c)))
        n = rng.randint(-1000, 1000)
        pairs.append(("CAST(%d AS INTERVAL MINUTE)" % n, fmt_dt(n * UNIT["MINUTE"])))
        # Datetimes.
        day = datetime.date(rng.randint(1900, 2100), rng.randint(1, 12), rng.randint(1, 28))
        if rng.random() < 0.3:
            day = day.replace(day=calendar.monthrange(day.year, day.month)[1])
        stamp = datetime.datetime.combine(day, datetime.time(rng.randint(0, 23), rng.randint(0, 59),
                                                             rng.randint(0, 59), rng.choice([0, 500000, 123456])))
        dlit = "DATE '%s'" % day.isoformat()
        tlit = "TIMESTAMP '%s'" % fmt_timestamp(stamp)
        clock = stamp.time()
        clit = "TIME '%s'" % fmt_time(clock)
        pairs += [("%s + %s" % (dlit, a_sql), add_months(day, a).isoformat()),
                  ("%s - %s" % (tlit, a_sql), fmt_timestamp(add_months(stamp, -a))),
                  ("%s + %s" % (c_sql, tlit), fmt_timestamp(stamp + datetime.timedelta(microseconds=c))),
                  ("%s - %s" % (dlit, c_sql),
                   fmt_timestamp(datetime.datetime.combine(day, datetime.time()) - datetime.timedelta(microseconds=c)))]
        moved = (datetime.datetime.combine(datetime.date(2000, 1, 1), clock) +
                 datetime.timedelta(microseconds=d)).time()
        pairs.append(("%s + %s" % (clit, d_sql), fmt_time(moved)))
        other = stamp + datetime.timedelta(microseconds=rng.randint(-10**14, 10**14))
        diff = other - stamp
        pairs.append(("TIMESTAMP '%s' - %s" % (fmt_timestamp(other), tlit),
                      fmt_dt(diff.days * 86400 * 10**6 + diff.seconds * 10**6 + diff.microseconds)))
        checks += compare(engine, pairs)
    # A table of intervals: ordering, grouping and aggregates.
    engine.run("CREATE TABLE iv(id INT, ym INTERVAL YEAR TO MONTH, dt INTERVAL DAY TO SECOND)")
    rows = []
    for i in range(300):
        ym = None if rng.random() < 0.1 else rng.randint(-60, 60)
        dt = None if rng.random() < 0.1 else rng.choice([rng.randint(-10**11, 10**11), rng.randint(-5, 5) * 3600 * 10**6])
        rows.append((i, ym, dt))
    for start in range(0, len(rows), 50):
        values = ", ".join("(%d, %s, %s)" % (i, "NULL" if ym is None else "INTERVAL '%d' MONTH" % ym,
                                             "NULL" if dt is None else "CAST('%s' AS INTERVAL DAY TO SECOND)" % fmt_dt(dt))
                           for i, ym, dt in rows[start:start + 50])
        assert engine.run("INSERT INTO iv VALUES " + values) == []
    got = engine.run("SELECT id FROM iv ORDER BY dt NULLS FIRST, id")
    assert [r[0] for r in got] == [r[0] for r in sorted(rows, key=lambda r: (r[2] is not None, r[2] or 0, r[0]))]
    yms = [r[1] for r in rows if r[1] is not None]
    dts = [r[2] for r in rows if r[2] is not None]
    got = engine.run("SELECT SUM(ym), AVG(ym), MIN(ym), MAX(ym), SUM(dt), AVG(dt), MIN(dt), MAX(dt), COUNT(dt) FROM iv")
    expected = (fmt_ym(sum(yms)), fmt_ym(trunc(Fraction(sum(yms), len(yms)))), fmt_ym(min(yms)), fmt_ym(max(yms)),
                fmt_dt(sum(dts)), fmt_dt(round_away(Fraction(sum(dts), len(dts)))), fmt_dt(min(dts)), fmt_dt(max(dts)),
                len(dts))
    assert got == [expected], (got, expected)
    got = engine.run("SELECT dt, COUNT(*) FROM iv WHERE dt BETWEEN INTERVAL '-5' HOUR AND INTERVAL '5' HOUR "
                     "GROUP BY dt ORDER BY dt")
    counts = {}
    for _, _, dt in rows:
        if dt is not None and -5 * 3600 * 10**6 <= dt <= 5 * 3600 * 10**6:
            counts[dt] = counts.get(dt, 0) + 1
    assert got == [(fmt_dt(k), v) for k, v in sorted(counts.items())], got
    got = engine.run("SELECT COUNT(DISTINCT ym) FROM iv")
    assert got == [(len(set(yms)),)], got
    # RANGE frames over datetime keys with interval offsets.
    engine.run("CREATE TABLE ev(t TIMESTAMP, v INT)")
    base = datetime.datetime(2026, 1, 1)
    events = [(base + datetime.timedelta(minutes=rng.randint(0, 6000)), rng.randint(1, 9)) for _ in range(60)]
    engine.run("INSERT INTO ev VALUES " + ", ".join("(TIMESTAMP '%s', %d)" % (fmt_timestamp(t), v) for t, v in events))
    for _ in range(20):
        before, after = rng.randint(0, 600), rng.randint(0, 600)
        got = engine.run("SELECT t, SUM(v) OVER (ORDER BY t RANGE BETWEEN INTERVAL '%d' MINUTE PRECEDING AND "
                         "INTERVAL '%d' MINUTE FOLLOWING) FROM ev ORDER BY t" % (before, after))
        expected = sorted((fmt_timestamp(t), sum(w for u, w in events
                                                 if t - datetime.timedelta(minutes=before) <= u <=
                                                 t + datetime.timedelta(minutes=after)))
                          for t, _ in events)
        assert sorted(got) == expected, (before, after)
        checks += 1
    # Errors: mixing classes, bad text, overflow.
    for bad, code in [("SELECT INTERVAL '1' DAY + INTERVAL '1' MONTH", -5),
                      ("SELECT INTERVAL '1' DAY < INTERVAL '1' MONTH", -5),
                      ("SELECT TIME '10:00:00' + INTERVAL '1' MONTH", -5),
                      ("SELECT INTERVAL '1-13' YEAR TO MONTH", -6),
                      ("SELECT INTERVAL '1 24:00' DAY TO MINUTE", -6),
                      ("SELECT INTERVAL '1 month 2 days'", -6),
                      ("SELECT INTERVAL '1' DAY / 0", -6),
                      ("SELECT INTERVAL '999999999' YEAR", -6),
                      ("SELECT DATE '9999-12-01' + INTERVAL '1' MONTH", -6),
                      ("SELECT CAST(INTERVAL '1' DAY AS INTERVAL MONTH)", -5),
                      ("SELECT CAST(1.5 AS INTERVAL MONTH)", -6),
                      ("SELECT EXTRACT(DAY FROM INTERVAL '1' YEAR)", -5)]:
        result = engine.run(bad)
        assert isinstance(result, tuple) and result[1] == code, (bad, result)
        checks += 1
    print("intervals compared with the exact model: %d" % checks)


if __name__ == "__main__":
    main(sys.argv[1])
