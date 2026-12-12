"""Statements other engines' users write: SHOW and DESCRIBE, AUTO_INCREMENT
and SERIAL, DEFAULT for an INTEGER primary key, INSERT IGNORE and OR
IGNORE, REPLACE and OR REPLACE, ON DUPLICATE KEY UPDATE, LOCK TABLE and
LOCK TABLES, FOR UPDATE and FOR SHARE, CREATE DATABASE and USE. Random
writes in the SQLite spellings are compared with SQLite."""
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
    same(db, "DESC u", [("id", "integer", "NO", None, "PRIMARY KEY", "identity by default", None),
                        ("t_id", "integer", "YES", None, "FOREIGN KEY", None, None),
                        ("at", "timestamp without time zone", "YES", None, None, None, None)])
    same(db, "SHOW COLUMNS FROM t LIKE 'p%'", [("price", "decimal(8, 2)", "YES", None, None, None, None)])
    same(db, "SHOW FULL FIELDS IN v", [("id", "integer", "YES", None, None, None, None)])
    same(db, "SHOW INDEXES FROM t", [("t_name_key", "YES", "name", 1), ("ti", "NO", "price", 1)])
    same(db, "SHOW search_path", [("public",)])
    same(db, "SHOW TRANSACTION ISOLATION LEVEL", [("serializable",)])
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
    # SERIAL: an identity column BY DEFAULT.
    fails(db, "CREATE TABLE d (n BIGSERIAL, m SMALLSERIAL)", "42000")
    db.execute("CREATE TABLE d (n BIGSERIAL, m VARCHAR(3))")
    db.execute("CREATE TABLE d2 (n SMALLSERIAL PRIMARY KEY, m VARCHAR(3))")
    same(db, "INSERT INTO d2 (m) VALUES ('a') RETURNING n", [(1,)])
    same(db, "SELECT data_type FROM information_schema.columns WHERE table_name IN ('d', 'd2') "
             "AND column_name = 'n' ORDER BY 1", [("bigint",), ("smallint",)])
    db.execute("CREATE TABLE e (n SERIAL, m INTEGER)")
    same(db, "INSERT INTO e (m) VALUES (1), (2) RETURNING n", [(1,), (2,)])
    same(db, "INSERT INTO e VALUES (DEFAULT, 3) RETURNING n", [(3,)])
    same(db, "SELECT data_type, is_identity FROM information_schema.columns WHERE table_name = 'e' "
             "AND column_name = 'n'", [("integer", "YES")])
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
    fails(db, "SELECT DATE_PART('fortnight', DATE '2024-03-05')", "42601")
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
             "WHERE table_name = 'uv' AND column_name = 'id'", [("character varying", 36)])
    fails(db, "CREATE TABLE ux (k VARCHAR(10) DEFAULT GEN_RANDOM_UUID())", "42804")
    fails(db, "CREATE TABLE ux (k INTEGER DEFAULT UUID())", "42804")
    fails(db, "ALTER TABLE uu ALTER COLUMN a SET DEFAULT GEN_RANDOM_UUID()", "42804")
    # The words stay names.
    same(db, "SELECT lock.id FROM t lock WHERE lock.id = 1", [(1,)])
    db.execute("CREATE TABLE show (describe INTEGER, lock INTEGER)")
    same(db, "SELECT describe, lock FROM show", [])


total = sum(random_writes(seed) for seed in range(30))
rules()
print("compatibility: %d writes compared with SQLite, %d rule checks" % (total, checks))
