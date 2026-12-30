"""Other engines' spellings: MySQL's, SQL Server's, PostgreSQL's and
SQLite's functions written as standard SQL (LOG2, DIV, LEN, LOCATE,
CHARINDEX, UCASE, LCASE, SPACE, CHAR, DATABASE, VERSION, CURDATE,
GETDATE, NEWID, ISNULL, PG_TYPEOF, EOMONTH, UNIX_TIMESTAMP, FROM_UNIXTIME,
TO_TIMESTAMP(epoch), DATE_FORMAT, STR_TO_DATE, SHA1, SHA2, CRC32,
QUOTE_LITERAL, QUOTE_NULLABLE), PostgreSQL's E'...' and $tag$...$tag$
strings, its CREATE FUNCTION ... AS $$...$$ LANGUAGE SQL with $n
parameters and IMMUTABLE, STABLE, VOLATILE and STRICT, SET search_path
and session settings, other engines' table options, WITH ... AS [NOT]
MATERIALIZED, and UNNEST, GENERATE_SERIES and STRING_TO_TABLE as
select-list items (against a model). Random values
are compared with Python (hashlib, zlib, datetime, the format rules);
then the rules."""
import datetime
import glob
import hashlib
import importlib.util
import os
import random
import sys
import zlib


def load_module(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


HERE = os.path.dirname(os.path.abspath(__file__))
dsadb = load_module(sys.argv[1] if len(sys.argv) > 1 else
                    glob.glob(os.path.join(HERE, "..", "build", "python", "dsadb*.so"))[0])
ROUNDS = int(sys.argv[2]) if len(sys.argv) > 2 else 300

checks = 0
values = 0
ALPHABET = "abcxyz XYZ012'%_\\\"-é€😀"


def same(db, sql, want, args=()):
    global checks
    got = db.execute(sql, args)
    assert got == want, (sql, args, got, want)
    checks += 1


def fails(db, sql, state, args=()):
    global checks
    try:
        db.execute(sql, args)
    except dsadb.Error as error:
        assert error.sqlstate == state, (sql, error.sqlstate, str(error))
        checks += 1
        return
    raise AssertionError("no error: " + sql)


def mysql_format(moment, fmt):
    """MySQL's DATE_FORMAT for the specifiers tests use."""
    out = []
    i = 0
    while i < len(fmt):
        c = fmt[i]
        if c == "%" and i + 1 < len(fmt):
            s = fmt[i + 1]
            i += 2
            hour12 = moment.hour % 12 or 12
            out.append({"Y": "%04d" % moment.year, "y": "%02d" % (moment.year % 100),
                        "m": "%02d" % moment.month, "c": str(moment.month), "d": "%02d" % moment.day,
                        "e": str(moment.day), "H": "%02d" % moment.hour, "k": str(moment.hour),
                        "h": "%02d" % hour12, "I": "%02d" % hour12, "l": str(hour12),
                        "i": "%02d" % moment.minute, "s": "%02d" % moment.second,
                        "S": "%02d" % moment.second, "p": "AM" if moment.hour < 12 else "PM",
                        "M": moment.strftime("%B"), "b": moment.strftime("%b"), "W": moment.strftime("%A"),
                        "a": moment.strftime("%a"), "j": "%03d" % moment.timetuple().tm_yday,
                        "T": "%02d:%02d:%02d" % (moment.hour, moment.minute, moment.second),
                        "%": "%"}[s])
        else:
            out.append(c)
            i += 1
    return "".join(out)


def check_round(db, seed):
    global values
    rng = random.Random(seed)
    text = "".join(rng.choice(ALPHABET) for _ in range(rng.randint(0, 40)))
    data = text.encode("utf-8")
    same(db, "SELECT SHA1(?), SHA2(?, 256), CRC32(?), MD5(?)", [(hashlib.sha1(data).hexdigest(),
         hashlib.sha256(data).hexdigest(), zlib.crc32(data), hashlib.md5(data).hexdigest())],
         (text, text, text, text))
    same(db, "SELECT UCASE(?) = UPPER(?), LCASE(?) = LOWER(?), LEN(?), CHAR_LENGTH(?)",
         [(True, True, len(text.rstrip(" ")), len(text))], (text, text, text, text, text, text))
    needle = text[rng.randint(0, len(text)):][:rng.randint(0, 3)] if text else "q"
    want = text.find(needle) + 1 if needle else 1
    same(db, "SELECT LOCATE(?, ?), CHARINDEX(?, ?)", [(want, want)], (needle, text, needle, text))
    # PostgreSQL's quoting: quotes doubled, and backslashes behind an E.
    quoted = ("E" if "\\" in text else "") + "'" + text.replace("\\", "\\\\").replace("'", "''") + "'"
    same(db, "SELECT QUOTE_LITERAL(?), QUOTE_NULLABLE(?)", [(quoted,) * 2], (text, text))
    a, b = rng.randint(-1000, 1000), rng.choice([-7, -3, -1, 1, 2, 5, 9])
    same(db, "SELECT DIV(?, ?), ISNULL(?, ?), SPACE(?)",
         [(int(a / b), a, " " * (abs(b) % 6))], (a, b, a, b, abs(b) % 6))
    n = rng.randint(0, 4 * 10 ** 9)
    moment = datetime.datetime(1970, 1, 1) + datetime.timedelta(seconds=n)
    same(db, "SELECT FROM_UNIXTIME(?), UNIX_TIMESTAMP(FROM_UNIXTIME(?))",
         [(moment.strftime("%Y-%m-%d %H:%M:%S"), n)], (n, n))
    fmt = rng.choice(["%Y-%m-%d", "%d/%m/%y %H:%i:%s", "%W, %M %e, %Y", "%h:%i %p", "%j %T", "%c-%k-%l %a %b"])
    literal = moment.strftime("%Y-%m-%d %H:%M:%S")
    same(db, "SELECT DATE_FORMAT(TIMESTAMP '%s', '%s')" % (literal, fmt), [(mysql_format(moment, fmt),)])
    same(db, "SELECT STR_TO_DATE(?, '%Y-%m-%d %H:%i:%s'), STR_TO_DATE(?, '%d/%m/%Y')",
         [(literal, moment.strftime("%Y-%m-%d"))], (literal, moment.strftime("%d/%m/%Y")))
    day = datetime.date(2000, 1, 1) + datetime.timedelta(days=rng.randint(0, 20000))
    months = rng.randint(-30, 30)
    y, m = divmod(day.month - 1 + months, 12)
    first = datetime.date(day.year + y, m + 1, 1)
    last = (first.replace(day=28) + datetime.timedelta(days=4)).replace(day=1) - datetime.timedelta(days=1)
    same(db, "SELECT EOMONTH(DATE '%s', ?)" % day.isoformat(), [(last.isoformat(),)], (months,))
    # E'...' escapes and dollar quoting.
    escaped = "".join("\\x%02x" % ord(ch) if ord(ch) < 128 and ch.isalnum() else
                      ("\\\\" if ch == "\\" else ("\\'" if ch == "'" else ch)) for ch in text)
    same(db, "SELECT E'%s'" % escaped, [(text,)])
    if "$q$" not in text:
        same(db, "SELECT $q$%s$q$" % text, [(text,)])
    values += 1


def rules():
    db = dsadb.connect()
    same(db, "SELECT LOG2(8), LOG2(1)", [(3.0, 0.0)])
    same(db, "SELECT CHAR(65) || CHAR(66), SPACE(0)", [("AB", "")])
    same(db, "SELECT DATABASE(), SCHEMA()", [("public", "public")])
    # PostgreSQL's version first, as tools parse it, then the commit.
    same(db, "SELECT VERSION() LIKE 'PostgreSQL 16.0 (DSA DB %)'", [(True,)])
    same(db, "SELECT CURDATE() = CURRENT_DATE, GETDATE() IS NOT NULL, NEWID() <> NEWID()", [(True, True, True)])
    same(db, "SELECT ISNULL(NULL), ISNULL(0), ISNULL(NULL, 'x')", [(True, False, "x")])
    same(db, "SELECT PG_TYPEOF(1), PG_TYPEOF('a')", [("integer", "text")])
    same(db, "SELECT EOMONTH(DATE '2024-02-10'), EOMONTH(DATE '2023-12-31', 2)", [("2024-02-29", "2024-02-29")])
    same(db, "SELECT TO_TIMESTAMP(0), TO_TIMESTAMP('2020-01-02', 'YYYY-MM-DD')",
         [("1970-01-01 00:00:00", "2020-01-02 00:00:00")])
    same(db, "SELECT SHA2('abc', 512), SHA2(NULL, 256), SHA1(NULL), CRC32(NULL)", [(None, None, None, None)])
    same(db, "SELECT QUOTE_NULLABLE(NULL), QUOTE_LITERAL(42)", [("NULL", "'42'")])
    same(db, "SELECT E'a\\tb\\101\\u00e9\\U0001F600', e'x''y'", [("a\tbAé😀", "x'y")])
    same(db, "SELECT $$it's$$, $a$$$ inside$a$, $$$$", [("it's", "$$ inside", "")])
    fails(db, "SELECT E'\\u12'", "42601")
    fails(db, "SELECT $$open", "42601")
    fails(db, "SELECT DATE_FORMAT(CURRENT_DATE, ?)", "0A000", ("%Y",))
    fails(db, "SELECT DATE_FORMAT(CURRENT_DATE, '%Q')", "0A000")
    fails(db, "SELECT LOCATE('a', 'b', 1, 2)", "42883")
    # PostgreSQL's CREATE FUNCTION.
    db.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER)")
    db.execute("INSERT INTO t VALUES (1, 10), (2, 20)")
    db.execute("CREATE FUNCTION addone(x INTEGER) RETURNS INTEGER AS $$ SELECT x + 1 $$ LANGUAGE SQL")
    db.execute("CREATE FUNCTION addtwo(x INTEGER) RETURNS INTEGER LANGUAGE SQL IMMUTABLE AS 'SELECT x + 2'")
    db.execute("CREATE FUNCTION addthree(x INTEGER) RETURNS INTEGER LANGUAGE SQL IMMUTABLE STRICT RETURN x + 3")
    db.execute("CREATE FUNCTION total() RETURNS INTEGER STABLE LANGUAGE sql AS $body$ SELECT SUM(a) FROM t; $body$")
    db.execute("CREATE FUNCTION pick(x INTEGER, y INTEGER) RETURNS INTEGER AS $$ SELECT $1 * 10 + $2 $$ "
               "LANGUAGE SQL PARALLEL SAFE COST 10 VOLATILE")
    db.execute("CREATE FUNCTION greet(n VARCHAR(20)) RETURNS VARCHAR(40) AS E'SELECT \\'hi \\' || n' LANGUAGE SQL")
    same(db, "SELECT addone(1), addtwo(1), addthree(1), addthree(NULL), total(), pick(3, 4), greet('bo')",
         [(2, 3, 4, None, 30, 34, "hi bo")])
    db.execute("CREATE OR REPLACE FUNCTION addone(x INTEGER) RETURNS INTEGER AS $$ SELECT x + 100 $$ LANGUAGE SQL")
    same(db, "SELECT addone(1)", [(101,)])
    same(db, "SELECT is_deterministic FROM information_schema.routines WHERE routine_name IN ('addtwo', 'total') "
             "ORDER BY routine_name", [("YES",), ("NO",)])
    db.execute("CREATE FUNCTION plus(x INTEGER) RETURNS INTEGER AS $$ BEGIN RETURN x + 5; END $$ LANGUAGE plpgsql")
    same(db, "SELECT plus(1)", [(6,)])
    fails(db, "CREATE FUNCTION bad(x INTEGER) RETURNS INTEGER AS $$ SELECT x $$ LANGUAGE plperl", "0A000")
    # Several statements: the last one's first row, as in PostgreSQL.
    db.execute("CREATE FUNCTION two(x INTEGER) RETURNS INTEGER AS $$ SELECT 1; SELECT x + 1 $$ LANGUAGE SQL")
    same(db, "SELECT two(5)", [(6,)])
    fails(db, "SELECT pick(1)", "42601")
    fails(db, "CREATE FUNCTION past(x INTEGER) RETURNS INTEGER AS $$ SELECT $2 $$ LANGUAGE SQL", "42703")
    # PostgreSQL's and MySQL's SET forms.
    db.execute("CREATE SCHEMA app")
    for sql, schema in [("SET search_path TO app, public", "app"), ("SET search_path = \"$user\", public", "public"),
                        ("SET LOCAL search_path TO app", "app"), ("SET search_path TO '$user'", "app"),
                        ("SET SESSION search_path = public", "public")]:
        db.execute(sql)
        same(db, "SELECT CURRENT_SCHEMA", [(schema,)])
    fails(db, "SET search_path TO nowhere", "3F000")
    for sql in ["SET timezone TO 'UTC'", "SET timezone = '+05:30'", "SET client_encoding TO 'UTF8'",
                "SET application_name = 'x'", "SET statement_timeout = 5000", "SET SESSION work_mem = '64MB'",
                "SET NAMES utf8mb4", "SET NAMES utf8mb4 COLLATE utf8mb4_bin", "SET CHARACTER SET utf8",
                "SET autocommit = 1"]:
        same(db, sql, [])
    # SET timezone moves LOCALTIMESTAMP as SET TIME ZONE does.
    stamps = []
    for zone in ("'UTC'", "'+05:30'"):
        db.execute("SET timezone TO " + zone)
        stamps.append(datetime.datetime.strptime(db.execute("SELECT CAST(LOCALTIMESTAMP AS VARCHAR(40))")[0][0],
                                                 "%Y-%m-%d %H:%M:%S.%f"))
    assert abs((stamps[1] - stamps[0]).total_seconds() - 19800) < 5, stamps
    fails(db, "SET timezone TO 'Mars/Olympus'", "22023")  # PostgreSQL's invalid_parameter_value
    db.execute("SET timezone TO DEFAULT")
    # Other engines' table options.
    for sql in ["CREATE TABLE o1 (id INTEGER) WITH (fillfactor = 70, autovacuum_enabled = false)",
                "CREATE UNLOGGED TABLE o2 (id INTEGER)",
                "CREATE TABLE o3 (id INTEGER PRIMARY KEY) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_bin",
                "CREATE TABLE o4 (id INTEGER) ENGINE = MyISAM AUTO_INCREMENT = 100 COMMENT = 'hello'",
                "CREATE TABLE o5 (id INTEGER PRIMARY KEY, v TEXT) WITHOUT ROWID",
                "CREATE TABLE o6 (id INTEGER) STRICT", "CREATE TABLE o7 (id INTEGER) WITHOUT OIDS TABLESPACE pg_default",
                "CREATE TEMP TABLE o8 (id INTEGER) ON COMMIT PRESERVE ROWS", "CREATE TABLE o9 (id INTEGER) CHARACTER SET = latin1"]:
        same(db, sql, [])
    same(db, "SELECT COUNT(*) FROM information_schema.tables WHERE table_name LIKE 'o_'", [(9,)])
    fails(db, "CREATE TABLE o10 (id INTEGER) FOO", "42601")
    same(db, "WITH x AS MATERIALIZED (SELECT 1 AS v), y AS NOT MATERIALIZED (SELECT 2 AS v) SELECT * FROM x, y", [(1, 2)])
    # Set-returning functions as select-list items.
    same(db, "SELECT UNNEST(ARRAY[1, 2, 3])", [(1,), (2,), (3,)])
    same(db, "SELECT GENERATE_SERIES(1, ?) AS g", [(1,), (2,)], (2,))
    same(db, "SELECT generate_series(DATE '2020-01-01', DATE '2020-01-03', INTERVAL '1' DAY)",
         [("2020-01-01",), ("2020-01-02",), ("2020-01-03",)])
    same(db, "SELECT unnest FROM (SELECT UNNEST(ARRAY['x', 'y'])) AS q ORDER BY 1", [("x",), ("y",)])
    same(db, "SELECT ?, GENERATE_SERIES(1, 2) FROM t WHERE id = ?", [(5, 1), (5, 2)], (5, 1))
    same(db, "SELECT UNNEST(ARRAY[1]) + 1", [(2,)])
    same(db, "SELECT UNNEST(ARRAY[1]), UNNEST(ARRAY[2, 3])", [(1, 2), (None, 3)])
    # Grouped ones expand after grouping, as PostgreSQL's do.
    same(db, "SELECT COUNT(*), SUM(g) FROM (SELECT a, GENERATE_SERIES(1, a) AS g FROM t GROUP BY a) AS z",
         [(30, 265)])
    same(db, "SELECT COUNT(*), UNNEST(ARRAY[1]) FROM t", [(2, 1)])
    fails(db, "SELECT GENERATE_SERIES(1, ?) FROM (SELECT * FROM t WHERE id = ?) AS z", "0A000", (2, 1))
    # GENERATE_SERIES after other FROM items reads them (PostgreSQL's implicit LATERAL).
    db.execute("CREATE TABLE gs (id INTEGER PRIMARY KEY, n INTEGER)")
    db.execute("INSERT INTO gs VALUES (1, 2), (2, 0), (3, 3)")
    want = [(1, 1), (1, 2), (3, 1), (3, 2), (3, 3)]
    same(db, "SELECT gs.id, g.value FROM gs, GENERATE_SERIES(1, gs.n) AS g ORDER BY 1, 2", want)
    same(db, "SELECT gs.id, g.x FROM gs CROSS JOIN GENERATE_SERIES(1, gs.n) AS g(x) ORDER BY 1, 2", want)
    same(db, "SELECT gs.id, g.x FROM gs JOIN LATERAL GENERATE_SERIES(1, gs.n) AS g(x) ON TRUE ORDER BY 1, 2", want)
    same(db, "SELECT gs.id, g.x FROM gs LEFT JOIN LATERAL GENERATE_SERIES(1, gs.n) AS g(x) ON TRUE ORDER BY 1, 2",
         [(1, 1), (1, 2), (2, None), (3, 1), (3, 2), (3, 3)])
    same(db, "SELECT gs.id, generate_series.value FROM gs, GENERATE_SERIES(?, gs.n) ORDER BY 1, 2",
         [(1, 2), (3, 2), (3, 3)], (2,))
    same(db, "SELECT COUNT(*) FROM gs, GENERATE_SERIES(1, 3) g, GENERATE_SERIES(1, g.value) h", [(18,)])
    same(db, "SELECT gs.id, g.value FROM gs RIGHT JOIN GENERATE_SERIES(1, 3) g ON g.value = gs.n ORDER BY 2",
         [(None, 1), (1, 2), (3, 3)])
    fails(db, "SELECT * FROM gs FULL JOIN LATERAL GENERATE_SERIES(1, 2) g ON TRUE", "42601")


def srf_round(seed):
    """UNNEST, GENERATE_SERIES and STRING_TO_TABLE as select-list items:
    each row of the FROM items once for each value."""
    global values
    rng = random.Random(seed)
    db = dsadb.connect()
    db.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, n INTEGER, arr INTEGER ARRAY[8], tags VARCHAR(40))")
    rows = []
    for i in range(rng.randint(0, 12)):
        arr = None if rng.random() < 0.15 else [rng.randint(-5, 5) for _ in range(rng.randint(0, 5))]
        tags = None if rng.random() < 0.15 else ",".join(rng.choice("abc") for _ in range(rng.randint(1, 4)))
        n = rng.choice([None, -1, 0, 1, 2, 4])
        rows.append((i, n, arr, tags))
        db.execute("INSERT INTO t VALUES (?, ?, ?, ?)", (i, n, arr, tags))
    low = rng.randint(-2, 2)
    threshold = rng.randint(-1, 12)

    def expand(kind, row):
        if kind == "UNNEST(arr)":
            return row[2] or []
        if kind == "GENERATE_SERIES(?, n)":
            return [] if row[1] is None else list(range(low, row[1] + 1))
        return row[3].split(",") if row[3] is not None else []

    for kind in ("UNNEST(arr)", "GENERATE_SERIES(?, n)", "STRING_TO_TABLE(tags, ',')"):
        args = (low,) if "?" in kind else ()
        want = sorted([(r[0], v) for r in rows if r[0] < threshold for v in expand(kind, r)])
        got = db.execute("SELECT id, %s AS v FROM t WHERE id < %d ORDER BY id, v" % (kind, threshold), args)
        assert got == want, (kind, got[:8], want[:8])
        got = db.execute("SELECT COUNT(*) FROM (SELECT %s FROM t) AS q" % kind, args)
        assert got == [(sum(len(expand(kind, r)) for r in rows),)], (kind, got)
        want = sorted(set(v for r in rows for v in expand(kind, r)))
        got = db.execute("SELECT DISTINCT %s AS v FROM t ORDER BY v" % kind, args)
        assert got == [(v,) for v in want], (kind, got, want)
    values += 1


def main():
    rules()
    for seed in range(ROUNDS // 3):
        srf_round(seed)
    db = dsadb.connect()
    for seed in range(ROUNDS):
        check_round(db, seed)
    print("dialects: %d random value sets compared with Python, %d checks" % (values, checks))


main()
