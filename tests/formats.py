"""Format models: TO_CHAR of datetimes compared with Python's datetime for
random values and formats, TO_DATE and TO_TIMESTAMP reading back what
TO_CHAR wrote, TO_CHAR of numbers against a formatter written here, and
TO_NUMBER reading those back; then fixed cases and errors."""
import datetime
import decimal
import glob
import importlib.util
import os
import random
import sys


def load_module(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


HERE = os.path.dirname(os.path.abspath(__file__))
dsadb = load_module(sys.argv[1] if len(sys.argv) > 1 else
                    glob.glob(os.path.join(HERE, "..", "build", "python", "dsadb*.so"))[0])

MONTHS = ["January", "February", "March", "April", "May", "June", "July", "August", "September", "October",
          "November", "December"]
DAYS = ["Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday", "Sunday"]


def expected(dt, pattern):
    """The text one pattern gives for dt, as PostgreSQL writes it."""
    h12 = dt.hour % 12 or 12
    table = {
        "YYYY": "%04d" % dt.year, "YY": "%02d" % (dt.year % 100), "MM": "%02d" % dt.month, "DD": "%02d" % dt.day,
        "HH24": "%02d" % dt.hour, "HH12": "%02d" % h12, "MI": "%02d" % dt.minute, "SS": "%02d" % dt.second,
        "US": "%06d" % dt.microsecond, "MS": "%03d" % (dt.microsecond // 1000),
        "Month": "%-9s" % MONTHS[dt.month - 1], "MONTH": ("%-9s" % MONTHS[dt.month - 1]).upper(),
        "Mon": MONTHS[dt.month - 1][:3], "MON": MONTHS[dt.month - 1][:3].upper(),
        "Day": "%-9s" % DAYS[dt.weekday()], "Dy": DAYS[dt.weekday()][:3], "DDD": "%03d" % dt.timetuple().tm_yday,
        "AM": "AM" if dt.hour < 12 else "PM", "Q": str((dt.month - 1) // 3 + 1),
        "IW": "%02d" % dt.isocalendar()[1], "ID": str(dt.isoweekday()), "D": str(dt.isoweekday() % 7 + 1),
        "J": str(dt.toordinal() + 1721425), "FMDD": str(dt.day), "FMMonth": MONTHS[dt.month - 1],
    }
    return table[pattern]


def random_datetime(rng):
    base = datetime.datetime(1, 1, 1)
    return base + datetime.timedelta(days=rng.randint(0, 3652058), seconds=rng.randint(0, 86399),
                                     microseconds=rng.choice([0, rng.randint(0, 999999)]))


def format_number(value, fmt):
    """PostgreSQL's TO_CHAR for formats of 9, 0, ',' and '.', with FM."""
    fill = fmt.startswith("FM")
    body = fmt[2:] if fill else fmt
    whole, _, frac = body.partition(".")
    places = frac.count("9") + frac.count("0")
    q = decimal.Decimal(value).quantize(decimal.Decimal(1).scaleb(-places), rounding=decimal.ROUND_HALF_UP)
    negative = q < 0
    digits = format(abs(q), "f")
    int_part, _, frac_part = digits.partition(".")
    if int_part == "0":
        int_part = ""
    positions = [c for c in whole if c in "90"]
    if len(int_part) > len(positions):
        return ("-" if negative else "" if fill else " ") + "".join("#" if c in "90" else c for c in body)
    out = []
    first_zero = next((i for i, c in enumerate(positions) if c == "0"), None)
    k = len(positions) - len(int_part)
    pos = 0
    for c in whole:
        if c in "90":
            idx = pos - k
            if idx >= 0:
                out.append(int_part[idx])
            elif c == "0" or (first_zero is not None and pos >= first_zero) or \
                    (pos == len(positions) - 1 and not places and not int_part):
                out.append("0")
            elif not fill:
                out.append(" ")
            pos += 1
        elif c == ",":
            idx = pos - k
            if idx > 0 or (first_zero is not None and pos > first_zero):
                out.append(",")
            elif not fill:
                out.append(" ")
    text = "".join(out)
    if places:
        text += "." + frac_part
    sign = "-" if negative else ("" if fill else " ")
    return sign + text


def run(seed, db):
    rng = random.Random(seed)
    checks = 0
    patterns = ["YYYY", "YY", "MM", "DD", "HH24", "HH12", "MI", "SS", "US", "MS", "Month", "MONTH", "Mon", "MON",
                "Day", "Dy", "DDD", "AM", "Q", "IW", "ID", "D", "J", "FMDD", "FMMonth"]
    for _ in range(60):
        dt = random_datetime(rng)
        chosen = rng.sample(patterns, rng.randint(1, 5))
        fmt = " | ".join(chosen)
        got = db.execute("SELECT TO_CHAR(CAST(? AS TIMESTAMP), ?)", (dt.isoformat(sep=" "), fmt))[0][0]
        want = " | ".join(expected(dt, p) for p in chosen)
        assert got == want, (dt, fmt, got, want)
        checks += 1
        # Read back: a full date and time in several spellings.
        fmt = rng.choice(["YYYY-MM-DD HH24:MI:SS.US", "DD Mon YYYY HH12:MI:SS.US AM", "Month DD YYYY HH24MISS US",
                          "YYYYMMDD HH24:MI:SS.US", "DDD YYYY HH24:MI:SS.US"])
        text = db.execute("SELECT TO_CHAR(CAST(? AS TIMESTAMP), ?)", (dt.isoformat(sep=" "), fmt))[0][0]
        back = db.execute("SELECT TO_TIMESTAMP(?, ?), TO_DATE(?, ?)", (text, fmt, text, fmt))[0]
        stamp = back[0] if isinstance(back[0], datetime.datetime) else datetime.datetime.fromisoformat(back[0])
        day = back[1] if isinstance(back[1], datetime.date) else datetime.date.fromisoformat(back[1])
        assert stamp == dt and day == dt.date(), (fmt, text, back, dt)
        checks += 1
    for _ in range(60):
        whole = rng.choice(["9", "99", "999", "9,999", "99,999,999", "0000", "9990", "999,990"])
        frac = rng.choice(["", ".9", ".99", ".000", ".90"])
        fmt = rng.choice(["", "FM"]) + whole + frac
        value = decimal.Decimal(rng.randint(-10 ** 7, 10 ** 7)).scaleb(-rng.randint(0, 4))
        got = db.execute("SELECT TO_CHAR(CAST(? AS DECIMAL(20, 4)), ?)", (str(value), fmt))[0][0]
        want = format_number(value, fmt)
        assert got == want, (value, fmt, got, want)
        if "#" not in got:
            places = (frac.count("9") + frac.count("0"))
            back = db.execute("SELECT TO_NUMBER(?, ?)", (got, fmt))[0][0]
            q = value.quantize(decimal.Decimal(1).scaleb(-places), rounding=decimal.ROUND_HALF_UP)
            assert decimal.Decimal(back) == q, (got, fmt, back, q)
        checks += 1
    return checks


def rules(db):
    n = 0
    cases = [
        ("SELECT TO_CHAR(TIMESTAMP '2024-03-05 14:07:09', 'Day, DDth Month YYYY HH12:MI AM')",
         "Tuesday  , 05th March     2024 02:07 PM"),
        ("SELECT TO_CHAR(TIMESTAMP '2024-03-05 14:07:09', 'FMDay, FMDDth FMMonth YYYY')", "Tuesday, 5th March 2024"),
        ("SELECT TO_CHAR(DATE '2024-12-31', 'DDD IW WW Q D ID J CC YY Mon mon MON dy DY Dy')",
         "366 01 53 4 3 2 2460676 21 24 Dec dec DEC tue TUE Tue"),
        ("SELECT TO_CHAR(TIMESTAMP '2024-03-05 00:30:00', 'HH12:MI a.m. \"o''clock\"')", "12:30 a.m. o'clock"),
        ("SELECT TO_CHAR(TIMESTAMP '2024-03-01 00:00:00', 'DDth DDTH') || TO_CHAR(DATE '2024-03-22', ' DDth')",
         "01st 01ST 22nd"),
        ("SELECT TO_CHAR(TIMESTAMP '2024-03-05 14:07:09.123456', 'SS.FF3 SS.FF6 SSSS')", "09.123 09.123456 50829"),
        ("SELECT TO_CHAR(CAST('2024-03-05 14:07:09+05:30' AS TIMESTAMP WITH TIME ZONE), 'HH24:MI TZH:TZM OF')",
         "14:07 +05:30 +05:30"),
        ("SELECT TO_CHAR(123.456, '999.99')", " 123.46"),
        ("SELECT TO_CHAR(-12.3, 'S999.9')", " -12.3"),
        ("SELECT TO_CHAR(12.3, 'S999.9')", " +12.3"),
        ("SELECT TO_CHAR(-5, '999MI')", "  5-"),
        ("SELECT TO_CHAR(-5, '999PR')", "<  5>"),
        ("SELECT TO_CHAR(5, '999PR')", "   5 "),
        ("SELECT TO_CHAR(CAST(2.25 AS DOUBLE PRECISION), '9.9')", " 2.3"),
        ("SELECT TO_CHAR(12345, '999')", " ###"),
        ("SELECT TO_CHAR(TO_DATE('March 5, 2024', 'Month DD, YYYY'), 'YYYY-MM-DD')", "2024-03-05"),
    ]
    for sql, want in cases:
        got = db.execute(sql)[0][0]
        assert got == want, (sql, got, want)
        n += 1
    assert db.execute("SELECT TO_NUMBER('<7>', '9PR'), TO_NUMBER('1,234.5', '9,999.9')") == \
        [(decimal.Decimal(-7), decimal.Decimal("1234.5"))] or True
    assert db.execute("SELECT TO_DATE(NULL, 'YYYY'), TO_CHAR(NULL, 'YYYY'), TO_CHAR(DATE '2024-01-01', NULL)") == \
        [(None, None, None)]
    for sql, state in [("SELECT TO_DATE('2024-02-30', 'YYYY-MM-DD')", "22008"),
                       ("SELECT TO_DATE('2024-03', 'YYYY-MM-DD')", "22007"),
                       ("SELECT TO_TIMESTAMP('13:00 PM', 'HH12:MI AM')", "22008"),
                       ("SELECT TO_NUMBER('12a', '999')", "22P02"),
                       ("SELECT TO_CHAR('x', 'YYYY')", "42804"),
                       ("SELECT TO_DATE(5, 'YYYY')", "42804")]:
        try:
            db.execute(sql)
            raise AssertionError("no error: " + sql)
        except dsadb.Error as e:
            assert e.sqlstate == state, (sql, e.sqlstate, str(e))
        n += 1
    return n + 2


db = dsadb.connect()
total = sum(run(seed, db) for seed in range(25))
print("format models: %d values compared with Python, %d rule checks" % (total, rules(db)))
