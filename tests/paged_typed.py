"""Paged secondary postings on BIGINT, DATE, TIMESTAMP, TIMESTAMP WITH
TIME ZONE, DOUBLE, TEXT, CHAR and BYTEA columns (paged_secondary_types),
against a resident copy.

Values crowd the places where posting codes change their step: BIGINT
codes past +-1,879,048,192 and timestamp codes outside 1940-2059 keep 22
leading bits, DOUBLE codes keep 20 bits of fraction, -0.0 equals 0.0,
TEXT and BYTEA codes are hashes, CHAR compares without its padding.
Random equalities, IN lists and ranges, with literals typed and untyped,
parameters, DECIMAL bounds beside DOUBLE and DATE bounds beside
TIMESTAMP, must return what the resident copy returns, through the
postings (EXPLAIN says so) and after random paged inserts, updates and
deletes, savepoints, rollback, checkpoints and reopening. A UNIQUE TEXT
column is checked by the paged writer. The image versions, with posting
lists (34 without typed columns or with the setting off, 38, 40 beside a
BIGINT-keyed table), survive offline compaction and index rebuilds;
collated and enumerated columns get no postings and still answer. Each
random condition's COUNT(*) must match too; counts from posting lists
of equalities, ranges and IN lists read no row (INTEGER, DATE) or one
(TEXT, CHAR, BYTEA), and other shapes, a tail and entries read rows.
"""
from pathlib import Path
import datetime
import importlib.util
import os
import random
import struct
import sys
import tempfile

spec = importlib.util.spec_from_file_location("dsadb", sys.argv[1])
dsadb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dsadb)

CHECKS = [0]
SECONDARY = "SECONDARY KEY"
COLUMNS = ("b", "d", "ts", "tz", "x", "s", "c", "v")
ORDERED = ("b", "d", "ts", "tz", "x")
EPOCH = datetime.datetime(2000, 1, 1)
EXACT = 1879048192


def check(got, want, context):
    CHECKS[0] += 1
    assert got == want, (context, got, want)


def status_of(db, sql, args=()):
    try:
        db.execute(sql, args)
    except dsadb.Error as e:
        return e.status
    raise AssertionError(sql)


# Sealed stores (make test-encrypted) show no plain headers.
SEALED = bool(os.environ.get("DSADB_TEST_KEY"))


def version(path):
    with (path / "dsadb.idx").open("rb") as f:
        magic, number = struct.unpack("<4sI", f.read(8))
    assert magic == b"DSLI", magic
    return number


def check_version(path, want, context):
    if not SEALED:
        check(version(path), want, context)


def plan(db, sql, args=()):
    return " ".join(row[0] for row in db.execute("EXPLAIN " + sql, args))


class Values:
    """Values near the codes' edges, and some random ones."""

    def __init__(self, rng):
        self.rng = rng
        edges = [0, 1, -1, 2 ** 31 - 1, -2 ** 31, EXACT - 1, EXACT, EXACT + 1, -EXACT, -EXACT - 1,
                 2 ** 31, 2 ** 40, 2 ** 40 + 1, 2 ** 62, 2 ** 63 - 1, -2 ** 63, 1700000000000]
        self.bigints = edges + [e + d for e in (EXACT, 2 ** 40, 2 ** 50) for d in (-3, 2, 512, 1024, 4096)]
        seconds = [0, 1, -1, EXACT - 1, EXACT, EXACT + 5, -EXACT, -EXACT - 7, 2 ** 31 + 100, -2 ** 31 - 100]
        self.times = [EPOCH + datetime.timedelta(seconds=s) for s in seconds] + [
            datetime.datetime(1, 1, 1), datetime.datetime(9999, 12, 31, 23, 59, 59, 999999),
            datetime.datetime(2024, 5, 6, 7, 8, 9), datetime.datetime(2024, 5, 6, 7, 8, 9, 1),
            datetime.datetime(2024, 5, 6, 7, 8, 9, 999999), datetime.datetime(1900, 2, 28, 23, 59, 59)]
        self.doubles = [0.0, -0.0, 1.0, 1.0 + 2 ** -30, 1.0 + 2 ** -19, -1.0, -1.0 - 2 ** -30, 5e-324, -5e-324,
                        1e308, -1e308, 2.5, 1 / 3, 1e-300, 123456.789, -123456.789]
        self.texts = ["", "a", "ab", "ab ", "b", "abc", "s1", "s2", "\u00e9t\u00e9", "x" * 40]
        self.chars = ["", "ab", "ab ", "abc", "a b", "zz"]
        self.bytes = [b"", b"\x00", b"\x00\x00", b"\xff", b"ab", b"\x01\x02\x03"]

    def bigint(self):
        r = self.rng.random()
        if r < 0.5:
            return self.rng.choice(self.bigints)
        if r < 0.7:
            return self.rng.randint(-2 ** 63, 2 ** 63 - 1)
        return self.rng.randint(-50, 50)

    def time(self):
        r = self.rng.random()
        if r < 0.4:
            return self.rng.choice(self.times)
        if r < 0.7:
            return datetime.datetime(2024, 5, 6, 7, 8, 9) + datetime.timedelta(
                microseconds=self.rng.randint(-3000000, 3000000))
        return datetime.datetime(1, 1, 1) + datetime.timedelta(seconds=self.rng.randint(0, 315537897599))

    def date(self):
        return self.time().date()

    def double(self):
        r = self.rng.random()
        if r < 0.5:
            return self.rng.choice(self.doubles)
        if r < 0.75:
            return self.rng.uniform(-10, 10)
        return self.rng.choice([1, -1]) * 10 ** self.rng.uniform(-300, 300)

    def text(self):
        return self.rng.choice(self.texts) if self.rng.random() < 0.7 else "t%d" % self.rng.randint(0, 30)

    def char(self):
        return self.rng.choice(self.chars)

    def binary(self):
        return self.rng.choice(self.bytes) if self.rng.random() < 0.7 else bytes([self.rng.randint(0, 3)] * 2)

    def value(self, column):
        if self.rng.random() < 0.08:
            return None
        return {"b": self.bigint, "d": self.date, "ts": self.time, "tz": self.time, "x": self.double,
                "s": self.text, "c": self.char, "v": self.binary}[column]()


def stamp(t):
    return t.strftime("%Y-%m-%d %H:%M:%S.%f").rjust(26, "0")


def zoned(t, rng):
    """A TIMESTAMPTZ literal's text: the instant t (UTC) in a random zone."""
    hours = rng.choice([0, 2, -5, 9])
    try:
        local = t + datetime.timedelta(hours=hours)
    except OverflowError:
        local, hours = t, 0
    return "%s%+03d" % (stamp(local), hours)


def sql_literal(column, value, rng, typed=True):
    """The value as SQL text: typed, or a quoted string with no type."""
    if value is None:
        return "NULL"
    if column == "b":
        return "'%d'" % value if not typed else str(value)
    if column == "d":
        return ("DATE '%s'" if typed else "'%s'") % value.isoformat().rjust(10, "0")
    if column == "ts":
        if typed and rng.random() < 0.2:
            return "DATE '%s'" % value.date().isoformat().rjust(10, "0")
        return ("TIMESTAMP '%s'" if typed else "'%s'") % stamp(value)
    if column == "tz":
        return ("TIMESTAMPTZ '%s'" if typed else "'%s'") % zoned(value, rng)
    if column == "x":
        text = repr(float(value))
        if "e" not in text and "inf" not in text and rng.random() < 0.5:
            return text if typed else "'%s'" % text
        return "CAST('%s' AS DOUBLE PRECISION)" % text
    if column == "v":
        return "X'%s'" % value.hex()
    return "'%s'" % value.replace("'", "''")


def row_literals(row, rng):
    return ", ".join([str(row[0])] + [sql_literal(c, v, rng) for c, v in zip(COLUMNS, row[1:])] +
                     ["'%s'" % row[-1] if row[-1] is not None else "NULL"])


SCHEMA = ("CREATE TABLE t(id INT PRIMARY KEY, b BIGINT, d DATE, ts TIMESTAMP, tz TIMESTAMPTZ, "
          "x DOUBLE PRECISION, s TEXT, c CHAR(6), v BYTEA, u TEXT UNIQUE)",
          "CREATE INDEX t_b ON t(b)", "CREATE INDEX t_d ON t(d)", "CREATE INDEX t_ts ON t(ts)",
          "CREATE INDEX t_tz ON t(tz)", "CREATE INDEX t_x ON t(x)", "CREATE INDEX t_s ON t(s)",
          "CREATE INDEX t_c ON t(c)", "CREATE INDEX t_v ON t(v)")


def random_row(key, values, rng):
    return (key,) + tuple(values.value(c) for c in COLUMNS) + ("u%d" % key,)


def condition(values, rng):
    """A random predicate on one column, and whether postings answer it."""
    column = rng.choice(COLUMNS)
    pick = values.value(column)
    while pick is None:
        pick = values.value(column)
    typed = rng.random() < 0.6 or column in ("s", "c", "v")
    shape = rng.random()
    if shape < 0.3 or column not in ORDERED and shape < 0.75:
        return "%s = %s" % (column, sql_literal(column, pick, rng, typed)), True
    if shape < 0.5 or column not in ORDERED:
        items = [sql_literal(column, values.value(column), rng, typed) for _ in range(rng.randint(1, 4))]
        items.append(sql_literal(column, pick, rng, typed))
        return "%s IN (%s)" % (column, ", ".join(items)), "NULL" not in items or len(items) > 1
    other = values.value(column)
    while other is None:
        other = values.value(column)
    low, high = sql_literal(column, pick, rng, typed), sql_literal(column, other, rng, typed)
    form = rng.randrange(5)
    if form == 0:
        return "%s BETWEEN %s AND %s" % (column, low, high), True
    if form == 1:
        return "%s >= %s AND %s < %s" % (column, low, column, high), True
    if form == 2:
        return "%s > %s" % (column, low), True
    if form == 3:
        return "%s < %s" % (low, column), True
    return "%s <= %s" % (column, high), True


def compare(db, ref, values, rng, rounds, context, plans=True):
    used = 0
    for _ in range(rounds):
        where, posted = condition(values, rng)
        # No ORDER BY: primary-key order would take another path.
        sql = "SELECT id FROM t WHERE %s" % where
        check(sorted(db.execute(sql)), sorted(ref.execute(sql)), (context, where))
        if plans and posted and SECONDARY in plan(db, sql):
            used += 1
        # COUNT(*) alone: from the postings where they are exact.
        sql = "SELECT count(*) FROM t WHERE %s" % where
        check(db.execute(sql), ref.execute(sql), (context, "count", where))
    if plans:
        assert used > rounds // 3, (context, used, rounds)
    for column in COLUMNS:
        if column in ("s", "c", "v"):
            continue
        pick = values.value(column)
        if pick is None:
            continue
        if column in ("d", "ts", "tz"):
            arg = stamp(pick) if column != "d" else pick.isoformat().rjust(10, "0")
            cast = {"d": "DATE", "ts": "TIMESTAMP", "tz": "TIMESTAMPTZ"}[column]
            sql = "SELECT id FROM t WHERE %s >= CAST(? AS %s)" % (column, cast)
        else:
            arg = pick
            sql = "SELECT id FROM t WHERE %s = ?" % column
        check(sorted(db.execute(sql, (arg,))), sorted(ref.execute(sql, (arg,))), (context, sql, arg))


def seed(path, rows, rng, settings=(), extra=()):
    with dsadb.connect(live=str(path)) as db:
        for sql in settings:
            db.execute(sql)
        for sql in SCHEMA + tuple(extra):
            db.execute(sql)
        for row in rows:
            db.execute("INSERT INTO t VALUES(%s)" % row_literals(row, rng))
        db.vacuum_indexed()


def history(root):
    rng = random.Random(4242)
    values = Values(rng)
    rows = [random_row(k, values, rng) for k in range(1, 2000)]
    path, shadow = root / "history", root / "shadow"
    seed(path, rows, random.Random(1), ("SET paged_secondary = on",))
    seed(shadow, rows, random.Random(1))
    check_version(path, 38, "typed postings")
    with dsadb.connect(live=str(path), reader=True) as db, dsadb.connect(live=str(shadow)) as ref:
        db.execute("SELECT set_config('paged_secondary','on',false)")
        compare(db, ref, values, rng, 400, "reader")
        db.integrity_check()
    key = 2000
    for epoch in range(5):
        with dsadb.connect(live=str(path), paged_write=True) as db, dsadb.connect(live=str(shadow)) as ref:
            db.execute("SET paged_secondary = on")
            explicit = epoch % 2 == 1
            if explicit:
                for c in (db, ref):
                    c.execute("BEGIN")
            for j in range(80):
                if explicit and j == 30:
                    for c in (db, ref):
                        c.execute("SAVEPOINT s")
                # Mostly single rows, so the changed slots stay few
                # enough for readers to merge them with the postings.
                r = rng.random()
                column = rng.choice(COLUMNS)
                if r < 0.35:
                    key += 1
                    sql = "INSERT INTO t VALUES(%s)" % row_literals(random_row(key, values, rng), rng)
                elif r < 0.7:
                    sql = "UPDATE t SET %s = %s WHERE id = %d" % (
                        column, sql_literal(column, values.value(column), rng), rng.randint(1, key))
                elif r < 0.73:
                    where, _ = condition(values, rng)
                    sql = "UPDATE t SET %s = %s WHERE %s AND id %% 97 = %d" % (
                        column, sql_literal(column, values.value(column), rng), where, epoch)
                elif r < 0.83:
                    sql = "UPDATE t SET u = %s WHERE id = %d" % (
                        rng.choice(["'u%d'" % rng.randint(1, key), "NULL", "'fresh%d'" % j]), rng.randint(1, key))
                elif r < 0.95:
                    sql = "DELETE FROM t WHERE id BETWEEN %d AND %d" % (lambda k: (k, k + 2))(rng.randint(1, key))
                else:
                    where, _ = condition(values, rng)
                    sql = "DELETE FROM t WHERE %s AND id %% 89 = %d" % (where, epoch)
                outcome = []
                for c in (db, ref):
                    try:
                        c.execute(sql)
                        outcome.append("OK")
                    except dsadb.Error as e:
                        outcome.append(e.status)
                check(outcome[0], outcome[1], sql)
                if j % 20 == 19:
                    compare(db, ref, values, rng, 25, ("epoch", epoch, j))
            if explicit:
                for c in (db, ref):
                    c.execute("ROLLBACK TO s")
                compare(db, ref, values, rng, 40, ("rolled back", epoch))
                for c in (db, ref):
                    c.execute("COMMIT")
            if epoch == 2:
                db.execute("CHECKPOINT")
            compare(db, ref, values, rng, 80, ("written", epoch))
            db.integrity_check()
    with dsadb.connect(live=str(path), reader=True) as db, dsadb.connect(live=str(shadow)) as ref:
        db.execute("SELECT set_config('paged_secondary','on',false)")
        compare(db, ref, values, rng, 200, "reopened")
    dsadb.compact_paged(str(path), paged_secondary=True)
    check_version(path, 38, "compacted")
    with dsadb.connect(live=str(path), reader=True) as db, dsadb.connect(live=str(shadow)) as ref:
        db.execute("SELECT set_config('paged_secondary','on',false)")
        compare(db, ref, values, rng, 200, "compacted")
        db.integrity_check()


def formats(root):
    """Versions, the setting, and columns without postings."""
    rng = random.Random(9)
    values = Values(rng)
    rows = [random_row(k, values, rng) for k in range(1, 60)]
    off = root / "off"
    seed(off, rows, rng, ("SET paged_secondary = on", "SET paged_secondary_types = off"))
    check_version(off, 34, "typed postings off")
    with dsadb.connect(live=str(off), paged_write=True) as db:
        db.execute("SET paged_secondary = on")
        check(SECONDARY in plan(db, "SELECT id FROM t WHERE ts = TIMESTAMP '2024-05-06 07:08:09'"), False,
              "no typed postings")
        check(status_of(db, "UPDATE t SET s = 'x' WHERE id = 1"), "STATE", "a typed index without postings")
    dsadb.rebuild_live_index(str(off), paged_secondary=True)
    check_version(off, 38, "rebuilt with typed postings")
    with dsadb.connect(live=str(off), paged_write=True) as db:
        db.execute("SET paged_secondary = on")
        db.execute("UPDATE t SET s = 'x' WHERE id = 1")
        check(db.execute("SELECT id FROM t WHERE s = 'x'"), [(1,)], "a paged write after the rebuild")
        check(SECONDARY in plan(db, "SELECT id FROM t WHERE s = 'x'"), True, "rebuilt postings")
        db.integrity_check()
    dsadb.compact_paged(str(off), paged_secondary=False)
    check_version(off, 1, "compacted without postings")

    plain = root / "plain"
    with dsadb.connect(live=str(plain)) as db:
        db.execute("SET paged_secondary = on")
        db.execute("CREATE TABLE p(id INT PRIMARY KEY, n INT, s TEXT)")
        db.execute("CREATE INDEX p_n ON p(n)")
        db.executemany("INSERT INTO p VALUES(?,?,?)", [(k, k % 9, "s%d" % k) for k in range(100)])
        db.vacuum_indexed()
    check_version(plain, 34, "no typed column: version 34")

    for keys, version in (("on", 46), ("fit", 40)):
        wide = root / ("wide_" + keys)
        with dsadb.connect(live=str(wide)) as db:
            db.execute("SET paged_secondary = on")
            db.execute("SET paged_bigint_keys = " + keys)
            db.execute("CREATE TABLE w(k BIGINT PRIMARY KEY, s TEXT)")
            db.execute("CREATE INDEX w_s ON w(s)")
            db.executemany("INSERT INTO w VALUES(?,?)", [(k * 1000, "s%d" % (k % 5)) for k in range(200)])
            db.vacuum_indexed()
        check_version(wide, version, (keys, "BIGINT keys and typed postings"))
        with dsadb.connect(live=str(wide), paged_write=True) as db:
            db.execute("SET paged_secondary = on")
            db.execute("UPDATE w SET s = 's9' WHERE k = 3000")
            check(db.execute("SELECT k FROM w WHERE s = 's9'"), [(3000,)], (keys, "a wide table's typed postings"))
            check(SECONDARY in plan(db, "SELECT k FROM w WHERE s = 's9'"), True, (keys, "wide typed plan"))
            db.integrity_check()

    zones = root / "zones"
    with dsadb.connect(live=str(zones)) as db:
        db.execute("SET paged_secondary = on")
        db.execute("CREATE TABLE z(id INT PRIMARY KEY, tz TIMESTAMPTZ)")
        db.execute("CREATE INDEX z_tz ON z(tz)")
        db.executemany("INSERT INTO z VALUES(?, CAST(? AS TIMESTAMPTZ))",
                       [(h * 100 + i, "2024-01-01 %02d:00:00+00" % h) for h in range(24) for i in range(h + 1)])
        db.vacuum_indexed()
    # A quoted string without an offset is read in the session's zone
    # when the statement is planned, by the WHERE and the postings alike.
    texts = ("SELECT id FROM z WHERE tz = '2024-01-01 09:00:00'",
             "SELECT id FROM z WHERE tz >= '2024-01-01 09:00:00' AND tz < '2024-01-01 12:00'",
             "SELECT id FROM z WHERE tz IN ('2024-01-01 03:00:00', '2024-01-01 05:00:00+02')")
    answers = {}
    for mode in ("off", "on"):
        with dsadb.connect(live=str(zones), reader=True) as db:
            db.execute("SELECT set_config('paged_secondary', '%s', false)" % mode)
            for zone in ("UTC", "Asia/Tokyo", "America/New_York"):
                db.execute("SELECT set_config('TimeZone', '%s', false)" % zone)
                for sql in texts:
                    answers.setdefault((zone, sql), []).append(sorted(db.execute(sql)))
                    answers[zone, sql].append(sorted(db.execute(sql + " AND id >= 0")))
            check(SECONDARY in plan(db, texts[1]), mode == "on", "zoned plan")
    for key, got in answers.items():
        check(got[:2], got[2:], key)

    other = root / "other"
    setup = ("CREATE TYPE mood AS ENUM ('sad', 'ok', 'happy')",
             "CREATE TABLE o(id INT PRIMARY KEY, m mood, n TEXT COLLATE \"nocase\", s TEXT)",
             "CREATE INDEX o_m ON o(m)", "CREATE INDEX o_n ON o(n)", "CREATE INDEX o_s ON o(s)")
    data = [(k, ["sad", "ok", "happy"][k % 3], ["a", "B", "b"][k % 3], "sS"[k % 2] + str(k % 4)) for k in range(90)]
    ref = dsadb.connect()
    with dsadb.connect(live=str(other)) as db:
        db.execute("SET paged_secondary = on")
        for c in (db, ref):
            for sql in setup:
                c.execute(sql)
            c.executemany("INSERT INTO o VALUES(?,?,?,?)", data)
        db.vacuum_indexed()
    with dsadb.connect(live=str(other), reader=True) as db:
        db.execute("SELECT set_config('paged_secondary','on',false)")
        for sql in ("SELECT id FROM o WHERE m = 'ok'", "SELECT id FROM o WHERE m > 'sad'",
                    "SELECT id FROM o WHERE n = 'b'", "SELECT id FROM o WHERE s = 's1'",
                    "SELECT id FROM o WHERE s = 's1' COLLATE \"nocase\""):
            check(sorted(db.execute(sql)), sorted(ref.execute(sql)), sql)
        check(SECONDARY in plan(db, "SELECT id FROM o WHERE m = 'ok'"), False, "an enumerated column")
        check(SECONDARY in plan(db, "SELECT id FROM o WHERE n = 'b'"), False, "a collated column")
        check(SECONDARY in plan(db, "SELECT id FROM o WHERE s = 's1'"), True, "a plain TEXT column")
    ref.close()


def counted(db, sql, args=()):
    """A statement's rows and the base rows it decoded."""
    p = db.execute("EXPLAIN ANALYZE " + sql, args)[0]
    return db.execute(sql, args), int(p[5])


COUNT_SCHEMA = ("CREATE TABLE k(id INT PRIMARY KEY, n INT, d DATE, s TEXT, c CHAR(6), v BYTEA, b BIGINT, "
                "m INT NOT NULL, z TEXT)",
                "CREATE INDEX k_n ON k(n)", "CREATE INDEX k_d ON k(d)", "CREATE INDEX k_s ON k(s)",
                "CREATE INDEX k_c ON k(c)", "CREATE INDEX k_v ON k(v)", "CREATE INDEX k_b ON k(b)",
                "CREATE VIEW kv AS SELECT * FROM k WHERE n > 3")


def count_row(i):
    return (i, None if i % 31 == 0 else i % 23 - 5,
            None if i % 37 == 0 else datetime.date(2020, 1, 1) + datetime.timedelta(days=i % 40),
            "mpmbhjf" if i % 97 == 0 else "s%d" % (i % 50), "c%d" % (i % 7), bytes([i % 5]), i % 11, i % 3,
            None if i % 2 else "z")


def counts(root):
    """COUNT(*) of an equality, a range or an IN list from posting lists:
    INTEGER and DATE keys counted unread, TEXT, CHAR and BYTEA keys (the
    column's keys exact) with their first row read; other shapes, BIGINT
    keys and a tail read rows; a seek past its share of the rows scans."""
    path = root / "counts"
    ref = dsadb.connect()
    rows = [count_row(i) for i in range(1, 3001)]
    with dsadb.connect(live=str(path)) as db:
        db.execute("SET paged_secondary = on")
        for c in (db, ref):
            for sql in COUNT_SCHEMA:
                c.execute(sql)
            c.executemany("INSERT INTO k VALUES(?,?,?,?,?,?,?,?,?)", rows)
        db.vacuum_indexed()
    exact = ("n = 5", "n = -5", "n = 100", "n < 3", "n >= 10", "n > 2 AND n <= 9", "9 >= n AND n > 2",
             "n BETWEEN 0 AND 4", "n IN (1, 2, 17)", "n IN (3, 3, NULL)", "n IN (-7, 40)",
             "d = DATE '2020-01-05'", "d < DATE '2020-01-20'", "d BETWEEN DATE '2020-01-03' AND DATE '2020-01-09'",
             "d > '2020-01-30'", "d >= DATE '2019-01-01'")
    hashed = ("s = 's7'", "s = 'nosuch'", "s = 'wiyrptm'", "s = 'mpmbhjf'", "c = 'c3'", "c = 'c3    '",
              "c = 'c9'")
    rows_read = ("b = 3", "n > 2 AND n > 5", "n < 9 AND n < 4", "n = 5 AND m = 1", "s IN ('s1', 's2')",
                 "n BETWEEN SYMMETRIC 9 AND 2", "n <> 5", "n = 5 OR n = 6", "n + 0 = 5", "n = 4294967301")
    with dsadb.connect(live=str(path), reader=True) as db:
        db.execute("SELECT set_config('paged_secondary', 'on', false)")
        for where in exact + hashed + rows_read:
            for what in ("count(*)", "count(id)", "count(m)", "count(z)", "count(n)"):
                sql = "SELECT %s FROM k WHERE %s" % (what, where)
                got, read = counted(db, sql)
                check(got, ref.execute(sql), sql)
                if what in ("count(*)", "count(id)", "count(m)") and where in exact:
                    check(read, 0, (sql, "rows read for an exact count"))
                elif what == "count(*)" and where in hashed:
                    check(read <= 1, True, (sql, "rows read for a hashed count", read))
        got, read = counted(db, "SELECT count(*) FROM k WHERE v = ?", (bytes([3]),))
        check((got, read <= 1), (ref.execute("SELECT count(*) FROM k WHERE v = ?", (bytes([3]),)), True), "BYTEA")
        for value in (5, 100, -5, None):
            sql = "SELECT count(*) FROM k WHERE n = ?"
            check(db.execute(sql, (value,)), ref.execute(sql, (value,)), (sql, value))
        # The statement around the count still applies.
        for sql in ("SELECT count(*) FROM k WHERE n = 5 HAVING count(*) > 1000",
                    "SELECT count(*) FROM k WHERE n < 3 LIMIT 1 OFFSET 1",
                    "SELECT count(*) + 1 FROM k WHERE n = 5", "SELECT count(*) FROM kv WHERE n = 2",
                    "SELECT count(*) FROM kv WHERE n < 6", "SELECT (SELECT count(*) FROM k WHERE n = 7)",
                    "SELECT count(*), max(id) FROM k WHERE n = 5", "SELECT count(*) FROM k WHERE n = 5 GROUP BY m"):
            check(sorted(db.execute(sql)), sorted(ref.execute(sql)), sql)
        # Most of the rows: a scan reads them, the same rows.
        for sql in ("SELECT id FROM k WHERE n > -5", "SELECT id FROM k WHERE n IN (0, 1, 2, 3, 4, 5, 6, 7, 8)",
                    "SELECT id FROM k WHERE b < 11", "SELECT id FROM k WHERE n = 5"):
            check(sorted(db.execute(sql)), sorted(ref.execute(sql)), sql)
            check(SECONDARY in plan(db, sql), True, (sql, "planned through the postings"))
        db.integrity_check()
    # A tail: counted through its rows, the changes merged.
    with dsadb.connect(live=str(path), paged_write=True) as db:
        db.execute("SET paged_secondary = on")
        for c in (db, ref):
            c.execute("INSERT INTO k VALUES(5000, 5, DATE '2020-01-05', 's7', 'c3', NULL, 3, 0, NULL)")
            c.execute("UPDATE k SET n = 6, s = 's8' WHERE id = 10")
            c.execute("DELETE FROM k WHERE id = 33")
        for where in exact + hashed:
            sql = "SELECT count(*) FROM k WHERE %s" % where
            check(db.execute(sql), ref.execute(sql), ("written", sql))
    with dsadb.connect(live=str(path), reader=True) as db:
        db.execute("SELECT set_config('paged_secondary', 'on', false)")
        for where in exact + hashed:
            sql = "SELECT count(*) FROM k WHERE %s" % where
            check(db.execute(sql), ref.execute(sql), ("tail", sql))
    # Entries, one a posting: counted through the rows.
    entries = root / "count_entries"
    with dsadb.connect(live=str(entries)) as db:
        db.execute("SET paged_secondary = entries")
        for sql in COUNT_SCHEMA:
            db.execute(sql)
        db.executemany("INSERT INTO k VALUES(?,?,?,?,?,?,?,?,?)", rows[:1500])
        db.vacuum_indexed()
    small = dsadb.connect()
    for sql in COUNT_SCHEMA:
        small.execute(sql)
    small.executemany("INSERT INTO k VALUES(?,?,?,?,?,?,?,?,?)", rows[:1500])
    with dsadb.connect(live=str(entries), reader=True) as db:
        db.execute("SELECT set_config('paged_secondary', 'on', false)")
        for where in exact + hashed:
            sql = "SELECT count(*) FROM k WHERE %s" % where
            check(db.execute(sql), small.execute(sql), ("entries", sql))
    small.close()
    ref.close()


with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    history(root)
    formats(root)
    counts(root)
print("paged typed postings: %d checks passed" % CHECKS[0])
