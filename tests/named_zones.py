"""Named time zones (zones.c) against Python's zoneinfo, which reads the
same TZif files.

For zones chosen for their rules (DST north and south, half-hour and
45-minute zones, Lord Howe's half-hour DST, Santiago's 24:00 and Nuuk's
negative transition times, Dublin's winter "daylight" time, Casablanca's
many transitions, Apia's lost day, zones that gave DST up) and others at
random: random UTC instants from 1970 to 2150 shown in the zone (AT TIME
ZONE, and a cast to a local TIMESTAMP under SET TIME ZONE), past the
files' last transitions too, where the footer's POSIX rule decides; and
local times around every transition of a few years, in gaps and overlaps,
read in the zone (a literal naming it, and a cast under SET TIME ZONE):
PostgreSQL's choice, the displacement before a gap and after an overlap.
Then at_time_zone = postgresql against PostgreSQL's rules: a TIMESTAMP
WITH TIME ZONE AT TIME ZONE z is z's local TIMESTAMP, a TIMESTAMP AT TIME
ZONE z the instant whose local time in z it is. Then names without regard
to case, POSIX TZ strings, SHOW, RESET, set_config, and the errors
(unknown zones, and names that would leave the zone directory, which are
never opened).

Usage: named_zones.py LIBDSADB.so [instants per zone] [seed]
"""
import datetime
import os
import random
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from concurrency import Database, Engine, Failure  # noqa: E402

CHECKS = [0]
UTC = datetime.timezone.utc
CHOSEN = ["America/New_York", "Europe/Rome", "Europe/London", "Australia/Sydney", "Australia/Lord_Howe",
          "America/Santiago", "America/Nuuk", "Asia/Kolkata", "Asia/Kathmandu", "Pacific/Chatham",
          "Pacific/Apia", "Africa/Casablanca", "America/Sao_Paulo", "Asia/Tehran", "Pacific/Kiritimati",
          "Etc/GMT+12", "America/St_Johns", "Europe/Dublin", "America/Los_Angeles", "Asia/Tokyo"]


def check(got, want, context):
    CHECKS[0] += 1
    if got != want:
        raise AssertionError((context, got, want))


def zone_directory():
    for d in (os.environ.get("TZDIR"), "/usr/share/zoneinfo", "/usr/lib/zoneinfo", "/usr/share/lib/zoneinfo",
              "/etc/zoneinfo"):
        if d and os.path.isfile(os.path.join(d, "America", "New_York")):
            return d
    return None


def parse(text):
    return datetime.datetime.fromisoformat(text)


def whole_minutes(offset):
    return offset.total_seconds() % 60 == 0


def literal(dt):
    return dt.strftime("%Y-%m-%d %H:%M:%S")


def pg_offset(zone, local):
    """PostgreSQL's displacement for a local time: in a gap or an overlap, the smaller."""
    a = local.replace(fold=0, tzinfo=zone).utcoffset()
    b = local.replace(fold=1, tzinfo=zone).utcoffset()
    return min(a, b)


def failure(db, sql):
    try:
        db.run(sql)
    except Failure as f:
        return f.state
    return None


def transitions(zone, year):
    """The UTC instants in year when zone's displacement changes."""
    found = []
    start = datetime.datetime(year, 1, 1, tzinfo=UTC)
    prev = start.astimezone(zone).utcoffset()
    for day in range(1, 367):
        t = start + datetime.timedelta(days=day)
        off = t.astimezone(zone).utcoffset()
        if off != prev:
            lo, hi = t - datetime.timedelta(days=1), t
            while (hi - lo).total_seconds() > 1:
                mid = lo + (hi - lo) / 2
                if mid.astimezone(zone).utcoffset() == prev:
                    lo = mid
                else:
                    hi = mid
            found.append(hi.replace(microsecond=0))
            prev = off
    return found


def instants(db, zone, name, rng, count):
    for _ in range(count):
        t = datetime.datetime(1970, 1, 1, tzinfo=UTC) + datetime.timedelta(
            seconds=rng.randrange(0, int((datetime.datetime(2150, 1, 1, tzinfo=UTC) -
                                          datetime.datetime(1970, 1, 1, tzinfo=UTC)).total_seconds())))
        want = t.astimezone(zone)
        if not whole_minutes(want.utcoffset()):
            continue
        got = db.run("SELECT TIMESTAMP WITH TIME ZONE '%s+00:00' AT TIME ZONE '%s'" % (literal(t), name))[0][0]
        check(parse(got), want, ("AT TIME ZONE", name, literal(t)))
        check(parse(got).utcoffset(), want.utcoffset(), ("its displacement", name, literal(t)))
        got = db.run("SELECT CAST(TIMESTAMP WITH TIME ZONE '%s+00:00' AS TIMESTAMP)" % literal(t))[0][0]
        check(got, literal(want), ("the session's local time", name, literal(t)))


def local_times(db, zone, name, years):
    for year in years:
        for t in transitions(zone, year):
            before = (t - datetime.timedelta(seconds=1)).astimezone(zone).utcoffset()
            after = t.astimezone(zone).utcoffset()
            if not whole_minutes(before) or not whole_minutes(after):
                continue
            # Local times just around the change, by the clock before and after it.
            edge = t.replace(tzinfo=None)
            for base in (edge + before, edge + after):
                for minutes in (-61, -30, -1, 0, 1, 29, 30, 59, 60, 90):
                    local = base + datetime.timedelta(minutes=minutes)
                    want = pg_offset(zone, local)
                    got = parse(db.run("SELECT TIMESTAMP WITH TIME ZONE '%s %s'" % (literal(local), name))[0][0])
                    check((got.replace(tzinfo=None), got.utcoffset()), (local, want),
                          ("a literal naming the zone", name, literal(local)))
                    got = parse(db.run("SELECT CAST(TIMESTAMP '%s' AS TIMESTAMP WITH TIME ZONE)" %
                                       literal(local))[0][0])
                    check(got.utcoffset(), want, ("a cast in the session's zone", name, literal(local)))


def postgresql_mode(db, zone, name, other, other_name, rng, count):
    """at_time_zone = postgresql, the session in zone, conversions to other."""
    db.run("SET at_time_zone = postgresql")
    db.run("SET TIME ZONE '%s'" % name)
    for _ in range(count):
        t = datetime.datetime(1975, 1, 1, tzinfo=UTC) + datetime.timedelta(seconds=rng.randrange(0, 4000000000))
        want = t.astimezone(other)
        if not whole_minutes(want.utcoffset()):
            continue
        got = db.run("SELECT TIMESTAMP WITH TIME ZONE '%s+00:00' AT TIME ZONE '%s'" % (literal(t), other_name))
        check(got, [(literal(want),)], ("timestamptz AT TIME ZONE: z's local time", other_name, literal(t)))
        local = want.replace(tzinfo=None)
        expected = local - pg_offset(other, local)
        got = parse(db.run("SELECT TIMESTAMP '%s' AT TIME ZONE '%s'" % (literal(local), other_name))[0][0])
        check(got.astimezone(UTC).replace(tzinfo=None), expected, ("timestamp AT TIME ZONE: the instant",
                                                                  other_name, literal(local)))
        shown = expected.replace(tzinfo=UTC).astimezone(zone)
        if whole_minutes(shown.utcoffset()):
            check(got.utcoffset(), shown.utcoffset(), ("shown in the session's zone", name, literal(local)))
    db.run("SET at_time_zone = standard")


def fixed(db, directory):
    # Without files: displacements, POSIX TZ strings, errors.
    db.run("SET TIME ZONE '<+0330>-3:30'")
    check(db.run("SHOW TIME ZONE"), [("<+0330>-3:30",)], "a POSIX string's name")
    check(db.run("SELECT CAST(TIMESTAMP WITH TIME ZONE '2024-07-01 12:00:00+00' AS TIMESTAMP)"),
          [("2024-07-01 15:30:00",)], "a fixed POSIX zone")
    rule = "EST5EDT,M3.2.0,M11.1.0"
    for utc, want in (("2024-07-01 12:00:00", "-04:00"), ("2024-01-15 12:00:00", "-05:00"),
                      ("2024-03-10 06:59:59", "-05:00"), ("2024-03-10 07:00:00", "-04:00"),
                      ("2024-11-03 05:59:59", "-04:00"), ("2024-11-03 06:00:00", "-05:00"),
                      ("2400-07-01 00:00:00", "-04:00")):
        got = db.run("SELECT TIMESTAMP WITH TIME ZONE '%s+00' AT TIME ZONE '%s'" % (utc, rule))[0][0]
        check(got[-6:], want, ("a POSIX rule", utc))
    check(db.run("SELECT TIMESTAMP WITH TIME ZONE '2024-03-10 02:30:00 %s'" % rule)[0][0][-6:], "-05:00",
          "a POSIX rule's gap: the displacement before it")
    for bad in ("Mars/Olympus", "../../etc/passwd", "/etc/passwd", "America/../Europe/Rome", "Europe//Rome",
                ".hidden", "Europe/Rome\\x00", "a" * 300):
        check(failure(db, "SET TIME ZONE '%s'" % bad), "22023", ("SET TIME ZONE", bad[:40]))
        check(failure(db, "SELECT TIMESTAMP WITH TIME ZONE '2024-01-01 00:00:00+00' AT TIME ZONE '%s'" % bad),
              "22023", ("AT TIME ZONE", bad[:40]))
    check(failure(db, "SELECT TIMESTAMP WITH TIME ZONE '2024-01-01 00:00:00 Mars/Olympus'"), "22023",
          "a literal's unknown zone")
    check(failure(db, "SELECT set_config('TimeZone', 'Mars/Olympus', false)"), "22023", "set_config")
    check(db.run("SHOW TIME ZONE"), [("<+0330>-3:30",)], "a failed SET changes nothing")
    db.run("RESET timezone")
    check(db.run("SHOW TIME ZONE"), [("UTC",)], "RESET")
    db.run("SET TIME ZONE '+05:30'")
    check(db.run("SHOW TIME ZONE"), [("+05:30",)], "a displacement")
    db.run("SET TIME ZONE LOCAL")
    check(db.run("SHOW TIME ZONE"), [("UTC",)], "LOCAL")
    if not directory:
        return
    db.run("SET TIME ZONE 'aMeRiCa/nEw_YoRk'")
    check(db.run("SHOW TIME ZONE"), [("America/New_York",)], "names without regard to case")
    check(db.run("SELECT current_setting('TimeZone'), set_config('timezone', 'europe/rome', false)"),
          [("America/New_York", "Europe/Rome")], "set_config")
    db.run("SET timezone TO 'Asia/Tokyo'")
    check(db.run("SHOW timezone"), [("Asia/Tokyo",)], "SET timezone TO")
    db.run("SET TIME ZONE 'America/New_York'")
    check(db.run("SELECT TIMESTAMP WITH TIME ZONE '2024-07-01 12:00'"), [("2024-07-01 12:00:00-04:00",)],
          "a literal without a zone: the session's")
    check(db.run("SELECT TIMESTAMP '2024-07-01 12:00 Europe/Rome'"), [("2024-07-01 12:00:00+02:00",)],
          "a TIMESTAMP literal naming a zone is one with a time zone")
    # TIME WITH TIME ZONE: a named zone's displacement on today's date.
    got = parse("2000-01-01 " + db.run("SELECT CAST(TIME '12:00:00' AS TIME WITH TIME ZONE)")[0][0]).utcoffset()
    import zoneinfo
    z = zoneinfo.ZoneInfo("America/New_York")
    today = datetime.datetime.now(UTC)
    check(got in [(today + datetime.timedelta(days=d)).astimezone(z).utcoffset() for d in (-1, 0, 1)], True,
          "TIME's displacement: today's")
    # A table: values keep their instants, the session's zone shows them.
    db.run("CREATE TABLE ev (id INTEGER PRIMARY KEY, at TIMESTAMP WITH TIME ZONE, wall TIMESTAMP)")
    db.run("INSERT INTO ev VALUES (1, '2024-03-31 00:30:00+00', '2024-03-31 02:30:00')")
    db.run("SET TIME ZONE 'Europe/Rome'")
    check(db.run("SELECT CAST(at AS TIMESTAMP), CAST(wall AS TIMESTAMP WITH TIME ZONE) FROM ev"),
          [("2024-03-31 01:30:00", "2024-03-31 02:30:00+01:00")], "Rome's gap of 2024: the time before it")
    check(db.run("SELECT count(*) FROM ev WHERE at < TIMESTAMP WITH TIME ZONE '2024-03-31 02:00 Europe/Rome'"),
          [(1,)], "comparisons by instant")
    # PostgreSQL's AT TIME ZONE, chained, beside SQL's; a SET prepares again.
    db.run("SET TIME ZONE 'America/New_York'")
    chained = "SELECT TIMESTAMP '2024-07-01 12:00:00' AT TIME ZONE 'UTC' AT TIME ZONE 'Asia/Tokyo'"
    check(db.run(chained), [("2024-07-02 01:00:00+09:00",)], "SQL's, left to right")
    db.run("SET at_time_zone = postgresql")
    check(db.run(chained), [("2024-07-01 21:00:00",)], "PostgreSQL's: UTC's wall time read, Tokyo's shown")
    check(db.run("SELECT DATE '2024-07-01' AT TIME ZONE 'Europe/Rome', TIMESTAMP '2024-07-01 12:00:00' AT LOCAL, "
                 "TIMESTAMP WITH TIME ZONE '2024-07-01 12:00:00+00' AT LOCAL, CAST(NULL AS TIMESTAMP WITH TIME "
                 "ZONE) AT TIME ZONE 'UTC'"),
          [("2024-06-30 18:00:00-04:00", "2024-07-01 12:00:00-04:00", "2024-07-01 08:00:00", None)],
          "a date, AT LOCAL both ways, NULL")
    check(db.run("SELECT TIME WITH TIME ZONE '12:00:00+00' AT TIME ZONE 'Asia/Kolkata', TIMESTAMP WITH TIME ZONE "
                 "'2024-07-01 12:00:00+00' AT TIME ZONE INTERVAL '+05:30' HOUR TO MINUTE"),
          [("17:30:00+05:30", "2024-07-01 17:30:00")], "times keep their zone; an interval's displacement")
    db.run("BEGIN")
    db.run("SET at_time_zone = standard")
    check(db.run(chained), [("2024-07-02 01:00:00+09:00",)], "inside a transaction")
    db.run("ROLLBACK")
    check(db.run(chained), [("2024-07-01 21:00:00",)], "ROLLBACK: back to PostgreSQL's")
    db.run("RESET at_time_zone")
    db.run("DROP TABLE ev")
    db.run("RESET timezone")


def main():
    engine = Engine(sys.argv[1])
    count = int(sys.argv[2]) if len(sys.argv) > 2 else 40
    seed = int(sys.argv[3]) if len(sys.argv) > 3 else 3
    directory = zone_directory()
    db = Database(engine)
    fixed(db, directory)
    if not directory:
        print("named zones: %d checks passed (no tz database: zone files skipped)" % CHECKS[0])
        return
    import zoneinfo
    os.environ["TZDIR"] = directory
    zoneinfo.reset_tzpath([directory])
    rng = random.Random(seed)
    names = [n for n in CHOSEN if os.path.isfile(os.path.join(directory, n))]
    table = os.path.join(directory, "zone1970.tab")
    if os.path.isfile(table):
        listed = [line.split("\t")[2].strip() for line in open(table) if line.strip() and not line.startswith("#")]
        listed = [n for n in listed if os.path.isfile(os.path.join(directory, n))]
        names += rng.sample(listed, min(12, len(listed)))
    for name in names:
        zone = zoneinfo.ZoneInfo(name)
        db.run("SET TIME ZONE '%s'" % name)
        instants(db, zone, name, rng, count)
        local_times(db, zone, name, (1987, 2011, 2024, 2047))
        other_name = rng.choice(names)
        postgresql_mode(db, zone, name, zoneinfo.ZoneInfo(other_name), other_name, rng, count // 2)
    db.run("RESET timezone")
    db.close()
    print("named zones: %d checks passed (%d zones)" % (CHECKS[0], len(names)))


if __name__ == "__main__":
    main()
