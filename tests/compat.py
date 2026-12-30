"""Statements other engines' users write: SHOW and DESCRIBE, AUTO_INCREMENT
and SERIAL, DEFAULT for an INTEGER primary key, INSERT IGNORE and OR
IGNORE, REPLACE and OR REPLACE, ON DUPLICATE KEY UPDATE, LOCK TABLE and
LOCK TABLES, FOR UPDATE and FOR SHARE, CREATE DATABASE and USE, x::type,
TOP, DIV and MOD, DECODE, the date functions of SQL Server, MySQL and
Oracle, CONCAT of any values, ANALYZE and CLUSTER, CREATE USER, INCLUDE,
GENERATE_SERIES of dates and PostgreSQL's array functions. Random writes
in the SQLite spellings are compared with SQLite; DATEDIFF, ADD_MONTHS,
MONTHS_BETWEEN, TO_HEX and TOP are compared with Python on random
values."""
import datetime
import glob
import importlib.util
import os
import random
import sqlite3
import sys


def load_module(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


HERE = os.path.dirname(os.path.abspath(__file__))
dsadb = load_module(sys.argv[1] if len(sys.argv) > 1 else
                    glob.glob(os.path.join(HERE, "..", "build", "python", "dsadb*.so"))[0])

checks = 0


def same(db, sql, want, args=()):
    global checks
    got = db.execute(sql, args)
    assert got == want, (sql, got, want)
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


def random_writes(seed):
    """INSERT OR IGNORE, INSERT OR REPLACE and DEFAULT keys against SQLite."""
    rng = random.Random(seed)
    db = dsadb.connect()
    lite = sqlite3.connect(":memory:")
    db.execute("CREATE TABLE t (id INTEGER PRIMARY KEY AUTOINCREMENT, k VARCHAR(4), v INTEGER DEFAULT 5)")
    lite.execute("CREATE TABLE t (id INTEGER PRIMARY KEY AUTOINCREMENT, k VARCHAR(4), v INTEGER DEFAULT 5)")
    n = 0
    for _ in range(120):
        verb = rng.choice(["INSERT", "INSERT OR IGNORE", "INSERT OR REPLACE", "REPLACE"])
        rows = []
        for _ in range(rng.randint(1, 3)):
            rows.append((rng.choice([None, rng.randint(1, 30)]), rng.choice("abc"), rng.randint(0, 9)))
        if rng.random() < 0.3:
            # Leave v out: its default fills it, also when a row is replaced.
            columns, values = "(id, k)", ", ".join("(%s, '%s')" % ("DEFAULT" if r[0] is None else r[0], r[1])
                                                    for r in rows)
            lite_values = ", ".join("(%s, '%s')" % ("NULL" if r[0] is None else r[0], r[1]) for r in rows)
        else:
            columns = ""
            values = ", ".join("(%s, '%s', %d)" % ("DEFAULT" if r[0] is None else r[0], r[1], r[2]) for r in rows)
            lite_values = ", ".join("(%s, '%s', %d)" % ("NULL" if r[0] is None else r[0], r[1], r[2]) for r in rows)
        sql = "%s INTO t %s VALUES %s" % (verb, columns, values)
        lite_sql = "%s INTO t %s VALUES %s" % (verb, columns, lite_values)
        error = lite_error = None
        try:
            db.execute(sql)
        except dsadb.Error as e:
            error = e.sqlstate
        try:
            lite.execute(lite_sql)
        except sqlite3.Error as e:
            lite_error = str(e)
        assert (error is None) == (lite_error is None), (sql, error, lite_error)
        if error:
            # A failed statement changes nothing in either.
            assert error == "23505", (sql, error)
        got = db.execute("SELECT id, k, v FROM t ORDER BY id")
        want = lite.execute("SELECT id, k, v FROM t ORDER BY id").fetchall()
        assert got == want, (sql, got, want)
        n += 1
    return n


def rules():
    db = dsadb.connect()
    db.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, name VARCHAR(20) NOT NULL DEFAULT 'x', "
               "price DECIMAL(8,2), UNIQUE (name))")
    db.execute("CREATE TABLE u (id SERIAL PRIMARY KEY, t_id INTEGER REFERENCES t (id), at TIMESTAMP)")
    db.execute("CREATE INDEX ti ON t (price)")
    db.execute("CREATE VIEW v AS SELECT id FROM t")
    # SHOW and DESCRIBE.
    same(db, "SHOW TABLES", [("t", "BASE TABLE", None), ("u", "BASE TABLE", None), ("v", "VIEW", None)])
    same(db, "SHOW TABLES LIKE 'u%'", [("u", "BASE TABLE", None)])
    same(db, "DESCRIBE t", [("id", "integer", "NO", None, "PRIMARY KEY", None, None),
                            ("name", "character varying(20)", "NO", "'x'", "UNIQUE", None, None),
                            ("price", "decimal(8, 2)", "YES", None, None, None, None)])
    # A SERIAL is PostgreSQL's: its sequence's next value is the default.
    same(db, "DESC u", [("id", "integer", "NO", "nextval('u_id_seq'::regclass)", "PRIMARY KEY", None, None),
                        ("t_id", "integer", "YES", None, "FOREIGN KEY", None, None),
                        ("at", "timestamp without time zone", "YES", None, None, None, None)])
    same(db, "SHOW COLUMNS FROM t LIKE 'p%'", [("price", "decimal(8, 2)", "YES", None, None, None, None)])
    same(db, "SHOW FULL FIELDS IN v", [("id", "integer", "YES", None, None, None, None)])
    same(db, "SHOW INDEXES FROM t", [("t_name_key", "YES", "name", 1), ("ti", "NO", "price", 1)])
    same(db, "SHOW search_path", [("public",)])
    same(db, "SHOW TRANSACTION ISOLATION LEVEL", [("read committed",)])
    fails(db, "DESCRIBE nope", "42P01")
    fails(db, "SHOW COLUMNS FROM ti", "42P01")
    fails(db, "SHOW nonsense", "42601")
    # CREATE DATABASE, USE and DROP DATABASE: schemas by other names.
    db.execute("CREATE DATABASE shop")
    db.execute("CREATE DATABASE IF NOT EXISTS shop")
    db.execute("USE shop")
    db.execute("CREATE TABLE items (id INTEGER PRIMARY KEY)")
    same(db, "SHOW TABLES", [("items", "BASE TABLE", None)])
    same(db, "SHOW SCHEMAS LIKE 's%'", [("shop",)])
    same(db, "SHOW TABLES FROM public LIKE 't'", [("t", "BASE TABLE", None)])
    same(db, "SHOW COLUMNS FROM items FROM shop", [("id", "integer", "NO", None, "PRIMARY KEY", None, None)])
    db.execute("USE public")
    db.execute("DROP DATABASE shop")
    same(db, "SHOW DATABASES", [("information_schema",), ("public",)])
    # AUTO_INCREMENT is the INTEGER primary key's own numbering; DEFAULT
    # for that key numbers the row too, after keys earlier rows gave.
    db.execute("CREATE TABLE a (id INTEGER AUTO_INCREMENT PRIMARY KEY, v VARCHAR(5))")
    same(db, "INSERT INTO a (v) VALUES ('x'), ('y') RETURNING id", [(1,), (2,)])
    same(db, "INSERT INTO a VALUES (DEFAULT, 'z'), (10, 'p'), (DEFAULT, 'q') RETURNING id", [(3,), (10,), (11,)])
    same(db, "INSERT INTO a VALUES (DEFAULT, ?) RETURNING id", [(12,)], ("r",))
    fails(db, "INSERT INTO a VALUES (NULL, 'n')", "23502")
    fails(db, "CREATE TABLE b (id INTEGER AUTO_INCREMENT, v INTEGER)", "42601")
    fails(db, "CREATE TABLE b (id VARCHAR(4) AUTO_INCREMENT PRIMARY KEY)", "42601")
    fails(db, "CREATE TABLE b (id INTEGER AUTO_INCREMENT AUTO_INCREMENT PRIMARY KEY)", "42601")
    db.execute("CREATE TABLE c (id BIGINT AUTO_INCREMENT, v INTEGER, PRIMARY KEY (id))")
    same(db, "INSERT INTO c (v) VALUES (1) RETURNING id", [(1,)])
    # SERIAL: a sequence of its own, any number in a table.
    db.execute("CREATE TABLE dd (n BIGSERIAL, m SMALLSERIAL)")
    same(db, "INSERT INTO dd DEFAULT VALUES RETURNING n, m", [(1, 1)])
    db.execute("DROP TABLE dd")
    db.execute("CREATE TABLE d (n BIGSERIAL, m VARCHAR(3))")
    db.execute("CREATE TABLE d2 (n SMALLSERIAL PRIMARY KEY, m VARCHAR(3))")
    same(db, "INSERT INTO d2 (m) VALUES ('a') RETURNING n", [(1,)])
    same(db, "SELECT data_type FROM information_schema.columns WHERE table_name IN ('d', 'd2') "
             "AND column_name = 'n' ORDER BY 1", [("bigint",), ("smallint",)])
    db.execute("CREATE TABLE e (n SERIAL, m INTEGER)")
    same(db, "INSERT INTO e (m) VALUES (1), (2) RETURNING n", [(1,), (2,)])
    same(db, "INSERT INTO e VALUES (DEFAULT, 3) RETURNING n", [(3,)])
    same(db, "SELECT data_type, is_identity, column_default FROM information_schema.columns WHERE table_name = 'e' "
             "AND column_name = 'n'", [("integer", "NO", "nextval('e_n_seq'::regclass)")])
    # ON DUPLICATE KEY UPDATE, VALUES(column) the proposed value.
    db.execute("CREATE TABLE s (k VARCHAR(5) PRIMARY KEY, n INTEGER, g INTEGER GENERATED ALWAYS AS (n * 2))")
    db.execute("INSERT INTO s (k, n) VALUES ('a', 1) ON DUPLICATE KEY UPDATE n = s.n + VALUES(n)")
    db.execute("INSERT INTO s (k, n) VALUES ('a', 8), ('b', 2) ON DUPLICATE KEY UPDATE n = s.n + VALUES(n)")
    same(db, "SELECT * FROM s ORDER BY k", [("a", 9, 18), ("b", 2, 4)])
    db.execute("REPLACE INTO s (k, n) VALUES ('a', 7)")
    same(db, "SELECT * FROM s ORDER BY k", [("a", 7, 14), ("b", 2, 4)])
    fails(db, "INSERT IGNORE INTO s (k, n) VALUES ('a', 1) ON CONFLICT DO NOTHING", "42601")
    fails(db, "REPLACE INTO v VALUES (1)", "42601")
    fails(db, "REPLACE INTO nope VALUES (1)", "42P01")
    # LOCK TABLE needs a transaction; LOCK TABLES and UNLOCK TABLES do not.
    fails(db, "LOCK TABLE t", "25P01")
    db.execute("BEGIN")
    db.execute("LOCK TABLE t IN ACCESS EXCLUSIVE MODE NOWAIT")
    db.execute("LOCK TABLE ONLY t, u IN SHARE ROW EXCLUSIVE MODE")
    fails(db, "LOCK TABLE nope", "42P01")
    db.execute("ROLLBACK")
    db.execute("LOCK TABLES t READ, u AS x WRITE")
    db.execute("UNLOCK TABLES")
    # Locking reads: there is nothing to wait for.
    db.execute("INSERT INTO t (id, name) VALUES (1, 'one'), (2, 'two')")
    same(db, "SELECT id FROM t WHERE id = 1 FOR UPDATE", [(1,)])
    same(db, "SELECT id FROM t FOR NO KEY UPDATE OF t SKIP LOCKED", [(1,), (2,)])
    same(db, "SELECT id FROM t ORDER BY id DESC LIMIT 1 FOR SHARE NOWAIT", [(2,)])
    same(db, "SELECT id FROM t FOR KEY SHARE", [(1,), (2,)])
    same(db, "SELECT id FROM t LOCK IN SHARE MODE", [(1,), (2,)])
    same(db, "SELECT (SELECT name FROM t WHERE id = 2 FOR UPDATE) FROM t WHERE id = 1", [("two",)])
    # COMMENT ON: listed by information_schema.comments, SHOW TABLES and
    # DESCRIBE; they follow renames, go with drops and with ROLLBACK.
    db.execute("CREATE SEQUENCE sq")
    db.execute("CREATE FUNCTION f1(x INTEGER) RETURNS INTEGER RETURN x + 1")
    db.execute("CREATE INDEX t_price ON t (price)")
    db.execute("COMMENT ON TABLE t IS 'things'")
    db.execute("COMMENT ON COLUMN t.name IS 'what it''s called'")
    db.execute("COMMENT ON COLUMN public.t.price IS 'in euros'")
    db.execute("COMMENT ON VIEW v IS 'ids'")
    db.execute("COMMENT ON SEQUENCE sq IS 'numbers'")
    db.execute("COMMENT ON FUNCTION f1(INTEGER) IS 'adds one'")
    db.execute("COMMENT ON SCHEMA public IS 'the default'")
    db.execute("COMMENT ON INDEX t_price IS 'by price'")
    same(db, "SELECT object_name, object_type, column_name, comment FROM information_schema.comments "
             "ORDER BY 2, 1, 3",
         [("t", "COLUMN", "name", "what it's called"), ("t", "COLUMN", "price", "in euros"),
          ("t_price", "INDEX", None, "by price"), ("f1", "ROUTINE", None, "adds one"),
          ("public", "SCHEMA", None, "the default"), ("sq", "SEQUENCE", None, "numbers"),
          ("t", "TABLE", None, "things"), ("v", "VIEW", None, "ids")])
    same(db, "SHOW TABLES LIKE 't'", [("t", "BASE TABLE", "things")])
    db.execute("BEGIN")
    db.execute("COMMENT ON TABLE t IS NULL")
    db.execute("ALTER TABLE t RENAME COLUMN name TO label")
    same(db, "SELECT object_name, column_name, comment FROM information_schema.comments "
             "WHERE object_type IN ('TABLE', 'COLUMN') ORDER BY 2",
         [("t", "label", "what it's called"), ("t", "price", "in euros")])
    db.execute("ROLLBACK")
    same(db, "SELECT column_name, comment FROM information_schema.comments WHERE object_name = 't' ORDER BY 1",
         [(None, "things"), ("name", "what it's called"), ("price", "in euros")])
    db.execute("DROP INDEX ti")
    db.execute("DROP INDEX t_price")
    db.execute("ALTER TABLE t DROP COLUMN price")
    db.execute("DROP SEQUENCE sq")
    same(db, "SELECT object_name, column_name FROM information_schema.comments ORDER BY 1, 2",
         [("f1", None), ("public", None), ("t", None), ("t", "name"), ("v", None)])
    fails(db, "COMMENT ON TABLE nope IS 'x'", "42P01")
    fails(db, "COMMENT ON COLUMN t.nope IS 'x'", "42703")
    fails(db, "COMMENT ON VIEW t IS 'x'", "42809")
    fails(db, "COMMENT ON INDEX nope IS 'x'", "42704")
    fails(db, "COMMENT ON SCHEMA nope IS 'x'", "3F000")
    fails(db, "COMMENT ON TABLE t IS 5", "42601")
    db.execute("CREATE SCHEMA bob_s AUTHORIZATION bob")
    db.execute("SET SESSION AUTHORIZATION 'bob'")
    fails(db, "COMMENT ON TABLE t IS 'mine'", "42501")
    db.execute("CREATE TABLE bob_s.own (a INTEGER)")
    db.execute("COMMENT ON TABLE bob_s.own IS 'bob''s'")
    same(db, "SELECT object_name FROM information_schema.comments WHERE object_schema = 'bob_s'", [("own",)])
    db.execute("SET SESSION AUTHORIZATION 'dsadb'")
    # Functions from other engines: MD5, SHA256, RANDOM, UUIDs, NOW,
    # STRPOS, INSTR, DATE_PART.
    import hashlib
    import re
    for text in ["", "abc", "The quick brown fox jumps over the lazy dog", "x" * 55, "y" * 56, "z" * 119,
                 "\u00e9t\u00e9"]:
        same(db, "SELECT MD5(?), SHA256(?)", [(hashlib.md5(text.encode()).hexdigest(),
                                              hashlib.sha256(text.encode()).digest())], (text, text))
    same(db, "SELECT MD5(X'00ff'), MD5(NULL), SHA256(NULL)", [(hashlib.md5(b"\x00\xff").hexdigest(), None, None)])
    values = [db.execute("SELECT RANDOM(), RAND()")[0] for _ in range(50)]
    assert all(0.0 <= v < 1.0 for pair in values for v in pair) and len(set(values)) == 50
    ids = [r[0] for r in db.execute("SELECT GEN_RANDOM_UUID() FROM generate_series(1, 200) g(x)")]
    assert len(set(ids)) == 200
    assert all(re.fullmatch("[0-9a-f]{8}-[0-9a-f]{4}-4[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}", u) for u in ids)
    same(db, "SELECT LENGTH(UUID()), LENGTH(UUID_GENERATE_V4())", [(36, 36)])
    same(db, "SELECT COUNT(*) > 300 AND COUNT(*) < 700 FROM generate_series(1, 1000) g(x) WHERE RANDOM() < 0.5",
         [(True,)])
    same(db, "SELECT CAST(NOW() AS DATE) = CURRENT_DATE", [(True,)])
    same(db, "SELECT STRPOS('abcdef', 'cd'), INSTR('abc', 'z'), STRPOS(NULL, 'a')", [(3, 0, None)])
    same(db, "SELECT DATE_PART('year', DATE '2024-03-05'), DATE_PART('Month', TIMESTAMP '2024-03-05 10:00:00'), "
             "DATE_PART('dow', DATE '2024-03-05')", [(2024, 3, 2)])
    fails(db, "SELECT DATE_PART('fortnight', DATE '2024-03-05')", "22023")   # PostgreSQL's unknown unit
    fails(db, "SELECT MD5(5)", "42804")
    fails(db, "CREATE TABLE r (a DOUBLE PRECISION CHECK (a < RANDOM()))", "42804")
    fails(db, "SELECT RANDOM(1)", "42601")
    # DEFAULT GEN_RANDOM_UUID(): a UUID of its own for each row, however
    # the row comes; the column is a character string of 36 or more.
    db.execute("CREATE TABLE ut (id VARCHAR(36) DEFAULT GEN_RANDOM_UUID() PRIMARY KEY, v INTEGER)")
    db.execute("INSERT INTO ut (v) VALUES (1), (2), (3)")
    db.execute("INSERT INTO ut VALUES (DEFAULT, 4)")
    db.execute("INSERT INTO ut (v) SELECT x FROM generate_series(5, 9) g(x)")
    db.execute("MERGE INTO ut USING (SELECT 10 AS v) s ON ut.v = s.v WHEN NOT MATCHED THEN INSERT (v) VALUES (s.v)")
    db.execute("INSERT INTO ut (v) VALUES (11) ON CONFLICT DO NOTHING")
    ids = [r[0] for r in db.execute("SELECT id FROM ut")]
    assert len(ids) == 11 and len(set(ids)) == 11
    assert all(re.fullmatch("[0-9a-f]{8}-[0-9a-f]{4}-4[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}", u) for u in ids)
    same(db, "SELECT column_default FROM information_schema.columns WHERE table_name = 'ut' AND column_name = 'id'",
         [("GEN_RANDOM_UUID()",)])
    db.execute("CREATE TABLE uu (a INTEGER)")
    db.execute("INSERT INTO uu VALUES (1), (2), (3)")
    db.execute("ALTER TABLE uu ADD COLUMN k TEXT DEFAULT UUID() NOT NULL")
    same(db, "SELECT COUNT(DISTINCT k), COUNT(*) FROM uu", [(3, 3)])
    db.execute("ALTER TABLE uu ADD COLUMN j VARCHAR(40)")
    db.execute("ALTER TABLE uu ALTER COLUMN j SET DEFAULT UUID_GENERATE_V4()")
    db.execute("INSERT INTO uu (a) VALUES (4)")
    same(db, "SELECT LENGTH(j) FROM uu WHERE a = 4", [(36,)])
    db.execute("CREATE DOMAIN uid AS VARCHAR(36) DEFAULT GEN_RANDOM_UUID()")
    db.execute("CREATE TABLE ud (id uid, n INTEGER)")
    db.execute("INSERT INTO ud (n) VALUES (1), (2)")
    same(db, "SELECT COUNT(DISTINCT id) FROM ud", [(2,)])
    db.execute("CREATE TABLE uv (id UUID PRIMARY KEY DEFAULT gen_random_uuid(), n INTEGER)")
    db.execute("INSERT INTO uv (n) VALUES (1), (2)")
    same(db, "SELECT COUNT(DISTINCT id), MAX(LENGTH(id)) FROM uv", [(2, 36)])
    same(db, "SELECT CAST('a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11' AS UUID)", [("a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11",)])
    same(db, "SELECT data_type, character_maximum_length FROM information_schema.columns "
             "WHERE table_name = 'uv' AND column_name = 'id'", [("uuid", None)])
    fails(db, "CREATE TABLE ux (k VARCHAR(10) DEFAULT GEN_RANDOM_UUID())", "42804")
    fails(db, "CREATE TABLE ux (k INTEGER DEFAULT UUID())", "42804")
    fails(db, "ALTER TABLE uu ALTER COLUMN a SET DEFAULT GEN_RANDOM_UUID()", "42804")
    # The words stay names.
    same(db, "SELECT lock.id FROM t lock WHERE lock.id = 1", [(1,)])
    db.execute("CREATE TABLE show (describe INTEGER, lock INTEGER)")
    same(db, "SELECT describe, lock FROM show", [])


def month_end(y, m):
    """The last day of month m (1 to 12) of year y."""
    return (datetime.date(y + m // 12, m % 12 + 1, 1) - datetime.timedelta(days=1)).day


def model_datediff(unit, a, b):
    """SQL Server's DATEDIFF: the unit's boundaries from a to b."""
    if unit == "year":
        return b.year - a.year
    if unit == "quarter":
        return (b.year * 4 + (b.month - 1) // 3) - (a.year * 4 + (a.month - 1) // 3)
    if unit == "month":
        return (b.year * 12 + b.month) - (a.year * 12 + a.month)
    if unit == "week":
        # Weeks begin on Sunday; 0001-01-01, ordinal 1, is a Monday.
        return b.date().toordinal() // 7 - a.date().toordinal() // 7
    epoch = datetime.datetime(1, 1, 1)
    us = {"day": 86400 * 10 ** 6, "hour": 3600 * 10 ** 6, "minute": 60 * 10 ** 6, "second": 10 ** 6,
          "millisecond": 1000, "microsecond": 1}[unit]
    ta = (a - epoch) // datetime.timedelta(microseconds=1)
    tb = (b - epoch) // datetime.timedelta(microseconds=1)
    return tb // us - ta // us


def model_add_months(d, n):
    """Oracle's ADD_MONTHS: a month's last day stays the last day."""
    total = d.year * 12 + d.month - 1 + n
    y, m = total // 12, total % 12 + 1
    day = d.day
    if day == month_end(d.year, d.month) or day > month_end(y, m):
        day = month_end(y, m)
    return datetime.date(y, m, day)


def model_months_between(a, b):
    months = (a.year - b.year) * 12 + (a.month - b.month)
    if a.day == b.day or (a.day == month_end(a.year, a.month) and b.day == month_end(b.year, b.month)):
        return float(months)
    seconds = (a.hour * 3600 + a.minute * 60 + a.second) - (b.hour * 3600 + b.minute * 60 + b.second)
    return months + ((a.day - b.day) + seconds / 86400.0) / 31.0


def random_moment(rng):
    y, m = rng.randrange(1990, 2040), rng.randrange(1, 13)
    return datetime.datetime(y, m, rng.randrange(1, month_end(y, m) + 1), rng.randrange(24), rng.randrange(60),
                             rng.randrange(60), rng.randrange(1000) * 1000 * rng.randrange(2))


def compared(seed):
    """Date functions, TO_HEX and TOP against models written here."""
    global checks
    rng = random.Random(seed)
    db = dsadb.connect()
    for _ in range(150):
        a, b = random_moment(rng), random_moment(rng)
        if rng.random() < 0.3:
            b = a + datetime.timedelta(seconds=rng.randrange(-200000, 200000))
        unit = rng.choice(["year", "quarter", "month", "week", "day", "hour", "minute", "second", "millisecond"])
        got = db.execute("SELECT DATEDIFF(%s, CAST(? AS TIMESTAMP), CAST(? AS TIMESTAMP))" % unit,
                         (a.isoformat(" "), b.isoformat(" ")))[0][0]
        assert got == model_datediff(unit, a, b), (unit, a, b, got, model_datediff(unit, a, b))
        d = a.date().replace(day=rng.choice([a.day, min(29, month_end(a.year, a.month)),
                                             min(30, month_end(a.year, a.month)), month_end(a.year, a.month)]))
        n = rng.randrange(-40, 41)
        got = db.execute("SELECT ADD_MONTHS(CAST(? AS DATE), ?)", (d.isoformat(), n))[0][0]
        assert got == model_add_months(d, n).isoformat(), (d, n, got)
        got = db.execute("SELECT MONTHS_BETWEEN(CAST(? AS TIMESTAMP), CAST(? AS TIMESTAMP))",
                         (a.replace(microsecond=0).isoformat(" "), b.replace(microsecond=0).isoformat(" ")))[0][0]
        want = model_months_between(a.replace(microsecond=0), b.replace(microsecond=0))
        assert abs(got - want) < 1e-9, (a, b, got, want)
        v = rng.randrange(-2 ** 31, 2 ** 31)
        assert db.execute("SELECT TO_HEX(?)", (v,))[0][0] == "%x" % (v & 0xFFFFFFFF)
        checks += 4
    db.execute("CREATE TABLE tp (id INTEGER PRIMARY KEY, g INTEGER)")
    db.executemany("INSERT INTO tp VALUES (?, ?)", [(i, rng.randrange(8)) for i in range(60)])
    for _ in range(40):
        n = rng.randrange(0, 70)
        same(db, "SELECT TOP %d id FROM tp ORDER BY g, id" % n,
             db.execute("SELECT id FROM tp ORDER BY g, id FETCH FIRST %d ROWS ONLY" % n))
        same(db, "SELECT TOP (%d) WITH TIES g FROM tp ORDER BY g" % n,
             db.execute("SELECT g FROM tp ORDER BY g FETCH FIRST %d ROWS WITH TIES" % n) if n else [])
        pct = rng.randrange(0, 101)
        same(db, "SELECT TOP %d PERCENT id FROM tp ORDER BY id" % pct,
             db.execute("SELECT id FROM tp ORDER BY id FETCH FIRST %d PERCENT ROWS ONLY" % pct))


def extensions():
    db = dsadb.connect()
    # x::type and PostgreSQL's type names.
    same(db, "SELECT '12'::INTEGER + 1, 3.7::int, '2026-12-12'::date, 1::text || 'x', '7'::varchar(3)",
         [(13, 4, "2026-12-12", "1x", "7")])
    same(db, "SELECT '5'::int4 + '6'::int8 + '1'::int2 + '2'::tinyint, -2::integer", [(14, -2)])
    # DIV and MOD, and the names stay names.
    same(db, "SELECT 7 DIV 2, -7 DIV 2, 7 MOD 3, 2 + 7 MOD 3 * 2", [(3, -3, 1, 4)])
    db.execute("CREATE TABLE dm (div INTEGER, mod INTEGER)")
    db.execute("INSERT INTO dm VALUES (8, 3)")
    same(db, "SELECT div DIV mod, div MOD mod, div, mod FROM dm", [(2, 2, 8, 3)])
    # TOP.
    fails(db, "SELECT TOP 1 WITH TIES div FROM dm", "42601")
    fails(db, "SELECT TOP 1 div FROM dm LIMIT 1", "42601")
    same(db, "SELECT top FROM (SELECT 1 AS top) AS x", [(1,)])
    # DECODE: NULL finds NULL; two arguments are PostgreSQL's DECODE.
    same(db, "SELECT DECODE(2, 5, 'five', 'other'), DECODE(NULL, NULL, 'null', 'x'), DECODE(3, 1, 'one', 2, 'two')",
         [("other", "null", None)])
    same(db, "SELECT DECODE('6869', 'hex')", [(b"hi",)])
    # Date functions.
    same(db, "SELECT DATEADD(DAY, 3, DATE '2026-01-01'), DATEADD(mm, 1, DATE '2026-01-31'), "
             "DATEDIFF(year, DATE '2025-12-31', DATE '2026-01-01')", [("2026-01-04", "2026-02-28", 1)])
    same(db, "SELECT DATEDIFF(DATE '2026-12-12', DATE '2026-01-01'), DATE_ADD(DATE '2026-01-31', INTERVAL '1' MONTH), "
             "ADDDATE(DATE '2026-01-01', 10), SUBDATE(DATE '2026-01-11', 10)",
         [(345, "2026-02-28", "2026-01-11", "2026-01-01")])
    same(db, "SELECT ADD_MONTHS(DATE '2026-02-28', 1), DAYOFWEEK(DATE '2026-12-12'), WEEKDAY(DATE '2026-12-12'), "
             "DAYOFMONTH(DATE '2026-12-12'), WEEKOFYEAR(DATE '2026-12-12'), DAYNAME(DATE '2026-12-12'), "
             "MONTHNAME(DATE '2026-12-12')", [("2026-03-31", 7, 5, 12, 50, "Saturday", "December")])
    fails(db, "SELECT DATEADD(fortnight, 1, DATE '2026-01-01')", "42601")
    fails(db, "SELECT ADD_MONTHS(DATE '9999-12-01', 1)", "22003")
    same(db, "SELECT TO_HEX(255), TO_HEX(-1), TO_HEX(CAST(-1 AS BIGINT)), TO_HEX(0)",
         [("ff", "ffffffff", "ffffffffffffffff", "0")])
    # CONCAT and CONCAT_WS of any values; text || value.
    same(db, "SELECT CONCAT('a', 1, NULL, 2.5, TRUE, DATE '2026-12-12'), CONCAT_WS('-', 'a', NULL, 'b', 3), "
             "CONCAT_WS(NULL, 'a'), 'a' || 1, 2 || 'b', 'c' || NULL", [("a12.5TRUE2026-12-12", "a-b-3", None, "a1", "2b", None)])
    same(db, "SELECT CONCAT(X'0102', X'03')", [(b"\x01\x02\x03",)])
    fails(db, "SELECT 1 || 2", "42804")
    # ANALYZE, CLUSTER, OPTIMIZE TABLE: checked, nothing to do.
    db.execute("CREATE TABLE mt (id INTEGER PRIMARY KEY, a VARCHAR(10), b INTEGER)")
    for sql in ("ANALYZE", "ANALYZE mt", "ANALYZE VERBOSE mt (id, a)", "ANALYZE TABLE mt", "CLUSTER mt",
                "CLUSTER VERBOSE mt USING mt_pkey", "OPTIMIZE TABLE mt"):
        same(db, sql, [])
    fails(db, "ANALYZE nosuch", "42P01")
    # CREATE, ALTER and DROP USER are roles.
    for sql in ("CREATE USER alice", "CREATE USER IF NOT EXISTS alice", "CREATE USER bob WITH LOGIN PASSWORD 'x'",
                "CREATE USER 'carol'@'localhost' IDENTIFIED BY 'pw'", "CREATE ROLE dave WITH LOGIN",
                "ALTER USER alice WITH PASSWORD 'y'", "ALTER USER 'carol'@'%' IDENTIFIED BY 'z'",
                "GRANT SELECT ON mt TO alice", "DROP USER bob", "DROP USER IF EXISTS bob", "DROP ROLE IF EXISTS zed"):
        same(db, sql, [])
    same(db, "SELECT role_name FROM information_schema.applicable_roles ORDER BY 1",
         [("alice",), ("carol",), ("dave",)])
    fails(db, "ALTER ROLE nobody WITH LOGIN", "42704")
    fails(db, "CREATE USER alice", "42710")
    # INCLUDE, CONCURRENTLY and storage parameters.
    same(db, "CREATE INDEX mi1 ON mt (b) INCLUDE (a)", [])
    same(db, "CREATE UNIQUE INDEX CONCURRENTLY mi2 ON mt (a) INCLUDE (b, id) WITH (fillfactor = 70)", [])
    fails(db, "CREATE INDEX mi3 ON mt (b) INCLUDE (nosuch)", "42703")
    # GENERATE_SERIES of dates and timestamps.
    same(db, "SELECT * FROM GENERATE_SERIES(DATE '2026-01-30', DATE '2026-02-01', INTERVAL '1' DAY) AS g(d)",
         [("2026-01-30",), ("2026-01-31",), ("2026-02-01",)])
    same(db, "SELECT * FROM GENERATE_SERIES(DATE '2026-01-01', DATE '2027-01-01', INTERVAL '5' MONTH) AS g(d)",
         [("2026-01-01",), ("2026-06-01",), ("2026-11-01",)])
    same(db, "SELECT * FROM GENERATE_SERIES(TIMESTAMP '2026-01-01 03:00:00', TIMESTAMP '2026-01-01 00:00:00', "
             "INTERVAL '-90' MINUTE) WITH ORDINALITY AS g(t, n)",
         [("2026-01-01 03:00:00", 1), ("2026-01-01 01:30:00", 2), ("2026-01-01 00:00:00", 3)])
    same(db, "SELECT COUNT(*) FROM GENERATE_SERIES(DATE '2026-01-01', DATE '2026-12-31', INTERVAL '1' DAY) AS g(d)",
         [(365,)])
    same(db, "SELECT * FROM GENERATE_SERIES(DATE '9999-12-30', DATE '9999-12-31', INTERVAL '1' DAY) AS g(d)",
         [("9999-12-30",), ("9999-12-31",)])
    fails(db, "SELECT * FROM GENERATE_SERIES(DATE '2026-01-01', DATE '2026-01-03', INTERVAL '12' HOUR) AS g(d)", "42804")
    fails(db, "SELECT * FROM GENERATE_SERIES(TIMESTAMP '2026-01-01 00:00:00', TIMESTAMP '2026-01-02 00:00:00') AS g(d)",
          "42804")
    # PostgreSQL's array functions.
    same(db, "SELECT STRING_TO_ARRAY('a,b,,c', ','), STRING_TO_ARRAY('héllo', NULL), STRING_TO_ARRAY('abc', ''), "
             "STRING_TO_ARRAY('', ','), STRING_TO_ARRAY('a,x,b', ',', 'x')",
         [(["a", "b", "", "c"], ["h", "é", "l", "l", "o"], ["abc"], [], ["a", None, "b"])])
    same(db, "SELECT ARRAY_TO_STRING(ARRAY[1, NULL, 3], '-'), ARRAY_TO_STRING(ARRAY[1, NULL, 3], '-', '*')",
         [("1-3", "1-*-3")])
    same(db, "SELECT ARRAY_POSITION(ARRAY[5, 6, 5], 5), ARRAY_POSITION(ARRAY[5, 6, 5], 5, 2), "
             "ARRAY_POSITION(ARRAY[1, NULL], NULL), ARRAY_POSITION(ARRAY[1], 9)", [(1, 3, 2, None)])
    same(db, "SELECT ARRAY_LENGTH(ARRAY[1, 2, 3], 1), ARRAY_UPPER(ARRAY[1, 2], 1), ARRAY_LOWER(ARRAY[1, 2], 1), "
             "ARRAY_LENGTH(TRIM_ARRAY(ARRAY[1], 1), 1), ARRAY_LOWER(TRIM_ARRAY(ARRAY[1], 1), 1)",
         [(3, 2, 1, None, None)])
    same(db, "SELECT ARRAY_APPEND(ARRAY[1, 2], 3), ARRAY_PREPEND(0, ARRAY[1, 2]), ARRAY_CAT(ARRAY[1], ARRAY[2, 3])",
         [([1, 2, 3], [0, 1, 2], [1, 2, 3])])
    fails(db, "SELECT ARRAY_LENGTH(ARRAY[1], 2)", "42601")


total = sum(random_writes(seed) for seed in range(30))
rules()
for seed in range(4):
    compared(seed)
extensions()
print("compatibility: %d writes compared with SQLite, %d rule checks" % (total, checks))
