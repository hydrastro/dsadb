"""TIME and TIMESTAMP WITH TIME ZONE against Python's datetime.

Random instants in random zones (whole minutes, -14:00 to +14:00) are
written as literals and as parameters, then read back through ordering,
equality across zones, AT TIME ZONE and AT LOCAL, EXTRACT (local fields,
TIMEZONE_HOUR and TIMEZONE_MINUTE, EPOCH), CAST to and from values
without a zone under changing session zones (SET TIME ZONE), interval
arithmetic and differences, grouping and DISTINCT by instant, sorts that
spill, the live log, snapshots and the paged reader. Errors and
information_schema are checked against the standard's rules.
"""
import datetime
import glob
import importlib.util
import os
import random
import sys
import tempfile


def load_module(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


HERE = os.path.dirname(os.path.abspath(__file__))
dsadb = load_module(sys.argv[1] if len(sys.argv) > 1 else
                    glob.glob(os.path.join(HERE, "..", "build", "python", "dsadb*.so"))[0])
UTC = datetime.timezone.utc


def zone(minutes):
    return datetime.timezone(datetime.timedelta(minutes=minutes))


def offset_text(minutes):
    sign = "-" if minutes < 0 else "+"
    return "%s%02d:%02d" % (sign, abs(minutes) // 60, abs(minutes) % 60)


def local_text(d):
    text = d.strftime("%Y-%m-%d %H:%M:%S")
    if d.microsecond:
        text += ("." + "%06d" % d.microsecond).rstrip("0")
    return text


def zoned_text(d):
    """Our spelling of an aware datetime: local time, then +HH:MM."""
    minutes = int(d.utcoffset().total_seconds() // 60)
    return local_text(d) + offset_text(minutes)


def random_instant(rng):
    base = datetime.datetime(1950, 1, 1, tzinfo=UTC)
    seconds = rng.randrange(0, 150 * 365 * 86400)
    micro = rng.choice([0, 0, 0, rng.randrange(1000000)])
    return base + datetime.timedelta(seconds=seconds, microseconds=micro)


def random_zone(rng):
    return rng.choice([0, 60, -300, 330, 345, -570, 840, -840, rng.randrange(-840, 841)])


def expect_error(db, sql, params, status, fragment=""):
    try:
        db.execute(sql, params)
    except dsadb.Error as error:
        assert error.status == status, (sql, error.status, str(error))
        assert fragment in str(error), (sql, str(error))
        return
    raise AssertionError("no error: " + sql)


def differential(rng, rounds, folder):
    checks = 0
    for round_no in range(rounds):
        db = dsadb.connect(sort_memory=rng.choice([0, 512, 1 << 20]))
        db.execute("CREATE TABLE e (id INTEGER PRIMARY KEY, at TIMESTAMP WITH TIME ZONE, "
                   "t TIME(3) WITH TIME ZONE, plain TIMESTAMP)")
        model = {}
        for i in range(rng.randint(20, 60)):
            instant = random_instant(rng)
            minutes = random_zone(rng)
            aware = instant.astimezone(zone(minutes))
            if rng.random() < 0.5:
                db.execute("INSERT INTO e (id, at) VALUES (%d, TIMESTAMP '%s')" % (i, zoned_text(aware)))
            else:
                db.execute("INSERT INTO e (id, at) VALUES (?, ?)", (i, aware))
            model[i] = aware
        # Ordering and equality follow the instant.
        got = db.execute("SELECT id FROM e ORDER BY at, id")
        expected = [i for i, _ in sorted(model.items(), key=lambda kv: (kv[1], kv[0]))]
        assert [r[0] for r in got] == expected
        got = db.execute("SELECT id, at FROM e ORDER BY id")
        assert got == [(i, zoned_text(model[i])) for i in sorted(model)], got[:3]
        # Sorted rows carry their zones, through spill files too.
        got = db.execute("SELECT at, id FROM e ORDER BY at DESC, id")
        assert got == [(zoned_text(v), i) for i, v in sorted(model.items(), key=lambda kv: (-kv[1].timestamp(), kv[0]))]
        checks += 3
        # Equality across zones; the same instant in another zone.
        for i in rng.sample(sorted(model), 5):
            other = model[i].astimezone(zone(random_zone(rng)))
            assert db.execute("SELECT id FROM e WHERE at = TIMESTAMP '%s' ORDER BY id" % zoned_text(other)) == \
                [(j,) for j in sorted(model) if model[j] == model[i]]
            assert db.execute("SELECT COUNT(*) FROM e WHERE at < ?", (other,)) == \
                [(sum(1 for v in model.values() if v < other),)]
            checks += 2
        # AT TIME ZONE, AT LOCAL and EXTRACT.
        for i in rng.sample(sorted(model), 5):
            minutes = random_zone(rng)
            shown = model[i].astimezone(zone(minutes))
            sign = "-" if minutes < 0 else ""
            got = db.execute("SELECT at AT TIME ZONE INTERVAL '%s%d:%02d' HOUR TO MINUTE, at AT TIME ZONE '%s', "
                             "EXTRACT(HOUR FROM at), EXTRACT(MINUTE FROM at), EXTRACT(DAY FROM at), "
                             "EXTRACT(TIMEZONE_HOUR FROM at), EXTRACT(TIMEZONE_MINUTE FROM at) FROM e WHERE id = %d"
                             % (sign, abs(minutes) // 60, abs(minutes) % 60, offset_text(minutes), i))
            own = int(model[i].utcoffset().total_seconds() // 60)
            tz_hour = -(-own // 60) if own < 0 else own // 60
            tz_minute = -(-own % 60) if own < 0 else own % 60
            assert got == [(zoned_text(shown), zoned_text(shown), model[i].hour, model[i].minute, model[i].day,
                            tz_hour, tz_minute)], (got, model[i], minutes)
            epoch = db.execute("SELECT EXTRACT(EPOCH FROM at) FROM e WHERE id = %d" % i)[0][0]
            assert abs(float(epoch) - model[i].timestamp()) < 1e-6
            checks += 2
        # Session zones: CAST to a TIMESTAMP is the session's local time,
        # and a local TIMESTAMP stored WITH TIME ZONE is read in it.
        for _ in range(3):
            session = random_zone(rng)
            db.execute("SET TIME ZONE '%s'" % offset_text(session))
            got = db.execute("SELECT id, CAST(at AS TIMESTAMP), CAST(at AS DATE), at AT LOCAL FROM e ORDER BY id")
            expected = [(i, local_text(model[i].astimezone(zone(session))),
                         model[i].astimezone(zone(session)).strftime("%Y-%m-%d"),
                         zoned_text(model[i].astimezone(zone(session)))) for i in sorted(model)]
            assert got == expected, (session, got[:2], expected[:2])
            when = random_instant(rng).replace(tzinfo=None)
            db.execute("UPDATE e SET plain = ?, at = ? WHERE id = 0", (when, when))
            model[0] = when.replace(tzinfo=zone(session))
            assert db.execute("SELECT plain, at FROM e WHERE id = 0") == [(local_text(when), zoned_text(model[0]))]
            checks += 2
        db.execute("SET TIME ZONE LOCAL")
        # Interval arithmetic and differences keep zones; differences are exact.
        for i in rng.sample(sorted(model), 4):
            days, minutes = rng.randint(-40, 40), rng.randint(0, 2000)
            shifted = model[i] + datetime.timedelta(days=days, minutes=minutes)
            got = db.execute("SELECT at + INTERVAL '%d' DAY + INTERVAL '%d' MINUTE FROM e WHERE id = %d"
                             % (days, minutes, i))
            assert got == [(zoned_text(shifted),)], (got, shifted)
            j = rng.choice(sorted(model))
            delta = model[i] - model[j]
            seconds = db.execute("SELECT EXTRACT(EPOCH FROM x.at - y.at) FROM e x, e y "
                                 "WHERE x.id = %d AND y.id = %d" % (i, j))[0][0]
            assert abs(float(seconds) - delta.total_seconds()) < 1e-6, (seconds, delta)
            checks += 2
        # Grouping and DISTINCT count instants, whatever their zones.
        db.execute("INSERT INTO e (id, at) SELECT id + 1000, at AT TIME ZONE '-07:00' FROM e WHERE id < 10")
        for i in range(10):
            if i in model:
                model[i + 1000] = model[i].astimezone(zone(-420))
        assert db.execute("SELECT COUNT(DISTINCT at) FROM e") == [(len(set(model.values())),)]
        groups = db.execute("SELECT COUNT(*) FROM e GROUP BY at ORDER BY 1 DESC LIMIT 1")
        assert groups[0][0] == max(list(model.values()).count(v) for v in model.values())
        checks += 2
        # TIME WITH TIME ZONE: a time of day in a zone, wrapping at midnight.
        for i in rng.sample(sorted(model), 4):
            minutes = random_zone(rng)
            local = model[i].astimezone(zone(minutes))
            local = local.replace(microsecond=local.microsecond // 1000 * 1000)
            db.execute("UPDATE e SET t = TIME '%s' WHERE id = %d"
                       % (local.strftime("%H:%M:%S.%f")[:12] + offset_text(minutes), i))
            other = random_zone(rng)
            moved = local.astimezone(zone(other))
            got = db.execute("SELECT t, t AT TIME ZONE '%s' FROM e WHERE id = %d" % (offset_text(other), i))
            expected_time = lambda d, m: (d.strftime("%H:%M:%S") +
                                          (("." + "%06d" % d.microsecond).rstrip("0") if d.microsecond else "") +
                                          offset_text(m))
            assert got == [(expected_time(local, minutes), expected_time(moved, other))], (got, local, moved)
            checks += 1
        # Persistence: live log, snapshot, paged reader.
        if round_no % 4 == 0:
            live = os.path.join(folder, "zones%d" % round_no)
            snap = live + ".snap"
            keep = dsadb.connect(live=live)
            keep.execute("CREATE TABLE e (id INTEGER PRIMARY KEY, at TIMESTAMP(6) WITH TIME ZONE, t TIME WITH TIME ZONE)")
            rows = db.execute("SELECT id, at, t FROM e ORDER BY id")
            for row in rows:
                keep.execute("INSERT INTO e VALUES (%d, %s, %s)" % (
                    row[0], "NULL" if row[1] is None else "TIMESTAMP '%s'" % row[1],
                    "NULL" if row[2] is None else "TIME '%s'" % row[2]))
            keep.save(snap)
            keep.close()
            for opened in (dsadb.connect(live=live), dsadb.connect(load=snap), dsadb.connect(snapshot=snap)):
                assert opened.execute("SELECT id, at, t FROM e ORDER BY id") == rows
                assert opened.execute("SELECT id FROM e ORDER BY at DESC, id") == \
                    db.execute("SELECT id FROM e ORDER BY at DESC, id")
                opened.integrity_check()
                opened.close()
            checks += 3
        db.close()
    return checks


def rules():
    db = dsadb.connect()
    checks = 0
    literals = [
        ("TIMESTAMP '2026-01-01 12:30:00+02:00'", "2026-01-01 12:30:00+02:00"),
        ("TIMESTAMP '2026-01-01T12:30:00Z'", "2026-01-01 12:30:00+00:00"),
        ("TIMESTAMP '2026-01-01 12:30:00.250 -05'", "2026-01-01 12:30:00.25-05:00"),
        ("TIMESTAMP '2026-01-01 00:30:00+0130'", "2026-01-01 00:30:00+01:30"),
        ("TIME '23:59:59+14:00'", "23:59:59+14:00"),
        ("CAST('2026-07-01 08:00:00-03:00' AS TIMESTAMPTZ)", "2026-07-01 08:00:00-03:00"),
        ("CAST('08:00:00' AS TIME WITH TIME ZONE)", "08:00:00+00:00"),
        ("TIMESTAMP '0001-01-01 10:00:00+09:00'", "0001-01-01 10:00:00+09:00"),
    ]
    for sql, expected in literals:
        assert db.execute("SELECT " + sql) == [(expected,)], sql
        checks += 1
    for sql in ["SELECT TIMESTAMP '2026-01-01 12:30:00+14:01'", "SELECT TIMESTAMP '2026-01-01 12:30:00+2:00'",
                "SELECT TIMESTAMP '0001-01-01 00:30:00+01:00'", "SELECT TIMESTAMP '9999-12-31 23:30:00-01:00'",
                "SELECT TIMESTAMP '2026-01-01 00:00:00+00:00' AT TIME ZONE INTERVAL '15' HOUR",
                "SELECT TIMESTAMP '2026-01-01 00:00:00+00:00' AT TIME ZONE INTERVAL '30' SECOND",
                "SELECT TIMESTAMP '2026-01-01 00:00:00+00:00' AT TIME ZONE 'Mars/Olympus'"]:
        expect_error(db, sql, (), "RANGE")
        checks += 1
    # Text read as a datetime WITHOUT TIME ZONE ignores a displacement or
    # zone after it, as PostgreSQL does.
    assert db.execute("SELECT CAST('2026-01-01 00:00:00+02:00' AS TIMESTAMP) = TIMESTAMP '2026-01-01 00:00:00', "
                      "CAST('10:00:00-03:00' AS TIME) = TIME '10:00:00'") == [(True, True)]
    checks += 1
    # A TIMESTAMP beside a TIMESTAMP WITH TIME ZONE compares and subtracts
    # read in the session's zone (SQL's comparable datetimes, PostgreSQL's cast).
    zone = db.execute("SHOW TIME ZONE")[0][0]
    db.execute("SET TIME ZONE INTERVAL '+01:00' HOUR TO MINUTE")
    assert db.execute("SELECT TIMESTAMP '2026-01-01 00:00:00+00:00' = TIMESTAMP '2026-01-01 01:00:00', "
                      "TIMESTAMP '2026-01-01 00:00:00+00:00' - TIMESTAMP '2026-01-01 00:00:00' = INTERVAL '1' HOUR, "
                      "DATE '2026-01-01' < TIMESTAMP '2025-12-31 23:30:00+00:00'") == [(True, True, True)]
    # So does a TIME beside a TIME WITH TIME ZONE (LOCALTIME = CURRENT_TIME).
    assert db.execute("SELECT TIME '10:00:00+01:00' = TIME '10:00:00', TIME '10:00:00+02:00' < TIME '10:00:00', "
                      "TIME '10:00:00+00:00' < TIME '10:00:00'") == [(True, True, False)]
    db.execute("SET TIME ZONE '%s'" % zone)
    checks += 1
    for sql in ["SELECT EXTRACT(TIMEZONE_HOUR FROM TIMESTAMP '2026-01-01 00:00:00')",
                "SELECT CAST(TIME '10:00:00+01:00' AS DATE)",
                "SELECT TIME '10:00:00+01:00' + INTERVAL '1' MONTH"]:
        expect_error(db, sql, (), "TYPE")
        checks += 1
    for sql in ["SET TIME ZONE '+15:00'", "SET TIME ZONE INTERVAL '1:30:30' HOUR TO SECOND", "SET TIME ZONE 'Mars/Olympus'"]:
        try:
            db.execute(sql)
            raise AssertionError("no error: " + sql)
        except dsadb.Error:
            checks += 1
    db.execute("SET TIME ZONE INTERVAL '-08:00' HOUR TO MINUTE")
    assert db.execute("SELECT TIMESTAMP '2026-01-01 00:00:00' AT LOCAL, "
                      "CAST(TIMESTAMP '2026-01-01 00:00:00Z' AS TIMESTAMP), "
                      "CAST(DATE '2026-01-01' AS TIMESTAMP WITH TIME ZONE)") == \
        [("2026-01-01 00:00:00-08:00", "2025-12-31 16:00:00", "2026-01-01 00:00:00-08:00")]
    db.execute("SET TIME ZONE INTERVAL '5' HOUR")
    assert db.execute("SELECT CAST(TIME '23:00:00+00:00' AS TIME)") == [("04:00:00",)]
    db.execute("SET TIME ZONE LOCAL")
    checks += 2
    # Columns, defaults, precision, information_schema.
    db.execute("CREATE TABLE z (id INTEGER PRIMARY KEY, made TIMESTAMP WITH TIME ZONE DEFAULT CURRENT_TIMESTAMP, "
               "at TIMESTAMP(0) WITH TIME ZONE, t TIME(2) WITH TIME ZONE, d TIMESTAMPTZ(3))")
    db.execute("SET TIME ZONE '+03:00'")
    db.execute("INSERT INTO z (id, at, t) VALUES (1, TIMESTAMP '2026-05-05 10:00:00.6-04:00', TIME '10:00:00.555+01:00')")
    assert db.execute("SELECT at, t, EXTRACT(TIMEZONE_HOUR FROM made) FROM z") == \
        [("2026-05-05 10:00:01-04:00", "10:00:00.56+01:00", 3)]
    db.execute("INSERT INTO z (id, at) VALUES (2, TIMESTAMP '2026-05-05 10:00:00')")
    assert db.execute("SELECT at FROM z WHERE id = 2") == [("2026-05-05 10:00:00+03:00",)]
    db.execute("SET TIME ZONE LOCAL")
    types = db.execute("SELECT column_name, data_type, datetime_precision FROM information_schema.columns "
                       "WHERE table_name = 'z' ORDER BY ordinal_position")
    assert types == [("id", "integer", None), ("made", "timestamp with time zone", 6),
                     ("at", "timestamp with time zone", 0), ("t", "time with time zone", 2),
                     ("d", "timestamp with time zone", 3)], types
    db.execute("CREATE TABLE k (at TIMESTAMP WITH TIME ZONE PRIMARY KEY, v INTEGER)")
    db.execute("INSERT INTO k VALUES (TIMESTAMP '2026-01-01 12:00:00+02:00', 1)")
    expect_error(db, "INSERT INTO k VALUES (TIMESTAMP '2026-01-01 10:00:00Z', 2)", (), "CONSTRAINT")
    assert db.execute("SELECT v FROM k WHERE at = TIMESTAMP '2026-01-01 05:00:00-05:00'") == [(1,)]
    checks += 5
    db.close()
    return checks


def mixed(rng, rounds):
    """A TIMESTAMP or DATE beside a TIMESTAMP WITH TIME ZONE in CASE,
    COALESCE, GREATEST, LEAST, NULLIF, IN, BETWEEN, VALUES, UNION and
    GENERATE_SERIES: the zoned type, the local value read in the
    session's zone, as PostgreSQL resolves them."""
    db = dsadb.connect()
    checks = 0
    for _ in range(rounds):
        session = random_zone(rng)
        db.execute("SET TIME ZONE INTERVAL '%s' HOUR TO MINUTE" % offset_text(session))
        instant = random_instant(rng).replace(year=rng.randrange(1950, 2100))
        own = random_zone(rng)
        z = instant.astimezone(zone(own))
        # A local datetime near the instant's local time in the session's zone.
        local = instant.astimezone(zone(session)).replace(tzinfo=None) + \
            datetime.timedelta(minutes=rng.choice([-90, -1, 0, 0, 1, 90]))
        day = local.date()
        lz = local.replace(tzinfo=zone(session))
        dz = datetime.datetime.combine(day, datetime.time(), zone(session))
        zt, lt = "TIMESTAMP '%s'" % zoned_text(z), "TIMESTAMP '%s'" % local_text(local)
        dt = "DATE '%s'" % day.isoformat()
        got = db.execute(("SELECT COALESCE(CAST(NULL AS TIMESTAMP), {z}), COALESCE({l}, {z}), COALESCE({d}, {z}), "
                          "CASE WHEN 1 = 1 THEN {l} ELSE {z} END, GREATEST({l}, {z}), LEAST({l}, {z}), "
                          "NULLIF({l}, {z}) IS NULL, {l} IN ({z}), {z} BETWEEN {d} AND {l}, "
                          "{l} BETWEEN SYMMETRIC {z} AND {d}, CASE {l} WHEN {z} THEN 1 ELSE 0 END")
                         .format(z=zt, l=lt, d=dt))[0]
        # On a tie, the first argument.
        first, second = lz if lz >= z else z, lz if lz <= z else z
        want = (zoned_text(z), zoned_text(lz), zoned_text(dz), zoned_text(lz), zoned_text(first),
                zoned_text(second), lz == z, lz == z, dz <= z <= lz, min(z, dz) <= lz <= max(z, dz), int(lz == z))
        assert got == want, (session, own, local, z, got, want)
        # One row per instant: UNION, DISTINCT and GROUP BY see the same values.
        rows = db.execute("SELECT x, count(*) FROM (SELECT %s AS x UNION ALL SELECT %s UNION ALL SELECT %s) AS u "
                          "GROUP BY x ORDER BY x" % (lt, zt, dt))
        values = sorted([lz, z.astimezone(zone(session)), dz])
        expected = []
        for v in values:
            if expected and expected[-1][0] == v: expected[-1][1] += 1
            else: expected.append([v, 1])
        assert [r[1] for r in rows] == [n for _, n in expected], (rows, expected)
        assert db.execute("SELECT count(*) FROM (SELECT %s UNION SELECT %s UNION SELECT %s) AS u" % (lt, zt, dt)) \
            == [(len(expected),)]
        assert db.execute("SELECT count(*) FROM (VALUES (%s), (%s)) AS v(x) WHERE x = %s" % (lt, zt, zt)) == \
            [(1 + (lz == z),)]
        checks += 4
    # A series between a TIMESTAMP and a TIMESTAMP WITH TIME ZONE.
    db.execute("SET TIME ZONE INTERVAL '+05:30' HOUR TO MINUTE")
    # MySQL's UNIX_TIMESTAMP() and SQLite's unixepoch() are the instant's.
    db.set_clock("2030-01-01 00:00:00")
    assert db.execute("SELECT UNIX_TIMESTAMP(), unixepoch(), CAST(EXTRACT(EPOCH FROM LOCALTIMESTAMP) AS BIGINT)") \
        == [(1893456000, 1893456000, 1893456000 + 19800)]
    db.set_clock(None)
    assert db.execute("SELECT t FROM GENERATE_SERIES(TIMESTAMP '2030-01-01 05:30:00', "
                      "TIMESTAMP '2030-01-01 02:00:00+00:00', INTERVAL '1' HOUR) AS g(t)") == \
        [("2030-01-01 05:30:00+05:30",), ("2030-01-01 06:30:00+05:30",), ("2030-01-01 07:30:00+05:30",)]
    checks += 1
    db.close()
    return checks


def add_months(d, n):
    """A local datetime n months on, its day kept within the month."""
    import calendar
    months = d.year * 12 + d.month - 1 + n
    year, month = months // 12, months % 12 + 1
    return d.replace(year=year, month=month, day=min(d.day, calendar.monthrange(year, month)[1]))


def readings(rng, rounds):
    """timestamptz_model: standard reads a value WITH TIME ZONE in its own
    displacement (DATE_TRUNC and months move its local datetime there);
    postgresql in the session's (EXTRACT, DATE_TRUNC, TO_CHAR, casts to
    text, with PostgreSQL's +HH), as Python's datetime does."""
    db = dsadb.connect()
    checks = 0
    for _ in range(rounds):
        instant = random_instant(rng).replace(microsecond=0)
        if not 1960 <= instant.year <= 2090:
            continue
        own, session = random_zone(rng), random_zone(rng)
        z = instant.astimezone(zone(own))
        lit = "TIMESTAMP '%s'" % zoned_text(z)
        n = rng.choice([-13, -1, 1, 2, 11, 25])
        db.execute("SET timestamptz_model = standard")
        db.execute("SET TIME ZONE INTERVAL '%s' HOUR TO MINUTE" % offset_text(session))
        got = db.execute("SELECT DATE_TRUNC('day', {z}), DATE_TRUNC('hour', {z}), DATE_TRUNC('month', {z}), "
                         "{z} + INTERVAL '{n}' MONTH, EXTRACT(HOUR FROM {z})".format(z=lit, n=n))[0]
        want = (zoned_text(z.replace(hour=0, minute=0, second=0)), zoned_text(z.replace(minute=0, second=0)),
                zoned_text(z.replace(day=1, hour=0, minute=0, second=0)), zoned_text(add_months(z, n)), z.hour)
        assert got == want, ("standard", own, session, z, n, got, want)
        db.execute("SET timestamptz_model = postgresql")
        s = instant.astimezone(zone(session))
        shown = local_text(s) + (offset_text(session)[:3] if session % 60 == 0 else offset_text(session))
        got = db.execute("SELECT EXTRACT(HOUR FROM {z}), EXTRACT(TIMEZONE_HOUR FROM {z}), DATE_TRUNC('day', {z}), "
                         "TO_CHAR({z}, 'YYYY-MM-DD HH24:MI:SS'), CAST({z} AS VARCHAR(40)), "
                         "{z} + INTERVAL '{n}' MONTH".format(z=lit, n=n))[0]
        want = (s.hour, int(session / 60), zoned_text(s.replace(hour=0, minute=0, second=0)),
                s.strftime("%Y-%m-%d %H:%M:%S"), shown, zoned_text(add_months(s, n)))
        assert got == want, ("postgresql", own, session, z, n, got, want)
        checks += 2
    db.close()
    return checks


def joins(rng, rounds):
    """Joins, subqueries and probes between TIMESTAMP, DATE and TIMESTAMP
    WITH TIME ZONE columns compare instants (the local values read in the
    session's zone), with and without indexes, against Python's datetime."""
    checks = 0
    for round_ in range(rounds):
        db = dsadb.connect()
        session = rng.choice([0, 60, -300, 330])
        db.execute("SET TIME ZONE INTERVAL '%s' HOUR TO MINUTE" % offset_text(session))
        base = datetime.datetime(2030, 1, 1, tzinfo=UTC)
        hours = lambda: base + datetime.timedelta(hours=rng.randrange(0, 72))
        a = [hours().astimezone(zone(session)).replace(tzinfo=None) for _ in range(rng.randrange(5, 160))]
        b = [hours().astimezone(zone(rng.choice([0, 120, -480, 345]))) for _ in range(rng.randrange(5, 160))]
        keyed = round_ % 2 == 0
        db.execute("CREATE TABLE a (id INTEGER, at TIMESTAMP, d DATE)")
        db.execute("CREATE TABLE b (id INTEGER, atz TIMESTAMP WITH TIME ZONE)")
        db.execute("CREATE TABLE k (at TIMESTAMP PRIMARY KEY)")
        if keyed:
            db.execute("CREATE INDEX a_at ON a (at)")
            db.execute("CREATE INDEX b_atz ON b (atz)")
        db.executemany("INSERT INTO a VALUES (?, ?, ?)", [(i, t, t.date()) for i, t in enumerate(a)])
        db.executemany("INSERT INTO b VALUES (?, ?)", list(enumerate(b)))
        db.executemany("INSERT INTO k VALUES (?)", [(t,) for t in sorted(set(a))])
        la = [t.replace(tzinfo=zone(session)) for t in a]           # a's values as instants
        da = [datetime.datetime.combine(t.date(), datetime.time(), zone(session)) for t in a]
        inb = set(b)
        cases = [
            ("SELECT count(*) FROM a JOIN b ON a.at = b.atz", sum(1 for x in la for y in b if x == y)),
            ("SELECT count(*) FROM a, b WHERE b.atz = a.at", sum(1 for x in la for y in b if x == y)),
            ("SELECT count(*) FROM a LEFT JOIN b ON a.at = b.atz WHERE b.id IS NULL", sum(1 for x in la if x not in inb)),
            ("SELECT count(*) FROM b RIGHT JOIN a ON a.at = b.atz WHERE b.id IS NULL", sum(1 for x in la if x not in inb)),
            ("SELECT count(*) FROM a WHERE at IN (SELECT atz FROM b)", sum(1 for x in la if x in inb)),
            ("SELECT count(*) FROM a WHERE at NOT IN (SELECT atz FROM b)", sum(1 for x in la if x not in inb)),
            ("SELECT count(*) FROM a WHERE EXISTS (SELECT 1 FROM b WHERE b.atz = a.at)", sum(1 for x in la if x in inb)),
            ("SELECT count(*) FROM a WHERE NOT EXISTS (SELECT 1 FROM b WHERE b.atz = a.at)",
             sum(1 for x in la if x not in inb)),
            ("SELECT count(*) FROM b WHERE atz IN (SELECT at FROM a)", sum(1 for y in b if y in set(la))),
            ("SELECT count(*) FROM b WHERE EXISTS (SELECT 1 FROM a WHERE a.at = b.atz)", sum(1 for y in b if y in set(la))),
            ("SELECT count(*) FROM a WHERE at < ANY (SELECT atz FROM b)", sum(1 for x in la if x < max(b))),
            ("SELECT count(*) FROM a WHERE at >= ALL (SELECT atz FROM b)", sum(1 for x in la if x >= max(b))),
            ("SELECT count(*) FROM a WHERE d IN (SELECT atz FROM b)", sum(1 for x in da if x in inb)),
            ("SELECT count(*) FROM k WHERE at IN (SELECT atz FROM b)",
             sum(1 for x in set(la) if x in inb)),
            ("SELECT count(*) FROM (SELECT at FROM a INTERSECT SELECT atz FROM b) AS i", len(set(la) & inb)),
            ("SELECT count(*) FROM (SELECT atz FROM b EXCEPT SELECT at FROM a) AS e", len(inb - set(la))),
            ("SELECT count(*) FROM a WHERE at = (SELECT max(atz) FROM b)", sum(1 for x in la if x == max(b))),
        ]
        for sql, want in cases:
            got = db.execute(sql)
            assert got == [(want,)], (round_, keyed, session, sql, got, want)
            checks += 1
        db.close()
    return checks


def main():
    rng = random.Random(int(os.environ.get("DSADB_SEED", "1414")))
    rounds = int(os.environ.get("DSADB_ZONE_ROUNDS", "24"))
    with tempfile.TemporaryDirectory() as folder:
        checks = differential(rng, rounds, folder)
    checks += rules()
    checks += mixed(rng, rounds * 10)
    checks += joins(rng, rounds)
    checks += readings(rng, rounds * 20)
    print("time zones: %d checks against Python's datetime over %d tables" % (checks, rounds))


if __name__ == "__main__":
    main()
