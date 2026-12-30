#!/usr/bin/env python3
"""PostgreSQL compatibility: what pg_dump writes, and what it relies on.

Fixed cases through the Python module: sequence defaults (DEFAULT
nextval('s'), NEXT VALUE FOR s) in every way a row can take its default,
their persistence, privileges, DROP SEQUENCE ... RESTRICT and CASCADE;
defaults that are constant expressions ('x'::character varying,
(0)::numeric, '{}'::text[]), now(), and array literals; x = ANY (array),
an untyped string there read as array text; data-modifying WITH queries;
a FROM item's rows as JSON (to_json(t), json_agg(t));
OWNER TO, ALTER SCHEMA ... OWNER TO, ALTER SEQUENCE ... OWNED BY; ALTER
COLUMN ... ADD GENERATED ... AS IDENTITY and the identity's sequence
name; pg_catalog.f(...) and set_config; CREATE TABLE ... AS EXECUTE;
ALTER TABLE ... {DISABLE | ENABLE [REPLICA | ALWAYS]} TRIGGER and
session_replication_role.

Then tests/pg_dump_sample.sql, written by PostgreSQL 16's pg_dump from
tests/pg_dump_source.sql, goes through the command line tool (psql's
meta-commands, COPY ... FROM stdin): its rows are checked one by one, its
sequences, identities, defaults and constraints behave, and its own dump
loads into the same text.

Usage: pg_compat.py DSADB_MODULE.so DSADB_CLI
"""
import decimal
import importlib.util
import os
import shutil
import subprocess
import sys
import tempfile
import time


def load(path, name="dsadb"):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


CHECKS = [0]


def check(got, want, context):
    CHECKS[0] += 1
    assert got == want, (context, got, want)


def run(db, sql, params=None):
    try:
        return db.execute(sql) if params is None else db.execute(sql, params)
    except Exception as e:  # dsadb.Error
        return ("error", str(e))


def case(db, sql, want, params=None):
    got = run(db, sql, params)
    if isinstance(want, str):
        assert isinstance(got, tuple) and got[0] == "error" and want in got[1], (sql, got, want)
        CHECKS[0] += 1
    else:
        check(got, want, sql)


def sequence_defaults(dsadb):
    db = dsadb.connect()
    case(db, "CREATE SEQUENCE s START WITH 10", [])
    case(db, "CREATE SCHEMA x", [])
    case(db, 'CREATE SEQUENCE x."Odd""Name" START WITH 100 INCREMENT BY 5', [])
    case(db, "CREATE TABLE a (id INTEGER DEFAULT nextval('s'::regclass), v TEXT)", [])
    case(db, "CREATE TABLE b (id BIGINT DEFAULT NEXT VALUE FOR s, w BIGINT DEFAULT nextval('x.\"Odd\"\"Name\"'), v TEXT)", [])
    case(db, "CREATE TABLE c (id DECIMAL(9, 0) DEFAULT NEXTVAL(s) PRIMARY KEY, v TEXT)", [])
    # Every way to a default: omitted, DEFAULT, DEFAULT VALUES, many rows, a query.
    case(db, "INSERT INTO a (v) VALUES ('one'), ('two')", [])
    case(db, "INSERT INTO a VALUES (DEFAULT, 'three')", [])
    case(db, "INSERT INTO a DEFAULT VALUES", [])
    case(db, "INSERT INTO a (v) SELECT 'q' || CAST(n AS VARCHAR(3)) FROM (VALUES (1), (2)) AS t (n)", [])
    case(db, "SELECT id, v FROM a ORDER BY id", [(10, "one"), (11, "two"), (12, "three"), (13, None),
                                                (14, "q1"), (15, "q2")])
    case(db, "INSERT INTO b (v) VALUES ('x')", [])
    case(db, "SELECT * FROM b", [(16, 100, "x")])
    case(db, "UPDATE b SET w = DEFAULT", [])
    case(db, "SELECT w FROM b", [(105,)])
    case(db, "INSERT INTO c (v) VALUES ('k')", [])
    case(db, "INSERT INTO c (id, v) VALUES (17, 'clash') ON CONFLICT (id) DO UPDATE SET id = DEFAULT", [])
    case(db, "SELECT * FROM c ORDER BY id", [(decimal.Decimal(18), "k")])
    case(db, "MERGE INTO a USING (VALUES ('m')) AS src (v) ON a.v = src.v "
             "WHEN NOT MATCHED THEN INSERT (v) VALUES (src.v)", [])
    case(db, "SELECT id FROM a WHERE v = 'm'", [(19,)])
    case(db, "SELECT currval('s'), currval('public.s')", [(19, 19)])
    # How the default reads back: as PostgreSQL's catalogs show it.
    case(db, "SELECT column_name, column_default FROM information_schema.columns WHERE table_name = 'b' ORDER BY 1",
         [("id", "nextval('s'::regclass)"), ("v", None), ("w", """nextval('x."Odd""Name"'::regclass)""")])
    case(db, "CREATE SEQUENCE \"it's\"", [])
    case(db, "CREATE TABLE q (n INTEGER DEFAULT nextval('\"it''s\"'))", [])
    case(db, "SELECT pg_get_expr(adbin, adrelid) FROM pg_attrdef WHERE adrelid = 'q'::regclass",
         [("""nextval('"it''s"'::regclass)""",)])
    case(db, "DROP TABLE q", [])
    case(db, "DROP SEQUENCE \"it's\"", [])
    shown = db.execute("SHOW CREATE TABLE b")[0][1]
    check('"id" BIGINT DEFAULT NEXT VALUE FOR "s"' in shown, True, shown)
    # The sequence must exist and the column hold numbers.
    case(db, "CREATE TABLE bad (id INTEGER DEFAULT nextval('nope'))", "unknown sequence")
    case(db, "CREATE TABLE bad (id VARCHAR(5) DEFAULT nextval('s'))", "a sequence default needs a numeric column")
    case(db, "CREATE DOMAIN d AS INTEGER DEFAULT nextval('s')", "a domain's default cannot be a sequence's next value")
    case(db, "CREATE TABLE bad (id INTEGER DEFAULT nextval('a'))", "not a sequence")
    # ALTER COLUMN: set, change type, drop.
    case(db, "CREATE TABLE d (id INTEGER, v TEXT)", [])
    case(db, "INSERT INTO d VALUES (1, 'old')", [])
    case(db, "ALTER TABLE d ALTER COLUMN id SET DEFAULT nextval('s')", [])
    case(db, "ALTER TABLE d ALTER COLUMN v SET DEFAULT nextval('s')", "a sequence default needs a numeric column")
    case(db, "INSERT INTO d (v) VALUES ('new')", [])
    case(db, "ALTER TABLE d ALTER COLUMN id SET DATA TYPE BIGINT", [])
    case(db, "INSERT INTO d (v) VALUES ('wider')", [])
    case(db, "ALTER TABLE d ALTER COLUMN id SET DATA TYPE VARCHAR(20)", "a sequence default needs a numeric column")
    case(db, "SELECT * FROM d ORDER BY id", [(1, "old"), (20, "new"), (21, "wider")])
    case(db, "BEGIN", [])
    case(db, "ALTER TABLE d ALTER COLUMN id DROP DEFAULT", [])
    case(db, "INSERT INTO d (v) VALUES ('none')", [])
    case(db, "ROLLBACK", [])
    case(db, "INSERT INTO d (v) VALUES ('back')", [])
    case(db, "SELECT id FROM d WHERE v = 'back'", [(22,)])
    # ADD COLUMN: each row there draws a number, in the rows' order.
    case(db, "CREATE SEQUENCE fill START WITH 5", [])
    case(db, "ALTER TABLE d ADD COLUMN n INTEGER DEFAULT nextval('fill')", [])
    case(db, "SELECT id, n FROM d ORDER BY id", [(1, 5), (20, 6), (21, 7), (22, 8)])
    case(db, "ALTER TABLE d DROP COLUMN n", [])
    case(db, "DROP SEQUENCE fill", [])
    case(db, "CREATE TABLE e (v TEXT)", [])
    case(db, "ALTER TABLE e ADD COLUMN n INTEGER DEFAULT nextval('s') NOT NULL", [])
    case(db, "INSERT INTO e (v) VALUES ('e')", [])
    case(db, "SELECT * FROM e", [("e", 23)])
    # DROP SEQUENCE: refused while a default draws from it; CASCADE drops the defaults.
    case(db, "DROP SEQUENCE s", "sequence s is used by the default of column")
    case(db, "ALTER TABLE s RENAME TO s2", "sequence s is used by the default of column")
    case(db, "BEGIN", [])
    case(db, "DROP SEQUENCE s CASCADE", [])
    case(db, "INSERT INTO a (v) VALUES ('after')", [])
    case(db, "SELECT id FROM a WHERE v = 'after'", [(None,)])
    case(db, "ROLLBACK", [])
    case(db, "INSERT INTO a (v) VALUES ('kept')", [])
    case(db, "SELECT id FROM a WHERE v = 'kept'", [(24,)])
    # USAGE on the sequence: needed to take its next value as a default.
    case(db, "CREATE USER u", [])
    case(db, "GRANT INSERT, SELECT ON a TO u", [])
    case(db, "SET SESSION AUTHORIZATION u", [])
    case(db, "INSERT INTO a (v) VALUES ('denied')", "USAGE")
    case(db, "INSERT INTO a (id, v) VALUES (1, 'given')", [])
    case(db, "SET SESSION AUTHORIZATION DEFAULT", [])
    case(db, "GRANT USAGE ON SEQUENCE s TO u", [])
    case(db, "SET SESSION AUTHORIZATION u", [])
    case(db, "INSERT INTO a (v) VALUES ('allowed')", [])
    case(db, "SET SESSION AUTHORIZATION DEFAULT", [])
    case(db, "SELECT id FROM a WHERE v = 'allowed'", [(25,)])
    db.close()


def persistence(dsadb, work):
    live = os.path.join(work, "live")
    db = dsadb.connect(live=live)
    for sql in ["CREATE SEQUENCE s START WITH 100", "CREATE TABLE t (id INTEGER DEFAULT nextval('s'), v TEXT)",
                "CREATE TABLE u (id BIGINT, v TEXT)", "ALTER TABLE u ALTER COLUMN id SET DEFAULT NEXT VALUE FOR s",
                "CREATE TABLE w (v TEXT)", "ALTER TABLE w ADD COLUMN k BIGINT DEFAULT nextval('s')",
                "ALTER TABLE w ALTER COLUMN k SET DATA TYPE DECIMAL(12, 0)",
                "INSERT INTO t (v) VALUES ('a')", "INSERT INTO u (v) VALUES ('b')", "INSERT INTO w (v) VALUES ('c')",
                "CREATE TABLE o (id INTEGER NOT NULL, v TEXT)",
                "ALTER TABLE o ALTER COLUMN id ADD GENERATED ALWAYS AS IDENTITY (SEQUENCE NAME o_seq START WITH 5)",
                "INSERT INTO o (v) VALUES ('o')", "ALTER SEQUENCE s OWNED BY t.id"]:
        db.execute(sql)
    db.close()
    for reopen in range(3):
        db = dsadb.connect(live=live)
        db.execute("INSERT INTO t (v) VALUES ('r%d')" % reopen)
        db.execute("INSERT INTO u (v) VALUES ('r%d')" % reopen)
        db.execute("INSERT INTO w (v) VALUES ('r%d')" % reopen)
        db.execute("INSERT INTO o (v) VALUES ('r%d')" % reopen)
        if reopen == 1:
            db.execute("CHECKPOINT")
        db.close()
    db = dsadb.connect(live=live)
    check(db.execute("SELECT * FROM t ORDER BY id"), [(100, "a"), (103, "r0"), (106, "r1"), (109, "r2")], "log, then snapshot")
    check(db.execute("SELECT * FROM u ORDER BY id"), [(101, "b"), (104, "r0"), (107, "r1"), (110, "r2")], "set default")
    check(db.execute("SELECT * FROM w ORDER BY k"),
          [("c", decimal.Decimal(102)), ("r0", decimal.Decimal(105)), ("r1", decimal.Decimal(108)),
           ("r2", decimal.Decimal(111))], "added column")
    check(db.execute("SELECT * FROM o ORDER BY id"), [(5, "o"), (6, "r0"), (7, "r1"), (8, "r2")], "added identity")
    check(db.execute("SELECT setval('o_seq', 20)"), [(20,)], "identity by its sequence name")
    db.execute("INSERT INTO o (v) VALUES ('after')")
    check(db.execute("SELECT id FROM o WHERE v = 'after'"), [(21,)], "identity after setval")
    check("ALTER SEQUENCE \"s\" OWNED BY \"t\".\"id\"" in db.dump(), True, "dump of OWNED BY")
    case(db, "DROP TABLE t", "sequence s is used by the default of column")
    db.execute("DROP TABLE t CASCADE")
    case(db, "SELECT nextval('s')", "unknown sequence")
    db.close()
    db = dsadb.connect(live=live)
    case(db, "SELECT nextval('s')", "unknown sequence")
    case(db, "INSERT INTO u (v) VALUES ('x')", [])
    case(db, "SELECT id FROM u WHERE v = 'x'", [(None,)])
    db.close()
    # A saved snapshot.
    snap = os.path.join(work, "seq.snap")
    db = dsadb.connect()
    db.execute("CREATE SEQUENCE q")
    db.execute("CREATE TABLE z (id INTEGER DEFAULT nextval('q'), v INTEGER)")
    db.execute("INSERT INTO z (v) VALUES (7)")
    db.save(snap)
    db.close()
    db = dsadb.connect(load=snap)
    db.execute("INSERT INTO z (v) VALUES (8)")
    check(db.execute("SELECT * FROM z ORDER BY v"), [(1, 7), (2, 8)], "snapshot")
    db.close()


def expression_defaults(dsadb):
    db = dsadb.connect()
    case(db, "CREATE TYPE status AS ENUM ('pending', 'done')", [])
    case(db, "CREATE TABLE d (a TEXT DEFAULT ''::text, b VARCHAR(10) DEFAULT 'abc'::character varying, "
             "c VARCHAR(5) DEFAULT NULL::character varying, e BOOLEAN DEFAULT false, f NUMERIC(6, 2) DEFAULT (0)::numeric, "
             "g INTEGER DEFAULT '-1'::integer, h status DEFAULT 'pending'::public.status, i INTEGER DEFAULT (1), "
             "j INTEGER DEFAULT 1 + 1, k TEXT DEFAULT 'a' || 'b', l TIMESTAMP(3) DEFAULT CURRENT_TIMESTAMP(3), "
             "m TIMESTAMP DEFAULT CURRENT_TIMESTAMP(), n DOUBLE PRECISION DEFAULT -1.5, o INTEGER DEFAULT -(3), "
             "p TEXT ARRAY DEFAULT '{}'::text[], q INTEGER ARRAY DEFAULT '{1,2}', r TIMESTAMP DEFAULT now(), "
             "s INTEGER DEFAULT abs(-4), t DATE DEFAULT '2020-01-02'::date)", [])
    case(db, "INSERT INTO d DEFAULT VALUES", [])
    case(db, "SELECT a, b, c, e, f, g, h, i, j, k, n, o, p, q, s, t, l IS NOT NULL, m IS NOT NULL, r IS NOT NULL FROM d",
         [("", "abc", None, False, decimal.Decimal("0.00"), -1, "pending", 1, 2, "ab", -1.5, -3, [], [1, 2], 4,
           "2020-01-02", True, True, True)])
    shown = db.execute("SHOW CREATE TABLE d")[0][1]
    for part in ('"p" TEXT ARRAY DEFAULT CAST(ARRAY[] AS TEXT ARRAY)', '"q" INTEGER ARRAY DEFAULT CAST(ARRAY[1, 2] AS INTEGER ARRAY)',
                 '"j" INTEGER DEFAULT 2', '"r" TIMESTAMP(6) DEFAULT LOCALTIMESTAMP'):
        check(part in shown, True, part)
    # Any other expression is computed for each row, as PostgreSQL computes it.
    case(db, "CREATE TABLE x (a TIMESTAMP DEFAULT CURRENT_TIMESTAMP + INTERVAL '1' DAY, "
             "r DOUBLE PRECISION DEFAULT random())", [])
    case(db, "INSERT INTO x DEFAULT VALUES", [])
    case(db, "SELECT a > LOCALTIMESTAMP, r >= 0 AND r < 1 FROM x", [(True, True)])
    case(db, "CREATE TABLE x2 (a INTEGER DEFAULT (SELECT 1))", "cannot use subquery in DEFAULT expression")
    case(db, "ALTER TABLE d ALTER COLUMN b SET DEFAULT 'zz'::varchar", [])
    case(db, "ALTER TABLE d ALTER COLUMN p SET DEFAULT '{q,\"r s\"}'", [])
    case(db, "INSERT INTO d (a) VALUES ('second')", [])
    case(db, "SELECT b, p FROM d WHERE a = 'second'", [("zz", ["q", "r s"])])
    # Array literals: casts and assignments.
    case(db, "CREATE TABLE arr (tags TEXT ARRAY, n INTEGER ARRAY[3])", [])
    case(db, "INSERT INTO arr VALUES ('{a,b}', '{1,2,NULL}'), ('{\"x y\",\"q\\\"r\", NULL, \"NULL\"}', '{}')", [])
    case(db, "SELECT * FROM arr ORDER BY n", [(["x y", 'q"r', None, "NULL"], []), (["a", "b"], [1, 2, None])])
    case(db, "INSERT INTO arr VALUES ('{a}', '{1,2,3,4}')", "array data, right truncation")
    case(db, "SELECT '{1,x}'::integer[]", "invalid")
    case(db, "SELECT 'nope'::integer[]", "malformed array literal")
    case(db, "SELECT CAST('{1,2}' AS INTEGER ARRAY), '{a}'::text[]", [([1, 2], ["a"])])
    # x op ANY (array), x op ALL (array).
    case(db, "SELECT 2 = ANY (ARRAY[1, 2, 3]), 5 = ANY (ARRAY[1, 2]), 1 = ANY (ARRAY[NULL, 1]), "
             "3 = ANY (ARRAY[NULL, 1]), 1 = ANY (CAST(ARRAY[] AS INTEGER ARRAY)), 1 < ALL (ARRAY[2, 3]), "
             "3 < ALL (ARRAY[2, 3]), NULL = ANY (ARRAY[1]), 'b' = ANY ('{a,b}'::text[])",
         [(True, False, True, None, False, True, False, None, True)])
    case(db, "CREATE TABLE ck (status VARCHAR(10), CONSTRAINT k CHECK (((status)::text = ANY "
             "((ARRAY['new'::character varying, 'paid'::character varying])::text[]))))", [])
    case(db, "INSERT INTO ck VALUES ('new')", [])
    case(db, "INSERT INTO ck VALUES ('bad')", "violates check constraint")
    case(db, "SELECT 1 = ANY (5)", "incompatible")
    case(db, "SELECT status FROM ck WHERE status <> ALL (ARRAY['x', 'y'])", [("new",)])
    # An untyped string beside = ANY is the array text of its operand's
    # type, as PostgreSQL reads '{...}'; other strings an int2vector's.
    case(db, "SELECT status FROM ck WHERE status = ANY ('{new,old}')", [("new",)])
    case(db, "SELECT 2 = ANY ('{1,2}'), 3 = ANY (' {1,2}'), 'b' = ANY ('{a,b}'), 2 = ANY ('1 2'), "
             "DATE '2024-01-02' = ANY ('{2024-01-02}'), 1 <> ALL ('{2,3}')", [(True, False, True, True, True, True)])
    case(db, "SELECT 1 = ANY ('{1,x}')", "invalid")
    # Interval text keeps its seconds.
    case(db, "CREATE TABLE iv (span INTERVAL DAY TO SECOND(6))", [])
    case(db, "INSERT INTO iv VALUES ('1 day 02:03:04'), ('00:00:00.000001')", [])
    case(db, "SELECT CAST(span AS VARCHAR(30)) FROM iv ORDER BY span", [("00:00:00.000001",), ("1 02:03:04",)])
    case(db, "SELECT CAST('-1 mons +3 days' AS INTERVAL DAY TO SECOND)", "not both")
    db.close()


def ownership(dsadb):
    db = dsadb.connect()
    for sql in ["CREATE TABLE t (a INTEGER, b INTEGER)", "CREATE VIEW v AS SELECT a FROM t",
                "CREATE SEQUENCE sq", "CREATE FUNCTION f(x INTEGER) RETURNS INTEGER RETURN x + 1",
                "CREATE DOMAIN dom AS INTEGER", "CREATE TYPE mood AS ENUM ('a', 'b')", "CREATE SCHEMA sx",
                "CREATE TABLE sx.t1 (a INTEGER)", "CREATE USER bob"]:
        case(db, sql, [])
    # Objects belong to their schema's owner: OWNER TO checks and keeps them.
    for sql in ["ALTER TABLE t OWNER TO postgres", "ALTER TABLE ONLY t OWNER TO CURRENT_USER",
                "ALTER VIEW v OWNER TO postgres", "ALTER MATERIALIZED VIEW v OWNER TO postgres",
                "ALTER SEQUENCE sq OWNER TO postgres", "ALTER FUNCTION f(integer) OWNER TO postgres",
                "ALTER DOMAIN dom OWNER TO postgres", "ALTER TYPE mood OWNER TO postgres",
                "ALTER SCHEMA public OWNER TO postgres"]:
        case(db, sql, [])
    for sql, error in [("ALTER TABLE nope OWNER TO x", "unknown table"), ("ALTER VIEW t OWNER TO x", "unknown view"),
                       ("ALTER SEQUENCE t OWNER TO x", "unknown sequence"),
                       ("ALTER FUNCTION nope(integer) OWNER TO x", "unknown function"),
                       ("ALTER SCHEMA nope OWNER TO x", "unknown schema"),
                       ("ALTER SCHEMA sx RENAME TO sy", "ALTER SCHEMA supports OWNER TO only")]:
        case(db, sql, error)
    case(db, "SET SESSION AUTHORIZATION bob", [])
    case(db, "ALTER TABLE t OWNER TO bob", "permission denied")
    case(db, "ALTER SCHEMA sx OWNER TO bob", "permission denied")
    case(db, "SET SESSION AUTHORIZATION DEFAULT", [])
    # A schema's owner does change, and with it who owns its objects.
    case(db, "ALTER SCHEMA sx OWNER TO bob", [])
    case(db, "SELECT schema_owner FROM information_schema.schemata WHERE schema_name = 'sx'", [("bob",)])
    case(db, "SET SESSION AUTHORIZATION bob", [])
    case(db, "INSERT INTO sx.t1 VALUES (1)", [])
    case(db, "ALTER TABLE sx.t1 OWNER TO anyone", [])
    case(db, "SELECT * FROM t", "permission denied")
    case(db, "SET SESSION AUTHORIZATION DEFAULT", [])
    check("CREATE SCHEMA \"sx\" AUTHORIZATION \"bob\"" in db.dump(), True, "dump of the schema's owner")
    # OWNED BY: the sequence goes with its column or table.
    case(db, "ALTER SEQUENCE sq OWNED BY t.b", [])
    case(db, "ALTER SEQUENCE sq OWNED BY t.zz", "unknown column")
    case(db, "ALTER SEQUENCE sq OWNED BY sx.t1.a", "same schema")
    case(db, "ALTER TABLE t RENAME COLUMN b TO bb", [])
    case(db, "ALTER TABLE t RENAME TO tt", [])
    check("ALTER SEQUENCE \"sq\" OWNED BY \"tt\".\"bb\"" in db.dump(), True, "renames carried")
    case(db, "BEGIN", [])
    case(db, "ALTER TABLE tt DROP COLUMN bb", [])
    case(db, "SELECT nextval('sq')", "unknown sequence")
    case(db, "ROLLBACK", [])
    case(db, "SELECT nextval('sq')", [(1,)])
    case(db, "ALTER SEQUENCE sq OWNED BY NONE", [])
    case(db, "ALTER TABLE tt DROP COLUMN bb", [])
    case(db, "SELECT nextval('sq')", [(2,)])
    # A table's drop takes its sequence; another table's default stops it, or CASCADE drops that default.
    case(db, "CREATE SEQUENCE s2", [])
    case(db, "CREATE TABLE own (id INTEGER DEFAULT nextval('s2'))", [])
    case(db, "CREATE TABLE other (id INTEGER DEFAULT nextval('s2'))", [])
    case(db, "ALTER SEQUENCE s2 OWNED BY own.id", [])
    case(db, "DROP TABLE own", "sequence s2 is used by the default of column id of table other")
    case(db, "DROP TABLE own CASCADE", [])
    case(db, "SELECT nextval('s2')", "unknown sequence")
    case(db, "INSERT INTO other DEFAULT VALUES", [])
    case(db, "SELECT * FROM other", [(None,)])
    db.close()


def identities(dsadb):
    db = dsadb.connect()
    case(db, "CREATE TABLE a (id INTEGER NOT NULL, v TEXT)", [])
    case(db, "ALTER TABLE a ALTER COLUMN id ADD GENERATED ALWAYS AS IDENTITY "
             "(SEQUENCE NAME public.a_id_seq START WITH 7 INCREMENT BY 3 NO MINVALUE NO MAXVALUE CACHE 1)", [])
    case(db, "INSERT INTO a (v) VALUES ('x')", [])
    case(db, "INSERT INTO a (id, v) VALUES (1, 'y')", "GENERATED ALWAYS")
    case(db, "SELECT pg_catalog.setval('public.a_id_seq', 30, true)", [(30,)])
    case(db, "INSERT INTO a (v) VALUES ('z')", [])
    case(db, "SELECT * FROM a ORDER BY id", [(7, "x"), (33, "z")])
    case(db, "CREATE TABLE b (k TEXT, n BIGINT NOT NULL)", [])
    case(db, "ALTER TABLE b ALTER COLUMN n ADD GENERATED BY DEFAULT AS IDENTITY", [])
    case(db, "SELECT nextval('b_n_seq'), nextval('public.b_n_seq')", [(1, 2)])
    case(db, "INSERT INTO b (k) VALUES ('k')", [])
    case(db, "SELECT * FROM b", [("k", 3)])
    case(db, "ALTER TABLE b ALTER COLUMN n ADD GENERATED ALWAYS AS IDENTITY", "at most one identity column")
    case(db, "CREATE TABLE c (n INTEGER)", [])
    case(db, "ALTER TABLE c ALTER COLUMN n ADD GENERATED ALWAYS AS IDENTITY", "NOT NULL")
    case(db, "CREATE TABLE e (n VARCHAR(4) NOT NULL)", [])
    case(db, "ALTER TABLE e ALTER COLUMN n ADD GENERATED ALWAYS AS IDENTITY", "SMALLINT, INTEGER or BIGINT")
    case(db, "BEGIN", [])
    case(db, "CREATE TABLE f (n INTEGER NOT NULL)", [])
    case(db, "COMMIT", [])
    case(db, "BEGIN", [])
    case(db, "ALTER TABLE f ALTER COLUMN n ADD GENERATED ALWAYS AS IDENTITY", [])
    case(db, "ROLLBACK", [])
    case(db, "INSERT INTO f VALUES (4)", [])
    shown = db.execute("SHOW CREATE TABLE a")[0][1]
    check("GENERATED ALWAYS AS IDENTITY (START WITH 7 INCREMENT BY 3)" in shown, True, shown)
    # ALTER SEQUENCE reaches an identity's sequence by its PostgreSQL name,
    # a serial column's table_column_seq or its SEQUENCE NAME, as NEXTVAL does.
    case(db, "CREATE TABLE g (id SERIAL PRIMARY KEY, v TEXT)", [])
    case(db, "INSERT INTO g (v) VALUES ('a')", [])
    case(db, "ALTER SEQUENCE g_id_seq RESTART WITH 1000", [])
    case(db, "INSERT INTO g (v) VALUES ('b')", [])
    case(db, "ALTER SEQUENCE public.g_id_seq INCREMENT BY 10", [])
    case(db, "INSERT INTO g (v) VALUES ('c')", [])
    case(db, "SELECT id, v FROM g ORDER BY id", [(1, "a"), (1000, "b"), (1010, "c")])
    case(db, "SELECT increment_by, last_value FROM pg_sequences WHERE sequencename = 'g_id_seq'", [(10, 1010)])
    case(db, "ALTER SEQUENCE a_id_seq RESTART WITH 100", [])
    case(db, "INSERT INTO a (v) VALUES ('w')", [])
    case(db, "SELECT max(id) FROM a", [(100,)])
    case(db, "ALTER SEQUENCE g_nothing_seq RESTART", "unknown sequence")
    # pg_catalog's functions and settings.
    case(db, "SELECT pg_catalog.set_config('search_path', '', false), pg_catalog.upper('a')", [("", "A")])
    case(db, "SET statement_timeout = 0", [])
    case(db, "SET client_min_messages = warning", [])
    db.close()


def sample(dsadb, cli, work):
    """tests/pg_dump_sample.sql through the command line tool."""
    here = os.path.dirname(os.path.abspath(__file__))
    snap = os.path.join(work, "sample.db")
    # PostgreSQL wrote the times with its server's displacement, +01.
    env = dict(os.environ, TZ="UTC")
    with open(os.path.join(here, "pg_dump_sample.sql"), "rb") as f:
        done = subprocess.run([cli, "--save", snap], stdin=f, capture_output=True, env=env)
    assert done.returncode == 0, done.stderr.decode(errors="replace")
    db = dsadb.connect(load=snap)
    check(db.execute("SELECT * FROM people ORDER BY id"), [
        (1, 'Ann', 'an  ', 30, 1.5, 0.5, decimal.Decimal('100.25'), True, '1994-05-06', '07:30:00',
         '2024-01-02 03:04:05.123456', '2024-01-02 02:04:05+01:00', '1 02:03:04', b'\x00\xff\x10',
         '123e4567-e89b-12d3-a456-426614174000', 'happy', 7, [1, 2, None], ['a b', 'c,d', ''], 'tab\there',
         '{"k": [1, 2]}'),
        (2, "Bob O'Neil", None, 17, None, 0.5, decimal.Decimal('-3.50'), False, '2007-02-28', None,
         '2023-12-31 23:59:59', '2024-01-01 06:29:59+01:00', '-3 04:00:00', None,
         '00000000-0000-0000-0000-000000000001', 'sad', None, None, [], 'back\\slash', None),
        (3, 'Ünïcode', 'ü   ', 45, 2.25, 0.5, decimal.Decimal('0.00'), None, '2000-02-29', '23:59:59.5',
         '2000-01-01 00:00:00', '2000-01-01 01:00:00+01:00', '00:00:00.000001', b'',
         '00000000-0000-0000-0000-000000000002', 'ok', 1, [], None, 'line1\nline2', '[]')], "people")
    check(db.execute("SELECT * FROM shop.orders ORDER BY order_no"), [
        (1, 1, '2024-02-01 10:00:00+01:00', decimal.Decimal('150.00'), 'paid'),
        (2, 2, '2024-02-02 11:00:00+01:00', decimal.Decimal('20.50'), 'new'),
        (3, None, '2024-02-03 12:00:00+01:00', decimal.Decimal('0.00'), 'sent')], "orders")
    check(db.execute("SELECT * FROM shop.items ORDER BY 1, 2"), [(1, 1, 'X-1', 2), (1, 2, 'Y-2', 1), (2, 1, 'X-1', 5)],
          "items")
    check(db.execute("SELECT * FROM counters ORDER BY k"), [("a", 1), ("b", 2)], "counters")
    check(db.execute("SELECT * FROM always_id ORDER BY id"), [(7, "x"), (10, "y")], "always_id")
    check(db.execute("SELECT * FROM shop.big_orders"), [(1, decimal.Decimal("150.00"))], "view")
    check(db.execute("SELECT comment FROM information_schema.comments WHERE object_name = 'people' "
                     "AND column_name = 'name'"), [("full name",)], "comment")
    # Their sequences, identities, defaults and constraints carry on.
    check(db.execute("SELECT nextval('tickets')"), [(1020,)], "sequence")
    db.execute("INSERT INTO always_id (v) VALUES ('z')")
    db.execute("INSERT INTO counters (k) VALUES ('c')")
    db.execute("INSERT INTO people (name) VALUES ('New')")
    db.execute("INSERT INTO shop.orders (person_id, total) VALUES (4, 1)")
    check(db.execute("SELECT id FROM always_id WHERE v = 'z'"), [(13,)], "identity ALWAYS")
    check(db.execute("SELECT n FROM counters WHERE k = 'c'"), [(3,)], "identity BY DEFAULT")
    check(db.execute("SELECT id, ratio, balance, active, feelings, words, note, born IS NOT NULL, "
                     "length(token) FROM people WHERE name = 'New'"),
          [(4, 0.5, decimal.Decimal("0.00"), True, "ok", [], "", True, 36)], "defaults")
    check(db.execute("SELECT order_no, status, placed IS NOT NULL FROM shop.orders WHERE person_id = 4"),
          [(4, "new", True)], "serial and now()")
    case(db, "INSERT INTO shop.orders (total, status) VALUES (5, 'bad')", 'violates check constraint "status_known"')
    case(db, "INSERT INTO people (name, age) VALUES ('Neg', -1)", "violates check constraint")
    case(db, "INSERT INTO people (name) VALUES ('Ann')", "violates unique constraint")
    case(db, "INSERT INTO shop.items VALUES (99, 1, 'Z', 1)", 'violates foreign key constraint "items_order_no_fkey"')
    db.execute("DELETE FROM shop.orders WHERE order_no = 1")
    check(db.execute("SELECT count(*) FROM shop.items"), [(1,)], "ON DELETE CASCADE")
    db.execute("DELETE FROM people WHERE id = 2")
    check(db.execute("SELECT person_id FROM shop.orders WHERE order_no = 2"), [(None,)], "ON DELETE SET NULL")
    db.close()
    # Its own dump makes the same text again.
    db = dsadb.connect(load=snap)
    text = db.dump()
    db.close()
    for needle in ('DEFAULT NEXT VALUE FOR "people_id_seq"', 'ALTER SEQUENCE "people_id_seq" OWNED BY "people"."id"',
                   'GENERATED ALWAYS AS IDENTITY (START WITH 7 INCREMENT BY 3)', 'CREATE SCHEMA "shop"'):
        check(needle in text, True, needle)
    again = os.path.join(work, "again.db")
    done = subprocess.run([cli, "--save", again], input=text.encode(), capture_output=True, env=env)
    assert done.returncode == 0, done.stderr.decode(errors="replace")
    db = dsadb.connect(load=again)
    second = db.dump()
    db.close()
    if second != text:
        import difflib
        diff = "\n".join(difflib.unified_diff(text.splitlines(), second.splitlines(), lineterm="", n=1))
        raise AssertionError("the dump of the loaded dump differs:\n" + diff[:4000])
    CHECKS[0] += 1


def cli_details(cli, work):
    """COPY ... FROM stdin after comments, long lines, \\. and psql meta-commands."""
    script = ("\\restrict abc\n-- a comment\n/* another */\nCREATE TABLE a (id INTEGER, name TEXT);\n\n--\n-- Data\n--\n\n"
              "COPY a (id, name) FROM stdin;\n1\tAnn with a long name\n2\t\\N\n3\tback\\\\slash\n\\.\n"
              "\\unrestrict abc\nSELECT * FROM a ORDER BY id;\n")
    done = subprocess.run([cli], input=script.encode(), capture_output=True)
    assert done.returncode == 0, done.stderr.decode(errors="replace")
    out = done.stdout.decode()
    check("1\tAnn with a long name" in out and "2\tNULL" in out and "3\tback\\\\slash" in out, True, out)


def drivers(dsadb):
    """What drivers and psql ask: regular expression operators, reports,
    pg_catalog's views, TRUNCATE of several tables."""
    db = dsadb.connect()
    check(db.execute("SELECT 'abc' ~ '^a', 'abc' !~ '^pg_toast', 'ABC' ~* 'b', 'ABC' !~* 'b', 'ABC' ~ 'b'"),
          [(True, True, True, False, False)], "regular expression operators")
    check(db.execute("SELECT NULL ~ 'x', 'x' ~ NULL"), [(None, None)], "NULL operands")
    db.execute("CREATE TABLE r (s TEXT)")
    db.execute("INSERT INTO r VALUES ('apple'), ('banana'), ('cherry')")
    check(db.execute("SELECT s FROM r WHERE s ~ 'an+a' OR s ~* '^CH' ORDER BY s"), [("banana",), ("cherry",)], "in WHERE")
    check(db.execute("SELECT count(*) FROM r WHERE s !~ 'e'"), [(1,)], "negated")
    check(db.execute("SHOW server_version_num"), [("160000",)], "server_version_num")
    check(db.execute("SHOW TIME ZONE"), [("UTC",)], "time zone")
    db.execute("SET TIME ZONE '+05:30'")
    check(db.execute("SELECT current_setting('TimeZone')"), [("+05:30",)], "the session's zone")
    check(db.execute("SHOW standard_conforming_strings"), [("on",)], "strings")
    check(db.execute("SELECT current_database(), pg_backend_pid(), pg_table_is_visible(1)"), [("dsadb", 0, None)],
          "functions")
    try:
        db.execute("SHOW no_such_parameter")
        raise AssertionError("unknown SHOW")
    except dsadb.Error:
        pass
    db.execute("CREATE SCHEMA s2")
    db.execute("CREATE TABLE s2.b (x INTEGER)")
    db.execute("CREATE TABLE a (id INTEGER PRIMARY KEY)")
    db.execute("CREATE VIEW va AS SELECT id FROM a")
    check(db.execute("SELECT schemaname, tablename, hasindexes FROM pg_catalog.pg_tables ORDER BY 2"),
          [("public", "a", True), ("s2", "b", False), ("public", "r", False)], "pg_tables")
    check(db.execute("SELECT viewname, definition FROM pg_catalog.pg_views"), [("va", "SELECT id FROM a")], "pg_views")
    check(db.execute("SELECT nspname FROM pg_catalog.pg_namespace ORDER BY 1"),
          [("information_schema",), ("pg_catalog",), ("public",), ("s2",)], "pg_namespace")
    check(db.execute("SELECT datname FROM pg_catalog.pg_database"), [("dsadb",)], "pg_database")
    db.execute("SET synchronous_commit = off")
    check(db.execute("SELECT setting, source, boot_val FROM pg_catalog.pg_settings WHERE name = 'synchronous_commit'"),
          [("off", "session", "on")], "pg_settings")
    db.execute("INSERT INTO a VALUES (1), (2)")
    db.execute("BEGIN")
    db.execute("DECLARE c1 CURSOR WITH HOLD FOR SELECT id FROM a")
    db.execute("OPEN c1")
    check(db.execute("SELECT name, is_holdable, is_scrollable FROM pg_catalog.pg_cursors"), [("c1", True, False)],
          "pg_cursors")
    db.execute("COMMIT")
    db.execute("CLOSE c1")
    db.execute("INSERT INTO r VALUES ('x')")
    db.execute("TRUNCATE TABLE ONLY a, r RESTART IDENTITY")
    check(db.execute("SELECT (SELECT count(*) FROM a) + (SELECT count(*) FROM r)"), [(0,)], "TRUNCATE a, r")
    try:
        db.execute("INSERT INTO pg_catalog.pg_tables VALUES ('x')")
        raise AssertionError("pg_catalog written")
    except dsadb.Error:
        pass
    # pg_stat_user_tables: committed rows by kind, reads by scan and index.
    db.execute("CREATE TABLE st (id INTEGER PRIMARY KEY, v TEXT)")
    db.execute("INSERT INTO st VALUES (1, 'a'), (2, 'b'), (3, 'c')")
    db.execute("UPDATE st SET v = 'x' WHERE id = 2")
    db.execute("UPDATE st SET v = v || '!'")
    db.execute("DELETE FROM st WHERE id = 3")
    db.execute("BEGIN")
    db.execute("INSERT INTO st VALUES (9, 'gone')")
    db.execute("ROLLBACK")
    db.execute("BEGIN")
    db.execute("INSERT INTO st VALUES (10, 'kept')")
    db.execute("COMMIT")
    db.execute("SELECT * FROM st")
    db.execute("SELECT * FROM st WHERE id = 1")
    check(db.execute("SELECT n_tup_ins, n_tup_upd, n_tup_del, n_live_tup, seq_scan >= 1, idx_scan >= 1 "
                     "FROM pg_catalog.pg_stat_user_tables WHERE relname = 'st'"),
          [(4, 4, 1, 3, True, True)], "pg_stat_user_tables")


def jdbc_keys(dsadb):
    """pgJDBC expands foreign key pairs through the configured maximum."""
    db = dsadb.connect()
    case(db, "SELECT setting, context, vartype FROM pg_settings WHERE name='max_index_keys'",
         [("64", "internal", "integer")])
    case(db, "SHOW max_index_keys", [("64",)])
    case(db, "SELECT current_setting('max_index_keys')", [("64",)])
    for pattern, expected in [("p!_a", True), ("p!_b", False), ("p%", True)]:
        check(db.execute("SELECT 'p_a' OPERATOR(pg_catalog.~~) (?) ESCAPE '!'", (pattern,)),
              [(expected,)], "bound catalog pattern")
    db.execute("CREATE TABLE pp (x INT, y INT, z INT, CONSTRAINT pk_pp PRIMARY KEY (y,x), "
               "CONSTRAINT uq_pp UNIQUE(z))")
    db.execute("CREATE TABLE cc (a INT, b INT, c INT, CONSTRAINT fk_ab FOREIGN KEY (a,b) "
               "REFERENCES pp(x,y) ON UPDATE CASCADE ON DELETE RESTRICT, "
               "CONSTRAINT fk_c FOREIGN KEY (c) REFERENCES pp(z))")
    db.execute("CREATE TABLE single_key (id INT PRIMARY KEY)")
    db.execute("CREATE TABLE child (v INT, CONSTRAINT fk_v FOREIGN KEY (v) REFERENCES single_key(id))")
    case(db, "SELECT con.conname, pk.relname, p.attname, f.attname, pos.n, con.confupdtype, con.confdeltype "
         "FROM pg_constraint con, pg_class pk, pg_attribute p, pg_attribute f, generate_series(1,64) pos(n) "
         "WHERE pk.oid=con.conindid AND pk.relkind='i' AND con.contype='f' "
         "AND p.attrelid=con.confrelid AND p.attnum=con.confkey[pos.n] "
         "AND f.attrelid=con.conrelid AND f.attnum=con.conkey[pos.n] ORDER BY con.conname, pos.n",
         [("fk_ab", "pk_pp", "x", "a", 1, "c", "r"), ("fk_ab", "pk_pp", "y", "b", 2, "c", "r"),
          ("fk_c", "uq_pp", "z", "c", 1, "a", "a"), ("fk_v", "single_key_pkey", "id", "v", 1, "a", "a")])
    case(db, "SELECT q.a[0], q.a[1], q.a[3] FROM (SELECT confkey AS a FROM pg_constraint WHERE conname='fk_ab') q",
         [(None, 1, None)])
    case(db, "SELECT (ARRAY[1])[2]", "position out of range")
    db.close()


def bytea_text(dsadb):
    """A quoted string as PostgreSQL's bytea reads it, as pg_dump --inserts
    writes bytea: \\x and hexadecimal pairs (spaces between them), or the
    bytes with \\\\ and \\ooo escapes. In INSERT and UPDATE, a column's
    DEFAULT, comparisons, IN lists, ::bytea and CAST(... AS BYTEA); BLOB
    and VARBINARY keep a text's own bytes, as MySQL does. PostgreSQL's
    errors, word for word."""
    db = dsadb.connect()
    case(db, "CREATE TABLE b (id INTEGER PRIMARY KEY, raw BYTEA, other BYTEA DEFAULT '\\x00ff')", [])
    case(db, "INSERT INTO b (id, raw) VALUES (1, '\\x0041ff'), (2, 'abc'), (3, '\\001\\134x'), (4, '\\x 00 41'), "
             "(5, '\\x'), (6, '')", [])
    case(db, "UPDATE b SET other = '\\x99' WHERE id = 6", [])
    case(db, "SELECT id, raw, other FROM b ORDER BY id",
         [(1, b"\x00A\xff", b"\x00\xff"), (2, b"abc", b"\x00\xff"), (3, b"\x01\\x", b"\x00\xff"),
          (4, b"\x00A", b"\x00\xff"), (5, b"", b"\x00\xff"), (6, b"", b"\x99")])
    case(db, "SELECT id FROM b WHERE raw = '\\x0041ff' OR raw IN ('abc', '\\x0041') ORDER BY id", [(1,), (2,), (4,)])
    case(db, "SELECT '\\x0041ff'::bytea, CAST('\\x41' AS BYTEA), CAST('\\x41' AS BLOB), "
             "CAST('\\x41' AS VARBINARY(10)), 'a\\\\b\\001'::bytea",
         [(b"\x00A\xff", b"A", b"\\x41", b"\\x41", b"a\\b\x01")])
    for text, message in (("\\x4", "invalid hexadecimal data: odd number of digits"),
                          ("\\xzz", 'invalid hexadecimal digit: "z"'),
                          ("\\xé", 'invalid hexadecimal digit: "é"'),
                          ("a\\b", "invalid input syntax for type bytea"),
                          ("x\\400", "invalid input syntax for type bytea")):
        case(db, "SELECT '%s'::bytea" % text, message)
        case(db, "INSERT INTO b (id, raw) VALUES (9, '%s')" % text, message)
    db.close()


def replica_identity(dsadb, cli, work):
    """ALTER TABLE ... REPLICA IDENTITY as PostgreSQL has it, in pg_dump's
    spelling too: DEFAULT, FULL, NOTHING and USING INDEX, the index checked
    with PostgreSQL's errors; pg_class.relreplident, pg_index.indisreplident
    and pg_get_replica_identity_index; a published table whose identity is
    NOTHING refusing updates and deletes (55000); a renamed table keeping
    its setting, a dropped index leaving NOTHING, and dumps writing it back."""
    db = dsadb.connect()
    case(db, "CREATE TABLE ri (id INTEGER PRIMARY KEY, a INTEGER NOT NULL, b INTEGER, c INTEGER NOT NULL)", [])
    for sql in ("CREATE UNIQUE INDEX ri_a ON ri (a)", "CREATE UNIQUE INDEX ri_b ON ri (b)", "CREATE INDEX ri_c ON ri (c)",
                "CREATE UNIQUE INDEX ri_part ON ri (c) WHERE c > 0",
                "CREATE UNIQUE INDEX ri_low ON ri (lower(CAST(a AS TEXT)))",
                "CREATE TABLE plain (x INTEGER, y TEXT)", "CREATE TABLE other (z INTEGER NOT NULL)",
                "CREATE UNIQUE INDEX other_z ON other (z)"):
        case(db, sql, [])
    for name, message in (("nope", 'index "nope" for table "ri" does not exist'),
                          ("ri_b", 'index "ri_b" cannot be used as replica identity because column "b" is nullable'),
                          ("ri_c", 'cannot use non-unique index "ri_c" as replica identity'),
                          ("ri_part", 'cannot use partial index "ri_part" as replica identity'),
                          ("ri_low", 'cannot use expression index "ri_low" as replica identity'),
                          ("other_z", 'index "other_z" for table "ri" does not exist')):
        case(db, "ALTER TABLE ri REPLICA IDENTITY USING INDEX " + name, message)
    case(db, "ALTER TABLE ONLY public.ri REPLICA IDENTITY USING INDEX ri_a", [])
    case(db, "ALTER TABLE ONLY public.plain REPLICA IDENTITY FULL", [])
    case(db, "ALTER TABLE other REPLICA IDENTITY NOTHING", [])
    catalog = ("SELECT c.relname, c.relreplident, (SELECT ic.relname FROM pg_index i JOIN pg_class ic "
               "ON ic.oid = i.indexrelid WHERE i.indrelid = c.oid AND i.indisreplident) FROM pg_class c "
               "WHERE c.relname IN ('ri', 'plain', 'other', 'ri2') ORDER BY 1")
    case(db, catalog, [("other", "n", None), ("plain", "f", None), ("ri", "i", "ri_a")])
    case(db, "SELECT pg_get_replica_identity_index('ri'::regclass)::regclass, "
             "pg_get_replica_identity_index('plain'::regclass)", [("ri_a", None)])
    case(db, "SELECT relreplident FROM pg_class WHERE relname = 'ri_a'", [("n",)])
    case(db, "CREATE PUBLICATION ripub FOR TABLE other, plain", [])
    case(db, "INSERT INTO other VALUES (1), (2)", [])
    case(db, "UPDATE other SET z = 3 WHERE z = 1",
         'cannot update table "other" because it does not have a replica identity and publishes updates')
    case(db, "DELETE FROM other WHERE z = 1",
         'cannot delete from table "other" because it does not have a replica identity and publishes deletes')
    case(db, "INSERT INTO plain VALUES (1, 'one')", [])
    case(db, "UPDATE plain SET y = 'uno'", [])
    case(db, "DROP PUBLICATION ripub", [])
    case(db, "DELETE FROM other WHERE z = 1", [])
    case(db, "ALTER TABLE ri RENAME TO ri2", [])
    case(db, catalog, [("other", "n", None), ("plain", "f", None), ("ri2", "i", "ri_a")])
    case(db, "DROP INDEX ri_a", [])
    case(db, catalog, [("other", "n", None), ("plain", "f", None), ("ri2", "n", None)])
    case(db, "ALTER TABLE ri2 REPLICA IDENTITY DEFAULT", [])
    case(db, "SELECT pg_get_replica_identity_index('ri2'::regclass)::regclass", [("ri2_pkey",)])
    case(db, "DROP TABLE plain", [])
    case(db, catalog, [("other", "n", None), ("ri2", "d", None)])
    db.close()
    # A store's dump writes them back.
    store, copy = os.path.join(work, "ri"), os.path.join(work, "ri-copy")
    run_cli = lambda *args: subprocess.run([cli] + list(args), capture_output=True, text=True, timeout=120)
    made = run_cli(store, "-c", "CREATE TABLE k (id INTEGER PRIMARY KEY, w INTEGER NOT NULL)",
                   "-c", "CREATE UNIQUE INDEX k_w ON k (w)", "-c", "CREATE TABLE f (a INTEGER)",
                   "-c", "ALTER TABLE k REPLICA IDENTITY USING INDEX k_w", "-c", "ALTER TABLE f REPLICA IDENTITY FULL")
    check(made.returncode, 0, made.stderr)
    dumped = run_cli(store, "--dump")
    check(dumped.returncode, 0, dumped.stderr)
    check([line for line in dumped.stdout.splitlines() if "REPLICA IDENTITY" in line],
          ['ALTER TABLE "f" REPLICA IDENTITY FULL;', 'ALTER TABLE "k" REPLICA IDENTITY USING INDEX "k_w";'], "dumped")
    script = os.path.join(work, "ri.sql")
    with open(script, "w") as f:
        f.write(dumped.stdout)
    loaded = run_cli(copy, "-f", script)
    check(loaded.returncode, 0, loaded.stderr)
    shown = run_cli(copy, "-c", "SELECT relname, relreplident FROM pg_class WHERE relname IN ('k', 'f') ORDER BY 1")
    check(shown.stdout.split(), ["relname", "|", "relreplident", "---------+--------------", "f", "|", "f", "k",
                                 "|", "i", "(2", "rows)"], "restored")


def changing_with(dsadb):
    """WITH x AS (INSERT | UPDATE | DELETE ... RETURNING ...): each runs
    once, read or not, with the statement that holds it, a change that
    reads it returning its own rows once."""
    db = dsadb.connect()
    case(db, "CREATE TABLE jobs (id INTEGER PRIMARY KEY, state TEXT, n INTEGER)", [])
    case(db, "CREATE TABLE done (id INTEGER PRIMARY KEY, state TEXT, n INTEGER)", [])
    case(db, "INSERT INTO jobs VALUES (1, 'new', 1), (2, 'new', 2), (3, 'old', 3), (4, 'old', 4)", [])
    case(db, "WITH d AS (DELETE FROM jobs WHERE state = 'old' RETURNING *) SELECT count(*), sum(n) FROM d", [(2, 7)])
    case(db, "SELECT id FROM jobs ORDER BY id", [(1,), (2,)])
    case(db, "WITH moved AS (DELETE FROM jobs WHERE id = 2 RETURNING *) INSERT INTO done SELECT * FROM moved", [])
    case(db, "SELECT * FROM done", [(2, "new", 2)])
    case(db, "WITH u AS (UPDATE jobs SET n = n + 10 RETURNING id, n) SELECT id, n FROM u", [(1, 11)])
    case(db, "WITH i AS (INSERT INTO jobs VALUES (5, 'new', 5) RETURNING id) SELECT id * 100 FROM i", [(500,)])
    # Read twice, run once; read by the outer UPDATE; never read.
    case(db, "WITH d AS (DELETE FROM jobs WHERE id = 5 RETURNING id) SELECT a.id, b.id FROM d AS a, d AS b", [(5, 5)])
    case(db, "WITH u AS (UPDATE jobs SET state = 'run' WHERE id = 1 RETURNING state) "
             "UPDATE done SET state = (SELECT state FROM u) WHERE id = 2", [])
    case(db, "SELECT state FROM done", [("run",)])
    case(db, "WITH gone AS (DELETE FROM done) SELECT 1", [(1,)])
    case(db, "WITH gone AS (DELETE FROM done) SELECT * FROM gone", "without RETURNING")
    case(db, "SELECT count(*) FROM done", [(0,)])
    case(db, "WITH d(x, y) AS (UPDATE jobs SET n = 0 RETURNING id, state) SELECT x, y FROM d", [(1, "run")])
    case(db, "WITH i AS (INSERT INTO jobs VALUES (1, 'dup', 0) ON CONFLICT (id) DO UPDATE SET n = 9 RETURNING n) "
             "SELECT n FROM i", [(9,)])
    # One statement: a failure undoes the change; a rollback too.
    case(db, "WITH d AS (DELETE FROM jobs RETURNING id) SELECT 1 / (id - id) FROM d", "division by zero")
    case(db, "SELECT count(*) FROM jobs", [(1,)])
    case(db, "BEGIN", [])
    case(db, "WITH d AS (DELETE FROM jobs RETURNING id) SELECT count(*) FROM d", [(1,)])
    case(db, "ROLLBACK", [])
    case(db, "SELECT count(*) FROM jobs", [(1,)])
    case(db, "SELECT * FROM (WITH d AS (DELETE FROM jobs RETURNING *) SELECT * FROM d) AS s", "outermost")
    # A change that reads one and returns rows itself: each row once.
    case(db, "INSERT INTO jobs VALUES (2, 'new', 2), (3, 'new', 3)", [])
    case(db, "WITH moved AS (DELETE FROM jobs WHERE id = 2 RETURNING *) INSERT INTO done SELECT * FROM moved "
             "RETURNING id, state", [(2, "new")])
    case(db, "WITH u AS (UPDATE jobs SET n = n + 1 WHERE id = 3 RETURNING id) UPDATE done SET n = 7 FROM u "
             "WHERE done.id = 2 RETURNING done.id, done.n", [(2, 7)])
    case(db, "WITH i AS (INSERT INTO jobs SELECT g, 'bulk', g FROM generate_series(10, 2009) AS s (g) RETURNING id) "
             "INSERT INTO done SELECT id, 'copied', 0 FROM i RETURNING id", [(g,) for g in range(10, 2010)])
    case(db, "WITH d AS (DELETE FROM jobs WHERE state = 'bulk' RETURNING id) DELETE FROM done USING d "
             "WHERE done.id = d.id AND d.id < 13 RETURNING done.id", [(10,), (11,), (12,)])
    case(db, "SELECT count(*), count(*) FILTER (WHERE state = 'copied') FROM done", [(1998, 1997)])
    db.close()


def json_rows(dsadb):
    """A FROM item's name in to_json, to_jsonb, row_to_json, json_agg and
    jsonb_agg: its rows as objects of their columns, json's in the order
    and layout PostgreSQL writes them, jsonb's as documents."""
    db = dsadb.connect()
    case(db, "CREATE TABLE t (id INTEGER PRIMARY KEY, b TEXT, n NUMERIC(5,2), d DATE, j JSONB)", [])
    case(db, "INSERT INTO t VALUES (1, 'x', 1.5, DATE '2024-01-02', '{\"a\": [1]}'), (2, NULL, NULL, NULL, NULL)", [])
    one = '{"id":1,"b":"x","n":1.50,"d":"2024-01-02","j":{"a": [1]}}'
    two = '{"id":2,"b":null,"n":null,"d":null,"j":null}'
    one_b = '{"b": "x", "d": "2024-01-02", "j": {"a": [1]}, "n": 1.50, "id": 1}'
    two_b = '{"b": null, "d": null, "j": null, "n": null, "id": 2}'
    case(db, "SELECT to_json(t) FROM t ORDER BY id", [(one,), (two,)])
    case(db, "SELECT to_jsonb(t), row_to_json(t) FROM t WHERE id = 2", [(two_b, two)])
    case(db, "SELECT json_agg(t) FROM t", [("[%s, \n %s]" % (one, two),)])
    case(db, "SELECT jsonb_agg(t ORDER BY id DESC) FROM t", [("[%s, %s]" % (two_b, one_b),)])
    case(db, "SELECT json_agg(t) FILTER (WHERE id = 1), json_agg(t) FILTER (WHERE id > 5) FROM t",
         [("[%s]" % one, None)])
    case(db, "SELECT b, json_agg(t) FROM t GROUP BY b ORDER BY b", [(None, "[%s]" % two), ("x", "[%s]" % one)])
    case(db, "SELECT json_agg(x) FROM (SELECT id, b FROM t ORDER BY id) AS x",
         [('[{"id":1,"b":"x"}, \n {"id":2,"b":null}]',)])
    case(db, "SELECT to_json(a) FROM t AS a JOIN t AS c ON a.id = c.id WHERE c.id = 1", [(one,)])
    case(db, "SELECT u.id, (SELECT json_agg(t) FROM t WHERE t.id = u.id) FROM t AS u ORDER BY 1",
         [(1, "[%s]" % one), (2, "[%s]" % two)])
    # A column of that name is the column.
    case(db, "CREATE TABLE w (w INTEGER, v TEXT)", [])
    case(db, "INSERT INTO w VALUES (5, 'q')", [])
    case(db, "SELECT to_json(w) FROM w", [("5",)])
    case(db, "SELECT to_json(nothing) FROM t", "unknown column")
    db.close()


def json_layouts(dsadb):
    """PostgreSQL's json functions: to_json, row_to_json and array_to_json
    (pretty too), json_build_object, json_build_array, json_object of text
    arrays, json_agg and json_object_agg give json text in their order and
    layout, a json value inside written as it is, jsonb's as jsonb writes
    it, composite values named by their type, and PostgreSQL's errors. The
    expected values are PostgreSQL 17's."""
    db = dsadb.connect()
    case(db, 'CREATE TABLE jt (id integer, n text, j json, b jsonb, d numeric, t timestamp, f boolean, a integer[])',
         [])
    case(db, ('INSERT INTO jt VALUES (1, \'one\', \'{"z" :  1, "a":[1, 2]}\', \'{"z": 1, "a": [1, 2]}\', 1.50, '
              "'2024-01-02 03:04:05', true, ARRAY[1,2]), (2, NULL, NULL, NULL, NULL, NULL, NULL, NULL)"),
         [])
    case(db, 'SELECT row_to_json(jt) FROM jt ORDER BY id',
         [(('{"id":1,"n":"one","j":{"z" :  1, "a":[1, 2]},"b":{"a": [1, 2], "z": 1},"d":1.50,'
            '"t":"2024-01-02T03:04:05","f":true,"a":[1,2]}'),),
          ('{"id":2,"n":null,"j":null,"b":null,"d":null,"t":null,"f":null,"a":null}',)])
    case(db, 'SELECT row_to_json(jt, true) FROM jt WHERE id = 1',
         [(('{"id":1,\n "n":"one",\n "j":{"z" :  1, "a":[1, 2]},\n "b":{"a": [1, 2], "z": 1},\n "d":1.50,\n '
            '"t":"2024-01-02T03:04:05",\n "f":true,\n "a":[1,2]}'),)])
    case(db, 'SELECT json_agg(jt ORDER BY id) FROM jt',
         [(('[{"id":1,"n":"one","j":{"z" :  1, "a":[1, 2]},"b":{"a": [1, 2], "z": 1},"d":1.50,'
            '"t":"2024-01-02T03:04:05","f":true,"a":[1,2]}, \n {"id":2,"n":null,"j":null,"b":null,"d":null,"t":null,'
            '"f":null,"a":null}]'),)])
    case(db, 'SELECT json_agg(id ORDER BY id), json_agg(n ORDER BY id), json_agg(j ORDER BY id) FROM jt',
         [('[1, 2]', '["one", null]', '[{"z" :  1, "a":[1, 2]}, null]')])
    case(db, 'SELECT json_object_agg(id, n ORDER BY id), json_object_agg(id, j ORDER BY id) FROM jt',
         [('{ "1" : "one", "2" : null }', '{ "1" : {"z" :  1, "a":[1, 2]}, "2" : null }')])
    case(db, ("SELECT json_build_object('b', 1, 'a', 'x', 'c', NULL, 'd', true, 'e', 1.5, 'f', ARRAY[1,2], 'g', "
              '\'{"q": 1}\'::json, \'h\', \'{"q": 1}\'::jsonb)'),
         [('{"b" : 1, "a" : "x", "c" : null, "d" : true, "e" : 1.5, "f" : [1,2], "g" : {"q": 1}, "h" : {"q": 1}}',)])
    case(db, ('SELECT json_build_array(1, \'x\', NULL, true, ARRAY[\'a\',\'b\'], \'{"q":  1}\'::json), '
              'json_build_object(), json_build_array()'),
         [('[1, "x", null, true, ["a","b"], {"q":  1}]', '{}', '[]')])
    case(db, ("SELECT to_json('x'::text), to_json(1), to_json(1.50), to_json(true), to_json(NULL::text), "
              "to_json(ARRAY[1,2]), to_json('2024-01-02 03:04:05'::timestamp)"),
         [('"x"', '1', '1.50', 'true', None, '[1,2]', '"2024-01-02T03:04:05"')])
    case(db, ("SELECT array_to_json(ARRAY[1,2]), array_to_json(ARRAY['a',NULL]), array_to_json(ARRAY[1,2], true), "
              'array_to_json(ARRAY[1], NULL)'),
         [('[1,2]', '["a",null]', '[1,\n 2]', None)])
    case(db, ('SELECT json_object(\'{a,1,b,2}\'), json_object(\'{a,b}\', \'{1,2}\'), json_object(\'{a, b, "c d"}\', '
              "'{1, NULL, 3}'), json_object('{}')"),
         [('{"a" : "1", "b" : "2"}', '{"a" : "1", "b" : "2"}', '{"a" : "1", "b" : null, "c d" : "3"}', '{}')])
    case(db, "SELECT row_to_json(ROW(1, 'x', NULL)), to_json(ROW(2, 'y'))",
         [('{"f1":1,"f2":"x","f3":null}', '{"f1":2,"f2":"y"}')])
    case(db, ('SELECT pg_typeof(row_to_json(ROW(1)))::text, pg_typeof(json_agg(1))::text, '
              "pg_typeof(json_build_object())::text, pg_typeof(to_json(1))::text, pg_typeof(json_object('{}'))::text"),
         [('json', 'json', 'json', 'json', 'json')])
    case(db, 'SELECT to_json(\'a"b\\c\'::text), json_build_object(\'k"\', E\'v\\n\')',
         [('"a\\"b\\\\c"', '{"k\\"" : "v\\n"}')])
    case(db, 'SELECT json_agg(x) FROM (SELECT 1 AS a UNION ALL SELECT 2) x',
         [('[{"a":1}, \n {"a":2}]',)])
    case(db, "SELECT json_object_agg(k, v) FROM (VALUES ('b', 1), ('a', 2), ('b', 3)) s (k, v)",
         [('{ "b" : 1, "a" : 2, "b" : 3 }',)])
    case(db, 'CREATE TYPE jp AS (a integer, b text, j json)',
         [])
    case(db, 'CREATE TABLE jq (id integer, p jp, arr integer[])',
         [])
    case(db, ('INSERT INTO jq VALUES (1, ROW(1, \'x\', \'{"k" : [1]}\'), ARRAY[1,2]), (2, NULL, ARRAY[3]), (3, '
              'ROW(NULL, NULL, NULL), NULL)'),
         [])
    case(db, 'SELECT row_to_json(jq, true) FROM jq WHERE id = 1',
         [('{"id":1,\n "p":{"a":1,"b":"x","j":{"k" : [1]}},\n "arr":[1,2]}',)])
    case(db, "SELECT json_build_object('r', ROW(1, 'x'), 'p', p, 'n', NULL::jp) FROM jq WHERE id = 1",
         [('{"r" : {"f1":1,"f2":"x"}, "p" : {"a":1,"b":"x","j":{"k" : [1]}}, "n" : null}',)])
    case(db, 'SELECT json_agg(p ORDER BY id), json_agg(arr ORDER BY id), json_agg(NULL::integer) FROM jq',
         [('[{"a":1,"b":"x","j":{"k" : [1]}}, null, \n {"a":null,"b":null,"j":null}]',
           '[[1,2], \n [3], null]',
           '[null, null, null]')])
    case(db, 'SELECT json_agg(id) FROM jq WHERE false',
         [(None,)])
    case(db, 'SELECT json_object_agg(id, p ORDER BY id) FROM jq',
         [('{ "1" : {"a":1,"b":"x","j":{"k" : [1]}}, "2" : null, "3" : {"a":null,"b":null,"j":null} }',)])
    case(db, ('SELECT json_build_object(\'a\', \'{"x" : 1}\'::json, \'b\', \'{"x" : 1}\'::jsonb, \'c\', '
              '\'text\'::text, \'d\', \' {"x":1} \'::json)'),
         [('{"a" : {"x" : 1}, "b" : {"x": 1}, "c" : "text", "d" :  {"x":1} }',)])
    case(db, ('SELECT jsonb_build_object(\'a\', \'{"x" : 1}\'::json)::text, to_jsonb(\'{"x" : [1, 2]}\'::json)::text, '
              'jsonb_agg(\'{"y":2}\'::json)::text'),
         [('{"a": {"x": 1}}', '{"x": [1, 2]}', '[{"y": 2}]')])
    case(db, 'SELECT row_to_json(q) FROM (SELECT 1 AS "a b", \'x\' AS "c""d") q',
         [('{"a b":1,"c\\"d":"x"}',)])
    case(db, "SELECT json_build_object(VARIADIC ARRAY['a', 'b']), json_build_array(VARIADIC ARRAY[1, 2])",
         [('{"a" : "b"}', '[1, 2]')])
    case(db, "SELECT json_build_object('c', coalesce(j, '{}'::json)) FROM jt ORDER BY id",
         [('{"c" : {"z" :  1, "a":[1, 2]}}',), ('{"c" : {}}',)])
    case(db, ("SELECT json_agg(x ORDER BY a DESC) FILTER (WHERE a > 0) FROM (VALUES (1, 'p'), (2, 'q'), (0, 'r')) AS "
              'x (a, b)'),
         [('[{"a":2,"b":"q"}, \n {"a":1,"b":"p"}]',)])
    case(db, 'SELECT json_agg(x) OVER (ORDER BY id) FROM jq x WHERE id < 3 ORDER BY id',
         [('[{"id":1,"p":{"a":1,"b":"x","j":{"k" : [1]}},"arr":[1,2]}]',),
          ('[{"id":1,"p":{"a":1,"b":"x","j":{"k" : [1]}},"arr":[1,2]}, \n {"id":2,"p":null,"arr":[3]}]',)])
    case(db, 'SELECT pg_typeof(json_agg(x) OVER ())::text FROM jq x LIMIT 1',
         [('json',)])
    case(db, "SELECT json_build_object('a', 1, 'b')",
         'argument list must have even number of elements')
    case(db, 'SELECT json_build_object(NULL, 1)',
         'null value not allowed for object key')
    case(db, 'SELECT json_build_object(ARRAY[1], 1)',
         'key value must be scalar, not array, composite, or json')
    case(db, "SELECT json_build_object('{}'::json, 1)",
         'key value must be scalar, not array, composite, or json')
    case(db, 'SELECT json_object_agg(NULL::text, 1)',
         'null value not allowed for object key')
    case(db, "SELECT json_object('{a}')",
         'array must have even number of elements')
    case(db, "SELECT json_object('{NULL, 1}')",
         'null value not allowed for object key')
    case(db, "SELECT json_object(ARRAY['a', 'b'], ARRAY['1'])",
         'mismatched array dimensions')
    case(db, 'SELECT row_to_json(1)',
         'a json function takes no argument of this type')
    case(db, "SELECT array_to_json('x'::text)",
         'a json function takes no argument of this type')
    case(db, "SELECT json_build_object('a', 'nope'::text::json)",
         'invalid input syntax for type json')
    # A trigger's row (to_json (NEW) and row_to_json (NEW)).
    case(db, "CREATE TABLE ja (id integer PRIMARY KEY, n text, j json)", [])
    case(db, "CREATE TABLE jlog (t text)", [])
    case(db, "CREATE FUNCTION jtrg() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN INSERT INTO jlog VALUES "
             "(row_to_json(NEW)::text || to_json(NEW)::text || to_jsonb(NEW)::text); RETURN NEW; END $$", [])
    case(db, "CREATE TRIGGER ja1 AFTER INSERT ON ja FOR EACH ROW EXECUTE FUNCTION jtrg()", [])
    case(db, "INSERT INTO ja VALUES (1, 'one', '{\"a\" : 1}')", [])
    case(db, "SELECT t FROM jlog",
         [('{"id":1,"n":"one","j":{"a" : 1}}{"id":1,"n":"one","j":{"a" : 1}}{"j": {"a": 1}, "n": "one", "id": 1}',)])
    db.close()


def json_reads(dsadb):
    """The reads of json values, PostgreSQL's: ->, ->>, #>, #>>,
    json_extract_path[_text], json_typeof, json_array_length,
    json_strip_nulls, json_each[_text], json_array_elements[_text] and
    json_object_keys over the text as written: values as their text is,
    members in their order, repeated keys kept (-> finds the last), and
    the errors PostgreSQL 17 gives."""
    db = dsadb.connect()
    case(db, 'SELECT \'{"a": {"b" :  1}, "a": [2]}\'::json -> \'a\', \'{"a": 1, "a": 2}\'::json ->> \'a\'',
         [('[2]', '2')])
    case(db, ('SELECT \'[1, {"x":2},  "s" ]\'::json -> 1, \'[1, {"x":2},  "s" ]\'::json -> -1, \'[1, {"x":2},  "s" '
              "]'::json ->> 2, '[1,2]'::json -> 5"),
         [('{"x":2}', '"s"', 's', None)])
    case(db, ('SELECT \'{"a": {"b" : [1, {"c" :  "d"}]}}\'::json #> \'{a,b,1}\', \'{"a": {"b" : [1, {"c" :  '
              '"d"}]}}\'::json #>> \'{a,b,1,c}\''),
         [('{"c" :  "d"}', 'd')])
    case(db, ('SELECT pg_typeof(\'{"a":1}\'::json -> \'a\')::text, pg_typeof(\'{"a":1}\'::json ->> \'a\')::text, '
              'pg_typeof(\'{"a":1}\'::json #> \'{a}\')::text'),
         [('json', 'text', 'json')])
    case(db, 'SELECT key, value, pg_typeof(value)::text FROM json_each(\'{"b" : [1,  2], "a": "x", "b": null}\')',
         [('b', '[1,  2]', 'json'), ('a', '"x"', 'json'), ('b', 'null', 'json')])
    case(db, 'SELECT key, value FROM json_each_text(\'{"b" : [1,  2], "a": "x\\ty", "c": null}\')',
         [('b', '[1,  2]'), ('a', 'x\ty'), ('c', None)])
    case(db, 'SELECT value, pg_typeof(value)::text FROM json_array_elements(\'[1, {"x" :  2}, "s", null]\')',
         [('1', 'json'), ('{"x" :  2}', 'json'), ('"s"', 'json'), ('null', 'json')])
    case(db, 'SELECT value FROM json_array_elements_text(\'[1, {"x" :  2}, "s\\n", null]\')',
         [('1',), ('{"x" :  2}',), ('s\n',), (None,)])
    case(db, 'SELECT json_object_keys(\'{"b": 1, "a": 2, "b": 3}\')',
         [('b',), ('a',), ('b',)])
    case(db, 'SELECT * FROM json_each(\'{"q" : {"r":1}}\') WITH ORDINALITY AS e (k, v, n)',
         [('q', '{"r":1}', 1)])
    case(db, ('SELECT json_typeof(\'{"a":1}\'), json_typeof(\' [1] \'), json_typeof(\'"s"\'), json_typeof(\'1.5\'), '
              "json_typeof('true'), json_typeof('null')"),
         [('object', 'array', 'string', 'number', 'boolean', 'null')])
    case(db, "SELECT json_array_length('[1, [2, 3], {}]'), json_array_length('[]')",
         [(3, 0)])
    case(db, ('SELECT json_extract_path(\'{"a": {"b" :  [1, 2]}}\', \'a\', \'b\'), json_extract_path_text(\'{"a": '
              '{"b" :  "x"}}\', \'a\', \'b\')'),
         [('[1, 2]', 'x')])
    case(db, 'SELECT json_strip_nulls(\'{"b": 1, "a": null, "c": {"d": null, "e" : [null, 1]}}\')',
         [('{"b":1,"c":{"e":[null,1]}}',)])
    case(db, ('SELECT json_strip_nulls(\'{"a":"\\u00e9", "b" : null, "c" : [1, null]}\'), '
              'json_strip_nulls(\'[{"a":null}, null, 2]\'), json_strip_nulls(\'null\'), json_strip_nulls(\' 5 \')'),
         [('{"a":"é","c":[1,null]}', '[{},null,2]', 'null', '5')])
    case(db, 'SELECT \'{"a": 1}\'::json -> \'zz\', \'[1]\'::json -> \'a\', \'"s"\'::json -> 0, \'{"a": 1}\'::json -> 0',
         [(None, None, None, None)])
    case(db, 'SELECT \'{"a":"\\u00e9\\n"}\'::json ->> \'a\', \'{"a":"\\u00e9"}\'::json -> \'a\'',
         [('é\n', '"\\u00e9"')])
    case(db, 'SELECT j -> \'k\', j ->> \'k\' FROM (SELECT \'{"k" :  {"z" : 1}}\'::json AS j) q',
         [('{"z" : 1}', '{"z" : 1}')])
    case(db, ('SELECT \'{"a":[1,2,3]}\'::json #> \'{a,-1}\', \'{"a":[1,2,3]}\'::json #>> \'{a,-3}\', \'{"a":[1,2,'
              '3]}\'::json #> \'{a,x}\', \'{"a":1}\'::json #> \'{}\', \'"s"\'::json #>> \'{}\''),
         [('3', '1', None, '{"a":1}', 's')])
    case(db, 'SELECT json_typeof(\'{"a":1}\'::json -> \'a\'), json_typeof(\'[1]\'::json -> 5)',
         [('number', None)])
    case(db, ('SELECT \'{"a" :  1}\'::json -> \'a\', \'{"a" : "x" }\'::json -> \'a\', \'{"a":  [ 1 ,2 ] }\'::json ->> '
              "'a'"),
         [('1', '"x"', '[ 1 ,2 ]')])
    case(db, "SELECT ('[1, 2]'::json -> 0)::text, ('[1, 2]'::json -> 0)::jsonb::text",
         [('1', '1')])
    case(db, ('SELECT json_extract_path(\'{"a":{"b":[1,{"c" : 2}]}}\', \'a\', \'b\', \'1\', \'c\'), '
              'json_extract_path_text(\'{"a":"x"}\', \'z\')'),
         [('2', None)])
    case(db, 'SELECT \'{"k":"a\\"b"}\'::json ->> \'k\', \'{"k":"a\\"b"}\'::json -> \'k\'',
         [('a"b', '"a\\"b"')])
    case(db, "SELECT json_scalar(1.5)::text, json_scalar('x')::text, pg_typeof(json_scalar(1))::text",
         [('1.5', '"x"', 'json')])
    case(db, 'SELECT json_array_length(\'{"a":1}\')',
         'cannot get array length of a non-array')
    case(db, "SELECT json_array_length('5')",
         'cannot get array length of a scalar')
    case(db, 'SELECT json_array_elements(\'{"a":1}\')',
         'cannot call json_array_elements on a non-array')
    case(db, "SELECT json_array_elements('5')",
         'cannot call json_array_elements on a scalar')
    case(db, 'SELECT json_array_elements_text(\'{"a":1}\')',
         'cannot call json_array_elements_text on a non-array')
    case(db, "SELECT * FROM json_each('[1,2]')",
         'cannot deconstruct an array as an object')
    case(db, "SELECT * FROM json_each('5')",
         'cannot deconstruct a scalar')
    case(db, "SELECT * FROM json_each_text('[1]')",
         'cannot deconstruct an array as an object')
    case(db, "SELECT json_object_keys('[1]')",
         'cannot call json_object_keys on an array')
    case(db, "SELECT json_object_keys('5')",
         'cannot call json_object_keys on a scalar')
    case(db, 'SELECT \'{"a":\'::json -> \'a\'',
         'invalid input syntax for type json')
    db.close()
    # A long value's items are read once, not once for each of them.
    db = dsadb.connect(memory_limit=256 << 20)
    started = time.monotonic()
    case(db, ("SELECT count(*), sum(value::text::integer), max(o) FROM json_array_elements(('[' || repeat('1, ', "
              "59999) || '1]')::json) WITH ORDINALITY AS e (value, o)"),
         [(60000, 60000, 60000)])
    case(db, ("SELECT count(*), count(DISTINCT key), sum(value::integer) FROM json_each_text((SELECT '{' || "
              "string_agg('\"k' || (i % 30000) || '\": ' || i, ', ') || '}' FROM generate_series(1, 60000) AS g "
              "(i))::json)"),
         [(60000, 30000, 1800030000)])
    elapsed = time.monotonic() - started
    if elapsed > 30:
        raise AssertionError("json items of a long value took %.1f s" % elapsed)
    db.close()


def json_values(dsadb):
    """json, a string here: CAST(x AS json) and x::json, a document stored
    into json and text columns and a json string into jsonb ones, and the
    reads of documents (->, ->>, #>>, json_each ...) on json values."""
    db = dsadb.connect()
    case(db, "CREATE TABLE j (id INTEGER PRIMARY KEY, a json, b jsonb, c text, d varchar(5))", [])
    for sql in ("INSERT INTO j VALUES (1, json_build_object('x', 1), json_build_object('x', 1), "
                "json_build_object('x', 1), json_build_array())",
                "INSERT INTO j (id, a) VALUES (2, '{\"n\": 2, \"tags\": [\"p\", \"q\"]}')",
                "INSERT INTO j (id, c) VALUES (3, '{\"z\": 3}'::jsonb)",
                "INSERT INTO j (id, a) VALUES (4, to_json('s'::text))",
                "UPDATE j SET b = a WHERE id = 2",
                "INSERT INTO j (id, b) SELECT 5, c FROM j WHERE id = 3"):
        case(db, sql, [])
    case(db, "SELECT id, a, b, c, d FROM j ORDER BY id",
         [(1, '{"x" : 1}', '{"x": 1}', '{"x" : 1}', "[]"),
          (2, '{"n": 2, "tags": ["p", "q"]}', '{"n": 2, "tags": ["p", "q"]}', None, None),
          (3, None, None, '{"z": 3}', None), (4, '"s"', None, None, None), (5, None, '{"z": 3}', None, None)])
    case(db, "INSERT INTO j (id, d) VALUES (6, json_build_object('x', 1))", "VARCHAR character limit exceeded")
    case(db, "INSERT INTO j (id, b) VALUES (7, CAST('not json' AS text))", "invalid input syntax for type json")
    case(db, "SELECT CAST('{\"b\":1, \"a\": [1,2]}' AS json), '{\"a\":1}'::json, json '[1, 2]', "
             "CAST(jsonb_build_object('k', 2) AS json), CAST(NULL AS json)",
         [('{"b":1, "a": [1,2]}', '{"a":1}', '[1, 2]', '{"k": 2}', None)])
    case(db, "SELECT 'nope'::json", "invalid input syntax for type json")
    case(db, "SELECT a->>'n', a->'tags', a#>>'{tags,1}', json_typeof(a->'tags'), json_array_length(a->'tags'), "
             "json_extract_path_text(a, 'n') FROM j WHERE id = 2", [("2", '["p", "q"]', "q", "array", 2, "2")])
    case(db, "SELECT key, value FROM j, json_each(j.a) WHERE id = 2 ORDER BY key",
         [("n", "2"), ("tags", '["p", "q"]')])
    case(db, "SELECT json_array_elements_text(a->'tags') FROM j WHERE id = 2", [("p",), ("q",)])
    case(db, "CREATE FUNCTION doc(n int) RETURNS json RETURN json_build_object('n', n)", [])
    case(db, "CREATE FUNCTION doc2(n int) RETURNS json LANGUAGE plpgsql AS $$ DECLARE v json; BEGIN "
             "v := json_build_object('m', n); RETURN v; END $$", [])
    case(db, "SELECT doc(3), doc(4)->>'n', doc2(5)", [('{"n" : 3}', "4", '{"m" : 5}')])
    case(db, "SELECT b = c FROM j WHERE id = 1", "comparison operands have different types")
    db.close()


def migrations(dsadb):
    """DDL as migration tools write it for PostgreSQL: constraints added
    NOT VALID and validated later, ALTER COLUMN ... TYPE ... USING casts,
    DROP INDEX CONCURRENTLY and UNIQUE indexes NULLS NOT DISTINCT."""
    db = dsadb.connect()
    for sql in ("CREATE TABLE parents (id int PRIMARY KEY)",
                "CREATE TABLE kids (id int, parent_id int, code varchar(10))",
                "INSERT INTO parents VALUES (1), (2)",
                "INSERT INTO kids VALUES (1, 1, '10'), (2, 2, '20')",
                "ALTER TABLE kids ADD CONSTRAINT kids_parent_fk FOREIGN KEY (parent_id) REFERENCES parents (id) "
                "NOT VALID",
                "ALTER TABLE kids VALIDATE CONSTRAINT kids_parent_fk",
                "ALTER TABLE kids ADD CONSTRAINT kids_id_positive CHECK (id > 0) NOT VALID",
                "ALTER TABLE kids VALIDATE CONSTRAINT kids_id_positive",
                'ALTER TABLE "kids" ALTER COLUMN "code" TYPE integer USING "code"::integer',
                "ALTER TABLE kids ALTER COLUMN code TYPE bigint USING CAST(code AS bigint)",
                "ALTER TABLE kids ALTER COLUMN code SET DATA TYPE numeric(10,2) USING (code)",
                "CREATE INDEX CONCURRENTLY kids_code ON kids (code)",
                "DROP INDEX CONCURRENTLY kids_code",
                "DROP INDEX CONCURRENTLY IF EXISTS kids_code",
                "CREATE UNIQUE INDEX kids_parent_once ON kids (parent_id) NULLS NOT DISTINCT"):
        case(db, sql, [])
    case(db, "SELECT id, code FROM kids ORDER BY id", [(1, decimal.Decimal("10.00")), (2, decimal.Decimal("20.00"))])
    case(db, "INSERT INTO kids VALUES (3, 9, 1)", 'violates foreign key constraint "kids_parent_fk"')
    case(db, "INSERT INTO kids VALUES (-1, NULL, 1)", "violates check constraint")
    case(db, "INSERT INTO kids VALUES (3, NULL, 1)", [])
    case(db, "INSERT INTO kids VALUES (4, NULL, 1)", "duplicate key")
    case(db, "ALTER TABLE kids VALIDATE CONSTRAINT nothing_here", "constraint does not exist")
    case(db, "ALTER TABLE kids ADD CONSTRAINT kids_unique UNIQUE (id) NOT VALID",
         "only CHECK and FOREIGN KEY constraints can be marked NOT VALID")
    case(db, "ALTER TABLE kids ALTER COLUMN code TYPE integer USING code + 1", "USING takes the column")
    case(db, "SELECT indexdef FROM pg_indexes WHERE indexname = 'kids_parent_once'",
         [("CREATE UNIQUE INDEX kids_parent_once ON kids USING btree (parent_id) NULLS NOT DISTINCT",)])
    case(db, "CREATE INDEX kids_plain ON kids (code) NULLS NOT DISTINCT", "needs a UNIQUE index")
    db.close()


def structure_sample(dsadb, cli, work):
    """tests/pg_structure_sample.sql, a schema as pg_dump --schema-only
    writes it (Rails' db/structure.sql), through the command line tool:
    extensions' comments and schema-qualified functions, operator classes
    and the citext type, CREATE INDEX ... ON ONLY and COPY FROM stdin."""
    here = os.path.dirname(os.path.abspath(__file__))
    snap = os.path.join(work, "structure.db")
    env = dict(os.environ, TZ="UTC")
    with open(os.path.join(here, "pg_structure_sample.sql"), "rb") as f:
        done = subprocess.run([cli, "--save", snap], stdin=f, capture_output=True, env=env)
    assert done.returncode == 0, done.stderr.decode(errors="replace")
    db = dsadb.connect(load=snap)
    case(db, "SELECT version FROM schema_migrations ORDER BY 1",
         [("20240101000000",), ("20240102000000",), ("20240103000000",)])
    # citext: text compared without case, its unique key too (the refused
    # row took identity 3, as in PostgreSQL).
    case(db, "SELECT id, full_name FROM app.users WHERE email = 'ANN@example.COM'", [(1, "Dr. ann")])
    case(db, "INSERT INTO app.users (email, name) VALUES ('BOB@Example.com', 'bo')", "duplicate key")
    case(db, "INSERT INTO app.users (email, name) VALUES ('cy@example.com', 'cy')", [])
    case(db, "SELECT id, email, full_name FROM app.users ORDER BY email",
         [(1, "Ann@Example.com", "Dr. ann"), (2, "bob@example.com", None), (4, "cy@example.com", "Dr. cy")])
    case(db, "SELECT n FROM app.user_counts", [(2,)])
    case(db, "SELECT data_type, collation_name FROM information_schema.columns WHERE table_schema = 'app' "
             "AND table_name = 'users' AND column_name = 'email'", [("text", "NOCASE")])
    case(db, "SELECT CAST('Abc' AS citext), 'x'::public.citext", [("Abc", "x")])
    # Sequences go on from their setval; defaults, triggers, keys work.
    case(db, "INSERT INTO public.accounts (username, email, created_at, updated_at) "
             "VALUES ('ann', 'a@x', '2024-01-01', '2024-01-01')", [])
    case(db, "SELECT id, status, settings, tags, score FROM accounts",
         [(1, "active", "{}", [], decimal.Decimal("0.00"))])
    case(db, "UPDATE accounts SET score = 5", [])
    case(db, "SELECT updated_at > created_at FROM accounts", [(True,)])
    case(db, "UPDATE accounts SET score = -1", "violates check constraint")
    case(db, "INSERT INTO posts (account_id, title, created_at, updated_at) VALUES (1, 'hi', now(), now())", [])
    case(db, "SELECT id, length(uuid), published FROM posts", [(1, 36, False)])
    case(db, "INSERT INTO posts (account_id, title, created_at, updated_at) VALUES (9, 'no', now(), now())",
         "violates foreign key")
    case(db, "DELETE FROM accounts", [])
    case(db, "SELECT count(*) FROM posts", [(0,)])
    case(db, "SELECT obj_description('public.account_status'::regtype, 'pg_type')", [("where an account stands",)])
    case(db, "INSERT INTO app.events VALUES (1, 1, '2024-05-01', '{}')", [])
    case(db, "SELECT id FROM app.events_2024", [(1,)])
    case(db, "SELECT length(public.gen_random_uuid()), length(public.uuid_generate_v4())", [(36, 36)])
    # A function of the schema named as a built-in one stays the schema's.
    case(db, "CREATE FUNCTION public.shout(t text) RETURNS text RETURN upper(t) || '!'", [])
    case(db, "SELECT public.shout('hi')", [("HI!",)])
    case(db, "COMMENT ON EXTENSION nothing IS 'x'", [])
    case(db, "COMMENT ON CONSTRAINT accounts_pkey ON accounts IS NULL", [])
    case(db, "SELECT has_schema_privilege('anyone', 'app', 'USAGE'), has_table_privilege('anyone', "
             "'app.active_users', 'SELECT'), has_table_privilege('anyone', 'app.users', 'SELECT')",
         [(True, True, False)])
    case(db, "SELECT defaclobjtype, defaclacl FROM pg_default_acl", [("r", ["=r/postgres"])])
    case(db, "CREATE INDEX users_name ON ONLY app.users (name)", [])
    case(db, "CREATE TABLE only (x int)", [])
    case(db, "CREATE INDEX only_x ON only (x)", [])
    db.close()


def contrib_functions(dsadb):
    """Functions of PostgreSQL's contrib modules, built in: pg_trgm
    (similarity, word_similarity, strict_word_similarity, show_trgm, % and
    <-> on text, set_limit), unaccent, fuzzystrmatch (levenshtein, soundex,
    difference), pgcrypto (digest, hmac, gen_random_bytes) and uuid-ossp,
    with the values PostgreSQL's documentation and the RFCs give."""
    db = dsadb.connect()
    case(db, "SELECT show_trgm('cat'), show_trgm('Hello, World!')",
         [(["  c", " ca", "at ", "cat"], ["  h", "  w", " he", " wo", "ell", "hel", "ld ", "llo", "lo ", "orl", "rld",
                                          "wor"])])
    case(db, "SELECT round(similarity('word', 'words')::numeric, 6), "
             "round(similarity('word', 'two words')::numeric, 6), "
             "round(word_similarity('word', 'two words')::numeric, 6), "
             "round(strict_word_similarity('word', 'two words')::numeric, 6), similarity('', 'x')",
         [(decimal.Decimal("0.571429"), decimal.Decimal("0.363636"), decimal.Decimal("0.800000"),
           decimal.Decimal("0.571429"), 0.0)])
    case(db, "SELECT 'word' % 'words', 'word' % 'two words', round(('abc' <-> 'abd')::numeric, 6), "
             "'[1,2]' <-> '[2,2]'", [(True, True, decimal.Decimal("0.666667"), 1.0)])
    case(db, "SELECT round(show_limit()::numeric, 2), set_limit(0.6) > 0.5, 'word' % 'words', "
             "current_setting('pg_trgm.similarity_threshold')", [(decimal.Decimal("0.30"), True, False, "0.6")])
    case(db, "SELECT set_limit(2)", "invalid value")
    case(db, "SELECT set_limit(0.3)", [(0.30000001192092896,)])
    case(db, "CREATE TABLE people (name text)", [])
    case(db, "INSERT INTO people VALUES ('john'), ('jon'), ('joan'), ('mary')", [])
    case(db, "CREATE INDEX people_trgm ON people USING gin (name public.gin_trgm_ops)", [])
    case(db, "SELECT name FROM people WHERE name % 'jon' ORDER BY name <-> 'jon', name", [("jon",)])
    case(db, "SELECT name FROM people ORDER BY name <-> 'jon', name LIMIT 2", [("jon",), ("joan",)])
    case(db, "SELECT unaccent('Hôtel crème brûlée'), unaccent('unaccent', 'Æsir straße Łódź œuvre'), "
             "unaccent('ﬁnal “quoted” – dash')", [("Hotel creme brulee", "AEsir strasse Lodz oeuvre",
                                                     'final "quoted" - dash')])
    case(db, "SELECT unaccent('nothing', 'x')", "dictionary does not exist")
    case(db, "SELECT levenshtein('kitten', 'sitting'), levenshtein('kitten', 'sitting', 1, 1, 2), "
             "levenshtein_less_equal('kitten', 'sitting', 2), levenshtein('ñu', 'nu')", [(3, 5, 3, 1)])
    case(db, "SELECT levenshtein(repeat('a', 256), 'a')", "maximum length of 255 characters")
    case(db, "SELECT soundex('Robert'), soundex('Rupert'), soundex('Tymczak'), soundex('Pfister'), "
             "soundex('Ashcraft'), difference('Robert', 'Rupert'), difference('Ann', 'Andrew'), soundex('')",
         [("R163", "R163", "T522", "P236", "A226", 4, 2, "")])
    case(db, "SELECT encode(digest('abc', 'md5'), 'hex'), encode(digest('abc', 'sha1'), 'hex'), "
             "encode(digest('abc', 'SHA224'), 'hex'), encode(digest(CAST('abc' AS bytea), 'sha256'), 'hex')",
         [("900150983cd24fb0d6963f7d28e17f72", "a9993e364706816aba3e25717850c26c9cd0d89d",
           "23097d223405d8228642a477bda255b32aadbce4bda0b3f7e36c9da7",
           "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad")])
    case(db, "SELECT encode(digest('abc', 'sha384'), 'hex'), encode(digest('abc', 'sha512'), 'hex')",
         [("cb00753f45a35e8bb5a03d699ac65007272c32ab0eded1631a8b605a43ff5bed8086072ba1e7cc2358baeca134c825a7",
           "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a2192992a274fc1a836ba3c23a3feebbd"
           "454d4423643ce80e2a9ac94fa54ca49f")])
    case(db, "SELECT digest('abc', 'sha3')", 'Cannot use "sha3": No such hash algorithm')
    case(db, "SELECT encode(hmac('what do ya want for nothing?', 'Jefe', 'sha256'), 'hex'), "
             "encode(hmac('what do ya want for nothing?', 'Jefe', 'md5'), 'hex')",
         [("5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843", "750c783e6ab0b503eaa86e310a5db738")])
    case(db, "SELECT length(gen_random_bytes(16)), gen_random_bytes(4) <> gen_random_bytes(4)", [(16, True)])
    case(db, "SELECT gen_random_bytes(0)", "Length not in range")
    case(db, "SELECT uuid_generate_v5(uuid_ns_dns(), 'www.example.com'), "
             "uuid_generate_v3(uuid_ns_dns(), 'www.example.com'), uuid_nil(), uuid_ns_url(), uuid_ns_oid(), "
             "uuid_ns_x500()", [("2ed6657d-e927-568b-95e1-2665a8aea6a2", "5df41881-3aed-3515-88a7-2f4a814cf09e",
                                 "00000000-0000-0000-0000-000000000000", "6ba7b811-9dad-11d1-80b4-00c04fd430c8",
                                 "6ba7b812-9dad-11d1-80b4-00c04fd430c8", "6ba7b814-9dad-11d1-80b4-00c04fd430c8")])
    case(db, "SELECT uuid_generate_v1() <> uuid_generate_v1(), substr(uuid_generate_v1mc(), 15, 1), "
             "substr(uuid_generate_v1(), 20, 1) IN ('8', '9', 'a', 'b')", [(True, "1", True)])
    case(db, "SELECT uuid_generate_v5('not a uuid', 'x')", "invalid input syntax for type uuid")
    # Time-ordered UUIDs as column defaults, per row, kept by the dump.
    case(db, "CREATE TABLE ids (id int, u uuid DEFAULT public.uuid_generate_v1mc(), plain text "
             "GENERATED ALWAYS AS (unaccent(name)) STORED, name text)", [])
    case(db, "INSERT INTO ids (id, name) VALUES (1, 'Crème'), (2, 'Brûlée')", [])
    case(db, "SELECT count(DISTINCT u), min(substr(u, 15, 1)), max(plain) FROM ids", [(2, "1", "Creme")])
    case(db, "SELECT column_default FROM information_schema.columns WHERE table_name = 'ids' AND column_name = 'u'",
         [("UUID_GENERATE_V1MC()",)])
    case(db, "CREATE TABLE bad (n text CHECK (n <> CAST(gen_random_bytes(1) AS text)))", "random value")
    case(db, "SELECT similarity(NULL, 'a'), unaccent(NULL), levenshtein(NULL, 'a'), digest(NULL, 'md5')",
         [(None, None, None, None)])
    # Called through the schema an extension was made in, as hosted
    # PostgreSQL keeps them in extensions: the built-in function, unless
    # the schema has its own.
    case(db, "CREATE SCHEMA extensions", [])
    case(db, "SELECT extensions.similarity('a', 'a'), length(extensions.uuid_generate_v4())", [(1.0, 36)])
    case(db, "CREATE TABLE keyed (id uuid DEFAULT extensions.uuid_generate_v4() PRIMARY KEY)", [])
    case(db, "CREATE FUNCTION extensions.mine(t text) RETURNS text RETURN 'mine ' || t", [])
    case(db, "SELECT extensions.mine('x'), extensions.soundex('Robert')", [("mine x", "R163")])
    case(db, "SELECT extensions.nothing_here()", "unknown SQL function")
    db.close()


def network_addresses(dsadb):
    """PostgreSQL's inet, cidr, macaddr and macaddr8, kept as their text:
    the casts read and write them as PostgreSQL does (its documentation's
    cidr input table), the functions and the <<, <<=, >>, >>= and &&
    operators read the text, and a Devise users table works."""
    db = dsadb.connect()
    for text, out in (("192.168.100.128/25", "192.168.100.128/25"), ("192.168/24", "192.168.0.0/24"),
                      ("192.168/25", "192.168.0.0/25"), ("192.168.1", "192.168.1.0/24"),
                      ("192.168", "192.168.0.0/24"), ("128.1", "128.1.0.0/16"), ("128", "128.0.0.0/16"),
                      ("128.1.2", "128.1.2.0/24"), ("10.1.2", "10.1.2.0/24"), ("10.1", "10.1.0.0/16"),
                      ("10", "10.0.0.0/8"), ("10.1.2.3/32", "10.1.2.3/32"),
                      ("2001:4f8:3:ba::/64", "2001:4f8:3:ba::/64"),
                      ("2001:4f8:3:ba:2e0:81ff:fe22:d1f1/128", "2001:4f8:3:ba:2e0:81ff:fe22:d1f1/128"),
                      ("::ffff:1.2.3.0/120", "::ffff:1.2.3.0/120"), ("::ffff:1.2.3.0/128", "::ffff:1.2.3.0/128")):
        case(db, "SELECT CAST('%s' AS cidr)" % text, [(out,)])
    case(db, "SELECT '10.1.2.3/8'::cidr", "invalid cidr value")
    case(db, "SELECT '192.168.1.5'::inet, '192.168.1.5/24'::inet, '192.168.1.5/32'::inet, '10.1/16'::inet, "
             "'::1'::inet, '2001:DB8::1/64'::inet, '2001:db8:0:0:1:0:0:1'::inet, inet '::ffff:1.2.3.4'",
         [("192.168.1.5", "192.168.1.5/24", "192.168.1.5", "10.1.0.0/16", "::1", "2001:db8::1/64",
           "2001:db8::1:0:0:1", "::ffff:1.2.3.4")])
    for bad in ("bad", "1.2.3.4/33", "10.1", "10.1/24", "1:2:3:4:5:6:7:8:9", "1::2::3"):
        case(db, "SELECT CAST('%s' AS inet)" % bad, "invalid input syntax for type inet")
    case(db, "SELECT host('192.168.1.5/24'), masklen('192.168.1.5/24'), family('::1'), network('192.168.1.5/24'), "
             "broadcast('192.168.1.5/24'), netmask('192.168.1.5/24'), hostmask('192.168.1.5/24')",
         [("192.168.1.5", 24, 6, "192.168.1.0/24", "192.168.1.255/24", "255.255.255.0", "0.0.0.255")])
    case(db, "SELECT set_masklen('192.168.1.5/24', 16), inet_same_family('1.2.3.4', '::1'), "
             "inet_merge('192.168.1.5/24', '192.168.2.5/24'), netmask('::1/64'), abbrev('10.1.0.0/16'::inet)",
         [("192.168.1.5/16", False, "192.168.0.0/22", "ffff:ffff:ffff:ffff::", "10.1.0.0/16")])
    case(db, "SELECT '192.168.1.5' << '192.168.1.0/24', '192.168.1.0/24' << '192.168.1.0/24', "
             "'192.168.1.0/24' <<= '192.168.1.0/24', '192.168.1.0/24' >> '192.168.1.5', "
             "'192.168.1.0/24' >>= '192.168.1.0/24', '192.168.1.0/24' && '192.168.1.80/28', "
             "'10.0.0.0/8' && '192.168.0.0/16', 1 << 3, 16 >> 2",
         [(True, False, True, True, True, True, False, 8, 4)])
    case(db, "SELECT '08:00:2b:01:02:03'::macaddr, '08-00-2B-01-02-03'::macaddr, '0800.2b01.0203'::macaddr, "
             "'08002b010203'::macaddr, '08:00:2b:01:02:03'::macaddr8",
         [("08:00:2b:01:02:03",) * 4 + ("08:00:2b:ff:fe:01:02:03",)])
    case(db, "SELECT '08:00:2b'::macaddr", "invalid input syntax for type macaddr")
    # A Devise users table: its trackable columns are inet.
    case(db, "CREATE TABLE users (id bigint PRIMARY KEY, email character varying DEFAULT ''::character varying "
             "NOT NULL, sign_in_count integer DEFAULT 0 NOT NULL, current_sign_in_ip inet, last_sign_in_ip inet, "
             "allowed cidr DEFAULT '10.0.0.0/8'::cidr)", [])
    case(db, "INSERT INTO users (id, current_sign_in_ip, last_sign_in_ip) VALUES (1, '127.0.0.1', '10.1.2.3')", [])
    case(db, "SELECT id, current_sign_in_ip, allowed FROM users WHERE last_sign_in_ip << allowed",
         [(1, "127.0.0.1", "10.0.0.0/8")])
    case(db, "SELECT host(current_sign_in_ip), family(last_sign_in_ip) FROM users", [("127.0.0.1", 4)])
    db.close()


FILMS = """{ "favorites" : [
   { "kind" : "comedy", "films" : [
     { "title" : "Bananas", "director" : "Woody Allen"},
     { "title" : "The Dinner Game", "director" : "Francis Veber" } ] },
   { "kind" : "horror", "films" : [ { "title" : "Psycho", "director" : "Alfred Hitchcock" } ] },
   { "kind" : "thriller", "films" : [ { "title" : "Vertigo", "director" : "Alfred Hitchcock" } ] },
   { "kind" : "drama", "films" : [ { "title" : "Yojimbo", "director" : "Akira Kurosawa" } ] }
  ] }"""

SHELF = """{"favorites": [{"movies": [{"name": "One", "director": "John Doe"}, {"name": "Two", "director": "Don Joe"}],
  "books": [{"name": "Mystery", "authors": [{"name": "Brown Dan"}]},
            {"name": "Wonder", "authors": [{"name": "Jun Murakami"}, {"name":"Craig Doe"}]}]}]}"""


def json_table(dsadb):
    """JSON_TABLE as PostgreSQL 17 has it: its documentation's examples and
    their tables, then each column's reading (JSON_VALUE's, JSON_QUERY's,
    JSON_EXISTS's) with its ON EMPTY and ON ERROR, nested and sibling
    paths, PASSING, parameters, LATERAL over a table, and JSON_TABLE in
    UPDATE, DELETE, MERGE, INSERT ... SELECT and a view."""
    db = dsadb.connect()
    case(db, "CREATE TABLE my_films (js jsonb)", [])
    case(db, "INSERT INTO my_films VALUES (?)", [], (FILMS,))
    case(db, "SELECT jt.* FROM my_films, JSON_TABLE (js, '$.favorites[*]' COLUMNS (id FOR ORDINALITY, "
             "kind text PATH '$.kind', title text PATH '$.films[*].title' WITH WRAPPER, "
             "director text PATH '$.films[*].director' WITH WRAPPER)) AS jt",
         [(1, "comedy", '["Bananas", "The Dinner Game"]', '["Woody Allen", "Francis Veber"]'),
          (2, "horror", '["Psycho"]', '["Alfred Hitchcock"]'), (3, "thriller", '["Vertigo"]', '["Alfred Hitchcock"]'),
          (4, "drama", '["Yojimbo"]', '["Akira Kurosawa"]')])
    case(db, "SELECT jt.* FROM my_films, JSON_TABLE (js, '$.favorites[*] ? (@.films[*].director == $filter)' "
             "PASSING 'Alfred Hitchcock' AS filter COLUMNS (id FOR ORDINALITY, kind text PATH '$.kind', "
             "title text FORMAT JSON PATH '$.films[*].title' OMIT QUOTES, "
             "director text PATH '$.films[*].director' KEEP QUOTES)) AS jt",
         [(1, "horror", "Psycho", '"Alfred Hitchcock"'), (2, "thriller", "Vertigo", '"Alfred Hitchcock"')])
    case(db, "SELECT jt.* FROM my_films, JSON_TABLE (js, '$.favorites[*] ? (@.films[*].director == $filter)' "
             "PASSING 'Alfred Hitchcock' AS filter COLUMNS (id FOR ORDINALITY, kind text PATH '$.kind', "
             "NESTED PATH '$.films[*]' COLUMNS (title text FORMAT JSON PATH '$.title' OMIT QUOTES, "
             "director text PATH '$.director' KEEP QUOTES))) AS jt",
         [(1, "horror", "Psycho", '"Alfred Hitchcock"'), (2, "thriller", "Vertigo", '"Alfred Hitchcock"')])
    case(db, "SELECT jt.* FROM my_films, JSON_TABLE (js, '$.favorites[*]' COLUMNS (id FOR ORDINALITY, "
             "kind text PATH '$.kind', NESTED PATH '$.films[*]' COLUMNS (title text FORMAT JSON PATH '$.title' "
             "OMIT QUOTES, director text PATH '$.director' KEEP QUOTES))) AS jt",
         [(1, "comedy", "Bananas", '"Woody Allen"'), (1, "comedy", "The Dinner Game", '"Francis Veber"'),
          (2, "horror", "Psycho", '"Alfred Hitchcock"'), (3, "thriller", "Vertigo", '"Alfred Hitchcock"'),
          (4, "drama", "Yojimbo", '"Akira Kurosawa"')])
    case(db, "SELECT * FROM JSON_TABLE (CAST(? AS json), '$.favorites[*]' COLUMNS (user_id FOR ORDINALITY, "
             "NESTED '$.movies[*]' COLUMNS (movie_id FOR ORDINALITY, mname text PATH '$.name', director text), "
             "NESTED '$.books[*]' COLUMNS (book_id FOR ORDINALITY, bname text PATH '$.name', "
             "NESTED '$.authors[*]' COLUMNS (author_id FOR ORDINALITY, author_name text PATH '$.name'))))",
         [(1, 1, "One", "John Doe", None, None, None, None), (1, 2, "Two", "Don Joe", None, None, None, None),
          (1, None, None, None, 1, "Mystery", 1, "Brown Dan"), (1, None, None, None, 2, "Wonder", 1, "Jun Murakami"),
          (1, None, None, None, 2, "Wonder", 2, "Craig Doe")], (SHELF,))
    # JSON_VALUE's reading: one scalar, its text cast; ON EMPTY and ON ERROR.
    one = "SELECT * FROM JSON_TABLE('%s', '$' COLUMNS (%s))"
    case(db, one % ('{"a": "x"}', "a int PATH '$.a' DEFAULT -1 ON ERROR, b int PATH '$.b' DEFAULT -2 ON EMPTY, "
                    "c int PATH '$.c' DEFAULT -3 ON EMPTY DEFAULT -4 ON ERROR, "
                    "d text PATH 'strict $.d' DEFAULT 'e' ON EMPTY DEFAULT 'f' ON ERROR, e text PATH '$.zz'"),
         [(-1, -2, -3, "f", None)])
    case(db, one % ('{"a": "x"}', "b int PATH '$.b' ERROR ON EMPTY"), [(None,)])
    case(db, one % ('{"a": "x"}', "b int PATH '$.b' ERROR ON EMPTY DEFAULT 3 ON ERROR"), [(3,)])
    case(db, one % ('{"a": "x"}', "b int PATH '$.b' ERROR ON EMPTY ERROR ON ERROR"),
         'no SQL/JSON item found for specified path of column "b"')
    case(db, one % ('{"a": "x"}', "a int PATH '$.a' ERROR ON ERROR"), "numeric")
    case(db, one % ('{"a": [1, 2]}', "a int PATH '$.a[*]', b int PATH '$.a[1]'"), [(None, 2)])
    case(db, one % ('{"a": [1, 2]}', "a int PATH '$.a[*]' ERROR ON ERROR"),
         'JSON path expression for column "a" should return single scalar item')
    case(db, one % ('{"a": {"b": 1}}', "a text PATH '$.a' ERROR ON ERROR"),
         'JSON path expression for column "a" should return single scalar item')
    case(db, one % ('{"a": null, "b": true, "c": "2024-01-02", "d": 2.5}',
                    "a int, b boolean, c date, ct text PATH '$.c', bt text PATH '$.b', d numeric(4,2), "
                    "s text PATH '$.c.size()', ab text PATH '$.a.type()'"),
         [(None, True, "2024-01-02", "2024-01-02", "true", decimal.Decimal("2.50"), "1", "null")])
    # JSON_QUERY's: FORMAT JSON, a wrapper, quotes, a json or jsonb type.
    case(db, one % ('{"a": {"b": 1}, "s": "x"}', "a text PATH '$.a', aj jsonb PATH '$.a', at json PATH '$.a', "
                    "ax text FORMAT JSON PATH '$.a', s text FORMAT JSON PATH '$.s', so text PATH '$.s' OMIT QUOTES, "
                    "sk text PATH '$.s' KEEP QUOTES ON SCALAR STRING"),
         [(None, '{"b": 1}', '{"b": 1}', '{"b": 1}', '"x"', "x", '"x"')])
    case(db, one % ('{"a": [1, 2]}', "a jsonb PATH '$.a[*]', b jsonb PATH '$.a[*]' WITH WRAPPER, "
                    "c jsonb PATH '$.a' WITH CONDITIONAL WRAPPER, d jsonb PATH '$.a[0]' WITH CONDITIONAL WRAPPER, "
                    "e jsonb PATH '$.zz' EMPTY ARRAY ON EMPTY, f jsonb PATH '$.zz' EMPTY OBJECT ON EMPTY, "
                    "g text PATH '$.a[*]' WITH UNCONDITIONAL ARRAY WRAPPER, h int[] PATH '$.a'"),
         [(None, "[1, 2]", "[1, 2]", "[1]", "[]", "{}", "[1, 2]", [1, 2])])
    case(db, one % ('{"a": [1, 2]}', "a jsonb PATH '$.a[*]' ERROR ON ERROR"),
         'JSON path expression for column "a" should return single item without wrapper')
    # JSON_EXISTS's.
    case(db, one % ('{"x": 1}', "e1 int EXISTS PATH '$.x', e2 int EXISTS PATH '$.y', e3 text EXISTS PATH '$.x', "
                    "e4 boolean EXISTS PATH 'strict $.y' TRUE ON ERROR, "
                    "e5 boolean EXISTS PATH 'strict $.y' UNKNOWN ON ERROR, e6 boolean EXISTS PATH 'strict $.y'"),
         [(1, 0, "true", True, None, False)])
    case(db, one % ('{"x": 1}', "e boolean EXISTS PATH 'strict $.y' ERROR ON ERROR"), 'does not contain key "y"')
    # The row path's errors: none by default (EMPTY ON ERROR), or reported.
    case(db, "SELECT * FROM JSON_TABLE('[1, 2]', 'strict $.a' COLUMNS (a int PATH '$'))", [])
    case(db, "SELECT * FROM JSON_TABLE('[1, 2]', 'strict $.a' COLUMNS (a int PATH '$') EMPTY ARRAY ON ERROR)", [])
    case(db, "SELECT * FROM JSON_TABLE('[1, 2]', 'strict $.a' COLUMNS (a int PATH '$') ERROR ON ERROR)",
         "can only be applied to an object")
    case(db, "SELECT * FROM JSON_TABLE(NULL, '$[*]' COLUMNS (a int PATH '$'))", [])
    # Names: the alias's columns, JSON_TABLE's own name, duplicates, nested.
    case(db, "SELECT * FROM JSON_TABLE('[{\"a\":1},{\"a\":2}]', '$[*]' AS rows COLUMNS (a int)) AS t(z)",
         [(1,), (2,)])
    case(db, "SELECT json_table.a, json_table.\"B\", nested FROM JSON_TABLE('[{\"a\":1}]', '$[*]' "
             "COLUMNS (a int, \"B\" text PATH '$.a', nested text PATH '$.a'))", [(1, "1", "1")])
    case(db, "SELECT * FROM JSON_TABLE('[]', '$[*]' COLUMNS (a int, a text))", "duplicate JSON_TABLE column name")
    case(db, "SELECT * FROM JSON_TABLE('[]', '$' COLUMNS (a text EMPTY ON EMPTY))", "invalid ON EMPTY behavior")
    case(db, "SELECT * FROM JSON_TABLE('[]', '$' COLUMNS (a text EXISTS NULL ON ERROR))", "invalid ON ERROR behavior")
    case(db, "SELECT * FROM JSON_TABLE('{\"a\": \"1\", \"b\": [1, 2]}', '$' COLUMNS (a int, "
             "NESTED PATH '$.b[*]' COLUMNS (b int PATH '$', n FOR ORDINALITY), NESTED PATH '$.c[*]' COLUMNS "
             "(c int PATH '$')))", [(1, 1, 1, None), (1, 2, 2, None)])
    # Parameters keep their places: the context, PASSING, a DEFAULT.
    case(db, "SELECT * FROM JSON_TABLE(?, '$[*] ? (@.a > $min)' PASSING ? AS min COLUMNS (a int, "
             "b int PATH '$.b' DEFAULT ? ON EMPTY))", [(2, 7), (3, 9)], ('[{"a":1},{"a":2},{"a":3,"b":9}]', 1, 7))
    # Over a table's rows, as LATERAL reads them.
    case(db, "CREATE TABLE orders (id int, doc jsonb)", [])
    case(db, "INSERT INTO orders VALUES (1, '{\"customer\": \"ann\", \"items\": [{\"sku\": \"a\", "
             "\"qty\": 2, \"price\": \"1.50\"}, {\"sku\": \"b\", \"qty\": \"x\"}]}'), "
             "(2, '{\"customer\": \"bob\", \"items\": []}'), (3, NULL), "
             "(4, '{\"customer\": \"cy\", \"items\": [{\"sku\": \"c\", \"qty\": 1, \"price\": null}]}')",
         [])
    case(db, "SELECT o.id, j.* FROM orders o, JSON_TABLE(o.doc, '$.items[*]' COLUMNS (n FOR ORDINALITY, sku text, "
             "qty int PATH '$.qty', price numeric(8,2) PATH '$.price')) AS j ORDER BY o.id, j.n",
         [(1, 1, "a", 2, decimal.Decimal("1.50")), (1, 2, "b", None, None), (4, 1, "c", 1, None)])
    case(db, "SELECT o.id, j.sku FROM orders o LEFT JOIN JSON_TABLE(o.doc, '$.items[*]' COLUMNS (sku text)) AS j "
             "ON TRUE ORDER BY o.id, j.sku", [(1, "a"), (1, "b"), (2, None), (3, None), (4, "c")])
    case(db, "SELECT o.id, j.* FROM orders o CROSS JOIN LATERAL JSON_TABLE(o.doc, '$' COLUMNS (customer text, "
             "n int PATH '$.items.size()', has_items boolean EXISTS PATH '$.items[0]')) j ORDER BY o.id",
         [(1, "ann", 2, True), (2, "bob", 0, False), (4, "cy", 1, True)])
    case(db, "SELECT (SELECT string_agg(sku, ',') FROM JSON_TABLE(o.doc, '$.items[*]' COLUMNS (sku text))) "
             "FROM orders o ORDER BY id", [("a,b",), (None,), (None,), ("c",)])
    case(db, "CREATE VIEW skus AS SELECT o.id, j.sku FROM orders o, JSON_TABLE(o.doc, '$.items[*]' "
             "COLUMNS (sku text)) j", [])
    case(db, "SELECT * FROM skus ORDER BY 1, 2", [(1, "a"), (1, "b"), (4, "c")])
    # In data changes.
    case(db, "CREATE TABLE items (sku text PRIMARY KEY, qty int, at timestamp)", [])
    case(db, "INSERT INTO items SELECT * FROM JSON_TABLE(?, '$[*]' COLUMNS (sku text, qty int, at timestamp))", [],
         ('[{"sku": "a", "qty": 1, "at": "2024-01-02 03:04:05"}, {"sku": "b", "qty": 2}]',))
    case(db, "UPDATE items SET qty = j.qty FROM JSON_TABLE('[{\"sku\": \"a\", \"qty\": 10}]', '$[*]' "
             "COLUMNS (sku text, qty int)) j WHERE items.sku = j.sku", [])
    case(db, "DELETE FROM items USING JSON_TABLE('[\"b\"]', '$[*]' COLUMNS (sku text PATH '$')) j "
             "WHERE items.sku = j.sku", [])
    case(db, "MERGE INTO items USING JSON_TABLE('[{\"sku\": \"a\", \"qty\": 7}, {\"sku\": \"c\", "
             "\"qty\": 3}]', '$[*]' COLUMNS (sku text, qty int)) j ON items.sku = j.sku WHEN MATCHED THEN "
             "UPDATE SET qty = j.qty WHEN NOT MATCHED THEN INSERT (sku, qty) VALUES (j.sku, j.qty)", [])
    case(db, "SELECT sku, qty, at FROM items ORDER BY sku", [("a", 7, "2024-01-02 03:04:05"), ("c", 3, None)])
    db.close()


def builtin_functions(dsadb):
    """PostgreSQL's built-in functions of builtins.c, with the values of
    PostgreSQL's documentation where it gives them: to_regclass and its
    kin, clock_timestamp, convert_from and convert_to, the byte and bit
    functions, uuidv7 and the uuid functions, a checked cast to uuid,
    unistr, to_bin and to_oct, pg_size_bytes, crc32c, ^@; and a function
    with a built-in function's name written with its schema."""
    db = dsadb.connect()
    case(db, "CREATE TABLE users (id int)", [])
    case(db, "CREATE SCHEMA app", [])
    case(db, "CREATE TABLE app.\"Orders\" (id int)", [])
    case(db, "SELECT to_regclass('users') IS NOT NULL, to_regclass('public.USERS') = 'users'::regclass, "
             "to_regclass('nope'), to_regclass('app.\"Orders\"') IS NOT NULL, to_regclass('app.orders'), "
             "to_regclass('pg_class'), to_regclass(NULL)", [(True, True, None, True, None, 1259, None)])
    case(db, "SELECT to_regtype('integer'), to_regtype('int4'), to_regtype('character varying(10)'), "
             "to_regtype('nope'), to_regnamespace('app') IS NOT NULL, to_regnamespace('nope'), to_regrole('nope'), "
             "to_regproc('pg_catalog.array_in'), to_regproc('nope')",
         [(23, 23, 1043, None, True, None, None, "array_in", None)])
    case(db, "SELECT clock_timestamp() >= CURRENT_TIMESTAMP, timeofday() LIKE '___ ___ __ __:__:__.______ ____ %'",
         [(True, True)])
    # Encodings: PostgreSQL's errors for bytes that are no such text.
    case(db, "SELECT convert_from('\\x4142c3a9'::bytea, 'UTF8'), convert_from('\\x41e9'::bytea, 'LATIN1'), "
             "convert_from('\\x80'::bytea, 'win-1252'), convert_to('Aé', 'LATIN1'), convert_to('A€', 'WIN1252'), "
             "convert_to('Aé', 'utf-8')", [("ABé", "Aé", "€", b"A\xe9", b"A\x80", b"A\xc3\xa9")])
    case(db, "SELECT convert_from('\\x41e9'::bytea, 'UTF8')", 'invalid byte sequence for encoding "UTF8": 0xe9')
    case(db, "SELECT convert_to('A€', 'LATIN1')",
         'character with byte sequence 0xe2 0x82 0xac in encoding "UTF8" has no equivalent in encoding "LATIN1"')
    case(db, "SELECT convert_from('\\x41'::bytea, 'KOI9')", 'invalid source encoding name "KOI9"')
    # The bytes and bits of PostgreSQL's documentation.
    case(db, "SELECT get_byte('\\x1234567890'::bytea, 4), set_byte('\\x1234567890'::bytea, 4, 64), "
             "get_bit('\\x1234567890'::bytea, 30), set_bit('\\x1234567890'::bytea, 30, 0), "
             "bit_count('\\x1234567890'::bytea), bit_count(7)",
         [(144, b"\x12\x34\x56\x78\x40", 1, b"\x12\x34\x56\x38\x90", 15, 3)])
    case(db, "SELECT get_byte('\\x12'::bytea, 1)", "index 1 out of valid range, 0..0")
    case(db, "SELECT set_bit('\\x12'::bytea, 0, 2)", "new bit must be 0 or 1")
    case(db, "SELECT encode(sha224('abc'), 'hex'), encode(sha384(''), 'hex'), length(sha512('abc'::bytea))",
         [("23097d223405d8228642a477bda255b32aadbce4bda0b3f7e36c9da7",
           "38b060a751ac96384cd9327eb1b1e36a21fdb71114be07434c0cc7bf63f6e1da274edebfe76f65fbd51ad2f14898b95b", 64)])
    case(db, "SELECT crc32c('abc'::bytea), crc32c('123456789'), crc32c('')", [(910901175, 3808858755, 0)])
    case(db, "SELECT uuid_send('a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11'), int2send(-2), int4send(258), "
             "int8send(CAST(-1 AS BIGINT))",
         [(bytes.fromhex("a0eebc999c0b4ef8bb6d6bb9bd380a11"), b"\xff\xfe", b"\x00\x00\x01\x02", b"\xff" * 8)])
    # UUIDs: version 7, each later than the one before; the extractions
    # of PostgreSQL's documentation and RFC 9562's version 1 example.
    case(db, "SELECT length(uuidv7()), substr(uuidv7(), 15, 1), uuid_extract_version(uuidv7()), "
             "uuid_extract_version(uuidv4()), uuid_extract_version('41db1265-8bc1-4ab3-992f-885799a4af1d'), "
             "uuid_extract_timestamp(uuidv7()) IS NOT NULL", [(36, "7", 7, 4, 4, True)])
    case(db, "SELECT count(DISTINCT u), bool_and(u < n) FROM (SELECT u, lead(u) OVER (ORDER BY g) AS n FROM "
             "(SELECT g, uuidv7() AS u FROM generate_series(1, 2000) AS s(g)) AS a) AS b", [(2000, True)])
    case(db, "SET TIME ZONE 'UTC'", [])
    case(db, "SELECT CAST(uuid_extract_timestamp('019535d9-3df7-79fb-b466-fa907fa17f9e') AS TEXT), "
             "CAST(uuid_extract_timestamp('C232AB00-9414-11EC-B3C8-9F6BDECED846') AS TEXT), "
             "uuid_extract_timestamp(gen_random_uuid())",
         [("2025-02-24 02:46:24.503+00:00", "2022-02-22 19:22:22+00:00", None)])
    case(db, "SELECT 'A0EEBC99-9C0B-4EF8-BB6D-6BB9BD380A11'::uuid, "
             "CAST('{a0eebc99-9c0b4ef8-bb6d6bb9-bd380a11}' AS uuid), CAST('a0eebc999c0b4ef8bb6d6bb9bd380a11' AS uuid)",
         [("a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11",) * 3])
    case(db, "SELECT 'a0eebc99-9c0b'::uuid", 'invalid input syntax for type uuid: "a0eebc99-9c0b"')
    case(db, "SELECT uuid_extract_version('nope')", 'invalid input syntax for type uuid: "nope"')
    # A function with a built-in name, written with its schema (an older
    # PostgreSQL's dump of its own uuidv7): the built-in one without it.
    case(db, "CREATE FUNCTION public.uuidv7() RETURNS uuid LANGUAGE sql AS $$ SELECT gen_random_uuid() $$", [])
    case(db, "SELECT substr(uuidv7(), 15, 1), substr(public.uuidv7(), 15, 1)", [("7", "4")])
    case(db, "CREATE FUNCTION clock_timestamp() RETURNS int RETURN 1", "a built-in function has this name")
    # The well-known uuid_generate_v7 of PL/pgSQL, before PostgreSQL 18.
    case(db, "CREATE FUNCTION uuid_generate_v7() RETURNS uuid AS $$ BEGIN RETURN encode(set_bit(set_bit("
             "overlay(uuid_send(gen_random_uuid()) placing substring(int8send(floor(extract(epoch from "
             "clock_timestamp()) * 1000)::bigint) from 3) from 1 for 6), 52, 1), 53, 1), 'hex')::uuid; END $$ "
             "LANGUAGE plpgsql VOLATILE", [])
    case(db, "SELECT substr(uuid_generate_v7(), 15, 1), uuid_extract_version(uuid_generate_v7()), "
             "abs(extract(epoch from uuid_extract_timestamp(uuid_generate_v7()) - clock_timestamp())) < 5",
         [("7", 7, True)])
    # Text, numbers, sizes.
    case(db, "SELECT unistr('d\\0061t\\+000061'), unistr('d\\u0061t\\U00000061'), unistr('\\\\ \\d83d\\de00')",
         [("data", "data", "\\ \U0001F600")])
    case(db, "SELECT unistr('\\xyz')", "invalid Unicode escape")
    case(db, "SELECT to_bin(2147483647), to_bin(-1234), to_oct(2147483647), to_oct(-1234), "
             "to_bin(CAST(-1 AS BIGINT)), to_oct(CAST(255 AS BIGINT))",
         [("1111111111111111111111111111111", "11111111111111111111101100101110", "17777777777", "37777775456",
           "1" * 64, "377")])
    case(db, "SELECT pg_size_bytes('1 kB'), pg_size_bytes('1.5 MB'), pg_size_bytes('100'), pg_size_bytes('1e3 bytes'), "
             "pg_size_bytes('-2 GB'), pg_size_bytes(' 1TB ')", [(1024, 1572864, 100, 1000, -2147483648, 1099511627776)])
    case(db, "SELECT pg_size_bytes('1 XB')", 'Invalid size unit: "XB"')
    case(db, "SELECT pg_size_bytes('abc')", 'invalid size: "abc"')
    case(db, "SELECT 'alphabet' ^@ 'alph', 'alphabet' ^@ 'bet', 2 ^ 3, CAST(date_subtract("
             "'2021-11-01 00:00:00+00'::timestamptz, '1 day'::interval) AS TEXT)",
         [(True, False, 8.0, "2021-10-31 00:00:00+00:00")])
    db.close()


def type_names(dsadb):
    """PostgreSQL's type names a schema writes: bool, serial2/4/8, oid, xid,
    name and bpchar(n), each as its cast reads it."""
    db = dsadb.connect()
    case(db, "CREATE TABLE tn (id serial8 PRIMARY KEY, f bool, o oid, x xid, n name, c bpchar(3))", [])
    case(db, "INSERT INTO tn (f, o, x, n, c) VALUES (true, 2147483647, 7, 'pg_class', 'ab')", [])
    case(db, "INSERT INTO tn (f, o, x, n, c) VALUES ('no', 1, 2, 'x', 'abc')", [])
    case(db, "SELECT id, f, o, x, n, c FROM tn ORDER BY id",
         [(1, True, 2147483647, 7, "pg_class", "ab "), (2, False, 1, 2, "x", "abc")])
    case(db, "CREATE TABLE tn4 (id serial4, v int)", [])
    case(db, "CREATE TABLE tn2 (id serial2, v int)", [])
    case(db, "INSERT INTO tn4 (v) VALUES (1), (2)", [])
    case(db, "INSERT INTO tn2 (v) VALUES (1)", [])
    case(db, "SELECT (SELECT max(id) FROM tn4), (SELECT max(id) FROM tn2)", [(2, 1)])
    case(db, "INSERT INTO tn (c) VALUES ('abcd')", "character limit exceeded")
    case(db, "SELECT CAST(f AS bool), o::oid, n::name FROM tn WHERE id = 1", [(True, 2147483647, "pg_class")])
    db.close()


def recursive_reads(dsadb):
    """WITH RECURSIVE as PostgreSQL reads it: its name inside a derived
    table or a WITH query of the recursive arm, rows a LIMIT asks for when
    the recursion has no end, and LATERAL items typed after those before
    them in a correlated subquery."""
    db = dsadb.connect()
    case(db, "CREATE TABLE i8 (q1 int8, q2 int8)", [])
    case(db, "INSERT INTO i8 VALUES (123, 456), (4567890123456789, 123)", [])
    case(db, "SELECT *, (SELECT r FROM (SELECT q1 AS q2) x, LATERAL (SELECT q2 AS r) y) FROM i8",
         [(123, 456, 123), (4567890123456789, 123, 4567890123456789)])
    case(db, "SELECT q1, (SELECT r + 1 FROM (SELECT q1 AS q2) x, LATERAL (SELECT q2 * 2 AS r) y, "
             "LATERAL (SELECT r AS s) z) FROM i8", [(123, 247), (4567890123456789, 9135780246913579)])
    case(db, "WITH RECURSIVE q(n) AS (SELECT 1 UNION ALL (SELECT n + 1 FROM (SELECT n FROM q) y WHERE n < 5)) "
             "SELECT * FROM q", [(1,), (2,), (3,), (4,), (5,)])
    case(db, "WITH RECURSIVE q(n) AS (SELECT 1 UNION ALL (WITH x AS (SELECT n FROM q) SELECT n + 1 FROM x "
             "WHERE n < 5)) SELECT sum(n) FROM q", [(15,)])
    case(db, "WITH RECURSIVE x(a) AS ((VALUES ('a'), ('b')) UNION ALL (WITH z AS NOT MATERIALIZED (SELECT * FROM x) "
             "SELECT z.a || z1.a AS a FROM z CROSS JOIN z AS z1 WHERE length(z.a || z1.a) < 5)) "
             "SELECT count(*), min(a), max(a) FROM x", [(22, "a", "bbbb")])
    case(db, "WITH RECURSIVE t(n) AS (VALUES (1) UNION ALL SELECT n + 1 FROM t) SELECT * FROM t LIMIT 4",
         [(1,), (2,), (3,), (4,)])
    case(db, "WITH RECURSIVE t(n) AS (VALUES (1) UNION ALL SELECT n + 1 FROM t) SELECT n FROM t WHERE n > 3 LIMIT 3",
         [(4,), (5,), (6,)])
    case(db, "WITH RECURSIVE t(n) AS (VALUES (1) UNION ALL SELECT n + 1 FROM t) SELECT n * 2 FROM t LIMIT 4 OFFSET 2",
         [(6,), (8,), (10,), (12,)])
    case(db, "WITH RECURSIVE t(n) AS (VALUES (1) UNION SELECT n % 3 + 1 FROM t) SELECT * FROM t LIMIT 10",
         [(1,), (2,), (3,)])
    case(db, "WITH RECURSIVE fib(a, b) AS (SELECT 0, 1 UNION ALL SELECT b, a + b FROM fib) SELECT a FROM fib LIMIT 8",
         [(0,), (1,), (1,), (2,), (3,), (5,), (8,), (13,)])
    case(db, "WITH RECURSIVE t(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM t) SELECT EXISTS (SELECT 1 FROM t "
             "WHERE n = 50)", [(True,)])
    case(db, "WITH RECURSIVE t(n) AS (VALUES (1) UNION ALL SELECT n + 1 FROM t) SELECT * FROM (SELECT * FROM t "
             "LIMIT 3) s", [(1,), (2,), (3,)])
    case(db, "WITH RECURSIVE t(n) AS (VALUES (1) UNION ALL SELECT n + 1 FROM t) SELECT * FROM t "
             "FETCH FIRST 2 ROWS ONLY", [(1,), (2,)])
    case(db, "WITH RECURSIVE t(n) AS (VALUES (1) UNION ALL SELECT n + 1 FROM t WHERE n < 5) SELECT * FROM t LIMIT 10",
         [(1,), (2,), (3,), (4,), (5,)])
    case(db, "CREATE TABLE dept (id int PRIMARY KEY, parent int, name text)", [])
    case(db, "INSERT INTO dept VALUES (0, NULL, 'ROOT'), (1, 0, 'A'), (2, 1, 'B'), (3, 2, 'C')", [])
    case(db, "WITH RECURSIVE q AS (SELECT * FROM dept UNION ALL (WITH x AS (SELECT * FROM q) SELECT * FROM x)) "
             "SELECT * FROM q LIMIT 6", [(0, None, "ROOT"), (1, 0, "A"), (2, 1, "B"), (3, 2, "C"), (0, None, "ROOT"),
                                         (1, 0, "A")])
    # Read twice, or wholly, the recursion runs to its end first.
    case(db, "WITH RECURSIVE t(n) AS (VALUES (1) UNION ALL SELECT n + 1 FROM t WHERE n < 6) "
             "SELECT (SELECT count(*) FROM t), n FROM t ORDER BY n DESC LIMIT 2", [(6, 6), (6, 5)])
    case(db, "WITH RECURSIVE t(n) AS (VALUES (1) UNION ALL SELECT n + 1 FROM t) SELECT * FROM t ORDER BY n LIMIT 2",
         "memory budget exceeded")
    db.close()


def computed_defaults(dsadb, work):
    """DEFAULT of any expression, computed for each row as PostgreSQL
    computes it: omitted columns, DEFAULT in VALUES, UPDATE SET, upserts
    and MERGE; ADD COLUMN, SET and DROP DEFAULT; what may not be read; the
    expressions kept across reopening. Each result PostgreSQL 17's."""
    db = dsadb.connect()
    case(db, "CREATE SEQUENCE xs", [])
    case(db, "CREATE TABLE xd (id int PRIMARY KEY, n bigint DEFAULT nextval('xs') * 10, t text DEFAULT 'v' || "
             "nextval('xs'), d date DEFAULT now(), e date DEFAULT CURRENT_DATE + 7, "
             "u text DEFAULT upper(current_user))", [])
    case(db, "INSERT INTO xd (id) VALUES (1), (2)", [])
    case(db, "INSERT INTO xd VALUES (3, DEFAULT, 'given', DEFAULT, DEFAULT, DEFAULT), "
             "(4, DEFAULT, DEFAULT, DEFAULT, DEFAULT, DEFAULT)", [])
    case(db, "SELECT id, n, t, d = current_date, e - current_date FROM xd ORDER BY id",
         [(1, 10, "v2", True, 7), (2, 30, "v4", True, 7), (3, 50, "given", True, 7), (4, 60, "v7", True, 7)])
    case(db, "UPDATE xd SET n = DEFAULT, t = DEFAULT WHERE id = 1", [])
    case(db, "INSERT INTO xd (id) VALUES (2) ON CONFLICT (id) DO UPDATE SET t = DEFAULT", [])
    case(db, "MERGE INTO xd USING (VALUES (5), (1)) AS s(k) ON xd.id = s.k WHEN NOT MATCHED THEN INSERT (id) "
             "VALUES (s.k) WHEN MATCHED THEN UPDATE SET n = DEFAULT", [])
    case(db, "MERGE INTO xd USING (VALUES (6)) AS s(k) ON xd.id = s.k WHEN NOT MATCHED THEN INSERT VALUES "
             "(s.k, DEFAULT, DEFAULT, DEFAULT, DEFAULT, DEFAULT)", [])
    case(db, "SELECT id, n, t FROM xd ORDER BY id", [(1, 150, "v9"), (2, 30, "v12"), (3, 50, "given"), (4, 60, "v7"),
                                                    (5, 130, "v14"), (6, 160, "v17")])
    # Existing rows take the value computed once; later rows, the new default.
    case(db, "ALTER TABLE xd ADD COLUMN w int DEFAULT length('abcd') * 2", [])
    case(db, "ALTER TABLE xd ALTER COLUMN w SET DEFAULT 1 + floor(random())::int", [])
    case(db, "INSERT INTO xd (id) VALUES (7)", [])
    case(db, "SELECT id, w FROM xd WHERE id IN (1, 7) ORDER BY id", [(1, 8), (7, 1)])
    case(db, "ALTER TABLE xd ALTER COLUMN t DROP DEFAULT", [])
    case(db, "INSERT INTO xd (id) VALUES (8)", [])
    case(db, "SELECT t IS NULL, u = upper(current_user) FROM xd WHERE id = 8", [(True, True)])
    case(db, "SELECT column_default FROM information_schema.columns WHERE table_name = 'xd' AND column_name = 'n'",
         [("nextval('xs') * 10",)])
    case(db, "CREATE TABLE xz (created_at timestamptz DEFAULT timezone('utc'::text, now()) NOT NULL, "
             "expires timestamptz DEFAULT now() + '30 days'::interval)", [])
    case(db, "INSERT INTO xz DEFAULT VALUES", [])
    case(db, "SELECT expires - now() > interval '29 days' FROM xz", [(True,)])
    case(db, "CREATE TABLE xe (a int DEFAULT (SELECT 1))", "cannot use subquery in DEFAULT expression")
    case(db, "CREATE TABLE xe (a int, b int DEFAULT a)", "cannot use column reference in DEFAULT expression")
    case(db, "CREATE TABLE xe (a int DEFAULT count(*))", "aggregate functions are not allowed in DEFAULT expressions")
    case(db, "CREATE TABLE xe (a int DEFAULT no_such_function(1))", "unknown SQL function")
    case(db, "CREATE TABLE xe (a int DEFAULT now() + interval '1 day')", "does not convert to the column's type")
    db.close()
    # Kept as written, through the log and a snapshot, and a dump read again.
    path = os.path.join(work, "expression_defaults")
    db = dsadb.connect(live=path)
    case(db, "CREATE SEQUENCE ys", [])
    case(db, "CREATE TABLE yd (id int DEFAULT ((nextval('ys') + 100)), a timestamptz DEFAULT now() + interval "
             "'1 day', g int GENERATED ALWAYS AS (id * 2) STORED, h text DEFAULT 'plain')", [])
    case(db, "INSERT INTO yd (h) VALUES ('one')", [])
    case(db, "ALTER TABLE yd ADD COLUMN b text DEFAULT 'b' || nextval('ys')", [])
    case(db, "ALTER TABLE yd ALTER COLUMN h SET DEFAULT 'h' || nextval('ys')", [])
    db.close()
    db = dsadb.connect(live=path)
    case(db, "INSERT INTO yd DEFAULT VALUES", [])
    case(db, "SELECT id, a > now(), g, h, b FROM yd ORDER BY id", [(101, True, 202, "one", "b2"),
                                                                  (103, True, 206, "h4", "b5")])
    shown = db.execute("SHOW CREATE TABLE yd")[0][1]
    check("\"id\" INTEGER DEFAULT (nextval('ys') + 100)" in shown, True, shown)
    db.close()
    db = dsadb.connect(live=path)
    case(db, "VACUUM", [])
    db.close()
    db = dsadb.connect(live=path)
    case(db, "INSERT INTO yd (id) VALUES (1)", [])
    case(db, "SELECT id, h, b FROM yd WHERE id = 1", [(1, "h6", "b7")])
    db.close()


def statement_forms(dsadb, work):
    """PostgreSQL's INSERT INTO t AS alias, read by ON CONFLICT's DO UPDATE
    and RETURNING; MERGE's INSERT DEFAULT VALUES; CREATE [OR REPLACE] TEMP
    VIEW and TEMP SEQUENCE, gone with the connection. Results PostgreSQL
    17's."""
    db = dsadb.connect()
    case(db, "CREATE TABLE ict (key int PRIMARY KEY, fruit text, n int DEFAULT 0)", [])
    case(db, "INSERT INTO ict AS i VALUES (1, 'apple', 0)", [])
    case(db, "INSERT INTO ict AS i VALUES (1, 'pear', 0) ON CONFLICT (key) DO UPDATE SET fruit = i.fruit || '+' "
             "|| excluded.fruit, n = i.n + 1", [])
    case(db, "INSERT INTO ict AS i (key, fruit) VALUES (1, 'kiwi') ON CONFLICT (key) DO UPDATE SET n = i.n + 10 "
             "WHERE i.n < 5 RETURNING i.key, i.n, i.fruit", [(1, 11, "apple+pear")])
    case(db, "INSERT INTO ict AS i VALUES (1, 'fig', 0) ON CONFLICT (key) DO UPDATE SET n = ict.n", "unknown")
    case(db, "CREATE TABLE md (k int, v text DEFAULT 'none', n int DEFAULT 5)", [])
    case(db, "MERGE INTO md USING (VALUES (1)) AS s(k) ON md.k = s.k WHEN NOT MATCHED THEN INSERT DEFAULT VALUES",
         [])
    case(db, "SELECT * FROM md", [(None, "none", 5)])
    # SELECT ... INTO a new table, as CREATE TABLE AS; ORDER BY ... USING; type 'literal'.
    case(db, "SELECT key, fruit INTO TABLE si1 FROM ict WHERE key = 1", [])
    case(db, "SELECT * FROM si1", [(1, "apple+pear")])
    case(db, "WITH x AS (SELECT key FROM ict) SELECT count(*) AS c INTO TEMP si2 FROM x", [])
    case(db, "SELECT * FROM si2", [(1,)])
    case(db, "SELECT k INTO si3 FROM (VALUES (1), (2)) AS v(k) UNION SELECT 7", [])
    case(db, "SELECT k FROM si3 ORDER BY k USING >", [(7,), (2,), (1,)])
    case(db, "SELECT char 'c' = char 'c', name 'n s' = name 'n s ', name 'abc' || 'd'", [(True, False, "abcd")])
    # A scalar function in FROM: a row of its value, named after the alias or the function.
    case(db, "CREATE FUNCTION sq(x int) RETURNS int LANGUAGE sql AS $$ SELECT x * x $$", [])
    case(db, "SELECT * FROM sq(4)", [(16,)])
    case(db, "SELECT s, s.s FROM sq(5) AS s", [(25, 25)])
    case(db, "SELECT t.v FROM sq(3) AS t(v)", [(9,)])
    case(db, "SELECT sq FROM sq(2)", [(4,)])
    case(db, "SELECT * FROM upper('abc')", [("ABC",)])
    case(db, "SELECT * FROM generate_series(1, 3) AS g, sq(g) AS q ORDER BY g", [(1, 1), (2, 4), (3, 9)])
    case(db, "SELECT g, q FROM generate_series(1, 2) AS g CROSS JOIN LATERAL sq(g + 1) AS q ORDER BY g",
         [(1, 4), (2, 9)])
    case(db, "SELECT * FROM sq(2) WITH ORDINALITY AS t(v, n)", [(4, 1)])
    case(db, "SELECT count(*) FROM now()", [(1,)])
    db.close()
    path = os.path.join(work, "temporary_views")
    db = dsadb.connect(live=path)
    case(db, "CREATE TABLE tb (a int)", [])
    case(db, "INSERT INTO tb VALUES (1), (2)", [])
    case(db, "CREATE TEMP TABLE tt (x int)", [])
    case(db, "INSERT INTO tt VALUES (10)", [])
    case(db, "CREATE TEMP VIEW tv AS SELECT a + (SELECT x FROM tt) AS b FROM tb", [])
    case(db, "SELECT * FROM tv ORDER BY b", [(11,), (12,)])
    case(db, "CREATE OR REPLACE TEMP VIEW tv AS SELECT a * 2 AS b FROM tb", [])
    case(db, "SELECT * FROM tv ORDER BY b", [(2,), (4,)])
    case(db, "CREATE TEMPORARY SEQUENCE ts START 5", [])
    case(db, "SELECT nextval('ts'), nextval('ts')", [(5, 6)])
    case(db, "CREATE VIEW sv AS SELECT x FROM tt", "cannot read a temporary table")
    db.close()
    db = dsadb.connect(live=path)
    case(db, "SELECT * FROM tb ORDER BY a", [(1,), (2,)])
    case(db, "SELECT * FROM tv", "unknown table")
    case(db, "SELECT nextval('ts')", "unknown sequence")
    db.close()


def out_parameters(dsadb):
    """PostgreSQL's OUT parameters of a function: one row of the OUT
    variables' values (the end of a PL/pgSQL body or a RETURN; gives it, an
    SQL body its first row), SETOF record's rows, and with one OUT
    parameter a scalar function. Results PostgreSQL 17's."""
    db = dsadb.connect()
    case(db, "CREATE FUNCTION pair(a int, OUT x int, OUT y text) LANGUAGE plpgsql AS $$ BEGIN x := a + 1; "
             "y := 'v' || a; END $$", [])
    case(db, "SELECT * FROM pair(1)", [(2, "v1")])
    case(db, "SELECT x, y FROM pair(2)", [(3, "v2")])
    case(db, "CREATE FUNCTION sp(a int, OUT x int, OUT y int) LANGUAGE sql AS $$ SELECT a, a * 2 $$", [])
    case(db, "SELECT * FROM sp(5)", [(5, 10)])
    case(db, "CREATE FUNCTION one(a int, OUT r int) LANGUAGE plpgsql AS $$ BEGIN r := a * 3; IF a > 5 THEN "
             "r := 0; RETURN; END IF; r := r + 1; END $$", [])
    case(db, "SELECT one(1), one(10)", [(4, 0)])
    case(db, "SELECT * FROM one(2)", [(7,)])
    case(db, "CREATE FUNCTION early(a int, OUT x int, OUT y int) RETURNS record LANGUAGE plpgsql AS $$ BEGIN "
             "x := a; IF a < 0 THEN y := -1; RETURN; END IF; y := a * a; END $$", [])
    case(db, "SELECT * FROM early(3) UNION ALL SELECT * FROM early(-2)", [(3, 9), (-2, -1)])
    case(db, "CREATE FUNCTION rows3(n int, OUT i int, OUT sq int) RETURNS SETOF record LANGUAGE plpgsql AS $$ "
             "BEGIN FOR k IN 1..n LOOP i := k; sq := k * k; RETURN NEXT; END LOOP; END $$", [])
    case(db, "SELECT * FROM rows3(3)", [(1, 1), (2, 4), (3, 9)])
    case(db, "CREATE FUNCTION sqone(a int, OUT x int) LANGUAGE sql AS $$ SELECT a + 100 $$", [])
    case(db, "SELECT sqone(1)", [(101,)])
    case(db, "CREATE FUNCTION two(OUT a int, OUT b text) LANGUAGE sql AS $$ SELECT 1, 'z' UNION ALL "
             "SELECT 2, 'w' $$", [])
    case(db, "SELECT * FROM two()", [(1, "z")])
    case(db, "CREATE FUNCTION bad(a int, OUT x int) RETURNS TABLE (y int) LANGUAGE sql AS $$ SELECT 1 $$",
         "OUT parameters and RETURNS TABLE are one or the other")
    case(db, "CREATE FUNCTION io(INOUT a int) LANGUAGE plpgsql AS $$ BEGIN a := a + 1; END $$",
         "INOUT parameters of a function are not supported")
    db.close()


def conflict_targets(dsadb):
    """ON CONFLICT ON CONSTRAINT name (PostgreSQL's table_pkey for a
    primary key), a target of index expressions and one with a WHERE
    condition for a partial UNIQUE index, as PostgreSQL 17 reads them."""
    db = dsadb.connect()
    case(db, "CREATE TABLE u (id int PRIMARY KEY, email text UNIQUE, n int DEFAULT 0)", [])
    case(db, "SELECT conname FROM pg_constraint WHERE conrelid = 'u'::regclass ORDER BY 1",
         [("u_email_key",), ("u_pkey",)])
    case(db, "INSERT INTO u (id, email) VALUES (1, 'a@x') ON CONFLICT ON CONSTRAINT u_pkey DO UPDATE "
             "SET n = u.n + 1", [])
    case(db, "INSERT INTO u (id, email) VALUES (1, 'a@x') ON CONFLICT ON CONSTRAINT u_pkey DO UPDATE "
             "SET n = u.n + 1", [])
    case(db, "INSERT INTO u (id, email) VALUES (2, 'a@x') ON CONFLICT ON CONSTRAINT u_email_key DO NOTHING", [])
    case(db, "SELECT id, n FROM u", [(1, 1)])
    case(db, "INSERT INTO u VALUES (2, 'b') ON CONFLICT ON CONSTRAINT nope DO NOTHING",
         'constraint "nope" for table "u" does not exist')
    case(db, "CREATE UNIQUE INDEX u_lower ON u (lower(email))", [])
    case(db, "INSERT INTO u (id, email) VALUES (3, 'A@X') ON CONFLICT (lower(email)) DO UPDATE SET n = u.n + 10",
         [])
    case(db, "INSERT INTO u (id, email) VALUES (3, 'A@X') ON CONFLICT ((LOWER( \"email\" ))) DO UPDATE "
             "SET n = u.n + 10", [])
    case(db, "SELECT id, email, n FROM u", [(1, "a@x", 21)])
    case(db, "INSERT INTO u (id, email) VALUES (3, 'A@X') ON CONFLICT (upper(email)) DO NOTHING",
         "there is no unique or exclusion constraint matching the ON CONFLICT specification")
    case(db, "CREATE TABLE w (id int, k int, live bool)", [])
    case(db, "CREATE UNIQUE INDEX w_k ON w (k) WHERE live", [])
    case(db, "INSERT INTO w VALUES (1, 5, true)", [])
    case(db, "INSERT INTO w VALUES (2, 5, true) ON CONFLICT (k) WHERE live DO UPDATE SET id = excluded.id", [])
    case(db, "INSERT INTO w VALUES (3, 5, true) ON CONFLICT (k) DO NOTHING",
         "there is no unique or exclusion constraint matching the ON CONFLICT specification")
    case(db, "INSERT INTO w VALUES (4, 5, false) ON CONFLICT (k) WHERE live DO NOTHING", [])
    case(db, "SELECT * FROM w ORDER BY id", [(2, 5, True), (4, 5, False)])
    case(db, "CREATE TABLE c (a int, b int CHECK (b > 0), CONSTRAINT c_ab UNIQUE (a, b))", [])
    case(db, "INSERT INTO c VALUES (1, 1) ON CONFLICT ON CONSTRAINT c_b_check DO NOTHING",
         "constraint in ON CONFLICT clause has no associated index")
    case(db, "INSERT INTO c VALUES (1, 1) ON CONFLICT (b, a) DO NOTHING", [])
    case(db, "INSERT INTO c VALUES (1, 1) ON CONFLICT ON CONSTRAINT c_ab DO UPDATE SET b = 2 RETURNING *", [(1, 2)])
    case(db, "CREATE TABLE k2 (a int, b text, PRIMARY KEY (a, b))", [])
    case(db, "INSERT INTO k2 VALUES (1, 'x') ON CONFLICT ON CONSTRAINT k2_pkey DO NOTHING", [])
    case(db, "INSERT INTO k2 VALUES (1, 'x') ON CONFLICT ON CONSTRAINT k2_pkey DO NOTHING", [])
    case(db, "ALTER TABLE k2 DROP CONSTRAINT k2_pkey", [])
    case(db, "SELECT count(*) FROM k2", [(1,)])
    db.close()


def variadic_calls(dsadb):
    """Named arguments of built-in functions, LIKE ANY and ALL of an
    array or a query, and VARIADIC: a function's VARIADIC parameter and
    VARIADIC arrays in calls of it and of format, concat, concat_ws and
    json_build_object. Results PostgreSQL 17's."""
    db = dsadb.connect()
    case(db, "SELECT make_interval(days => 3)::text, make_interval(years := 1)::text, "
             "make_date(year => 2024, month => 2, day => 3)", [("3 days", "1 year", "2024-02-03")])
    case(db, "SELECT jsonb_path_query_array('[1,2,3]', '$[*] ? (@ > $min)', vars => '{\"min\": 1}')::text, "
             "jsonb_path_exists('{\"a\": 1}', '$.b.c', silent => true), "
             "jsonb_path_match('{\"a\": 1}', '$.a == 1', silent => true)", [("[2, 3]", False, True)])
    case(db, "SELECT make_date(year => 2024, day => 3)", "a call leaves out an argument the function needs")
    case(db, "SELECT 'abc' LIKE ANY (ARRAY['x%', 'a%']), 'abc' ILIKE ALL (ARRAY['A%', '%C']), "
             "'abc' NOT LIKE ANY (ARRAY['a%', 'b%']), 'abc' NOT LIKE ALL (ARRAY['a%', 'b%'])",
         [(True, True, True, False)])
    case(db, "SELECT 'abc' LIKE ANY (ARRAY[NULL, 'z']), 'abc' LIKE ANY (ARRAY[NULL, 'a%']), "
             "'abc' LIKE ALL (ARRAY[]::text[]), 'abc' LIKE ANY (SELECT 'a%')", [(None, True, True, True)])
    case(db, "SELECT x FROM (VALUES ('apple'), ('banana'), ('cherry')) v(x) WHERE x LIKE ANY "
             "(ARRAY['%an%', 'ch%']) ORDER BY 1", [("banana",), ("cherry",)])
    case(db, "CREATE FUNCTION vsum(VARIADIC xs int[]) RETURNS int LANGUAGE sql AS $$ SELECT sum(x)::int "
             "FROM unnest(xs) x $$", [])
    case(db, "SELECT vsum(1, 2, 3), vsum(VARIADIC ARRAY[4, 5]), vsum(7), vsum(VARIADIC xs => ARRAY[1, 2])",
         [(6, 9, 7, 3)])
    case(db, "CREATE FUNCTION joinall(sep text, VARIADIC parts text[]) RETURNS text LANGUAGE plpgsql AS $$ "
             "BEGIN RETURN array_to_string(parts, sep); END $$", [])
    case(db, "SELECT joinall('-', 'a', 'b', 'c'), joinall(',', VARIADIC ARRAY['x', 'y']), joinall('+', 'solo')",
         [("a-b-c", "x,y", "solo")])
    case(db, "SELECT pg_get_function_arguments(oid), provariadic = 23 FROM pg_proc WHERE proname = 'vsum'",
         [("VARIADIC xs integer[]", True)])
    case(db, "CREATE FUNCTION bad(VARIADIC a int) RETURNS int LANGUAGE sql AS $$ SELECT 1 $$",
         "VARIADIC parameter must be an array")
    case(db, "SELECT format('%s|%s', VARIADIC ARRAY[1, 2]), format('x', VARIADIC NULL::text[]), "
             "concat(VARIADIC ARRAY['b', NULL, 'c']), concat(VARIADIC NULL::text[]), "
             "concat_ws(',', VARIADIC ARRAY[1, NULL, 3])", [("1|2", "x", "bc", None, "1,3")])
    case(db, "SELECT jsonb_build_object(VARIADIC ARRAY['a', '1', 'b', '2'])::text, "
             "jsonb_build_array(VARIADIC ARRAY[1, 2, 3])::text", [('{"a": "1", "b": "2"}', "[1, 2, 3]")])
    case(db, "SELECT json_build_object(VARIADIC ARRAY['a', 'b', 'c'])",
         "argument list must have even number of elements")
    case(db, "SELECT concat(VARIADIC 'x')", "VARIADIC argument must be an array")
    db.close()


def migration_transactions(dsadb, work):
    """Migrations as Django and Rails run them, in one transaction: several
    column changes of a table, a created table's column renames, drops and
    constraints, and ALTER TABLE of several actions, all kept across
    reopening; a column change after the transaction changed the table's
    rows is refused. PostgreSQL 17 takes each of these."""
    path = os.path.join(work, "migrations")
    db = dsadb.connect(live=path)
    for sql in ["BEGIN",
                "CREATE TABLE app_item (id int PRIMARY KEY, name text CHECK (name <> ''), kind int)",
                "ALTER TABLE app_item ADD COLUMN slug varchar(50) NOT NULL DEFAULT 'x'",
                "ALTER TABLE app_item RENAME COLUMN kind TO category",
                "ALTER TABLE app_item ADD COLUMN tmp int DEFAULT 7",
                "ALTER TABLE app_item DROP COLUMN tmp",
                "CREATE INDEX app_item_slug ON app_item (slug)",
                "ALTER TABLE app_item ADD CONSTRAINT app_item_slug_uniq UNIQUE (slug)",
                "ALTER TABLE app_item ADD CONSTRAINT app_item_cat_pos CHECK (category > 0)",
                "ALTER TABLE app_item DROP CONSTRAINT app_item_name_check",
                "ALTER TABLE app_item ALTER COLUMN category SET DEFAULT 3",
                "INSERT INTO app_item (id, name, slug) VALUES (1, '', 'a')",
                "COMMIT",
                "CREATE TABLE app_user (id int PRIMARY KEY, n int, s text)",
                "INSERT INTO app_user VALUES (1, 10, 's1'), (2, 20, 's2')",
                "BEGIN",
                "ALTER TABLE app_user ADD COLUMN x int DEFAULT 5",
                "ALTER TABLE app_user ALTER COLUMN n SET DEFAULT 99",
                "ALTER TABLE app_user ALTER COLUMN n SET NOT NULL",
                "ALTER TABLE app_user DROP COLUMN s",
                "ALTER TABLE app_user ALTER COLUMN x TYPE bigint",
                "ALTER TABLE app_user RENAME COLUMN x TO xx",
                "ALTER TABLE app_user ALTER COLUMN xx DROP DEFAULT",
                "CREATE INDEX app_user_xx ON app_user (xx)",
                "ALTER TABLE app_user ADD COLUMN y text DEFAULT 'yy'",
                "INSERT INTO app_user (id) VALUES (3)",
                "COMMIT",
                "BEGIN",
                "ALTER TABLE app_user ADD COLUMN r int DEFAULT 1",
                "SAVEPOINT s1",
                "ALTER TABLE app_user ADD COLUMN q int DEFAULT 2",
                "ALTER TABLE app_user DROP COLUMN r",
                "ROLLBACK TO SAVEPOINT s1",
                "ALTER TABLE app_user ADD COLUMN t int DEFAULT 4, ADD COLUMN o text DEFAULT 'o', "
                "ALTER COLUMN t SET NOT NULL",
                "COMMIT"]:
        case(db, sql, [])
    case(db, "BEGIN", [])
    case(db, "INSERT INTO app_user (id) VALUES (4)", [])
    case(db, "ALTER TABLE app_user ADD COLUMN late int", "alter a table's columns before its rows in a transaction")
    case(db, "ROLLBACK", [])
    case(db, "ALTER TABLE app_user ADD COLUMN u int, DROP COLUMN nope", "unknown column")
    checks = [("SELECT * FROM app_item", [(1, "", 3, "a")]),
              ("SELECT * FROM app_user ORDER BY id", [(1, 10, 5, "yy", 1, 4, "o"), (2, 20, 5, "yy", 1, 4, "o"),
                                                       (3, 99, None, "yy", 1, 4, "o")]),
              ("SELECT table_name, column_name, column_default IS NOT NULL, is_nullable FROM "
               "information_schema.columns WHERE table_name LIKE 'app_%' ORDER BY table_name, ordinal_position",
               [("app_item", "id", False, "NO"), ("app_item", "name", False, "YES"),
                ("app_item", "category", True, "YES"), ("app_item", "slug", True, "NO"),
                ("app_user", "id", False, "NO"), ("app_user", "n", True, "NO"), ("app_user", "xx", False, "YES"),
                ("app_user", "y", True, "YES"), ("app_user", "r", True, "YES"),
                ("app_user", "t", True, "NO"), ("app_user", "o", True, "YES")]),
              ("SELECT conname, contype FROM pg_constraint WHERE conrelid = 'app_item'::regclass ORDER BY 1",
               [("app_item_cat_pos", "c"), ("app_item_pkey", "p"), ("app_item_slug_uniq", "u")]),
              ("SELECT indexname FROM pg_indexes WHERE tablename LIKE 'app_%' ORDER BY 1",
               [("app_item_pkey",), ("app_item_slug",), ("app_item_slug_uniq",), ("app_user_pkey",),
                ("app_user_xx",)])]
    for sql, want in checks:
        case(db, sql, want)
    db.close()
    for _ in range(2):
        db = dsadb.connect(live=path)
        for sql, want in checks:
            case(db, sql, want)
        case(db, "INSERT INTO app_item (id, name, slug) VALUES (2, 'b', 'a')", "duplicate key")
        case(db, "INSERT INTO app_item (id, name, slug, category) VALUES (2, 'b', 'b', 0)", "app_item_cat_pos")
        case(db, "INSERT INTO app_user (id, n) VALUES (9, NULL)", "violates not-null constraint")
        db.close()


def alter_table_forms(dsadb):
    """ALTER TABLE as pg_dump and migrations write it: IF EXISTS, storage
    and planner hints (left aside here), CLUSTER ON, SET LOGGED and
    UNLOGGED. PostgreSQL 17 takes each of these."""
    db = dsadb.connect()
    case(db, "CREATE TABLE t (id int PRIMARY KEY, a text, b int)", [])
    case(db, "CREATE INDEX t_a ON t (a)", [])
    for sql in ["ALTER TABLE t ALTER COLUMN a SET STORAGE EXTERNAL",
                "ALTER TABLE ONLY t ALTER COLUMN a SET STORAGE MAIN",
                "ALTER TABLE t ALTER COLUMN b SET (n_distinct = 10)", "ALTER TABLE t ALTER COLUMN b RESET (n_distinct)",
                "ALTER TABLE t ALTER COLUMN a SET COMPRESSION pglz", "ALTER TABLE t ALTER COLUMN b SET STATISTICS 500",
                "ALTER TABLE t ALTER COLUMN b SET STATISTICS -1", "ALTER TABLE t CLUSTER ON t_a",
                "ALTER TABLE t CLUSTER ON t_pkey", "ALTER TABLE t SET WITHOUT CLUSTER", "ALTER TABLE t SET UNLOGGED",
                "ALTER TABLE t SET LOGGED", "ALTER TABLE IF EXISTS nope ADD COLUMN x int, ADD COLUMN y int",
                "ALTER TABLE IF EXISTS ONLY t ADD COLUMN c int",
                "ALTER TABLE t ADD COLUMN d numeric(10, 2) DEFAULT 1.5, ADD COLUMN e int[] DEFAULT ARRAY[1, 2]"]:
        case(db, sql, [])
    case(db, "ALTER TABLE t ALTER COLUMN zz SET STORAGE PLAIN", 'column "zz" of relation "t" does not exist')
    case(db, "ALTER TABLE t CLUSTER ON nope", "unknown index")
    case(db, "SELECT d, e FROM t", [])
    case(db, "INSERT INTO t (id) VALUES (1)", [])
    case(db, "SELECT c, d, e FROM t", [(None, decimal.Decimal("1.50"), [1, 2])])
    case(db, "ALTER TABLE t DROP COLUMN c,", "expected an ALTER TABLE action")
    # DROP IDENTITY: an ordinary NOT NULL column again, as Django's
    # migrations make an AutoField an IntegerField.
    case(db, "CREATE TABLE ai (id int GENERATED ALWAYS AS IDENTITY, v text)", [])
    case(db, "INSERT INTO ai (v) VALUES ('a'), ('b')", [])
    case(db, "ALTER TABLE ai ALTER COLUMN id DROP IDENTITY", [])
    case(db, "ALTER TABLE ai ALTER COLUMN id DROP IDENTITY", 'column "id" of relation "ai" is not an identity column')
    case(db, "ALTER TABLE ai ALTER COLUMN id DROP IDENTITY IF EXISTS", [])
    case(db, "ALTER TABLE ai ALTER COLUMN nope DROP IDENTITY", 'column "nope" of relation "ai" does not exist')
    case(db, "INSERT INTO ai VALUES (10, 'c')", [])
    case(db, "SELECT column_name, is_identity, is_nullable FROM information_schema.columns WHERE table_name = 'ai' "
             "ORDER BY ordinal_position", [("id", "NO", "NO"), ("v", "NO", "YES")])
    case(db, "SELECT * FROM ai ORDER BY id", [(1, "a"), (2, "b"), (10, "c")])
    db.close()


def constraint_renames(dsadb, work):
    """ALTER TABLE ... RENAME CONSTRAINT and ALTER INDEX ... RENAME TO of a
    key or UNIQUE index (Rails' rename_table renames t_pkey so), kept
    across reopening, a referenced key included. The names, messages and
    states are PostgreSQL 17's."""
    path = os.path.join(work, "renames")
    db = dsadb.connect(live=path)
    for sql in ["CREATE TABLE p (id int PRIMARY KEY, a int CONSTRAINT a_pos CHECK (a > 0), b int UNIQUE, c int)",
                "CREATE TABLE ch (id int PRIMARY KEY, pid int REFERENCES p)",
                "CREATE UNIQUE INDEX p_c_idx ON p (c)", "CREATE INDEX p_a_idx ON p (a)",
                "ALTER TABLE p RENAME CONSTRAINT a_pos TO a_positive",
                "ALTER TABLE p RENAME CONSTRAINT p_b_key TO p_b_unique",
                "ALTER TABLE ch RENAME CONSTRAINT ch_pid_fkey TO ch_parent", "ALTER INDEX p_pkey RENAME TO p_key",
                "ALTER INDEX p_c_idx RENAME TO p_c_uniq", "ALTER INDEX p_a_idx RENAME TO p_a_index",
                "BEGIN", "ALTER TABLE p RENAME CONSTRAINT a_positive TO a_tmp", "ROLLBACK",
                "BEGIN", "ALTER TABLE p ADD CONSTRAINT c_small CHECK (c < 100)",
                "ALTER TABLE p RENAME CONSTRAINT c_small TO c_lt", "ALTER TABLE p ADD CONSTRAINT p_cb UNIQUE (c, b)",
                "ALTER TABLE p RENAME CONSTRAINT p_cb TO p_cb2", "ALTER TABLE p RENAME CONSTRAINT p_cb2 TO p_cb3",
                "COMMIT", "BEGIN", "CREATE TABLE n (id int PRIMARY KEY, v int CHECK (v > 0))",
                "ALTER TABLE n RENAME CONSTRAINT n_v_check TO n_v", "ALTER TABLE n RENAME CONSTRAINT n_pkey TO n_key",
                "COMMIT", "ALTER TABLE p RENAME TO p2", "ALTER INDEX p_key RENAME TO p2_pkey"]:
        case(db, sql, [])
    case(db, "ALTER TABLE p2 RENAME CONSTRAINT nope TO x", 'constraint "nope" for table "p2" does not exist')
    case(db, "ALTER TABLE p2 RENAME CONSTRAINT a_positive TO p_b_unique",
         'constraint "p_b_unique" for relation "p2" already exists')
    checks = [("SELECT conrelid::regclass::text, conname, contype FROM pg_constraint WHERE conrelid::regclass::text "
               "IN ('p2', 'ch', 'n') ORDER BY 1, 2",
               [("ch", "ch_parent", "f"), ("ch", "ch_pkey", "p"), ("n", "n_key", "p"), ("n", "n_v", "c"),
                ("p2", "a_positive", "c"), ("p2", "c_lt", "c"), ("p2", "p2_pkey", "p"), ("p2", "p_b_unique", "u"),
                ("p2", "p_cb3", "u")]),
              ("SELECT tablename, indexname FROM pg_indexes WHERE tablename IN ('p2', 'ch', 'n') ORDER BY 1, 2",
               [("ch", "ch_pkey"), ("n", "n_key"), ("p2", "p2_pkey"), ("p2", "p_a_index"), ("p2", "p_b_unique"),
                ("p2", "p_c_uniq"), ("p2", "p_cb3")])]
    for sql, want in checks:
        case(db, sql, want)
    db.close()
    for _ in range(2):
        db = dsadb.connect(live=path)
        for sql, want in checks:
            case(db, sql, want)
        case(db, "INSERT INTO p2 VALUES (1, 0, 1, 1)", "a_positive")
        case(db, "INSERT INTO ch VALUES (1, 99)", "ch_parent")
        case(db, "INSERT INTO n VALUES (1, 0)", "n_v")
        db.close()


def empty_select_lists(dsadb):
    """PostgreSQL's SELECT of no columns: rows of nothing, which EXISTS
    (SELECT FROM ...) and count(*) read. Results PostgreSQL 17's."""
    db = dsadb.connect()
    case(db, "CREATE TABLE e (id int PRIMARY KEY, v int)", [])
    case(db, "INSERT INTO e VALUES (1, 10), (2, 20)", [])
    case(db, "SELECT FROM e", [(), ()])
    case(db, "SELECT FROM e WHERE id = 1", [()])
    case(db, "SELECT count(*) FROM (SELECT FROM e) s", [(2,)])
    case(db, "SELECT EXISTS (SELECT FROM e WHERE v > 15), EXISTS (SELECT FROM e WHERE v > 25)", [(True, False)])
    case(db, "SELECT id FROM e WHERE EXISTS (SELECT FROM e b WHERE b.v = e.v * 2) OR id = 2", [(1,), (2,)])
    case(db, "SELECT", [()])
    case(db, "SELECT FROM e GROUP BY v", [(), ()])
    case(db, "SELECT FROM e UNION ALL SELECT FROM e", [(), (), (), ()])
    case(db, "SELECT FROM e ORDER BY v DESC LIMIT 1", [()])
    case(db, "SELECT DISTINCT FROM e", "SELECT DISTINCT needs a select list")
    # EXPLAIN of a change: its plan, nothing written.
    case(db, "EXPLAIN UPDATE e SET v = 1 WHERE id = 1", [("UPDATE | SEARCH USING INTEGER PRIMARY KEY",)])
    case(db, "EXPLAIN DELETE FROM e WHERE v > 5", [("DELETE | SCAN TABLE",)])
    case(db, "EXPLAIN INSERT INTO e VALUES (3, 30)", [("INSERT VALUES",)])
    case(db, "EXPLAIN INSERT INTO e SELECT id + 10, v FROM e", [("INSERT SELECT",)])
    case(db, "EXPLAIN MERGE INTO e USING (VALUES (1)) s(k) ON e.id = s.k WHEN MATCHED THEN DELETE", [("MERGE",)])
    case(db, "CREATE TABLE members (team int, member text, PRIMARY KEY (team, member))", [])
    case(db, "EXPLAIN DELETE FROM members WHERE team = 1 AND member IN ('a', 'b', 'c')",
         [("DELETE | SEARCH USING UNIQUE KEY members_pkey MULTI-PROBE",)])
    case(db, "EXPLAIN ANALYZE DELETE FROM e", "EXPLAIN ANALYZE of INSERT, UPDATE, DELETE or MERGE is not supported")
    case(db, "SELECT * FROM e ORDER BY id", [(1, 10), (2, 20)])
    db.close()


def parenthesized_joins(dsadb):
    """Joins inside parentheses, as PostgreSQL reads them: (b JOIN c ON
    ...) joined as one FROM item whose tables keep their names outside
    (b.x, b.*), or with an alias that names its columns instead. Results
    PostgreSQL 17's."""
    db = dsadb.connect()
    for sql in ["CREATE TABLE pa (id int PRIMARY KEY, v int)", "CREATE TABLE pb (id int PRIMARY KEY, aid int)",
                "CREATE TABLE pc (id int PRIMARY KEY, bid int)", "INSERT INTO pa VALUES (1, 10), (2, 20), (3, 30)",
                "INSERT INTO pb VALUES (1, 1), (2, 2)", "INSERT INTO pc VALUES (1, 1)"]:
        case(db, sql, [])
    case(db, "SELECT * FROM pa LEFT JOIN (pb JOIN pc ON pc.bid = pb.id) ON pb.aid = pa.id ORDER BY 1",
         [(1, 10, 1, 1, 1, 1), (2, 20, None, None, None, None), (3, 30, None, None, None, None)])
    case(db, "SELECT pa.id, pb.id, pc.id FROM pa LEFT JOIN (pb JOIN pc ON pc.bid = pb.id) ON pb.aid = pa.id "
             "ORDER BY 1", [(1, 1, 1), (2, None, None), (3, None, None)])
    case(db, "SELECT pa.id, pb.* FROM pa LEFT JOIN (pb JOIN pc ON pc.bid = pb.id) ON pb.aid = pa.id ORDER BY 1",
         [(1, 1, 1), (2, None, None), (3, None, None)])
    case(db, "SELECT pa.id, j.* FROM pa LEFT JOIN (pb JOIN pc ON pc.bid = pb.id) AS j ON j.aid = pa.id ORDER BY 1",
         [(1, 1, 1, 1, 1), (2, None, None, None, None), (3, None, None, None, None)])
    case(db, "SELECT * FROM (pa JOIN pb ON pb.aid = pa.id) LEFT JOIN pc ON pc.bid = pb.id ORDER BY 1",
         [(1, 10, 1, 1, 1, 1), (2, 20, 2, 2, None, None)])
    case(db, "SELECT count(*) FROM pa JOIN (pb LEFT JOIN pc ON pc.bid = pb.id) ON pb.aid = pa.id WHERE pc.id IS NULL",
         [(1,)])
    case(db, "SELECT pa.id, x.id FROM pa LEFT JOIN ((pb JOIN pc ON pc.bid = pb.id) JOIN pb x ON x.id = pc.id) "
             "ON pb.aid = pa.id ORDER BY 1", [(1, 1), (2, None), (3, None)])
    case(db, "SELECT * FROM pa, (pb CROSS JOIN pc) WHERE pb.aid = pa.id ORDER BY 1",
         [(1, 10, 1, 1, 1, 1), (2, 20, 2, 2, 1, 1)])
    case(db, "SELECT id FROM pa LEFT JOIN (pb JOIN pc ON pc.bid = pb.id) ON pb.aid = pa.id",
         'column reference "id" is ambiguous')
    case(db, "SELECT pa.id, pb.id FROM pa LEFT JOIN (pb JOIN pb AS b2 ON b2.id = pb.id) ON pb.aid = pa.id "
             "ORDER BY 1", [(1, 1), (2, 2), (3, None)])
    case(db, "CREATE VIEW pv AS SELECT pa.id, pc.id AS cid FROM pa LEFT JOIN (pb JOIN pc ON pc.bid = pb.id) "
             "ON pb.aid = pa.id", [])
    case(db, "SELECT * FROM pv ORDER BY 1", [(1, 1), (2, None), (3, None)])
    db.close()


def merge_returning(dsadb):
    """PostgreSQL 17's MERGE ... RETURNING and merge_action(): the example
    of its documentation, MERGE as a WITH query, and the delta tables
    over MERGE as before."""
    db = dsadb.connect()
    case(db, "CREATE TABLE wines (winename text PRIMARY KEY, stock int)", [])
    case(db, "CREATE TABLE wine_stock_changes (winename text, stock_delta int)", [])
    case(db, "INSERT INTO wines VALUES ('Chateau', 10), ('Riesling', 5), ('Merlot', 2)", [])
    case(db, "INSERT INTO wine_stock_changes VALUES ('Chateau', 5), ('Riesling', -5), ('Malbec', 7), ('Merlot', -1), "
             "('Nope', -3)", [])
    case(db, "WITH m AS (MERGE INTO wines w USING wine_stock_changes s ON s.winename = w.winename "
             "WHEN NOT MATCHED AND s.stock_delta > 0 THEN INSERT VALUES (s.winename, s.stock_delta) "
             "WHEN MATCHED AND w.stock + s.stock_delta > 0 THEN UPDATE SET stock = w.stock + s.stock_delta "
             "WHEN MATCHED THEN DELETE RETURNING merge_action(), w.*) SELECT * FROM m ORDER BY winename",
         [("UPDATE", "Chateau", 15), ("INSERT", "Malbec", 7), ("UPDATE", "Merlot", 1), ("DELETE", "Riesling", 5)])
    case(db, "SELECT * FROM wines ORDER BY 1", [("Chateau", 15), ("Malbec", 7), ("Merlot", 1)])
    case(db, "MERGE INTO wines AS w USING (VALUES ('Malbec', 1)) AS s(n, d) ON w.winename = s.n WHEN MATCHED THEN "
             "UPDATE SET stock = w.stock + s.d RETURNING w.stock * 10 AS ten, merge_action() AS act, upper(winename)",
         [(80, "UPDATE", "MALBEC")])
    case(db, "MERGE INTO wines w USING (VALUES ('Zin')) AS s(n) ON w.winename = s.n WHEN NOT MATCHED THEN DO NOTHING "
             "RETURNING *", [])
    case(db, "SELECT merge_action()", "merge_action() can only be used in the RETURNING list of a MERGE command")
    case(db, "UPDATE wines SET stock = 0 RETURNING merge_action()", "merge_action() can only be used")
    case(db, "SELECT winename FROM FINAL TABLE (MERGE INTO wines w USING (VALUES ('Pinot', 3)) AS s(n, d) "
             "ON w.winename = s.n WHEN NOT MATCHED THEN INSERT VALUES (s.n, s.d))", [("Pinot",)])
    case(db, "SELECT stock FROM OLD TABLE (MERGE INTO wines w USING (VALUES ('Pinot')) AS s(n) ON w.winename = s.n "
             "WHEN MATCHED THEN DELETE)", [(3,)])
    # The source's columns too, NULL in BY SOURCE's rows; a bare star is the
    # source's columns, then the target's, as PostgreSQL 17 lists them.
    q = db.execute
    q("CREATE TABLE rt (id integer PRIMARY KEY, v integer, note text)")
    q("CREATE TABLE rs (id integer, x integer, label text)")
    q("CREATE TABLE re (id integer, tag text)")
    q("INSERT INTO rt VALUES (1, 1, 'one'), (2, 2, 'two'), (3, 3, 'three')")
    q("INSERT INTO rs VALUES (2, 20, 'b'), (4, 40, 'd')")
    q("INSERT INTO re VALUES (2, 'x2'), (4, 'x4')")
    case(db, "WITH m AS (MERGE INTO rt t USING rs s ON t.id = s.id WHEN MATCHED THEN UPDATE SET note = s.label || '!' "
             "WHEN NOT MATCHED THEN INSERT VALUES (s.id, s.x, s.label) WHEN NOT MATCHED BY SOURCE THEN "
             "UPDATE SET v = -t.v RETURNING merge_action() AS a, s.label, upper(s.label) AS u, t.note, "
             "s.x + t.v AS sum) SELECT * FROM m ORDER BY a, note",
         [("INSERT", "d", "D", "d", 80), ("UPDATE", "b", "B", "b!", 22), ("UPDATE", None, None, "one", None),
          ("UPDATE", None, None, "three", None)])
    case(db, "MERGE INTO rt t USING rs s JOIN re e ON e.id = s.id ON t.id = s.id WHEN MATCHED THEN UPDATE SET v = 0 "
             "RETURNING *", [(2, 20, "b", 2, "x2", 2, 0, "b!"), (4, 40, "d", 4, "x4", 4, 0, "d")])
    case(db, "MERGE INTO rt t USING generate_series(1, 2) g ON t.id = g WHEN MATCHED THEN UPDATE SET v = g * 100 "
             "RETURNING g.*, t.v, g + 1", [(1, 100, 2), (2, 200, 3)])
    case(db, "MERGE INTO rt t USING rs s ON t.id = s.id WHEN MATCHED THEN UPDATE SET v = 5 "
             "RETURNING (SELECT count(*) FROM re e WHERE e.id = s.id) AS c, s.id, ? + s.x", [(1, 2, 21), (1, 4, 41)],
         (1,))
    case(db, "MERGE INTO rt t USING (SELECT id AS k, label FROM rs) s ON t.id = s.k WHEN MATCHED THEN DELETE "
             "RETURNING s.*, t.id, label", [(2, "b", 2, "b"), (4, "d", 4, "d")])
    case(db, "MERGE INTO rt t USING rs s ON t.id = s.id WHEN MATCHED THEN DELETE RETURNING s.nope", "unknown column")
    case(db, "SELECT * FROM rt ORDER BY id", [(1, 100, "one"), (3, -3, "three")])
    db.close()


def merge_by_source(dsadb):
    """PostgreSQL 17's (and SQL Server's) WHEN NOT MATCHED BY SOURCE and
    BY TARGET: target rows no source row matches, their clauses reading
    the target alone, as PostgreSQL 17 answers them."""
    db = dsadb.connect()
    q = db.execute
    q("CREATE TABLE stock (item text PRIMARY KEY, qty integer, seen boolean DEFAULT true)")
    q("CREATE TABLE delivery (item text, qty integer)")
    q("INSERT INTO stock VALUES ('apple', 5, true), ('pear', 2, true), ('fig', 0, true), ('kiwi', 7, true)")
    q("INSERT INTO delivery VALUES ('apple', 3), ('plum', 4), ('kiwi', 1)")
    case(db, "WITH m AS (MERGE INTO stock s USING delivery d ON s.item = d.item "
             "WHEN MATCHED THEN UPDATE SET qty = s.qty + d.qty "
             "WHEN NOT MATCHED BY TARGET THEN INSERT (item, qty) VALUES (d.item, d.qty) "
             "WHEN NOT MATCHED BY SOURCE AND qty = 0 THEN DELETE "
             "WHEN NOT MATCHED BY SOURCE THEN UPDATE SET seen = false "
             "RETURNING merge_action() AS act, s.item, s.qty, s.seen) SELECT * FROM m ORDER BY item",
         [("UPDATE", "apple", 8, True), ("DELETE", "fig", 0, True), ("UPDATE", "kiwi", 8, True),
          ("UPDATE", "pear", 2, False), ("INSERT", "plum", 4, True)])
    # An empty source: every target row is BY SOURCE's, here with a row
    # assignment and DEFAULT.
    got = q("MERGE INTO stock s USING (SELECT * FROM delivery WHERE qty > 100) d ON s.item = d.item "
            "WHEN NOT MATCHED BY SOURCE THEN UPDATE SET (qty, seen) = (s.qty * 10, DEFAULT) "
            "RETURNING s.item, s.qty, s.seen")
    check(sorted(got), [("apple", 80, True), ("kiwi", 80, True), ("pear", 20, True), ("plum", 40, True)],
          "an empty source")
    case(db, "SELECT * FROM stock ORDER BY item",
         [("apple", 80, True), ("kiwi", 80, True), ("pear", 20, True), ("plum", 40, True)])
    case(db, "MERGE INTO stock s USING delivery d ON true WHEN NOT MATCHED BY SOURCE THEN DELETE RETURNING s.item", [])
    case(db, "MERGE INTO stock s USING delivery d ON s.item = d.item WHEN NOT MATCHED BY SOURCE THEN DO NOTHING "
             "WHEN MATCHED THEN DO NOTHING RETURNING s.item", [])
    # The scope of BY SOURCE: the target's columns alone.
    for sql, code, text in (
            ("MERGE INTO stock s USING delivery d ON s.item = d.item WHEN NOT MATCHED BY SOURCE THEN UPDATE "
             "SET qty = d.qty", "42P01", 'invalid reference to FROM-clause entry for table "d"'),
            ("MERGE INTO stock s USING (SELECT item, qty AS n FROM delivery) d ON s.item = d.item "
             "WHEN NOT MATCHED BY SOURCE AND n > 0 THEN DELETE", "42703", 'column "n" does not exist'),
            ("MERGE INTO stock s USING delivery d ON s.item = d.item WHEN NOT MATCHED BY SOURCE "
             "AND (SELECT d.qty) > 0 THEN DELETE", "42P01", 'invalid reference to FROM-clause entry for table "d"'),
            ("MERGE INTO stock s USING delivery d ON s.item = d.item WHEN NOT MATCHED BY SOURCE THEN "
             "INSERT VALUES ('x', 1)", "42601", None),
            ("MERGE INTO stock s USING delivery d ON s.item = d.item WHEN MATCHED THEN UPDATE SET qty = qty + 1",
             "42702", 'column reference "qty" is ambiguous'),
            ("MERGE INTO stock s USING delivery d ON s.item = d.item WHEN MATCHED BY SOURCE THEN DELETE",
             "42601", None),
            ("MERGE INTO stock s USING delivery d ON s.item = d.item WHEN NOT MATCHED BY TARGET BY SOURCE "
             "THEN DELETE", "42601", None)):
        try:
            q(sql)
            raise AssertionError(sql)
        except dsadb.Error as e:
            check(e.sqlstate, code, sql)
            if text:
                check(text in str(e), True, (sql, str(e)))
    # A correlated subquery may read the target; parameters bind in text
    # order across the clauses.
    got = q("MERGE INTO stock s USING delivery d ON s.item = d.item WHEN NOT MATCHED BY SOURCE AND "
            "(SELECT count(*) FROM delivery x WHERE x.item = s.item) = 0 THEN UPDATE SET qty = ? "
            "WHEN MATCHED THEN UPDATE SET qty = ? RETURNING merge_action(), s.item, s.qty", (1, 2))
    check(sorted(got), [("UPDATE", "apple", 2), ("UPDATE", "kiwi", 2), ("UPDATE", "pear", 1),
                        ("UPDATE", "plum", 2)], "parameters in text order")
    case(db, "SELECT item, qty FROM stock ORDER BY item", [("apple", 2), ("kiwi", 2), ("pear", 1), ("plum", 2)])
    # A source of a RIGHT JOIN and one of generate_series, against
    # PostgreSQL's rows.
    q("CREATE TABLE tgt (id integer PRIMARY KEY, v integer)")
    q("CREATE TABLE src (id integer, v integer)")
    q("INSERT INTO tgt VALUES (1, 0), (2, 0), (3, 0), (4, 4), (5, 5), (6, 6)")
    q("INSERT INTO src VALUES (2, 20), (4, 40), (5, 50)")
    got = q("MERGE INTO tgt t USING src a RIGHT JOIN src b ON a.id = b.id + 1 ON t.id = b.id "
            "WHEN MATCHED THEN UPDATE SET v = coalesce(a.v, -1) WHEN NOT MATCHED BY SOURCE THEN DELETE "
            "RETURNING merge_action(), t.*")
    check(sorted(got), [("DELETE", 1, 0), ("DELETE", 3, 0), ("DELETE", 6, 6), ("UPDATE", 2, -1),
                        ("UPDATE", 4, 50), ("UPDATE", 5, -1)], "a RIGHT JOIN source")
    got = q("MERGE INTO tgt t USING generate_series(1, 3) g ON t.id = g WHEN MATCHED THEN UPDATE SET v = 0 "
            "WHEN NOT MATCHED BY SOURCE THEN DELETE RETURNING merge_action(), t.*")
    check(sorted(got), [("DELETE", 4, 50), ("DELETE", 5, -1), ("UPDATE", 2, 0)], "a generate_series source")
    # Every row of a larger table, with the counts PostgreSQL gives.
    q("CREATE TABLE big (id integer PRIMARY KEY, v integer)")
    q("INSERT INTO big SELECT value, value FROM generate_series(1, 3000)")
    q("CREATE TABLE feed (id integer, v integer)")
    q("INSERT INTO feed SELECT value * 2, value FROM generate_series(1, 1000)")
    got = q("MERGE INTO big t USING feed s ON t.id = s.id WHEN MATCHED THEN UPDATE SET v = -s.v "
            "WHEN NOT MATCHED BY SOURCE AND t.id % 3 = 0 THEN DELETE "
            "WHEN NOT MATCHED BY SOURCE THEN UPDATE SET v = t.v + 100000 RETURNING merge_action()")
    check((sum(1 for (a,) in got if a == "UPDATE"), sum(1 for (a,) in got if a == "DELETE")), (2333, 667),
          "counts of a larger MERGE")
    case(db, "SELECT count(*), sum(v) FROM big", [(2333, 135132166)])
    db.close()


def rows_from(dsadb):
    """PostgreSQL's ROWS FROM (...) [WITH ORDINALITY]: functions side by
    side, NULLs for the shorter ones, in their rows' order, with column
    definitions, aliases, LATERAL arguments and parameters, as PostgreSQL
    17 answers them."""
    db = dsadb.connect()
    for sql, want in (
            ("SELECT * FROM ROWS FROM (generate_series(1, 3), generate_series(10, 11))",
             [(1, 10), (2, 11), (3, None)]),
            ("SELECT * FROM ROWS FROM (generate_series(1, 3), unnest(ARRAY['a', 'b'])) WITH ORDINALITY",
             [(1, "a", 1), (2, "b", 2), (3, None, 3)]),
            ("SELECT n, s, o FROM ROWS FROM (generate_series(1, 2), unnest(ARRAY['a', 'b', 'c'])) WITH ORDINALITY "
             "AS t(n, s, o)", [(1, "a", 1), (2, "b", 2), (None, "c", 3)]),
            ("SELECT t.* FROM ROWS FROM (unnest(ARRAY[1, 2]), upper('x')) AS t(a, b)", [(1, "X"), (2, None)]),
            ("SELECT * FROM ROWS FROM (generate_series(1, 2)) AS t", [(1,), (2,)]),
            ("SELECT * FROM ROWS FROM (json_to_recordset('[{\"a\":1,\"b\":\"x\"},{\"a\":2}]') AS (a int, b text), "
             "generate_series(1, 3))", [(1, "x", 1), (2, None, 2), (None, None, 3)]),
            ("SELECT * FROM (VALUES (2), (3)) v(k), LATERAL ROWS FROM (generate_series(1, v.k), generate_series(5, 5)) "
             "AS g(x, y) ORDER BY 1, 2", [(2, 1, 5), (2, 2, None), (3, 1, 5), (3, 2, None), (3, 3, None)]),
            ("SELECT * FROM (VALUES (2)) v(k), ROWS FROM (generate_series(1, v.k)) AS g(x)", [(2, 1), (2, 2)]),
            ("SELECT * FROM ROWS FROM (unnest(ARRAY[1,2], ARRAY['x','y','z']))", [(1, "x"), (2, "y"), (None, "z")]),
            ("SELECT * FROM ROWS FROM (generate_series(1, 0), generate_series(1, 0))", []),
            ("SELECT * FROM ROWS FROM (generate_series(1, 5), generate_series(10, 11), "
             "unnest(ARRAY['a','b','c','d','e','f','g'])) WITH ORDINALITY",
             [(1, 10, "a", 1), (2, 11, "b", 2), (3, None, "c", 3), (4, None, "d", 4), (5, None, "e", 5),
              (None, None, "f", 6), (None, None, "g", 7)]),
            ("SELECT * FROM ROWS FROM (unnest(ARRAY[]::int[]), generate_series(1, 3), unnest(ARRAY['x'])) "
             "WITH ORDINALITY", [(None, 1, "x", 1), (None, 2, None, 2), (None, 3, None, 3)]),
            ("SELECT * FROM ROWS FROM (regexp_split_to_table('a b c', ' '), string_to_table('x,y', ',')) "
             "WITH ORDINALITY", [("a", "x", 1), ("b", "y", 2), ("c", None, 3)]),
            ("SELECT * FROM regexp_split_to_table('a b', ' ') WITH ORDINALITY AS r(w, n)", [("a", 1), ("b", 2)]),
            ("SELECT * FROM generate_subscripts(ARRAY[5, 6], 1) WITH ORDINALITY", [(1, 1), (2, 2)])):
        case(db, sql, want)
    case(db, "SELECT * FROM ROWS FROM (generate_series(1, ?), unnest(CAST(? AS int[]))) WITH ORDINALITY",
         [(1, 7, 1), (2, 8, 2), (None, 9, 3)], (2, "{7,8,9}"))
    case(db, "SELECT x.*, ? FROM ROWS FROM (generate_series(?, 3), upper(?)) AS x(a, b)",
         [(2, "Q", "z"), (3, None, "z")], ("z", 2, "q"))
    case(db, "SELECT count(*), sum(a), sum(b) FROM ROWS FROM (generate_series(1, 30000), generate_series(1, 15000)) "
             "AS t(a, b)", [(30000, 450015000, 112507500)])
    case(db, "SELECT * FROM ROWS FROM ()", "")
    db.close()


def relation_sizes(dsadb):
    """pg_relation_size, pg_table_size, pg_indexes_size and
    pg_total_relation_size by name or oid: the bytes of PostgreSQL 17's
    pages for the same rows, the forks, sequences, views, indexes and the
    errors, as PostgreSQL 17 answers them."""
    db = dsadb.connect()
    q = db.execute
    q("CREATE TABLE t (id integer PRIMARY KEY, v text)")
    q("CREATE TABLE e (id integer)")
    sizes = ("SELECT pg_relation_size('t'), pg_table_size('t'), pg_indexes_size('t'), pg_total_relation_size('t'), "
             "pg_relation_size('t_pkey'), pg_relation_size('t', 'fsm'), pg_relation_size('t', 'vm')")
    case(db, sizes, [(0, 8192, 8192, 16384, 8192, 0, 0)])
    case(db, "SELECT pg_relation_size('e'), pg_table_size('e'), pg_indexes_size('e'), pg_total_relation_size('e')",
         [(0, 0, 0, 0)])
    q("INSERT INTO t SELECT g, repeat('x', 100) FROM generate_series(1, 10000) g")
    case(db, sizes, [(1417216, 1449984, 245760, 1695744, 245760, 24576, 0)])
    case(db, "SELECT pg_relation_size(oid) FROM pg_class WHERE relname = 't'", [(1417216,)])
    case(db, "SELECT pg_relation_size('t'::regclass, 'main'), pg_size_pretty(pg_total_relation_size('t'))",
         [(1417216, "1656 kB")])
    case(db, "SELECT pg_relation_size('\"t\"'), pg_relation_size('public.t'), pg_relation_size('T')",
         [(1417216, 1417216, 1417216)])
    q("CREATE TABLE nulls (a integer, b integer, c text)")
    q("INSERT INTO nulls SELECT CASE WHEN g % 2 = 0 THEN g END, g, NULL FROM generate_series(1, 9000) g")
    case(db, "SELECT pg_relation_size('nulls')", [(327680,)])
    q("CREATE SEQUENCE sq")
    q("CREATE VIEW vv AS SELECT 1")
    case(db, "SELECT pg_relation_size('sq'), pg_table_size('sq'), pg_total_relation_size('sq'), "
             "pg_relation_size('vv'), pg_total_relation_size('vv')", [(8192, 8192, 8192, 0, 0)])
    case(db, "SELECT pg_indexes_size('t_pkey'), pg_total_relation_size('t_pkey'), pg_table_size('t_pkey')",
         [(0, 245760, 245760)])
    case(db, "SELECT pg_relation_size('t', NULL), pg_relation_size(NULL::regclass)", [(None, None)])
    case(db, "SELECT pg_relation_size('t', 'bogus')", "invalid fork name")
    case(db, "SELECT pg_relation_size('nope')", 'relation "nope" does not exist')
    db.close()


def json_query_types(dsadb):
    """JSON_QUERY's result type as PostgreSQL 17's: jsonb for a jsonb
    document and for RETURNING jsonb, text for RETURNING text or json;
    OMIT QUOTES, and no QUOTES clause beside a wrapper."""
    db = dsadb.connect()
    case(db, "SELECT pg_typeof(JSON_QUERY('{\"a\":[1,2]}'::jsonb, '$.a')), JSON_QUERY('{\"a\":[1,2]}'::jsonb, '$.a'), "
             "pg_typeof(JSON_QUERY('{\"a\":[1,2]}', '$.a' RETURNING jsonb)), "
             "pg_typeof(JSON_QUERY('{\"a\":[1,2]}'::jsonb, '$.a' RETURNING text)), "
             "JSON_QUERY('{\"a\":[1,2]}'::jsonb, '$.a' RETURNING text)",
         [("jsonb", "[1, 2]", "jsonb", "text", "[1,2]")])
    case(db, "SELECT JSON_QUERY('{\"a\":1}'::jsonb, '$.b' EMPTY ARRAY ON EMPTY), "
             "pg_typeof(JSON_QUERY('{\"a\":1}'::jsonb, '$.b' EMPTY OBJECT ON EMPTY)), "
             "JSON_QUERY('{\"a\":1}'::jsonb, '$.b')", [("[]", "jsonb", None)])
    case(db, "SELECT JSON_QUERY('{\"a\":\"x\"}', '$.a' RETURNING text OMIT QUOTES), "
             "JSON_QUERY('{\"a\":\"x\"}', '$.a' RETURNING jsonb OMIT QUOTES), "
             "JSON_QUERY('{\"a\":[1]}', '$.a' RETURNING text OMIT QUOTES ON SCALAR STRING)", [("x", None, "[1]")])
    case(db, "SELECT JSON_QUERY('{\"a\":\"x\"}', '$.a' WITH WRAPPER OMIT QUOTES)",
         "SQL/JSON QUOTES behavior must not be specified when WITH WRAPPER is used")
    db.close()


def fuzzystrmatch_codes(dsadb):
    """fuzzystrmatch's phonetic codes and distances as PostgreSQL 17 gives
    them: soundex (H and W part letters as vowels do), metaphone with its
    limits, dmetaphone and dmetaphone_alt, daitch_mokotoff's codes in the
    module's order, and levenshtein_less_equal's distances past the bound."""
    db = dsadb.connect()
    case(db, "SELECT soundex('Ashcraft'), soundex('Tymczak'), soundex('Ab1b'), soundex('ab b'), soundex('Lloyd'), "
             "difference('', ''), difference('', 'x'), difference('Ashcraft', 'Ashcroft')",
         [("A226", "T522", "A100", "A110", "L300", 4, 0, 4)])
    case(db, "SELECT metaphone('Thompson', 10), metaphone('knight', 4), metaphone('Schmidt', 6), "
             "metaphone('Xavier', 8), metaphone('Wright', 5), metaphone('Aeschylus', 6), metaphone('Christina', 6)",
         [("0MPSN", "NFT", "SKMTT", "SFR", "RFT", "ESKLS", "KRSTN")])
    case(db, "SELECT metaphone('Schwartz', 6), metaphone('Dodge', 4), metaphone('laugh', 4), "
             "metaphone('campaign', 6), metaphone('Ägypten', 6), metaphone('Taxes', 3), metaphone('', 0)",
         [("XWRTS", "TJ", "LF", "KMPN", "JPTN", "TKS", "")])
    for sql, state in (("SELECT metaphone('abc', 0)", "2200F"), ("SELECT metaphone('abc', 256)", "22023"),
                       ("SELECT metaphone(repeat('a', 256), 4)", "22023"),
                       ("SELECT metaphone('abc', 4::bigint)", "42883")):
        try:
            db.execute(sql)
            check("no error", state, sql)
        except Exception as e:
            check(e.sqlstate, state, sql)
    case(db, "SELECT dmetaphone('Schmidt'), dmetaphone_alt('Schmidt'), dmetaphone('Jackson'), "
             "dmetaphone_alt('Jackson'), dmetaphone('Caesar'), dmetaphone_alt('Michael'), dmetaphone('Accident'), "
             "dmetaphone('Ghislane'), dmetaphone('Hugh')",
         [("XMT", "SMT", "JKSN", "AKSN", "SSR", "MXL", "AKST", "JLN", "H")])
    case(db, "SELECT dmetaphone('Laughlin'), dmetaphone('Cagney'), dmetaphone_alt('Tagliaro'), "
             "dmetaphone_alt('Gerhard'), dmetaphone_alt('Biaggi'), dmetaphone('San Jacinto'), "
             "dmetaphone_alt('Cabrillo'), dmetaphone_alt('Rogier'), dmetaphone('Island')",
         [("LFLN", "KKN", "TLR", "JRRT", "PK", "SNHS", "KPR", "RJR", "ALNT")])
    case(db, "SELECT dmetaphone_alt('Sugar'), dmetaphone('Schooner'), dmetaphone_alt('Resnais'), "
             "dmetaphone_alt('Filipowicz'), dmetaphone('Breaux'), dmetaphone('Zhao'), dmetaphone_alt('Arnow'), "
             "dmetaphone_alt('Wasserman'), dmetaphone_alt('Czerny'), dmetaphone('сок'), dmetaphone('')",
         [("SKR", "SKNR", "RSNS", "FLPF", "PR", "J", "ARNF", "FSRM", "XRN", "N", "")])
    case(db, "SELECT daitch_mokotoff('Schwarzenegger'), daitch_mokotoff('Jablonski'), daitch_mokotoff('Rzeszow'), "
             "daitch_mokotoff('Szczecin'), daitch_mokotoff('Hirschfeld')",
         [(["479465", "474659"], ["178645", "478645"], ["944700", "447000"], ["256000", "246000"],
           ["594578", "594783", "545783", "547830"])])
    case(db, "SELECT daitch_mokotoff('Ąbc'), daitch_mokotoff('Ţepeș'), daitch_mokotoff('Müller'), "
             "daitch_mokotoff('SJCK'), daitch_mokotoff('Yitzchak'), daitch_mokotoff('123'), "
             "pg_typeof(daitch_mokotoff('x'))",
         [(["750000", "740000"], ["370000", "470000"], ["689000"], ["450000", "440000"], ["145500", "145000"],
           None, "text[]")])
    case(db, "SELECT daitch_mokotoff('JJJJJJ')",
         [(["100000", "140000", "144000", "144400", "400000", "440000", "444000"],)])
    case(db, "SELECT levenshtein_less_equal('abc', '', 1), levenshtein_less_equal('abcdefgh', 'ab', -1), "
             "levenshtein_less_equal('', 'a', 2147483647, 1, 1, 5), levenshtein_less_equal('abcdef', 'xyzuvw', 1), "
             "levenshtein('', repeat('b', 256))", [(3, 6, 2147483647, 2, 256)])
    case(db, "SELECT levenshtein('GUMBO', 'GAMBOL', 2000000000, 2000000000, 2000000000)",
         "levenshtein distance out of range")
    q = db.execute
    q("CREATE TABLE people (name text)")
    q("INSERT INTO people VALUES ('Smith'), ('Smyth'), ('Schmidt'), ('Jones'), ('Snyder'), ('Schneider')")
    q("CREATE INDEX people_sound ON people (dmetaphone(name))")
    check(sorted(n for (n,) in q("SELECT name FROM people WHERE dmetaphone(name) IN (dmetaphone('Smith'), "
                                 "dmetaphone_alt('Smith')) OR dmetaphone_alt(name) IN (dmetaphone('Smith'), "
                                 "dmetaphone_alt('Smith'))")),
          ["Schmidt", "Smith", "Smyth"], "sounds like Smith")
    check(sorted(n for (n,) in q("SELECT name FROM people WHERE daitch_mokotoff(name) && daitch_mokotoff('Snider')")),
          ["Schneider", "Snyder"], "Daitch-Mokotoff overlap")
    db.close()


def before_trigger_writes(dsadb):
    """A BEFORE trigger's function, and a function a change calls, change
    other tables as PostgreSQL 17's do: each row's writes come before the
    row, later rows' triggers see them, they go with a failed statement,
    and the statement's AFTER triggers and views pass them. An INSERT's own
    table takes other rows meanwhile; an UPDATE's, DELETE's, MERGE's or
    upsert's waits (27000), and the schema stays (0A000)."""
    db = dsadb.connect()
    q = db.execute

    def rows(sql, want):
        check([tuple(r) for r in q(sql)], want, sql)

    def fails(sql, state):
        try:
            q(sql)
            check("no error", state, sql)
        except Exception as e:
            check(e.sqlstate, state, sql)
    q("CREATE TABLE audit (n serial PRIMARY KEY, what text)")
    q("CREATE TABLE t (id int PRIMARY KEY, v int)")
    q("CREATE TABLE src (id int, v int)")
    q("INSERT INTO src VALUES (10, 100), (11, 110), (12, 120)")
    q("CREATE FUNCTION t_before() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN INSERT INTO audit (what) VALUES "
      "(TG_OP || ' ' || COALESCE(NEW.id, OLD.id) || ' seen ' || (SELECT count(*) FROM audit)); "
      "IF TG_OP = 'DELETE' THEN RETURN OLD; END IF; RETURN NEW; END $$")
    q("CREATE TRIGGER t_b BEFORE INSERT OR UPDATE OR DELETE ON t FOR EACH ROW EXECUTE FUNCTION t_before()")
    for sql in ("INSERT INTO t VALUES (1, 10)", "INSERT INTO t VALUES (2, 20), (3, 30)",
                "INSERT INTO t SELECT * FROM src", "UPDATE t SET v = v + 1 WHERE id = 1",
                "UPDATE t SET v = v + 1 WHERE id > 10", "DELETE FROM t WHERE id = 12",
                "INSERT INTO t VALUES (1, 99) ON CONFLICT (id) DO UPDATE SET v = excluded.v",
                "UPDATE t SET v = s.v FROM src s WHERE t.id = s.id"):
        q(sql)
    rows("SELECT n, what FROM audit ORDER BY n",
         [(1, "INSERT 1 seen 0"), (2, "INSERT 2 seen 1"), (3, "INSERT 3 seen 2"), (4, "INSERT 10 seen 3"),
          (5, "INSERT 11 seen 4"), (6, "INSERT 12 seen 5"), (7, "UPDATE 1 seen 6"), (8, "UPDATE 11 seen 7"),
          (9, "UPDATE 12 seen 8"), (10, "DELETE 12 seen 9"), (11, "INSERT 1 seen 10"), (12, "UPDATE 1 seen 11"),
          (13, "UPDATE 10 seen 12"), (14, "UPDATE 11 seen 13")])
    rows("SELECT * FROM t ORDER BY id", [(1, 99), (2, 20), (3, 30), (10, 100), (11, 110)])
    fails("INSERT INTO t VALUES (2, 0)", "23505")
    rows("SELECT count(*) FROM audit", [(14,)])
    q("MERGE INTO t USING src s ON t.id = s.id WHEN MATCHED THEN UPDATE SET v = 0 WHEN NOT MATCHED THEN "
      "INSERT VALUES (s.id, s.v)")
    rows("SELECT what FROM audit WHERE n > 14 ORDER BY n",
         [("UPDATE 10 seen 14",), ("UPDATE 11 seen 15",), ("INSERT 12 seen 16",)])
    # A parent row made before its child is checked; a counter kept by each row.
    q("CREATE TABLE parent (id int PRIMARY KEY)")
    q("CREATE TABLE child (id int PRIMARY KEY, p int REFERENCES parent)")
    q("CREATE TABLE counters (k text PRIMARY KEY, n int)")
    q("INSERT INTO counters VALUES ('child', 0)")
    q("CREATE FUNCTION make_parent() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN INSERT INTO parent "
      "VALUES (NEW.p) ON CONFLICT DO NOTHING; UPDATE counters SET n = n + 1 WHERE k = 'child'; RETURN NEW; END $$")
    q("CREATE TRIGGER child_b BEFORE INSERT ON child FOR EACH ROW EXECUTE FUNCTION make_parent()")
    q("INSERT INTO child VALUES (1, 7), (2, 7), (3, 8)")
    rows("SELECT * FROM parent ORDER BY id", [(7,), (8,)])
    rows("SELECT * FROM counters", [("child", 3)])
    # A statement trigger through a function; an upsert's triggers in PostgreSQL's order.
    q("CREATE FUNCTION log_it(w text) RETURNS void LANGUAGE plpgsql AS $$ BEGIN INSERT INTO audit (what) "
      "VALUES (w); END $$")
    q("CREATE FUNCTION stmt_before() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN PERFORM log_it('statement ' || "
      "TG_OP); RETURN NULL; END $$")
    q("CREATE TRIGGER child_s BEFORE INSERT ON child FOR EACH STATEMENT EXECUTE FUNCTION stmt_before()")
    q("INSERT INTO child VALUES (6, 9)")
    rows("SELECT what FROM audit ORDER BY n DESC LIMIT 1", [("statement INSERT",)])
    q("CREATE TABLE u (id int PRIMARY KEY, v int)")
    q("INSERT INTO u VALUES (1, 1)")
    q("CREATE FUNCTION u_b() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN PERFORM log_it('upsert ' || TG_OP || "
      "' ' || NEW.id); RETURN NEW; END $$")
    q("CREATE TRIGGER u_b BEFORE INSERT OR UPDATE ON u FOR EACH ROW EXECUTE FUNCTION u_b()")
    rows("INSERT INTO u VALUES (1, 10), (2, 20) ON CONFLICT (id) DO UPDATE SET v = excluded.v RETURNING *",
         [(1, 10), (2, 20)])
    rows("SELECT what FROM audit WHERE what LIKE 'upsert%' ORDER BY n",
         [("upsert INSERT 1",), ("upsert UPDATE 1",), ("upsert INSERT 2",)])
    # An INSERT's table takes other rows meanwhile, even from an AFTER trigger of
    # the statement its trigger runs; an UPDATE's waits; the schema stays.
    q("CREATE TABLE a1 (id int PRIMARY KEY)")
    q("CREATE TABLE b1 (id int PRIMARY KEY)")
    q("CREATE FUNCTION a1_b() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN INSERT INTO b1 VALUES (NEW.id); "
      "RETURN NEW; END $$")
    q("CREATE FUNCTION b1_after() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN INSERT INTO a1 VALUES "
      "(NEW.id + 1000) ON CONFLICT DO NOTHING; RETURN NULL; END $$")
    q("CREATE TRIGGER a1_t BEFORE INSERT ON a1 FOR EACH ROW EXECUTE FUNCTION a1_b()")
    q("CREATE TRIGGER b1_a AFTER INSERT ON b1 FOR EACH ROW WHEN (NEW.id < 1000) EXECUTE FUNCTION b1_after()")
    q("INSERT INTO a1 VALUES (3)")
    rows("SELECT (SELECT array_agg(id ORDER BY id) FROM a1), (SELECT array_agg(id ORDER BY id) FROM b1)",
         [([3, 1003], [3, 1003])])
    q("CREATE FUNCTION self_up() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN UPDATE a1 SET id = id WHERE id = 3; "
      "RETURN NEW; END $$")
    q("CREATE TABLE a2 (id int PRIMARY KEY)")
    q("CREATE TRIGGER a1_u BEFORE UPDATE ON a1 FOR EACH ROW EXECUTE FUNCTION self_up()")
    fails("UPDATE a1 SET id = id + 0 WHERE id = 1003", "27000")
    q("CREATE FUNCTION ddl_before() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN CREATE TABLE scratch (x int); "
      "RETURN NEW; END $$")
    q("CREATE TRIGGER a2_b BEFORE INSERT ON a2 FOR EACH ROW EXECUTE FUNCTION ddl_before()")
    fails("INSERT INTO a2 VALUES (1)", "0A000")
    # A function the change calls writes too.
    q("CREATE FUNCTION bump() RETURNS int LANGUAGE plpgsql AS $$ BEGIN INSERT INTO audit (what) VALUES ('bump'); "
      "RETURN 1; END $$")
    q("CREATE TABLE e (id int, v int)")
    q("INSERT INTO e VALUES (1, bump())")
    q("UPDATE e SET v = bump() + v")
    rows("SELECT * FROM e", [(1, 2)])
    rows("SELECT count(*) FROM audit WHERE what = 'bump'", [(2,)])
    db.close()


def smallint_types(dsadb):
    """SMALLINT is a type of its own, as in PostgreSQL 17: its operators
    and the functions and aggregates that keep their argument's type give
    SMALLINT, which pg_typeof names, a new table's column keeps, and whose
    range an operation past it fails (22003); << keeps the low sixteen
    bits; a SMALLINT beside an INTEGER is INTEGER; and casts past an
    integer type's range fail with PostgreSQL's words."""
    db = dsadb.connect()
    q = db.execute
    q("CREATE TABLE s (a smallint, b int2, c integer, d bigint, e numeric, f float8, x smallint[])")
    q("INSERT INTO s VALUES (1, 2, 3, 4, 5.5, 6.5, '{1,2}'), (-7, 30000, 10, 11, 12, 13, '{3}')")
    first = "FROM s WHERE a = 1"

    def types(exprs, want):
        case(db, "SELECT %s %s" % (", ".join("pg_typeof(%s)" % e for e in exprs), first), [tuple(want)])

    types(["a", "a + b", "a - b", "a * b", "a / b", "a % b", "-a", "+a", "abs(a)", "@ a"], ["smallint"] * 10)
    types(["a & b", "a | b", "a # b", "~a", "a << 2", "a >> 1", "mod(a, b)", "a + '1'", "'1' + a", "a + NULL"],
          ["smallint"] * 10)
    types(["a + 1", "a + c", "a + d", "a + e", "a + f", "mod(a, 2)", "a::int", "c::smallint", "c::int2 + c::int2"],
          ["integer", "integer", "bigint", "numeric", "double precision", "integer", "integer", "smallint",
           "smallint"])
    types(["CASE WHEN a > 0 THEN a ELSE b END", "CASE WHEN a > 0 THEN a ELSE c END", "CASE WHEN a > 0 THEN a END",
           "CASE a WHEN 1 THEN b ELSE NULL END", "CASE WHEN a > 0 THEN a ELSE 0 END"],
          ["smallint", "integer", "smallint", "smallint", "integer"])
    types(["coalesce(a, b)", "coalesce(a, 0)", "nullif(a, b)", "nullif(a, 1)", "greatest(a, b)", "least(a, b, c)",
           "ARRAY[a, b]", "x", "x[1]", "(SELECT max(a) FROM s)"],
          ["smallint", "integer", "smallint", "smallint", "smallint", "integer", "smallint[]", "smallint[]",
           "smallint", "smallint"])
    case(db, "SELECT pg_typeof(max(a)), pg_typeof(min(a)), pg_typeof(sum(a)), pg_typeof(avg(a)), "
             "pg_typeof(count(a)), pg_typeof(bit_and(a)), pg_typeof(bit_or(a)), pg_typeof(bit_xor(a)), "
             "pg_typeof(any_value(a)), pg_typeof(array_agg(a)), pg_typeof(max(a) + max(b)) FROM s",
         [("smallint", "smallint", "bigint", "numeric", "bigint", "smallint", "smallint", "smallint", "smallint",
           "smallint[]", "smallint")])
    case(db, "SELECT pg_typeof(mode() WITHIN GROUP (ORDER BY a)), "
             "pg_typeof(percentile_disc(0.5) WITHIN GROUP (ORDER BY a)) FROM s", [("smallint", "smallint")])
    case(db, "SELECT pg_typeof(lag(a) OVER ()), pg_typeof(first_value(a) OVER ()), pg_typeof(max(a) OVER ()), "
             "pg_typeof(sum(a) OVER ()), pg_typeof(lag(a, 1, 0) OVER ()) " + first,
         [("smallint", "smallint", "smallint", "bigint", "integer")])
    case(db, "SELECT pg_typeof(x), pg_typeof(x + x) FROM (SELECT a FROM s UNION SELECT b FROM s) t(x) LIMIT 1",
         [("smallint", "smallint")])
    case(db, "SELECT pg_typeof(x) FROM (SELECT a FROM s UNION SELECT c FROM s) t(x) LIMIT 1", [("integer",)])
    case(db, "SELECT pg_typeof(x) FROM (VALUES (1::smallint), (NULL), (2::smallint)) t(x) LIMIT 1", [("smallint",)])
    case(db, "SELECT pg_typeof(x), x FROM (SELECT a FROM s UNION ALL SELECT 1) t(x) ORDER BY 2",
         [("integer", -7), ("integer", 1), ("integer", 1)])
    case(db, "SELECT pg_typeof(u), u FROM s, unnest(x) u ORDER BY u", [("smallint", 1), ("smallint", 2),
                                                                         ("smallint", 3)])
    case(db, "SELECT pg_typeof(y), y FROM (SELECT a + b AS y FROM s) t ORDER BY y", [("smallint", 3),
                                                                                     ("smallint", 29993)])
    # The type a new table or view takes.
    q("CREATE TABLE t2 AS SELECT a + b AS x, -a AS y, max(a) OVER () AS z, coalesce(a, b) AS w, a + 1 AS v FROM s")
    q("CREATE VIEW v2 AS SELECT a * b AS x, a & b AS y, ARRAY[a] AS z FROM s")
    case(db, "SELECT attrelid::regclass::text, attname, format_type(atttypid, atttypmod) FROM pg_attribute "
             "WHERE attrelid IN ('t2'::regclass, 'v2'::regclass) AND attnum > 0 ORDER BY 1, attnum",
         [("t2", "x", "smallint"), ("t2", "y", "smallint"), ("t2", "z", "smallint"), ("t2", "w", "smallint"),
          ("t2", "v", "integer"), ("v2", "x", "smallint"), ("v2", "y", "smallint"), ("v2", "z", "smallint[]")])
    # Its range.
    case(db, "SELECT a + b, a - b, b / 2, a * 2::smallint FROM s ORDER BY a",
         [(29993, -30007, 15000, -14), (3, -1, 1, 2)])
    for sql in ("SELECT 32767::smallint + 1::smallint", "SELECT (-32768)::smallint - 1::smallint",
                "SELECT 200::smallint * 200::smallint", "SELECT (-32768)::smallint / (-1)::smallint",
                "SELECT -((-32768)::smallint)", "SELECT abs((-32768)::smallint)", "SELECT a * b FROM s",
                "SELECT (SELECT max(b) FROM s) + (SELECT max(b) FROM s)", "SELECT 16384::smallint * 2::smallint",
                "SELECT sum(b + b) FROM s", "SELECT count(*) FROM s WHERE a * b > 0",
                "SELECT max(CASE WHEN a < 0 THEN b + b END) FROM s"):
        case(db, sql, "smallint out of range")
    case(db, "SELECT (-32768)::smallint % (-1)::smallint, 30000::smallint + 30000, b + b + 0 FROM s ORDER BY a",
         "smallint out of range")
    case(db, "SELECT (-32768)::smallint % (-1)::smallint, 30000::smallint + 30000, b + 0 + b FROM s ORDER BY a",
         [(0, 60000, 60000), (0, 60000, 4)])
    case(db, "SELECT 1::smallint << 15, 1::smallint << 16, (-1)::smallint >> 3, 16384::smallint << 1, "
             "3::smallint << 31, pg_typeof(1::smallint << 1::smallint)", [(-32768, 0, -1, -32768, 0, "smallint")])
    case(db, "SELECT 1 << 31, 1 << 32, -1 >> 40", [(-2147483648, 1, -1)])
    # Integer types' ranges, in PostgreSQL's words.
    for sql, want in (("SELECT 32768::smallint", "smallint out of range"),
                      ("SELECT CAST(70000 AS smallint)", "smallint out of range"),
                      ("SELECT 32767.6::smallint", "smallint out of range"),
                      ("SELECT 1e5::float8::smallint", "smallint out of range"),
                      ("SELECT '32768'::smallint", 'value "32768" is out of range for type smallint'),
                      ("SELECT CAST(' -32769 ' AS int2)", 'value " -32769 " is out of range for type smallint'),
                      ("SELECT 2147483648::int", "integer out of range"),
                      ("SELECT '2147483648'::int", 'value "2147483648" is out of range for type integer'),
                      ("SELECT 99999999999999999999::bigint", "bigint out of range"),
                      ("SELECT '99999999999999999999'::bigint",
                       'value "99999999999999999999" is out of range for type bigint'),
                      ("SELECT 2147483647 + 1", "integer out of range"),
                      ("SELECT 2147483647 * 2", "integer out of range"),
                      ("SELECT -(-2147483647 - 1)", "integer out of range"),
                      ("SELECT abs(-2147483647 - 1)", "integer out of range"),
                      ("SELECT 9223372036854775807::bigint + 1", "bigint out of range"),
                      ("SELECT 9223372036854775807::bigint * 2", "bigint out of range"),
                      ("INSERT INTO s (a) VALUES (32768)", "smallint out of range"),
                      ("SELECT * FROM pg_input_error_info('42000', 'smallint')",
                       [('value "42000" is out of range for type smallint', None, None, "22003")])):
        case(db, sql, want)
    case(db, "SELECT '-32768'::smallint, 32767::int2, '+7'::smallint", [(-32768, 32767, 7)])
    # Quoted literals and NULLs beside integers take their type.
    case(db, "SELECT pg_typeof(a & '3'), pg_typeof('3' | a), pg_typeof('1' << 1), pg_typeof(mod(a, '2')), "
             "pg_typeof(mod('2', a)), pg_typeof(CASE WHEN a > 0 THEN a ELSE '1' END), pg_typeof(nullif(NULL, a)), "
             "pg_typeof(nullif(NULL, c)), pg_typeof(NULL << 1), pg_typeof(a << NULL), '3' | a, c & '6', mod(c, '2') "
             + first, [("smallint", "smallint", "integer", "smallint", "smallint", "smallint", "smallint", "integer",
                        "integer", "smallint", 3, 2, 1)])
    case(db, "SELECT CASE WHEN false THEN 1 ELSE '2' END + 1, pg_typeof(CASE WHEN true THEN '2' ELSE 1 END), "
             "i << '10.0.0.0/8' FROM (SELECT '10.1.2.3'::inet AS i) t", [(3, "integer", True)])
    db.close()



def numeric_statistics(dsadb):
    """SUM of BIGINT and the statistical aggregates of exact values are
    numeric, as in PostgreSQL 17, to its last digit: the sum goes on past
    BIGINT's range; VAR and STDDEV come from the exact sums at the scale
    PostgreSQL's division picks, a window's too; of DOUBLEs they stay
    double precision. SIGN of an integer is double precision, ABS and SIGN
    of NULL too, and REGR_COUNT is a bigint."""
    db = dsadb.connect()
    q = db.execute
    q("CREATE TABLE g (s smallint, i integer, b bigint, n numeric, d float8)")
    q("INSERT INTO g VALUES (1, 2, 9223372036854775807, 1.5, 2.5), (3, 4, 1, 2.25, 3), (NULL, NULL, NULL, NULL, NULL)")
    case(db, "SELECT pg_typeof(sum(s)), pg_typeof(sum(i)), pg_typeof(sum(b)), pg_typeof(sum(n)), pg_typeof(sum(d)), "
             "pg_typeof(avg(b)), pg_typeof(stddev(s)), pg_typeof(variance(i)), pg_typeof(stddev_pop(b)), "
             "pg_typeof(var_samp(n)), pg_typeof(stddev(d)), pg_typeof(regr_count(d, d)) FROM g",
         [("bigint", "bigint", "numeric", "numeric", "double precision", "numeric", "numeric", "numeric", "numeric",
           "numeric", "double precision", "bigint")])
    case(db, "SELECT sum(b)::text, avg(b)::text, avg(i)::text, stddev(s)::text, stddev(i)::text, stddev(b)::text, "
             "stddev(n)::text, variance(s)::text, var_pop(i)::text, stddev_pop(b)::text, var_samp(n)::text, "
             "var_pop(b)::text FROM g",
         [("9223372036854775808", "4611686018427387904", "3.0000000000000000", "1.4142135623730950",
           "1.4142135623730950", "6521908912666391105", "0.53033008588991064330", "2.0000000000000000",
           "1.00000000000000000000", "4611686018427387903", "0.28125000000000000000",
           "21267647932558653957237540927630737409")])
    case(db, "SELECT (sum(b) OVER ())::text, (avg(b) OVER ())::text, (stddev(i) OVER ())::text FROM g LIMIT 1",
         [("9223372036854775808", "4611686018427387904", "1.4142135623730950")])
    case(db, "SELECT avg(x)::text, stddev(x)::text, variance(x)::text, stddev_pop(x)::text, var_pop(x)::text "
             "FROM (VALUES (1::bigint), (2), (4)) t(x)",
         [("2.3333333333333333", "1.5275252316519467", "2.3333333333333333", "1.2472191289246471",
           "1.5555555555555556")])
    case(db, "SELECT avg(x)::text, stddev(x)::text FROM (VALUES (1.5), (2.25), (4)) t(x)",
         [("2.5833333333333333", "1.2829003598617210")])
    case(db, "SELECT stddev(x)::text, var_pop(x)::text, variance(x)::text, stddev(DISTINCT x)::text "
             "FROM (VALUES (7), (7), (7)) t(x)", [("0", "0", "0", None)])
    case(db, "SELECT stddev(x), var_pop(x)::text, stddev_samp(x) FROM (VALUES (5)) t(x)", [(None, "0", None)])
    case(db, "SELECT stddev(x)::text, variance(x)::text FROM (VALUES (0.000001), (0.000002), (0.000004)) t(x)",
         [("0.0000015275252316519466579518", "0.0000000000023333333333333333")])
    case(db, "SELECT sum(x)::text, pg_typeof(sum(x)) FROM (VALUES (9223372036854775807::bigint), "
             "(9223372036854775807), (-1)) t(x)", [("18446744073709551613", "numeric")])
    case(db, "SELECT pg_typeof(sign(i)), pg_typeof(sign(b)), pg_typeof(sign(n)), pg_typeof(sign(d)), sign(-5), "
             "sign(0::bigint), sign(-2.5)::text, pg_typeof(abs(NULL)), pg_typeof(sign(NULL)), pg_typeof(abs(i)), "
             "pg_typeof(abs(b)) FROM g LIMIT 1",
         [("double precision", "double precision", "numeric", "double precision", -1.0, 0.0, "-1", "double precision",
           "double precision", "integer", "bigint")])
    db.close()


def integer_input(dsadb):
    """A string read as an exact number takes PostgreSQL 16's forms: 0x,
    0o and 0b integers and underscores between digits, in casts, quoted
    literals beside columns and inserts, with PostgreSQL's range errors;
    a decimal's text takes an exponent; misplaced underscores and digits
    of another base fail."""
    db = dsadb.connect()
    q = db.execute
    case(db, "SELECT '0x1F'::int, '-0x1F'::int, '0X1f'::int, ' 0x1F '::int, '0o17'::int, '0O17'::int, "
             "'0b101'::int, '0B101'::int, '+0x1F'::int, '+1_0'::int",
         [(31, -31, 31, 31, 15, 15, 5, 5, 31, 10)])
    case(db, "SELECT '1_000'::int, '1_000_000'::bigint, '-1_0'::smallint, '0x_1F'::int, '0x1_F'::int, "
             "'0x7FFFFFFF'::int, '-0x80000000'::int, '0x7FFF'::smallint, '-0x8000'::smallint, "
             "'0x7FFFFFFFFFFFFFFF'::bigint, '-0x8000000000000000'::bigint",
         [(1000, 1000000, -10, 31, 31, 2147483647, -2147483648, 32767, -32768, 9223372036854775807,
           -9223372036854775808)])
    case(db, "SELECT '1_000'::numeric::text, '1_000.000_1'::numeric::text, '0x1F'::numeric::text, "
             "'-0b11'::numeric::text, '1_0e1_0'::numeric::text, '1.50e1'::numeric::text, "
             "'0xFFFFFFFFFFFFFFFFFFFF'::numeric::text, '0x00000000000000000000001'::int",
         [("1000", "1000.0001", "31", "-3", "100000000000", "15.0", "1208925819614629174706175", 1)])
    for sql in ("SELECT '1__000'::int", "SELECT '_1000'::int", "SELECT '1000_'::int", "SELECT '0x'::int",
                "SELECT '0x1G'::int", "SELECT '0b102'::int", "SELECT '0o18'::int", "SELECT '0x1F.8'::numeric",
                "SELECT '1_000'::float8"):
        case(db, sql, "invalid")
    for sql, want in (("SELECT '0x80000000'::int", 'value "0x80000000" is out of range for type integer'),
                      ("SELECT '0x8000'::smallint", 'value "0x8000" is out of range for type smallint'),
                      ("SELECT '0x8000000000000000'::bigint",
                       'value "0x8000000000000000" is out of range for type bigint')):
        case(db, sql, want)
    case(db, "SELECT pg_input_is_valid('0x1F', 'integer'), pg_input_is_valid('1__0', 'integer'), "
             "pg_input_is_valid('0b2', 'bigint')", [(True, False, False)])
    q("CREATE TABLE z (i int, b bigint, n numeric, s smallint)")
    q("INSERT INTO z VALUES ('0x1F', '0b101', '1_000.5', '-0x8000'), ('1_000', '0x7FFFFFFFFFFFFFFF', '0xFF', '0o17')")
    case(db, "SELECT i, b, n::text, s FROM z ORDER BY i",
         [(31, 5, "1000.5", -32768), (1000, 9223372036854775807, "255", 15)])
    case(db, "SELECT count(*) FROM z WHERE i = '0x1F' OR i = '1_000'", [(2,)])
    case(db, "INSERT INTO z (i) VALUES ('0x80000000')", "out of range")
    db.close()

def text_kept_types(dsadb):
    """uuid, json, inet, cidr, macaddr and macaddr8 columns hold their
    text as PostgreSQL's input reads and its output writes it: a value
    that is none fails (22P02) on INSERT and UPDATE, pg_typeof, the
    catalogs and CREATE TABLE AS name the types, a quoted string compared
    with such a column reads as the type (keyed lookups too), and an inet
    cast to text keeps its mask."""
    db = dsadb.connect()
    q = db.execute
    q("CREATE TABLE pt (id integer PRIMARY KEY, u uuid, j json, i inet, c cidr, m macaddr, m8 macaddr8)")
    q("INSERT INTO pt VALUES (1, 'A0EEBC99-9C0B-4EF8-BB6D-6BB9BD380A11', '{\"a\": 1,  \"b\": [1, 2]}', "
      "'192.168.1.5/24', '10.1.0.0/16', '08-00-2B-01-02-03', '08:00:2b:01:02:03:04:05'), "
      "(2, '{a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a12}', '[1, \"x\"]', '::ffff:1.2.3.4', '2001:db8::/32', "
      "'0800.2b01.0204', '0800-2b01-0204'), (3, 'a0eebc999c0b4ef8bb6d6bb9bd380a13', '\"s\"', '10.0.0.1/32', "
      "'192.168/16', '08002b:010205', '08002b0102030406')")
    case(db, "SELECT id, u, j, i, c, m, m8 FROM pt ORDER BY id", [
        (1, "a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11", '{"a": 1,  "b": [1, 2]}', "192.168.1.5/24", "10.1.0.0/16",
         "08:00:2b:01:02:03", "08:00:2b:01:02:03:04:05"),
        (2, "a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a12", '[1, "x"]', "::ffff:1.2.3.4", "2001:db8::/32",
         "08:00:2b:01:02:04", "08:00:2b:ff:fe:01:02:04"),
        (3, "a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a13", '"s"', "10.0.0.1", "192.168.0.0/16", "08:00:2b:01:02:05",
         "08:00:2b:01:02:03:04:06")])
    case(db, "SELECT pg_typeof(u), pg_typeof(j), pg_typeof(i), pg_typeof(c), pg_typeof(m), pg_typeof(m8) "
             "FROM pt WHERE id = 1", [("uuid", "json", "inet", "cidr", "macaddr", "macaddr8")])
    case(db, "SELECT column_name, data_type, udt_name, character_maximum_length FROM information_schema.columns "
             "WHERE table_name = 'pt' ORDER BY ordinal_position",
         [("id", "integer", "int4", None), ("u", "uuid", "uuid", None), ("j", "json", "json", None),
          ("i", "inet", "inet", None), ("c", "cidr", "cidr", None), ("m", "macaddr", "macaddr", None),
          ("m8", "macaddr8", "macaddr8", None)])
    case(db, "SELECT format_type(atttypid, atttypmod) FROM pg_attribute WHERE attrelid = 'pt'::regclass "
             "AND attnum > 0 ORDER BY attnum",
         [("integer",), ("uuid",), ("json",), ("inet",), ("cidr",), ("macaddr",), ("macaddr8",)])
    for sql, want in (
            ("INSERT INTO pt (id, u) VALUES (4, 'a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a1')",
             'invalid input syntax for type uuid: "a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a1"'),
            ("INSERT INTO pt (id, u) VALUES (4, ' a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11')",
             'invalid input syntax for type uuid'),
            ("INSERT INTO pt (id, j) VALUES (4, '{\"a\": }')", "invalid input syntax for type json"),
            ("INSERT INTO pt (id, i) VALUES (4, '300.1.1.1')", 'invalid input syntax for type inet: "300.1.1.1"'),
            ("INSERT INTO pt (id, i) VALUES (4, ' 1.2.3.4')", 'invalid input syntax for type inet: " 1.2.3.4"'),
            ("INSERT INTO pt (id, c) VALUES (4, '10.1.0.1/16')", 'invalid cidr value: "10.1.0.1/16"'),
            ("INSERT INTO pt (id, m) VALUES (4, '0800:2b01:0203')",
             'invalid input syntax for type macaddr: "0800:2b01:0203"'),
            ("INSERT INTO pt (id, m8) VALUES (4, '08:00:2b-01:02:03:04:05')",
             'invalid input syntax for type macaddr8: "08:00:2b-01:02:03:04:05"'),
            ("UPDATE pt SET u = 'bad' WHERE id = 1", 'invalid input syntax for type uuid: "bad"'),
            ("SELECT id FROM pt WHERE u = 'nope'", 'invalid input syntax for type uuid: "nope"'),
            ("SELECT '{bad}'::inet[]", 'invalid input syntax for type inet: "bad"'),
            ("SELECT ' 1.2.3.4'::inet", 'invalid input syntax for type inet: " 1.2.3.4"'),
            ("SELECT '08:00:2b:01:02:03:04'::macaddr8", "invalid input syntax for type macaddr8")):
        case(db, sql, want)
    q("UPDATE pt SET u = 'B0EEBC99-9C0B-4EF8-BB6D-6BB9BD380A11', m = ' 8:0:2b:1:2:7 ' WHERE id = 3")
    case(db, "SELECT u, m FROM pt WHERE id = 3", [("b0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11", "08:00:2b:01:02:07")])
    case(db, "SELECT id FROM pt WHERE u = 'A0EEBC99-9C0B-4EF8-BB6D-6BB9BD380A11'", [(1,)])
    case(db, "SELECT id FROM pt WHERE u IN ('{A0EEBC99-9C0B-4EF8-BB6D-6BB9BD380A12}', "
             "'b0eebc999c0b4ef8bb6d6bb9bd380a11') ORDER BY id", [(2,), (3,)])
    case(db, "SELECT id FROM pt WHERE u > 'A0EEBC99-9C0B-4EF8-BB6D-6BB9BD380A11' ORDER BY id", [(2,), (3,)])
    case(db, "SELECT id FROM pt WHERE i = '::FFFF:1.2.3.4' OR c = '192.168/16' OR m = '0800.2b01.0203' "
             "ORDER BY id", [(1,), (2,), (3,)])
    case(db, "SELECT id, i::text, CAST(i AS varchar), host(i), c::text FROM pt ORDER BY id",
         [(1, "192.168.1.5/24", "192.168.1.5/24", "192.168.1.5", "10.1.0.0/16"),
          (2, "::ffff:1.2.3.4/128", "::ffff:1.2.3.4/128", "::ffff:1.2.3.4", "2001:db8::/32"),
          (3, "10.0.0.1/32", "10.0.0.1/32", "10.0.0.1", "192.168.0.0/16")])
    case(db, "SELECT pg_typeof(COALESCE(u, 'C0EEBC99-9C0B-4EF8-BB6D-6BB9BD380A11')), pg_typeof(u::text), "
             "pg_typeof(ARRAY[u]), pg_typeof(CASE WHEN id = 1 THEN i END) FROM pt WHERE id = 1",
         [("uuid", "text", "uuid[]", "inet")])
    q("CREATE TABLE pt2 AS SELECT u, j, c FROM pt WHERE id = 1")
    case(db, "SELECT column_name, data_type, udt_name FROM information_schema.columns WHERE table_name = 'pt2' "
             "ORDER BY ordinal_position", [("u", "uuid", "uuid"), ("j", "json", "json"), ("c", "cidr", "cidr")])
    case(db, "INSERT INTO pt2 (u) VALUES ('bad')", 'invalid input syntax for type uuid: "bad"')
    q("CREATE VIEW pv AS SELECT id, u, i FROM pt")
    case(db, "SELECT pg_typeof(u), pg_typeof(i) FROM pv WHERE id = 1", [("uuid", "inet")])
    case(db, "SELECT '{A0EEBC99-9C0B-4EF8-BB6D-6BB9BD380A11,a0eebc999c0b4ef8bb6d6bb9bd380a12}'::uuid[], "
             "pg_typeof('{}'::uuid[]), '{1.2.3.4/32,::1}'::inet[], '{08-00-2b-01-02-03}'::macaddr[], "
             "pg_typeof('{}'::json[])",
         [(["a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11", "a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a12"], "uuid[]",
           ["1.2.3.4", "::1"], ["08:00:2b:01:02:03"], "json[]")])
    q("CREATE TABLE pa (us uuid[], ns inet[])")
    q("INSERT INTO pa VALUES ('{A0EEBC99-9C0B-4EF8-BB6D-6BB9BD380A11,NULL}', '{1.2.3.4/32,::1}')")
    case(db, "INSERT INTO pa VALUES ('{bad}', NULL)", 'invalid input syntax for type uuid: "bad"')
    case(db, "SELECT us, ns, pg_typeof(us), pg_typeof(us[1]) FROM pa",
         [(["a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11", None], ["1.2.3.4", "::1"], "uuid[]", "uuid")])
    case(db, "SELECT column_name, data_type, udt_name FROM information_schema.columns WHERE table_name = 'pa' "
             "ORDER BY ordinal_position", [("us", "ARRAY", "_uuid"), ("ns", "ARRAY", "_inet")])
    case(db, "SELECT pg_typeof(gen_random_uuid()), pg_typeof(network('10.1.2.3/8')), "
             "pg_typeof(set_masklen('10.1.0.0/16'::cidr, 8)), pg_typeof(set_masklen('10.1.2.3/16'::inet, 8)), "
             "pg_typeof(broadcast('10.1.2.3/8')), pg_typeof(host('10.1.2.3/8'))",
         [("uuid", "cidr", "cidr", "inet", "inet", "text")])
    case(db, "SELECT '1.2.3.4'::inet::text, '1.2.3.4'::inet, '08:00:2b:01:02:03'::macaddr8, "
             "' 08:00:2b:01:02:03 '::macaddr, '0800.2b01.0203.0405'::macaddr8",
         [("1.2.3.4/32", "1.2.3.4", "08:00:2b:ff:fe:01:02:03", "08:00:2b:01:02:03", "08:00:2b:01:02:03:04:05")])
    q("CREATE TABLE pk (u uuid PRIMARY KEY, n integer)")
    q("INSERT INTO pk VALUES ('a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11', 1), ('a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a12', 2)")
    case(db, "SELECT n FROM pk WHERE u = 'A0EEBC99-9C0B-4EF8-BB6D-6BB9BD380A11'", [(1,)])
    case(db, "SELECT n FROM pk WHERE u >= 'A0EEBC99-9C0B-4EF8-BB6D-6BB9BD380A12'", [(2,)])
    q("INSERT INTO pk VALUES ('A0EEBC99-9C0B-4EF8-BB6D-6BB9BD380A11', 3) ON CONFLICT (u) DO UPDATE SET n = 4")
    q("DELETE FROM pk WHERE u = '{A0EEBC99-9C0B-4EF8-BB6D-6BB9BD380A12}'")
    case(db, "SELECT u, n FROM pk", [("a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11", 4)])
    q("CREATE FUNCTION fu(x uuid) RETURNS text LANGUAGE sql AS $$ SELECT pg_typeof(x)::text || ':' || x::text $$")
    case(db, "SELECT fu('A0EEBC99-9C0B-4EF8-BB6D-6BB9BD380A11')", [("uuid:a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11",)])
    q("CREATE FUNCTION fp() RETURNS text LANGUAGE plpgsql AS $$ DECLARE v uuid; i inet; BEGIN "
      "v := 'A0EEBC99-9C0B-4EF8-BB6D-6BB9BD380A11'; i := '1.2.3.4/32'; "
      "RETURN pg_typeof(v)::text || ' ' || v::text || ' ' || i::text; END $$")
    case(db, "SELECT fp()", [("uuid a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11 1.2.3.4/32",)])
    db.close()

def range_types(dsadb):
    """int4range, int8range, numrange, daterange, tsrange and tstzrange
    columns, casts and constructors hold PostgreSQL's text (discrete ones
    canonical, [lower,upper)), sort and compare as ranges, @>, <@, &&,
    <<, >>, &<, &>, -|-, +, * and - and the functions give PostgreSQL's
    results, and bad ranges fail as PostgreSQL's do."""
    from decimal import Decimal
    db = dsadb.connect()
    q = db.execute
    q("SET TIME ZONE 'UTC'")
    q("CREATE TABLE bk (id integer PRIMARY KEY, during tstzrange, slots int4range, price numrange, days daterange, "
      "ts tsrange, big int8range)")
    q("INSERT INTO bk VALUES (1, '[2020-01-01 10:00,2020-01-01 12:00)', '[1,5)', '[1.50,2.5)', "
      "'[2020-01-01,2020-01-10)', '[2020-01-01 10:00,2020-01-01 11:00]', '[1,10]'), "
      "(2, '[2020-01-01 11:00,2020-01-01 13:00)', '(4,9]', '[1.5,3)', '(2020-01-05,2020-01-07]', "
      "'(2020-01-01 09:00,)', '(5,)'), (3, 'empty', '[10,20)', '(,1]', 'empty', '(,)', 'empty'), "
      "(4, '(,2020-01-01 09:00]', '(,0)', NULL, '[2019-12-01,2019-12-02)', 'empty', '(,-5)')")
    case(db, "SELECT id, during, slots, price, days, ts, big FROM bk ORDER BY id", [
        (1, '["2020-01-01 10:00:00+00","2020-01-01 12:00:00+00")', "[1,5)", "[1.50,2.5)", "[2020-01-01,2020-01-10)",
         '["2020-01-01 10:00:00","2020-01-01 11:00:00"]', "[1,11)"),
        (2, '["2020-01-01 11:00:00+00","2020-01-01 13:00:00+00")', "[5,10)", "[1.5,3)", "[2020-01-06,2020-01-08)",
         '("2020-01-01 09:00:00",)', "[6,)"),
        (3, "empty", "[10,20)", "(,1]", "empty", "(,)", "empty"),
        (4, '(,"2020-01-01 09:00:00+00"]', "(,0)", None, "[2019-12-01,2019-12-02)", "empty", "(,-5)")])
    case(db, "SELECT pg_typeof(during), pg_typeof(slots), pg_typeof(price), pg_typeof(days), pg_typeof(ts), "
             "pg_typeof(big) FROM bk WHERE id = 1",
         [("tstzrange", "int4range", "numrange", "daterange", "tsrange", "int8range")])
    case(db, "SELECT column_name, data_type, udt_name FROM information_schema.columns WHERE table_name = 'bk' "
             "AND column_name <> 'id' ORDER BY ordinal_position",
         [("during", "tstzrange", "tstzrange"), ("slots", "int4range", "int4range"), ("price", "numrange", "numrange"),
          ("days", "daterange", "daterange"), ("ts", "tsrange", "tsrange"), ("big", "int8range", "int8range")])
    case(db, "SELECT '[1,5)'::int4range, '(1,5]'::int4range, '[1,5]'::int4range, '(1,5)'::int4range, "
             "'[5,5)'::int4range, 'EMPTY'::int4range, '[,5)'::int4range, '(,)'::int4range, ' [ 1 , 5 ) '::int4range",
         [("[1,5)", "[2,6)", "[1,6)", "[2,5)", "empty", "empty", "(,5)", "(,)", "[1,5)")])
    case(db, "SELECT '[1.5,2.50)'::numrange, '[1.50,1.5]'::numrange, '(2020-01-01,2020-02-01]'::daterange, "
             "'[2020-01-01 10:00,2020-01-01 10:00]'::tsrange",
         [("[1.5,2.50)", "[1.50,1.5]", "[2020-01-02,2020-02-02)", '["2020-01-01 10:00:00","2020-01-01 10:00:00"]')])
    case(db, "SELECT int4range(1, 5, '[]'), int8range(5, 10), numrange(1.5, 2.50, '()'), "
             "daterange('2020-01-01', '2020-01-03', '(]'), tsrange('2020-01-01 10:00', NULL), "
             "tstzrange(NULL, '2020-01-01 10:00+05'), int4range(NULL, NULL), int4range(5, 5)",
         [("[1,6)", "[5,10)", "(1.5,2.50)", "[2020-01-02,2020-01-04)", '["2020-01-01 10:00:00",)',
           '(,"2020-01-01 05:00:00+00")', "(,)", "empty")])
    case(db, "SELECT id FROM bk ORDER BY slots, id", [(4,), (1,), (2,), (3,)])
    case(db, "SELECT id FROM bk ORDER BY during DESC, id", [(2,), (1,), (4,), (3,)])
    case(db, "SELECT id FROM bk WHERE slots @> 4 ORDER BY id", [(1,)])
    case(db, "SELECT id FROM bk WHERE slots @> '[2,3)' OR '[12,13)' <@ slots ORDER BY id", [(1,), (3,)])
    case(db, "SELECT id FROM bk WHERE 5 <@ slots OR days @> '2020-01-06'::date ORDER BY id", [(1,), (2,)])
    case(db, "SELECT id FROM bk WHERE during @> '2020-01-01 11:30+00'::timestamptz OR "
             "ts @> '2020-01-01 08:30'::timestamp ORDER BY id", [(1,), (2,), (3,)])
    case(db, "SELECT a.id, b.id FROM bk a, bk b WHERE a.during && b.during AND a.id < b.id ORDER BY 1, 2", [(1, 2)])
    case(db, "SELECT id, slots << '[9,11)', slots >> '[0,1)', slots &< '[0,6)', slots &> '[3,4)', "
             "slots -|- '[5,6)' FROM bk ORDER BY id",
         [(1, True, True, True, False, True), (2, False, True, False, True, False),
          (3, False, True, False, True, False), (4, True, False, True, False, False)])
    case(db, "SELECT id, slots + '[3,12)', slots * '[3,12)', range_merge(slots, '[30,40)') FROM bk "
             "WHERE id IN (1, 2) ORDER BY id", [(1, "[1,12)", "[3,5)", "[1,40)"), (2, "[3,12)", "[5,10)", "[5,40)")])
    case(db, "SELECT '[1,5)'::int4range - '[3,12)'::int4range, '[1,5)'::int4range - '[0,2)'::int4range, "
             "'[1,5)'::int4range - '[0,9)'::int4range, '[1,5)'::int4range * '[6,7)'::int4range",
         [("[1,3)", "[2,5)", "empty", "empty")])
    case(db, "SELECT id, lower(slots), upper(slots), upper(price), lower(big), upper(big) FROM bk ORDER BY id",
         [(1, 1, 5, Decimal("2.5"), 1, 11), (2, 5, 10, Decimal("3"), 6, None), (3, 10, 20, Decimal("1"), None, None),
          (4, None, 0, None, None, -5)])
    case(db, "SELECT id, isempty(slots), lower_inc(slots), upper_inc(slots), lower_inf(slots), upper_inf(slots) "
             "FROM bk ORDER BY id",
         [(1, False, True, False, False, False), (2, False, True, False, False, False),
          (3, False, True, False, False, False), (4, False, False, False, True, False)])
    case(db, "SELECT pg_typeof(lower(slots)), pg_typeof(upper(big)), pg_typeof(lower(price)), "
             "pg_typeof(lower(days)), pg_typeof(lower(ts)), pg_typeof(lower(during)) FROM bk WHERE id = 1",
         [("integer", "bigint", "numeric", "date", "timestamp without time zone", "timestamp with time zone")])
    case(db, "SELECT slots, count(*) FROM (SELECT slots FROM bk UNION ALL SELECT '[1,4]'::int4range) s "
             "GROUP BY slots ORDER BY slots", [("(,0)", 1), ("[1,5)", 2), ("[5,10)", 1), ("[10,20)", 1)])
    case(db, "SELECT count(DISTINCT price), count(*) FROM (SELECT price FROM bk UNION ALL "
             "SELECT '[1.5000,2.5)'::numrange) s", [(3, 5)])
    case(db, "SELECT count(*) FROM bk WHERE price = '[1.5,2.5)' OR slots = '[5,10)'", [(2,)])
    q("CREATE TABLE bk2 AS SELECT id, slots, int4range(id, id + 2) AS r, slots * '[0,3)' AS cut FROM bk")
    case(db, "SELECT pg_typeof(slots), pg_typeof(r), pg_typeof(cut) FROM bk2 WHERE id = 1",
         [("int4range", "int4range", "int4range")])
    case(db, "SELECT id, r FROM bk2 ORDER BY r DESC", [(4, "[4,6)"), (3, "[3,5)"), (2, "[2,4)"), (1, "[1,3)")])
    q("CREATE TABLE uq (r numrange PRIMARY KEY)")
    q("INSERT INTO uq VALUES ('[1.5,2)')")
    case(db, "INSERT INTO uq VALUES ('[1.50,2.0)')", "duplicate")
    case(db, "SELECT r FROM uq WHERE r = '[1.500,2)'", [("[1.5,2)",)])
    for sql, want in (
            ("INSERT INTO bk (id, slots) VALUES (9, '[5,1)')",
             "range lower bound must be less than or equal to range upper bound"),
            ("INSERT INTO bk (id, slots) VALUES (9, '5')", 'malformed range literal: "5"'),
            ("INSERT INTO bk (id, slots) VALUES (9, '[a,5)')", 'invalid input syntax for type integer: "a"'),
            ("INSERT INTO bk (id, slots) VALUES (9, '[1,2147483647]')", "integer out of range"),
            ("INSERT INTO bk (id, ts) VALUES (9, '[\"a b\",c)')", 'invalid input syntax for type timestamp: "a b"'),
            ("SELECT int4range(1, 2, 'xx')", "invalid range bound flags"),
            ("SELECT '[1,5)'::int4range + '[7,9)'::int4range", "result of range union would not be contiguous"),
            ("SELECT '[1,9)'::int4range - '[4,6)'::int4range", "result of range difference would not be contiguous"),
            ("SELECT '[1,5)'::int4range @> '3'", 'malformed range literal: "3"')):
        case(db, sql, want)
    case(db, "SELECT '[1,2)'::int4range @> NULL::int, NULL::int4range @> 1, lower(NULL::int4range), "
             "lower('empty'::int4range), upper('[1,)'::int4range)", [(None, None, None, None, None)])
    db.close()

def statement_trigger_events(dsadb):
    """A statement trigger for several events fires once for each event a
    MERGE's clauses or an upsert can cause, in PostgreSQL 17's order
    (BEFORE: INSERT, UPDATE, DELETE; AFTER: DELETE, UPDATE, INSERT)."""
    db = dsadb.connect()
    q = db.execute
    q("CREATE TABLE tgt (id integer PRIMARY KEY, v integer, w integer)")
    q("CREATE TABLE src (id integer, v integer)")
    q("CREATE TABLE log (n serial, what text)")
    q("INSERT INTO tgt VALUES (1, 1, 1), (2, 2, 2), (3, 3, 3), (5, 5, 5)")
    q("INSERT INTO src VALUES (2, 20), (4, 40), (5, 50)")
    q("CREATE FUNCTION strg() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN INSERT INTO log (what) "
      "VALUES (TG_NAME || ' ' || TG_WHEN || ' ' || TG_OP); RETURN NULL; END $$")
    q("CREATE TRIGGER a AFTER INSERT OR UPDATE OR DELETE ON tgt FOR EACH STATEMENT EXECUTE FUNCTION strg()")
    q("CREATE TRIGGER c AFTER UPDATE OF w ON tgt FOR EACH STATEMENT EXECUTE FUNCTION strg()")

    def log(sql, want):
        q(sql)
        check([w for (w,) in q("SELECT what FROM log ORDER BY n")], want, sql)
        q("DELETE FROM log")
    log("MERGE INTO tgt t USING src s ON t.id = s.id WHEN MATCHED AND t.id = 2 THEN UPDATE SET v = s.v "
        "WHEN MATCHED THEN DELETE WHEN NOT MATCHED THEN INSERT VALUES (s.id, s.v, 0)",
        ["a AFTER DELETE", "a AFTER UPDATE", "a AFTER INSERT"])
    log("MERGE INTO tgt t USING src s ON t.id = s.id WHEN MATCHED THEN UPDATE SET w = 9 "
        "WHEN NOT MATCHED BY SOURCE THEN DELETE", ["a AFTER DELETE", "a AFTER UPDATE", "c AFTER UPDATE"])
    log("INSERT INTO tgt VALUES (2, 0, 0), (7, 7, 7) ON CONFLICT (id) DO UPDATE SET v = excluded.v",
        ["a AFTER UPDATE", "a AFTER INSERT"])
    log("INSERT INTO tgt VALUES (2, 0, 0), (8, 8, 8) ON CONFLICT (id) DO NOTHING", ["a AFTER INSERT"])
    log("MERGE INTO tgt t USING src s ON t.id = s.id WHEN MATCHED THEN DO NOTHING", [])
    # BEFORE: the DELETE event's trigger runs only for a MERGE that can
    # delete.
    q("CREATE FUNCTION btrg() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN IF TG_OP = 'DELETE' THEN "
      "RAISE EXCEPTION 'before delete'; END IF; RETURN NULL; END $$")
    q("CREATE TRIGGER b BEFORE INSERT OR UPDATE OR DELETE ON tgt FOR EACH STATEMENT EXECUTE FUNCTION btrg()")
    case(db, "MERGE INTO tgt t USING src s ON t.id = s.id WHEN MATCHED THEN UPDATE SET v = 0 "
             "WHEN NOT MATCHED BY SOURCE THEN DELETE", "before delete")
    log("MERGE INTO tgt t USING src s ON t.id = s.id WHEN MATCHED THEN UPDATE SET v = 0",
        ["a AFTER UPDATE"])
    db.close()


def set_functions(dsadb):
    """PostgreSQL's set-returning functions of the select list in FROM too
    (string_to_table, regexp_split_to_table, regexp_matches,
    generate_subscripts), and make_timestamp, make_timestamptz and
    make_time with fractional seconds."""
    db = dsadb.connect()
    case(db, "SELECT * FROM string_to_table('a,b,c', ',')", [("a",), ("b",), ("c",)])
    case(db, "SELECT x FROM string_to_table('a,b', ',') AS s (x)", [("a",), ("b",)])
    case(db, "SELECT w FROM regexp_split_to_table('a1b22c', '[0-9]+') AS w", [("a",), ("b",), ("c",)])
    case(db, "SELECT * FROM regexp_matches('a1b2', '([a-z])([0-9])', 'g')", [(["a", "1"],), (["b", "2"],)])
    case(db, "SELECT * FROM generate_subscripts(ARRAY[10, 20, 30], 1)", [(1,), (2,), (3,)])
    case(db, "SELECT i FROM generate_subscripts(ARRAY[10, 20, 30], 1, true) AS g (i)", [(3,), (2,), (1,)])
    case(db, "SELECT generate_subscripts(ARRAY['x', 'y'], 1)", [(1,), (2,)])
    case(db, "SELECT a[i] FROM (SELECT ARRAY[5, 6, 7] AS a) AS t, generate_subscripts(t.a, 1) AS g (i)",
         [(5,), (6,), (7,)])
    case(db, "SELECT t.id, w FROM (VALUES (1, 'p q'), (2, 'r')) AS t (id, s), regexp_split_to_table(t.s, ' ') AS w "
             "ORDER BY 1, 2", [(1, "p"), (1, "q"), (2, "r")])
    case(db, "SELECT t.id, w.x FROM (VALUES (1, 'p,q')) AS t (id, s) CROSS JOIN LATERAL string_to_table(t.s, ',') "
             "AS w (x)", [(1, "p"), (1, "q")])
    case(db, "SET TIME ZONE 'UTC'", [])
    case(db, "SELECT CAST(make_timestamp(2024, 1, 2, 3, 4, 5.5) AS text), CAST(make_time(1, 2, 3.5) AS text), "
             "CAST(make_timestamptz(2024, 7, 1, 12, 0, 0, 'Europe/Rome') AS text)",
         [("2024-01-02 03:04:05.5", "01:02:03.5", "2024-07-01 10:00:00+00:00")])
    case(db, "SELECT make_timestamp(2023, 2, 29, 0, 0, 0)", "date/time field value out of range")
    case(db, "SELECT make_timestamptz(2024, 1, 1, 0, 0, 0, 'Nowhere/City')", "not recognized")
    db.close()


def select_list_calls(dsadb):
    """Set-returning calls of a select list run in step, as PostgreSQL 10
    and later run them (a row for each row of the longest, NULLs where one
    has ended), inside other expressions too; jsonb_each and its kin give
    records, read whole, by field or as (call).*; a FULL JOIN of an empty
    input and a correlated one keeps the latter's rows."""
    db = dsadb.connect()
    case(db, "CREATE TABLE ts (id INT, a INT[], b TEXT[], n INT, j JSONB)", [])
    case(db, "INSERT INTO ts VALUES (1, ARRAY[1,2,3], ARRAY['x','y'], 2, '{\"k\": 1, \"m\": [2]}'), "
             "(2, ARRAY[4], ARRAY['p','q','r'], 0, '{}'), (3, NULL, ARRAY['z'], 3, '{\"t\": true}')", [])
    case(db, "SELECT id, unnest(a) AS x, unnest(b) AS y FROM ts ORDER BY id, x NULLS LAST, y",
         [(1, 1, "x"), (1, 2, "y"), (1, 3, None), (2, 4, "p"), (2, None, "q"), (2, None, "r"), (3, None, "z")])
    case(db, "SELECT upper(unnest(ARRAY['a','b'])), unnest(ARRAY[1,2]) * 10", [("A", 10), ("B", 20)])
    case(db, "SELECT id, unnest(a) + n FROM ts ORDER BY 1, 2", [(1, 3), (1, 4), (1, 5), (2, 4)])
    case(db, "SELECT id, generate_series(1, n) FROM ts WHERE n < 3 ORDER BY 1, 2", [(1, 1), (1, 2)])
    case(db, "SELECT DISTINCT unnest(b) FROM ts ORDER BY 1", [("p",), ("q",), ("r",), ("x",), ("y",), ("z",)])
    case(db, "SELECT count(*) FROM (SELECT unnest(a) FROM ts) s", [(4,)])
    case(db, "SELECT unnest(ARRAY[1,2]), unnest(ARRAY[3,4]), unnest(ARRAY[5,6,7]), generate_series(1,1)",
         [(1, 3, 5, 1), (2, 4, 6, None), (None, None, 7, None)])
    case(db, "SELECT generate_series(1, 3), generate_series(1, 2)", [(1, 1), (2, 2), (3, None)])
    case(db, "SELECT id, string_to_table('a,b', ','), regexp_split_to_table('x y z', ' ') FROM ts WHERE id = 1",
         [(1, "a", "x"), (1, "b", "y"), (1, None, "z")])
    case(db, "SELECT 1 + unnest(ARRAY[1,2]) FROM ts WHERE id = 1 UNION ALL SELECT 100 ORDER BY 1",
         [(2,), (3,), (100,)])
    case(db, "SELECT k, unnest(a), unnest(b) FROM (VALUES (1, ARRAY[1], ARRAY['x']), (2, CAST(NULL AS INT[]), "
             "ARRAY['y', 'w']), (3, ARRAY[5, 6], ARRAY['k'])) t(k, a, b) ORDER BY k",
         [(1, 1, "x"), (2, None, "y"), (2, None, "w"), (3, 5, "k"), (3, 6, None)])
    case(db, "SELECT t.k, z.* FROM (VALUES (1, CAST(NULL AS INT[]), ARRAY['y']), (2, ARRAY[5], ARRAY['k'])) "
             "t(k, a, b), LATERAL ROWS FROM (UNNEST(t.a), UNNEST(t.b)) AS z(x, y) ORDER BY 1",
         [(1, None, "y"), (2, 5, "k")])
    case(db, "SELECT CAST(jsonb_each(j) AS TEXT) FROM ts WHERE id = 1", [("(k,1)",), ("(m,[2])",)])
    case(db, "SELECT CAST(jsonb_each_text('{\"a\": 1}') AS TEXT), CAST(pg_typeof(jsonb_each(j)) AS TEXT) "
             "FROM ts WHERE id = 3", [("(a,1)", "record")])
    case(db, "SELECT id, (jsonb_each_text(j)).key, (jsonb_each_text(j)).value FROM ts ORDER BY 1, 2",
         [(1, "k", "1"), (1, "m", "[2]"), (3, "t", "true")])
    case(db, "SELECT (jsonb_each_text('{\"a\": 1, \"b\": 2}')).* ORDER BY 1", [("a", "1"), ("b", "2")])
    case(db, "SELECT sum(unnest(a)) FROM ts", "aggregate function calls cannot contain set-returning function calls")
    case(db, "SELECT ?, generate_series(1, ?) FROM ts WHERE id = ? ORDER BY 2", [("a", 1), ("a", 2)], ["a", 2, 1])
    case(db, "SELECT generate_series(1, ?), generate_series(?, 3)", [(1, 2), (2, 3)], [2, 2])
    # A lone generate_series is read as LIMIT asks, as PostgreSQL's
    # ProjectSet reads it: a billion rows, or an endless series, for three.
    case(db, "SELECT generate_series(1, 1000000000) LIMIT 3", [(1,), (2,), (3,)])
    case(db, "SELECT generate_series(1, 1000000000) * 2 AS d LIMIT 2 OFFSET 5", [(12,), (14,)])
    for sql in ("SET timestamptz_model = postgresql", "SET interval_model = postgresql"):
        run(db, sql)
    case(db, "SELECT CAST(generate_series(TIMESTAMP '2020-01-01', 'infinity'::timestamp, INTERVAL '1 year') AS TEXT) "
             "LIMIT 2", [("2020-01-01 00:00:00",), ("2021-01-01 00:00:00",)])
    case(db, "SELECT CAST(generate_series('-infinity'::timestamp, TIMESTAMP '2020-01-01', INTERVAL '1 day') AS TEXT) "
             "LIMIT 2", [("-infinity",), ("-infinity",)])
    case(db, "SELECT generate_series(1, 2) IS NULL, generate_series(1, 2) IN (2, 3), generate_series(1, 2) IS "
             "DISTINCT FROM 1, generate_series(1, 2) IS NOT NULL",
         [(False, False, False, True), (False, True, True, True)])
    case(db, "SELECT unnest(ARRAY[1, NULL]) IS NULL AS b", [(False,), (True,)])
    case(db, "SELECT generate_series(1, 10, 0)", "step size cannot equal zero")
    case(db, "SELECT * FROM generate_series(TIMESTAMP '2020-01-01', TIMESTAMP '2020-02-01', INTERVAL '0 days')",
         "step size cannot equal zero")
    db.close()


def numeric_series(dsadb):
    """generate_series of NUMERIC bounds or step, as PostgreSQL's: the
    start as it is, then each value the last plus the step with the larger
    of their scales; in FROM, in a select list, over a FROM item's columns
    and after grouping."""
    D = decimal.Decimal
    db = dsadb.connect()
    case(db, "SELECT * FROM generate_series(1.0, 2.0, 0.25)",
         [(D("1.0"),), (D("1.25"),), (D("1.50"),), (D("1.75"),), (D("2.00"),)])
    case(db, "SELECT generate_series(1.5, 3.5, 0.5)", [(D("1.5"),), (D("2.0"),), (D("2.5"),), (D("3.0"),), (D("3.5"),)])
    case(db, "SELECT * FROM generate_series(1, 3.5)", [(D("1"),), (D("2"),), (D("3"),)])
    case(db, "SELECT generate_series(1, 2, 0.333)", [(D("1"),), (D("1.333"),), (D("1.666"),), (D("1.999"),)])
    case(db, "SELECT generate_series(5.5, 1, -1.25)", [(D("5.5"),), (D("4.25"),), (D("3.00"),), (D("1.75"),)])
    case(db, "SELECT * FROM generate_series(1.5, 3) WITH ORDINALITY", [(D("1.5"), 1), (D("2.5"), 2)])
    case(db, "SELECT x, generate_series(x, x + 1, 0.5) FROM (VALUES (1.5), (10.25)) t(x) ORDER BY 1, 2",
         [(D("1.5"), D("1.5")), (D("1.5"), D("2.0")), (D("1.5"), D("2.5")), (D("10.25"), D("10.25")),
          (D("10.25"), D("10.75")), (D("10.25"), D("11.25"))])
    case(db, "SELECT t.x, g FROM (VALUES (1.5), (2.0)) t(x), generate_series(t.x, 3, 0.75) AS g ORDER BY 1, 2",
         [(D("1.5"), D("1.5")), (D("1.5"), D("2.25")), (D("1.5"), D("3.00")), (D("2.0"), D("2.0")),
          (D("2.0"), D("2.75"))])
    case(db, "SELECT sum(g), count(*), min(g), max(g) FROM generate_series(0.01, 100, 0.01) AS g",
         [(D("500050.00"), 10000, D("0.01"), D("100.00"))])
    case(db, "SELECT generate_series(min(x), max(x), 0.5) FROM (VALUES (1.0), (2.0)) t(x)",
         [(D("1.0"),), (D("1.5"),), (D("2.0"),)])
    case(db, "SELECT generate_series(12345678901234567890.5, 12345678901234567892, 1)",
         [(D("12345678901234567890.5"),), (D("12345678901234567891.5"),)])
    case(db, "SELECT generate_series(1.5, NULL::numeric), generate_series(3, 1, 0.5)", [])
    case(db, "SELECT generate_series(0.1, 0.3, 0.1) = 0.3", [(False,), (False,), (True,)])
    case(db, "SELECT * FROM generate_series(1.5, 3.5, 0.0)", "step size cannot equal zero")
    db.close()


def array_sets(dsadb):
    """PostgreSQL's a @> b, a <@ b and a && b on arrays, as sets of their
    elements: NULL elements equal none, an empty array is in any other."""
    db = dsadb.connect()
    t, f = True, False
    for sql, want in (
            ("ARRAY[1,2,3] @> ARRAY[2,3]", t), ("ARRAY[1,2,3] @> ARRAY[2,4]", f),
            ("ARRAY[2,3] <@ ARRAY[1,2,3]", t), ("ARRAY[1,4] <@ ARRAY[1,2,3]", f),
            ("ARRAY[1,2] && ARRAY[2,5]", t), ("ARRAY[1,2] && ARRAY[3,5]", f),
            ("ARRAY[1,NULL] @> ARRAY[NULL]::INTEGER[]", f), ("ARRAY[1,NULL] && ARRAY[NULL,3]", f),
            ("ARRAY[NULL]::INTEGER[] <@ ARRAY[1,NULL]", f),
            ("ARRAY[1,2] @> ARRAY[]::INTEGER[]", t), ("ARRAY[]::INTEGER[] <@ ARRAY[1]", t),
            ("ARRAY[]::INTEGER[] <@ ARRAY[]::INTEGER[]", t), ("ARRAY[]::INTEGER[] && ARRAY[1]", f),
            ("ARRAY[1,1,1] @> ARRAY[1,1,1,1]", t), ("ARRAY[3,1] @> ARRAY[1,3,3]", t),
            ("ARRAY[1.5,2] @> ARRAY[2.0]", t), ("ARRAY[1,2] @> '{1}'", t), ("'{1,2}' <@ ARRAY[1,2,3]", t),
            ("ARRAY['a','b'] && '{b,c}'", t), ("ARRAY['a','b'] @> '{B}'", f),
            ("NULL::INTEGER[] @> ARRAY[1]", None), ("ARRAY[1] && NULL::INTEGER[]", None),
            ("arraycontains(ARRAY[1,2], ARRAY[2])", t), ("arraycontained(ARRAY[1,2], ARRAY[2])", f),
            ("arrayoverlap(ARRAY[1,2], ARRAY[2])", t),
            ("ARRAY[1] && ARRAY[1] = true", t), ("'{\"a\": 1, \"b\": 2}'::JSONB @> '{\"a\": 1}'", t)):
        case(db, "SELECT " + sql, [(want,)])
    case(db, "SELECT ARRAY[1,2] @> 1", "need arrays or documents")
    case(db, "SELECT 1 && 1", "&& needs arrays")
    case(db, "SELECT ARRAY[1,2] && ARRAY['x']", "different element types")
    case(db, "SELECT 5 & 3", [(1,)])
    case(db, "CREATE TABLE t (id INTEGER PRIMARY KEY, tags TEXT[], n INTEGER[])", [])
    case(db, "INSERT INTO t VALUES (1, ARRAY['a','b'], ARRAY[1,2]), (2, ARRAY['c'], ARRAY[3]), "
             "(3, NULL, ARRAY[]::INTEGER[])", [])
    case(db, "SELECT id FROM t WHERE tags @> ARRAY['a'] ORDER BY id", [(1,)])
    case(db, "SELECT id FROM t WHERE tags && '{c,z}' ORDER BY id", [(2,)])
    case(db, "SELECT id FROM t WHERE n <@ '{1,2,3}' ORDER BY id", [(1,), (2,), (3,)])
    case(db, "SELECT id FROM t WHERE NOT (tags && ARRAY['a']) ORDER BY id", [(2,)])
    case(db, "SELECT id FROM t WHERE tags @> ? ORDER BY id", [(1,)], [["b"]])
    case(db, "SELECT id FROM t WHERE n && ? ORDER BY id", [(1,), (2,)], [[2, 3]])
    case(db, "SELECT id FROM t WHERE n @> ? ORDER BY id", [(1,), (2,), (3,)], [[]])
    case(db, "SELECT ? @> ?, ? <@ ?", [(t, f)], [[1, 2], [2], [1, 2], [2]])
    db.close()


def array_functions(dsadb):
    """PostgreSQL's a[lo:hi] slices and its array functions: array_dims,
    array_ndims, array_positions, array_fill, array_reverse, array_sort
    and array_to_json; array || element and element || array, and
    array_append, array_prepend and array_cat with NULL arrays."""
    db = dsadb.connect()
    for sql, want in (
            ("(ARRAY[1,2,3,4])[2:3]", [2, 3]), ("(ARRAY[1,2,3,4])[2:]", [2, 3, 4]), ("(ARRAY[1,2,3,4])[:2]", [1, 2]),
            ("(ARRAY[1,2,3,4])[:]", [1, 2, 3, 4]), ("(ARRAY[1,2,3,4])[3:2]", []),
            ("(ARRAY[1,2,3,4])[-5:10]", [1, 2, 3, 4]),
            ("(ARRAY[1,2,3,4])[5:9]", []), ("(ARRAY[1,2,3,4])[NULL:2]", None), ("(ARRAY[1,2,3])[1:NULL]", None),
            ("(NULL::INTEGER[])[1:2]", None), ("ARRAY['a','b','c'][2:2]", ["b"]), ("(ARRAY[1,2,3])[1:2][2]", 2),
            ("(ARRAY[1,2,3])[1::INTEGER:2]", [1, 2]), ("('{1,2,3}'::INTEGER[])[2:3]", [2, 3]),
            ("array_dims(ARRAY[1,2,3])", "[1:3]"), ("array_dims(ARRAY[]::INTEGER[])", None),
            ("array_ndims(ARRAY[1,2])", 1), ("array_ndims(ARRAY[]::INTEGER[])", None),
            ("array_positions(ARRAY[1,2,1,NULL,1], 1)", [1, 3, 5]),
            ("array_positions(ARRAY[1,NULL,NULL], NULL)", [2, 3]),
            ("array_positions(ARRAY['a','b'], 'z')", []), ("array_positions(NULL::INTEGER[], 1)", None),
            ("array_fill(7, ARRAY[3])", [7, 7, 7]), ("array_fill('x'::TEXT, ARRAY[2], ARRAY[1])", ["x", "x"]),
            ("array_fill(7, ARRAY[0])", []), ("array_fill(NULL::INTEGER, ARRAY[2])", [None, None]),
            ("array_reverse(ARRAY[1,2,3])", [3, 2, 1]), ("array_reverse(NULL::INTEGER[])", None),
            ("array_sort(ARRAY[3,NULL,1,2])", [1, 2, 3, None]),
            ("array_sort(ARRAY[3,NULL,1,2], true)", [None, 3, 2, 1]),
            ("array_sort(ARRAY[3,NULL,1,2], false, true)", [None, 1, 2, 3]),
            ("array_sort(ARRAY[3,NULL,1,2], true, false)", [3, 2, 1, None]),
            ("array_sort(ARRAY['b','a','c'])", ["a", "b", "c"]),
            ("array_to_json(ARRAY[1,2])", "[1,2]")):
        case(db, "SELECT " + sql, [(want,)])
    case(db, "SELECT 'abc'[1:2]", "only an array has slices")
    case(db, "SELECT array_fill(7, ARRAY[2,2])", "one dimension")
    case(db, "SELECT array_fill(7, ARRAY[2], ARRAY[0])", "start at 1")
    case(db, "SELECT array_fill(7, NULL)", "cannot be null")
    case(db, "SELECT array_sort(5)", "needs an array")
    case(db, "CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER[])", [])
    case(db, "INSERT INTO t VALUES (1, ARRAY[5,6,7]), (2, NULL), (3, ARRAY[]::INTEGER[])", [])
    case(db, "SELECT id, a[2:], a[:1], a[?:?] FROM t ORDER BY id",
         [(1, [6, 7], [5], [5, 6]), (2, None, None, None), (3, [], [], [])], [1, 2])
    # array || element and element || array, array_append and its kin: a
    # NULL array is none, as in PostgreSQL (array || NULL array stays NULL,
    # SQL:2023 6.37's).
    for sql, want in (
            ("ARRAY[1,2] || 3", [1, 2, 3]), ("0 || ARRAY[1,2]", [0, 1, 2]),
            ("ARRAY[1,2] || NULL::INTEGER", [1, 2, None]), ("NULL::INTEGER[] || 1", [1]), ("2 || NULL::INTEGER[]", [2]),
            ("ARRAY[1.5] || 2", [decimal.Decimal("1.5"), decimal.Decimal("2")]),
            ("pg_typeof(ARRAY[1] || 2.5)::text", "numeric[]"), ("pg_typeof(ARRAY[1] || 3::bigint)::text", "bigint[]"),
            ("ARRAY['a'] || 'b'::text", ["a", "b"]), ("ARRAY[1] || '{2,3}'", [1, 2, 3]), ("'{0}' || ARRAY[1]", [0, 1]),
            ("ARRAY[1] || ARRAY[2] || 3 || ARRAY[4]", [1, 2, 3, 4]), ("ARRAY[true] || false", [True, False]),
            ("array_append(NULL::INTEGER[], 1)", [1]), ("array_prepend(0, NULL::INTEGER[])", [0]),
            ("array_cat(NULL::INTEGER[], ARRAY[2])", [2]), ("array_cat(ARRAY[1], NULL::INTEGER[])", [1]),
            ("array_cat(NULL::INTEGER[], NULL::INTEGER[])", None), ("ARRAY[1] || NULL::INTEGER[]", None)):
        case(db, "SELECT " + sql, [(want,)])
    case(db, "SELECT ARRAY['a'] || 'b'", "malformed array literal")
    case(db, "SELECT ARRAY[1] || 'x'::text", "an array and an element")
    case(db, "UPDATE t SET a = a || id RETURNING id, a", [(1, [5, 6, 7, 1]), (2, [2]), (3, [3])])
    case(db, "UPDATE t SET a = 0 || a WHERE id = 3 RETURNING a", [([0, 3],)])
    case(db, ("WITH RECURSIVE r (n, path) AS (SELECT 1, ARRAY[1] UNION ALL SELECT n + 1, path || (n + 1) FROM r "
              "WHERE n < 4) SELECT path FROM r ORDER BY n DESC LIMIT 1"), [([1, 2, 3, 4],)])
    db.close()


def operators(dsadb):
    """PostgreSQL's ^ (left to right, above * and below a sign), |/, ||/
    and @, and its casts between booleans and integers."""
    db = dsadb.connect()
    for sql, want in (
            ("2 ^ 10, 2 ^ -1, 2.5 ^ 2, 4 ^ 0.5", (1024.0, 0.5, decimal.Decimal("6.25"), 2.0)),
            ("-2 ^ 2, 2 * 3 ^ 2, 2 ^ 3 ^ 2, 2 ^ (3 ^ 2)", (4.0, 18.0, 64.0, 512.0)),
            ("pg_typeof(2 ^ 10), pg_typeof(2.5 ^ 2), power(2, 3)", ("double precision", "numeric", 8)),
            ("|/ 16, ||/ 27, |/ 16 + 9, @ -5, @ 3 - 5", (4.0, 3.0, 5.0, 5, 2)),
            ("TRUE::INTEGER, CAST(FALSE AS INTEGER), CAST(TRUE AS BIGINT)", (1, 0, 1)),
            ("0::BOOLEAN, 5::BOOLEAN, 1::BOOLEAN", (False, True, True)),
            ("'yes'::BOOLEAN, 'no'::BOOLEAN, ' On '::BOOLEAN, 'OFF'::BOOLEAN", (True, False, True, False)),
            ("'y'::BOOLEAN, 'n'::BOOLEAN, 't'::BOOLEAN, 'F'::BOOLEAN, '1'::BOOLEAN", (True, False, True, False, True)),
            ("'unknown'::BOOLEAN, 5 & 3, 5 # 3", (None, 1, 6))):
        case(db, "SELECT " + sql, [want])
    case(db, "SELECT sum(x::INTEGER) FROM (VALUES (true), (false), (true)) AS v (x)", [(2,)])
    case(db, "SELECT x ^ 2 FROM (VALUES (3), (NULL)) AS v (x)", [(9.0,), (None,)])
    case(db, "SELECT ? ^ 2", [(9.0,)], [3])
    case(db, "SELECT 'maybe'::BOOLEAN", "invalid BOOLEAN")
    case(db, "SELECT TRUE::NUMERIC", "incompatible")
    db.close()


def numeric_power(dsadb):
    """power and ^ typed as PostgreSQL resolves them (a numeric where one
    meets no double, else a double), a numeric power at PostgreSQL's scale
    (16 significant digits at least, never fewer places than an operand),
    rounded half away from zero; doubles that underflow fail; a double's
    text is the shortest that reads back, laid out as float8 output."""
    db = dsadb.connect()
    for sql, want in (
            ("power(2.5, 2)", "6.2500000000000000"), ("power(2.5, 3)", "15.625000000000000"),
            ("power(2.5, -2)", "0.1600000000000000"), ("power(1.5, -3)", "0.2962962962962963"),
            ("power(-1.5, -3)", "-0.2962962962962963"), ("power(3.0, -5)", "0.004115226337448560"),
            ("power(10.0, 3)", "1000.0000000000000"), ("power(0.1, 3)", "0.0010000000000000000"),
            ("power(0.5, 23)", "0.0000001192092895507813"), ("power(-0.5, 23)", "-0.0000001192092895507813"),
            ("power(2.0, 100)", "1267650600228229401496703205376.0"), ("power(99999.5, 3)", "999985000074999.88"),
            ("power(1.23456789012345678901234, 2)", "1.52415787532388367504952"),
            ("power(1.23456789012345678901234, -2)", "0.65610001180980016061329"),
            ("power(1.000001, 100000)", "1.1051708628171399"), ("power(1.1, 10)", "2.5937424601000000"),
            ("power(0.0, 2)", "0.0000000000000000"), ("power(0.0, 0)", "1.0000000000000000"),
            ("power(0.00000000000000000000, 0)", "1.00000000000000000000"), ("power(2.5, 0)", "1.0000000000000000"),
            ("power(2.5, 2.0)", "6.2500000000000000"), ("power(-2.0, 3.0)", "-8.0000000000000000"),
            ("power(100.0, 0.5)", "10.000000000000000"), ("power(4.0, 0.5)", "2.0000000000000000"),
            ("power(10.0, 0.5)", "3.1622776601683793"), ("power(2, 3.5)", "11.313708498984760"),
            ("power(1000.0, 0.3333333333333333)", "9.9999999999999977"), ("power(0.5, 0.5)", "0.7071067811865475"),
            ("power(123.456, -1.5)", "0.0007290069984559876"), ("power(100.0, 1.5)", "1000.0000000000000"),
            ("power(1.000001, 1000000.5)", "2.7182818284592718"), ("power(1.0, 2147483648)", "1.0000000000000000"),
            ("power(1.5, 200.5)", "202440518355890068831634411684440407.4"),
            ("power(2.000000000000000000000, 0.5)", "1.414213562373095048802"),
            ("power(0.0, 0.5)", "0.0000000000000000"), ("power(4, 0.5)", "2.0000000000000000"),
            ("2.0 ^ -2", "0.2500000000000000"), ("power(2, 10)", "1024"), ("power(10, -3)", "0.001"),
            ("power(2, -44)", "5.684341886080802e-14"), ("power(12094, 4)", "2.1393402250106896e+16"),
            ("power(-19, 12)", "2.213314919066161e+15"), ("power(2::bigint, 62)", "4.611686018427388e+18"),
            ("1234567890123456::float8", "1.234567890123456e+15"), ("123456789012345.6::float8", "123456789012345.6"),
            ("0.00001234::float8", "1.234e-05"), ("1e15::float8", "1e+15"), ("1e14::float8", "100000000000000")):
        case(db, "SELECT CAST(" + sql + " AS TEXT)", [(want,)])
    for sql, want in (
            ("pg_typeof(power(2, 3))", "double precision"), ("pg_typeof(power(2.5, 2))", "numeric"),
            ("pg_typeof(power(2, 0.5))", "numeric"), ("pg_typeof(power(2.5, 2::float8))", "double precision"),
            ("pg_typeof(2::bigint ^ 2)", "double precision"), ("pg_typeof(power(NULL, 2.5))", "numeric")):
        case(db, "SELECT CAST(" + sql + " AS TEXT)", [(want,)])
    for sql, want in (
            ("power(0.0, -1)", "zero raised to a negative power is undefined"),
            ("power(0, -1)", "zero raised to a negative power is undefined"),
            ("power(0.0, -0.5)", "zero raised to a negative power is undefined"),
            ("power(-2.0, 0.5)", "a negative number raised to a non-integer power yields a complex result"),
            ("power(-8, 1.5::float8)", "a negative number raised to a non-integer power yields a complex result"),
            ("power(10, -400)", "underflow"), ("power(10, 400)", "overflow"),
            ("1e-300::float8 * 1e-300::float8", "underflow"), ("1e-300::float8 / 1e300::float8", "underflow"),
            ("exp(-1000::float8)", "underflow")):
        case(db, "SELECT " + sql, want)
    case(db, "SELECT power(x, 2), x ^ -1 FROM (VALUES (2.5), (NULL)) AS v (x) ORDER BY 1 NULLS FIRST",
         [(None, None), (decimal.Decimal("6.25"), decimal.Decimal("0.4"))])
    case(db, "SELECT CAST(power(?, 2) AS TEXT), CAST(power(2.5, ?) AS TEXT)", [("6.25", "6.2500000000000000")],
         [2.5, 2])
    # Exact powers on a midpoint of the last place round away from zero.
    for sql, want in (
            ("power(812.25, 3.5)", "15272636665.570313"), ("power(756.25, 3.5)", "11894025268.554688"),
            ("power(2.0, -23)", "0.0000001192092895507813"), ("power(6.25, 0.5)", "2.5000000000000000"),
            ("power(1.0201, 0.5)", "1.0100000000000000")):
        case(db, "SELECT CAST(" + sql + " AS TEXT)", [(want,)])
    db.close()


def numeric_math(dsadb):
    """sqrt, exp, ln and log of a numeric are PostgreSQL's numeric ones, at
    its scales (log(b, x) of integers too); |/ stays a double; the
    errors read as PostgreSQL's."""
    db = dsadb.connect()
    for sql, want in (
            ("sqrt(2.0)", "1.414213562373095"), ("sqrt(100.0)", "10.000000000000000"),
            ("sqrt(0.0001)", "0.01000000000000000"), ("sqrt(123456789.123)", "11111.11106609056"),
            ("sqrt(1.23456789012345678901234)", "1.11111110611111109936111"), ("sqrt(0.0)", "0.000000000000000"),
            ("sqrt(10000000000000000000000.0)", "100000000000.00000"),
            ("sqrt(2.00000000000000000000)", "1.41421356237309504880"),
            ("ln(2.0)", "0.6931471805599453"), ("ln(10.0)", "2.3025850929940457"), ("ln(1.0)", "0.0000000000000000"),
            ("ln(0.5)", "-0.6931471805599453"), ("ln(1000000.0)", "13.815510557964274"),
            ("ln(1.0000001)", "0.00000009999999500000033"), ("ln(2.00000000000000000000)", "0.69314718055994530942"),
            ("ln(0.000001)", "-13.815510557964274"),
            ("exp(1.0)", "2.7182818284590452"), ("exp(0.0)", "1.0000000000000000"), ("exp(2.5)", "12.182493960703473"),
            ("exp(-2.5)", "0.08208499862389880"), ("exp(10.0)", "22026.465794806717"),
            ("exp(50.0)", "5184705528587072464087.5"), ("exp(-50.0)", "0.0000000000000000000001928749847963918"),
            ("exp(1.00000000000000000000)", "2.71828182845904523536"), ("exp(0.5)", "1.6487212707001281"),
            ("log(100.0)", "2.0000000000000000"), ("log(2.0)", "0.3010299956639812"),
            ("log(0.001)", "-3.0000000000000000"),
            ("log10(100.0)", "2.0000000000000000"), ("log(2.0, 64.0)", "6.0000000000000000"),
            ("log(10.0, 1000.0)", "3.0000000000000000"), ("log(2.0, 3.0)", "1.5849625007211562"),
            ("log(1.5, 2.25)", "2.0000000000000000"), ("log(2, 64)", "6.0000000000000000"),
            ("sqrt(2)", "1.4142135623730951"), ("ln(2)", "0.6931471805599453"), ("exp(1)", "2.718281828459045"),
            ("|/ 16.0", "4")):
        case(db, "SELECT CAST(" + sql + " AS TEXT)", [(want,)])
    for sql, want in (
            ("pg_typeof(sqrt(2.0))", "numeric"), ("pg_typeof(sqrt(2))", "double precision"),
            ("pg_typeof(ln(2.0))", "numeric"), ("pg_typeof(exp(1))", "double precision"),
            ("pg_typeof(log(2, 64))", "numeric"), ("pg_typeof(|/ 16.0)", "double precision")):
        case(db, "SELECT CAST(" + sql + " AS TEXT)", [(want,)])
    for sql, want in (
            ("ln(0.0)", "cannot take logarithm of zero"), ("ln(-1.0)", "cannot take logarithm of a negative number"),
            ("ln(0)", "cannot take logarithm of zero"), ("sqrt(-1.0)", "cannot take square root of a negative number"),
            ("sqrt(-1)", "cannot take square root of a negative number"), ("log(1.0, 2.0)", "division by zero"),
            ("log(0.0, 2.0)", "cannot take logarithm of zero")):
        case(db, "SELECT " + sql, want)
    case(db, "SELECT CAST(sum(ln(x)) AS TEXT), CAST(sum(sqrt(x)) AS TEXT) FROM "
             "(SELECT CAST(g AS NUMERIC(10,2)) / 4 AS x FROM generate_series(1, 400) AS s(g)) AS v",
         [("1445.98295353528514054431", "2671.56376522076327507116")])
    db.close()


def numeric_results(dsadb):
    """ROUND and TRUNC with places give PostgreSQL's numeric of that many
    places, ROUND of a double without them takes a tie to the even
    integer, div gives a numeric, EXTRACT a numeric of every field, and
    date_trunc of a date the timestamptz of its midnight in the session's
    zone."""
    db = dsadb.connect()
    for sql, want in (
            ("round(2.5, 3)", "2.500"), ("trunc(2.5, 3)", "2.500"), ("round(2.12345, 2)", "2.12"),
            ("round(25, 1)", "25.0"), ("round(5, -1)", "10"), ("trunc(15, -1)", "10"), ("round(25, -1)", "30"),
            ("round(2147483647, -1)", "2147483650"), ("round(9223372036854775807, -1)", "9223372036854775810"),
            ("round(-2.5, 0)", "-3"), ("round(2.567, -1)", "0"), ("round(1234.5, -2)", "1200"),
            ("trunc(1234.5678, -2)", "1200"), ("round(12.345, 10)", "12.3450000000"),
            ("round(2.5::numeric(10,4), 2)", "2.50"), ("round(2.5)", "3"), ("trunc(-1.5)", "-1"),
            ("round(2.5::float8)", "2"), ("round(-2.5::float8)", "-2"), ("round(3.5::float8)", "4"),
            ("round(0.49999999999999994::float8)", "0"), ("round(-0.6::float8)", "-1"),
            ("round(4503599627370497::float8)", "4.503599627370497e+15"),
            ("div(7, 2)", "3"), ("div(-7, 2)", "-3"), ("div(7.5, 2)", "3"), ("div(2, 3)", "0"),
            ("div(100000000000000000000000000000, 3)", "33333333333333333333333333333"),
            ("div(7, 2) / 2", "1.5000000000000000"),
            ("extract(month FROM DATE '2021-03-04') / 2", "1.5000000000000000"),
            ("extract(year FROM DATE '2021-03-04')", "2021"), ("extract(epoch FROM DATE '2021-03-04')", "1614816000"),
            ("extract(epoch FROM TIMESTAMP '2021-01-01 10:20:30.5')", "1609496430.500000"),
            ("extract(second FROM TIMESTAMP '2021-01-01 10:20:30.5')", "30.500000"),
            ("extract(dow FROM DATE '2021-03-04')", "4"), ("extract(doy FROM DATE '2021-03-04')", "63"),
            ("extract(quarter FROM DATE '2021-03-04')", "1"), ("extract(hour FROM TIME '10:20:30')", "10"),
            ("CAST(date_trunc('month', DATE '2021-03-04') AS TIMESTAMP)", "2021-03-01 00:00:00"),
            ("CAST(date_trunc('day', DATE '2021-03-04') AS TIMESTAMP)", "2021-03-04 00:00:00")):
        case(db, "SELECT CAST(" + sql + " AS TEXT)", [(want,)])
    for sql, want in (
            ("pg_typeof(round(25, 1))", "numeric"), ("pg_typeof(trunc(25::bigint, 1))", "numeric"),
            ("pg_typeof(round(2.5::float8))", "double precision"), ("pg_typeof(div(7, 2))", "numeric"),
            ("pg_typeof(extract(year FROM DATE '2021-03-04'))", "numeric"),
            ("pg_typeof(extract(day FROM INTERVAL '5 days'))", "numeric"),
            ("pg_typeof(date_trunc('day', DATE '2021-03-04'))", "timestamp with time zone"),
            ("pg_typeof(round(NULL, 2))", "numeric")):
        case(db, "SELECT CAST(" + sql + " AS TEXT)", [(want,)])
    case(db, "SET TIME ZONE 'Asia/Tokyo'", [])
    case(db, "SELECT CAST(extract(epoch FROM date_trunc('month', DATE '2021-03-04')) AS TEXT)",
         [("1614524400.000000",)])
    case(db, "SELECT CAST(round(?, 1) AS TEXT), CAST(round(?, 2) AS TEXT)", [("25.0", "2.50")],
         [25, decimal.Decimal("2.5")])
    db.close()


def zone_fields(dsadb):
    """Time zones, dates and their fields as PostgreSQL reads them:
    TO_CHAR's TZ (the zone's abbreviation), OF, TZH and TZM, of a date
    (the timestamptz of its midnight) and of a timestamp (none); AT TIME
    ZONE's and timezone()'s zone texts, whose digits are POSIX's, west of
    Greenwich; SET TIME ZONE's plain numbers of hours (east) and its other
    texts; date_trunc's and EXTRACT's units in PostgreSQL's spellings,
    the decade, century and millennium, JULIAN, and their errors."""
    db = dsadb.connect()
    for sql in ("SET timestamptz_model = postgresql", "SET at_time_zone = postgresql",
                "SET interval_model = postgresql"):
        run(db, sql)
    case(db, "SET TIME ZONE 'UTC'", [])

    def text(sql, want):
        case(db, "SELECT CAST(" + sql + " AS TEXT)", [(want,)])

    stamp = "TIMESTAMPTZ '2020-01-01 12:00:00+00'"
    for zone, want in (("'+03'", "2020-01-01 09:00:00"), ("'+03:30'", "2020-01-01 08:30:00"),
                       ("'-05:30'", "2020-01-01 17:30:00"), ("'UTC+03'", "2020-01-01 09:00:00"),
                       ("'+3'", "2020-01-01 09:00:00"), ("'z'", "2020-01-01 12:00:00"),
                       ("'gmt'", "2020-01-01 12:00:00"), ("'<+0330>-3:30'", "2020-01-01 15:30:00"),
                       ("INTERVAL '+03:00'", "2020-01-01 15:00:00"), ("INTERVAL '-03:30'", "2020-01-01 08:30:00")):
        text(stamp + " AT TIME ZONE " + zone, want)
    case(db, "SELECT " + stamp + " AT TIME ZONE '+0330'", 'time zone "+0330" not recognized')
    case(db, "SELECT " + stamp + " AT TIME ZONE INTERVAL '1 day'", "must not include months or days")
    text("timezone('+03', " + stamp + ")", "2020-01-01 09:00:00")
    text("TIMESTAMP '2020-01-01 12:00:00' AT TIME ZONE '+03'", "2020-01-01 15:00:00+00")
    text("date_trunc('day', TIMESTAMPTZ '2020-01-01 01:00:00+00', '+03')", "2019-12-31 03:00:00+00")
    for zone, setting, shown, abbreviation in (
            ("'+03:30'", "+03:30", "2020-07-01 08:30:00-03:30", "[]"),
            ("'-05:30'", "-05:30", "2020-07-01 17:30:00+05:30", "[]"),
            ("'5.5'", "<+05:30>-05:30", "2020-07-01 17:30:00+05:30", "[+05:30]"),
            ("'-7'", "<-07>+07", "2020-07-01 05:00:00-07", "[-07]"),
            ("INTERVAL '-08:00' HOUR TO MINUTE", "<-08>+08", "2020-07-01 04:00:00-08", "[-08]"),
            ("'UTC'", "UTC", "2020-07-01 12:00:00+00", "[UTC]")):
        case(db, "SET TIME ZONE " + zone, [])
        case(db, "SELECT current_setting('TimeZone'), CAST(TIMESTAMPTZ '2020-07-01 12:00:00+00' AS TEXT), "
                 "to_char(TIMESTAMPTZ '2020-07-01 12:00:00+00', '[TZ]')", [(setting, shown, abbreviation)])
    case(db, "SET TIME ZONE '+0330'", 'invalid value for parameter "TimeZone": "+0330"')
    for sql, want in (
            ("to_char(TIMESTAMP '2020-07-01 12:00:00', 'HH24:MI [TZ] [tz] [OF] [TZH] [TZM]')",
             "12:00 [] [] [+00] [+00] [00]"),
            ("to_char(TIMESTAMP '2020-07-01 12:00:00', 'FMOF')", "+0"),
            ("to_char(DATE '2020-01-01', 'YYYY-MM-DD HH24:MI:SS TZ tz OF')", "2020-01-01 00:00:00 UTC utc +00"),
            ("to_char(DATE '2020-01-01', 'FMDD Month YYYY HH12 AM')", "1 January   2020 12 AM"),
            ("to_char(TIMESTAMP '2020-01-01 00:00:01', 'SSSS SSSSS FMSSSS')", "1 1 1"),
            ("to_char(TIMESTAMP '2020-01-09 00:00:01', 'W')", "2"),
            ("date_trunc('decade', TIMESTAMP '1999-01-01')", "1990-01-01 00:00:00"),
            ("date_trunc('decades', TIMESTAMP '1973-07-09 16:18:47')", "1970-01-01 00:00:00"),
            ("date_trunc('century', TIMESTAMP '2000-12-31')", "1901-01-01 00:00:00"),
            ("date_trunc('century', TIMESTAMP '2001-01-01')", "2001-01-01 00:00:00"),
            ("date_trunc('millennium', TIMESTAMP '2000-06-01')", "1001-01-01 00:00:00"),
            ("date_trunc('mil', TIMESTAMP '2001-06-01')", "2001-01-01 00:00:00"),
            ("date_trunc('c', DATE '0050-06-01')", "0001-01-01 00:00:00+00"),
            ("date_trunc('ms', TIMESTAMP '2020-01-01 12:00:00.123456')", "2020-01-01 12:00:00.123"),
            ("date_trunc('MILLISECONDS', TIMESTAMP '2020-01-01 12:00:00.123456')", "2020-01-01 12:00:00.123"),
            ("date_trunc('microseconds', TIMESTAMP '2020-01-01 12:00:00.123456')", "2020-01-01 12:00:00.123456"),
            ("date_trunc('hrs', TIMESTAMP '2020-01-01 12:34:56')", "2020-01-01 12:00:00"),
            ("extract(julian FROM TIMESTAMP '2020-01-01 12:00:00')", "2458850.50000000000000000000"),
            ("extract(julian FROM TIMESTAMP '2020-01-01 00:00:00')", "2458850.0000000000000000000000000000"),
            ("extract(julian FROM TIMESTAMP '0001-01-01 23:59:59.999999')", "1721426.99999999998842592593"),
            ("extract(julian FROM DATE '2020-01-01')", "2458850"), ("extract(j FROM DATE '2020-01-01')", "2458850"),
            ("extract(jd FROM DATE '2020-01-01')", "2458850"),
            ("extract(m FROM TIMESTAMP '2020-03-04 05:06:07')", "6"),
            ("extract(mm FROM TIMESTAMP '2020-03-04 05:06:07')", "6"),
            ("extract(years FROM TIMESTAMP '2020-03-04 05:06:07')", "2020"),
            ("extract(hours FROM TIMESTAMP '2020-03-04 05:06:07')", "5"),
            ("extract(secs FROM TIMESTAMP '2020-03-04 05:06:07.5')", "7.500000"),
            ("extract('year' FROM TIMESTAMP '2020-03-04 05:06:07')", "2020"),
            ("extract(\"YEAR\" FROM TIMESTAMP '2020-03-04 05:06:07')", "2020"),
            ("extract(timezone_m FROM TIMESTAMPTZ '2020-03-04 05:06:07+00')", "0"),
            ("date_part('hour', DATE '2020-03-04')", "0"), ("date_part('julian', DATE '2020-01-01')", "2458850"),
            ("date_part('j', TIMESTAMP '2020-01-01 18:00:00')", "2458850.75")):
        text(sql, want)
    for sql, want in (
            ("to_char(TIME '12:00:00', 'HH24 TZ')", "invalid format specification for an interval value"),
            ("date_trunc('timezone', TIMESTAMP '2020-01-01')",
             'unit "timezone" not supported for type timestamp without time zone'),
            ("date_trunc('foo', TIMESTAMP '2020-01-01')", 'unit "foo" not recognized'),
            ("date_trunc('dow', TIMESTAMP '2020-01-01')", 'unit "dow" not recognized'),
            ("extract(timezone FROM TIMESTAMP '2020-03-04 05:06:07')",
             'unit "timezone" not supported for type timestamp without time zone'),
            ("extract(foo FROM TIMESTAMP '2020-03-04 05:06:07')", 'unit "foo" not recognized'),
            ("extract(hour FROM DATE '2020-03-04')", 'unit "hour" not supported for type date'),
            ("extract(microseconds FROM DATE '2020-03-04')", 'unit "microseconds" not supported for type date'),
            ("extract(julian FROM TIME '12:00:00')", 'unit "julian" not supported for type time without time zone'),
            ("extract(day FROM TIME '12:00:00')", 'unit "day" not supported for type time without time zone'),
            ("extract(week FROM INTERVAL '10 days')", 'unit "week" not supported for type interval'),
            ("extract(dow FROM INTERVAL '1 day')", 'unit "dow" not supported for type interval'),
            ("date_part('timezone', DATE '2020-03-04')",
             'unit "timezone" not supported for type timestamp without time zone')):
        case(db, "SELECT " + sql, want)
    case(db, "SET TIME ZONE INTERVAL '+01:00' HOUR TO MINUTE", [])
    text("extract(julian FROM TIMESTAMPTZ '2020-01-01 12:00:00+00')", "2458850.54166666666666666667")
    # Abbreviations: fixed displacements before zones' names (CET is
    # +01:00 in July too); make_timestamptz's digits are ISO's.
    case(db, "SET TIME ZONE 'UTC'", [])
    july = "TIMESTAMPTZ '2020-07-01 12:00:00+00'"
    for sql, want in (
            (july + " AT TIME ZONE 'CET'", "2020-07-01 13:00:00"),
            (july + " AT TIME ZONE 'pst'", "2020-07-01 04:00:00"),
            ("TIMESTAMP '2020-07-01 12:00:00' AT TIME ZONE 'PDT'", "2020-07-01 19:00:00+00"),
            ("timezone('JST', " + july + ")", "2020-07-01 21:00:00"),
            ("make_timestamptz(2020, 7, 1, 12, 0, 0, 'PST')", "2020-07-01 20:00:00+00"),
            ("make_timestamptz(2020, 7, 1, 12, 0, 0, 'cet')", "2020-07-01 11:00:00+00"),
            ("make_timestamptz(2020, 7, 1, 12, 0, 0, '+03')", "2020-07-01 09:00:00+00"),
            ("make_timestamptz(2020, 7, 1, 12, 0, 0, 'UTC+3')", "2020-07-01 15:00:00+00"),
            ("date_trunc('day', TIMESTAMPTZ '2020-07-01 03:00:00+00', 'PST')", "2020-06-30 08:00:00+00"),
            ("TIMESTAMPTZ '2020-07-01 12:00:00 CEST'", "2020-07-01 10:00:00+00"),
            ("TIMESTAMPTZ '2020-01-01 12:00:00 PDT'", "2020-01-01 19:00:00+00"),
            ("TIMESTAMPTZ '2020-07-01 12:00:00 zulu'", "2020-07-01 12:00:00+00"),
            ("CAST('2020-07-01 12:00:00 PST' AS TIMESTAMP)", "2020-07-01 12:00:00")):
        text(sql, want)
    # Named zones' abbreviations, where the tz database is installed.
    if run(db, "SET TIME ZONE 'Europe/Rome'") != []:
        db.close()
        return
    for sql, want in (
            ("to_char(DATE '2020-01-01', 'YYYY-MM-DD HH24:MI:SS TZ tz OF TZH TZM')",
             "2020-01-01 00:00:00 CET cet +01 +01 00"),
            ("to_char(DATE '2020-07-01', 'HH24 TZ OF TZH:TZM')", "00 CEST +02 +02:00"),
            ("to_char(TIMESTAMPTZ '2020-07-01 12:00:00+00', 'HH24:MI TZ tz OF')", "14:00 CEST cest +02"),
            ("to_char(TIMESTAMPTZ '2020-07-01 12:00:00+00', 'tzh tzm of Of Tz')", "+02 00 +02 Of Tz"),
            ("to_char(TIMESTAMPTZ '2020-07-01 12:00:00+00', 'FMTZ FMtz FMOF')", "CEST cest +2"),
            ("to_char(TIMESTAMPTZ '2020-07-01 12:00:00+00', 'TZTH TZHTH OFth')", "CEST +02 +02"),
            ("to_char(TIMESTAMPTZ '1850-07-01 12:00:00+00', 'TZ OF')", "LMT +00:49")):
        text(sql, want)
    for zone, sql, want in (
            ("America/New_York", "to_char(TIMESTAMPTZ '2020-07-01 12:00:00+00', 'TZ') || "
                                 "to_char(TIMESTAMPTZ '2020-01-01 12:00:00+00', 'TZ')", "EDTEST"),
            ("EST5EDT", "to_char(TIMESTAMPTZ '2020-07-01 12:00:00+00', 'HH24:MI TZ tz OF')", "08:00 EDT edt -04"),
            ("America/St_Johns", "to_char(TIMESTAMPTZ '2020-01-01 12:00:00+00', 'TZ OF TZH TZM FMOF')",
             "NST -03:30 -03 30 -3:30"),
            ("Asia/Kathmandu", "to_char(TIMESTAMPTZ '2020-01-01 12:00:00+00', 'TZ OF')", "+0545 +05:45"),
            ("America/Sao_Paulo", "to_char(TIMESTAMPTZ '2020-07-01 12:00:00+00', 'TZ OF')", "-03 -03"),
            ("Europe/London", "to_char(TIMESTAMPTZ '2100-07-01 12:00:00+00', 'TZ')", "BST"),
            ("GMT", "current_setting('TimeZone') || to_char(TIMESTAMPTZ '2020-07-01 12:00:00+00', ' TZ')",
             "GMT GMT")):
        case(db, "SET TIME ZONE '%s'" % zone, [])
        text(sql, want)
    db.close()


def grouped_set_calls(dsadb):
    """Set-returning calls in the select list of a grouped or windowed
    query expand after grouping and windows, as PostgreSQL's do: each
    group's rows for its own, an aggregate's array unnested, a series
    between a group's bounds, calls inside larger items, parameters before
    and inside them, ORDER BY of an aggregate; and generate_series of a
    FROM item's columns (dates, timestamps, a text step, a BIGINT bound)."""
    db = dsadb.connect()
    for sql in ("SET default_null_order = nulls_last_on_asc_first_on_desc", "SET interval_model = postgresql",
                "SET timestamptz_model = postgresql", "SET at_time_zone = postgresql"):
        run(db, sql)
    case(db, "SET TIME ZONE 'UTC'", [])
    case(db, "CREATE TEMPORARY TABLE gt (a INTEGER, v INTEGER, d DATE)", [])
    case(db, "INSERT INTO gt VALUES (1, 10, DATE '2020-01-01'), (2, 20, DATE '2020-01-03'), "
             "(2, 30, DATE '2020-01-02'), (3, NULL, DATE '2020-01-05')", [])
    days = [("2020-01-0%d" % i,) for i in range(1, 6)]
    for sql, want, params in (
            ("SELECT a, generate_series(1, a) FROM gt GROUP BY a ORDER BY a, 2",
             [(1, 1), (2, 1), (2, 2), (3, 1), (3, 2), (3, 3)], None),
            ("SELECT a, generate_series(1, a) AS g FROM gt GROUP BY a ORDER BY a, g DESC",
             [(1, 1), (2, 2), (2, 1), (3, 3), (3, 2), (3, 1)], None),
            ("SELECT count(*), unnest(ARRAY[1, 2]) FROM gt", [(4, 1), (4, 2)], None),
            ("SELECT unnest(array_agg(v ORDER BY v)) FROM gt", [(10,), (20,), (30,), (None,)], None),
            ("SELECT CAST(CAST(generate_series(min(d), max(d), INTERVAL '1 day') AS DATE) AS TEXT) FROM gt",
             days, None),
            ("SELECT CAST(CAST(generate_series(min(d), max(d), '1 day') AS DATE) AS TEXT) AS day FROM gt",
             days, None),
            ("SELECT a, count(*) AS n, unnest(array_agg(v)) AS x FROM gt GROUP BY a HAVING count(*) > 1 "
             "ORDER BY 1, 3", [(2, 2, 20), (2, 2, 30)], None),
            ("SELECT a, unnest(array_agg(v)), unnest(ARRAY['p', 'q', 'r']) FROM gt GROUP BY a ORDER BY 1, 2, 3",
             [(1, 10, "p"), (1, None, "q"), (1, None, "r"), (2, 20, "p"), (2, 30, "q"), (2, None, "r"),
              (3, None, "p"), (3, None, "q"), (3, None, "r")], None),
            ("SELECT DISTINCT unnest(ARRAY[a, a]) FROM gt GROUP BY a ORDER BY 1", [(1,), (2,), (3,)], None),
            ("SELECT (jsonb_each(jsonb_object_agg(a, v))).key FROM (SELECT a, max(v) AS v FROM gt GROUP BY a) "
             "AS s ORDER BY 1", [("1",), ("2",), ("3",)], None),
            ("SELECT row_number() OVER (ORDER BY a) AS rn, generate_series(1, 2) AS g "
             "FROM (SELECT DISTINCT a FROM gt) AS s ORDER BY 1, 2",
             [(1, 1), (1, 2), (2, 1), (2, 2), (3, 1), (3, 2)], None),
            ("SELECT a, generate_series(1, a) FROM gt GROUP BY a ORDER BY count(*) DESC, 1, 2",
             [(2, 1), (2, 2), (1, 1), (3, 1), (3, 2), (3, 3)], None),
            ("SELECT sum(v), unnest(ARRAY[1, 2]) + 1 FROM gt", [(60, 2), (60, 3)], None),
            ("SELECT a, generate_series(1, a) + a FROM gt GROUP BY a ORDER BY 1, 2",
             [(1, 2), (2, 3), (2, 4), (3, 4), (3, 5), (3, 6)], None),
            ("SELECT a, generate_series(1, 2) FROM gt GROUP BY a ORDER BY 1, 2 LIMIT 3",
             [(1, 1), (1, 2), (2, 1)], None),
            ("SELECT a, generate_series(a, 3) FROM gt GROUP BY a UNION ALL SELECT 9, 9 ORDER BY 1, 2",
             [(1, 1), (1, 2), (1, 3), (2, 2), (2, 3), (3, 3), (9, 9)], None),
            ("SELECT count(*) AS n, generate_series(1, count(*)) AS k FROM gt",
             [(4, 1), (4, 2), (4, 3), (4, 4)], None),
            ("SELECT CAST(pg_typeof(generate_series(1, count(*))) AS TEXT) FROM gt LIMIT 1", [("bigint",)], None),
            ("SELECT a, generate_series(1, a) FROM gt WHERE v > ? GROUP BY a HAVING count(*) >= ? ORDER BY 1, 2",
             [(2, 1), (2, 2)], (5, 2)),
            ("SELECT ?, a, generate_series(1, a) FROM gt GROUP BY a ORDER BY 2, 3",
             [(7, 1, 1), (7, 2, 1), (7, 2, 2), (7, 3, 1), (7, 3, 2), (7, 3, 3)], (7,)),
            ("SELECT a, generate_series(?, a) FROM gt GROUP BY a ORDER BY 1, 2", [(2, 2), (3, 2), (3, 3)], (2,)),
            ("SELECT CAST(g AS TEXT) FROM gt, generate_series(gt.d, gt.d + 1, INTERVAL '1 day') AS g "
             "WHERE gt.a = 1 ORDER BY 1", [("2020-01-01 00:00:00+00",), ("2020-01-02 00:00:00+00",)], None),
            ("SELECT g FROM gt, generate_series(gt.a, gt.a + 1) AS g WHERE gt.a = 3 ORDER BY 1", [(3,), (4,)], None),
            ("SELECT CAST(g AS TEXT) FROM gt, generate_series(CAST(gt.d AS TIMESTAMP), "
             "CAST(gt.d AS TIMESTAMP) + INTERVAL '2 hours', '1 hour') AS g WHERE gt.a = 1 ORDER BY 1",
             [("2020-01-01 00:00:00",), ("2020-01-01 01:00:00",), ("2020-01-01 02:00:00",)], None)):
        case(db, sql, want, params)
    case(db, "SELECT sum(unnest(ARRAY[1, 2])) FROM gt",
         "aggregate function calls cannot contain set-returning function calls")
    db.close()


def json_records(dsadb):
    """jsonb_to_record and jsonb_to_recordset with a column definition
    list: members cast to the columns' types, JSON columns as they are,
    missing members and JSON nulls NULL, laterally and with parameters."""
    db = dsadb.connect()
    case(db, """SELECT * FROM jsonb_to_recordset('[{"a":1,"b":"x"},{"a":2}]') AS x(a int, b text)""",
         [(1, "x"), (2, None)])
    case(db, """SELECT * FROM jsonb_to_record('{"a":1,"b":"x","c":{"d":[1]},"e":true,"f":null}') """
             """AS x(a int, b text, c jsonb, e boolean, f text, g int)""", [(1, "x", '{"d": [1]}', True, None, None)])
    case(db, """SELECT * FROM jsonb_to_record('{"a":1}') AS (a int)""", [(1,)])
    case(db, """SELECT * FROM json_to_recordset('[{"a":1},{"a":2}]') WITH ORDINALITY AS x(a int)""",
         [(1, 1), (2, 2)])
    case(db, "SELECT * FROM jsonb_to_recordset(NULL) AS x(a int)", [])
    case(db, "SELECT * FROM jsonb_to_record(NULL) AS x(a int)", [(None,)])
    case(db, """SELECT * FROM jsonb_to_record('{"A":1,"a":2,"it''s":3}') AS x("A" int, a int, "it's" int)""",
         [(1, 2, 3)])
    case(db, """SELECT * FROM jsonb_to_record('{"n":"1.50","l":[1,2]}') AS x(n numeric(5,2), l int[])""",
         [(decimal.Decimal("1.50"), [1, 2])])
    case(db, """SELECT * FROM jsonb_to_recordset('[{"a":1}]')""", "column definition list is required")
    case(db, """SELECT * FROM jsonb_to_record('{"a":"x"}') AS x(a int)""", "invalid")
    case(db, "SELECT * FROM jsonb_to_recordset(?) AS x(id int, name text)", [(1, "a"), (2, None)],
         ['[{"id": 1, "name": "a"}, {"id": 2}]'])
    case(db, "CREATE TABLE t (id INTEGER PRIMARY KEY, j JSONB)", [])
    case(db, """INSERT INTO t VALUES (1, '[{"k":1},{"k":2}]'), (2, '[{"k":3}]'), (3, NULL)""", [])
    case(db, "SELECT t.id, x.k FROM t, jsonb_to_recordset(t.j) AS x(k int) ORDER BY 1, 2", [(1, 1), (1, 2), (2, 3)])
    case(db, "SELECT (SELECT count(*) FROM jsonb_to_recordset(t.j) AS r(k int)) FROM t ORDER BY id",
         [(2,), (1,), (0,)])
    case(db, "CREATE TABLE u (id INTEGER PRIMARY KEY, name TEXT)", [])
    case(db, "INSERT INTO u SELECT * FROM jsonb_to_recordset(?) AS x(id int, name text) "
             "ON CONFLICT (id) DO UPDATE SET name = EXCLUDED.name RETURNING id, name", [(1, "a"), (2, "b")],
         ['[{"id": 1, "name": "a"}, {"id": 2, "name": "b"}]'])
    db.close()


def json_populate(dsadb):
    """json[b]_populate_record and json[b]_populate_recordset, and the
    json[b]_to_record family: an object's members as the fields of a
    composite type (a table's row type too), each read as PostgreSQL 17
    reads it (json and jsonb the JSON itself, a composite type an object
    or a record literal, an array a JSON array or an array literal, any
    other type the text as its input reads it), base's fields where no
    member names them, laterally and with parameters, and the errors."""
    def state(db, sql, code, text=None):
        try:
            db.execute(sql)
            raise AssertionError(sql)
        except dsadb.Error as e:
            check(e.sqlstate, code, sql)
            if text:
                check(text in str(e), True, (sql, str(e)))
    db = dsadb.connect()
    for sql in ("CREATE TYPE pp AS (a integer, b text)",
                "CREATE TYPE qq AS (x pp, y integer[], z varchar(3), n numeric(5,2), d jsonb, j json)",
                "CREATE DOMAIN posint AS integer CHECK (VALUE > 0)",
                "CREATE TYPE rr AS (p posint, q text)",
                "CREATE TYPE mood AS ENUM ('sad', 'ok', 'happy')",
                "CREATE TYPE nest AS (p pp, m mood, t text[], js json[])",
                "CREATE TABLE pt (id integer, n text, d date, j jsonb, js json, p pp, arr integer[], f boolean, "
                "num numeric)"):
        case(db, sql, [])
    case(db, ('SELECT * FROM json_populate_record(NULL::pt, \'{"id": 1, "n": "x", "d": "2024-01-02", "j": {"k": '
              '[1]}, "js": {"q" :  1}, "p": {"a": 5, "b": "y"}, "arr": [1, 2], "f": true, "num": 1.50, "zz": 9}\')'),
         [(1, 'x', '2024-01-02', '{"k": [1]}', '{"q" :  1}', (5, 'y'), [1, 2], True, decimal.Decimal('1.50'))])
    case(db, ('SELECT * FROM jsonb_populate_record(NULL::pt, \'{"id": 2, "n": 7, "arr": "{3,4}", "p": "(6,z)", '
              '"js": {"q" :  1}}\')'),
         [(2, '7', None, None, '{"q": 1}', (6, 'z'), [3, 4], None, None)])
    case(db, ('SELECT * FROM json_populate_record(ROW(9, \'base\', NULL, NULL, NULL, NULL, NULL, NULL, NULL)::pt, '
              '\'{"n": null, "d": "2024-05-06"}\')'),
         [(9, None, '2024-05-06', None, None, None, None, None, None)])
    case(db, 'SELECT * FROM json_populate_record(NULL::pp, \'{"a": 1, "a": 2}\'), jsonb_populate_record(NULL::pp, '
             '\'{"a": 1, "a": 3, "A": 4}\')',
         [(2, None, 3, None)])
    case(db, 'SELECT * FROM json_populate_recordset(ROW(1, \'k\')::pp, \'[{"a": 5}, {}]\')',
         [(5, 'k'), (1, 'k')])
    case(db, 'SELECT * FROM jsonb_populate_recordset(NULL::pp, \'[{"a": 1, "b": "x"}, {"a": 2}, {}]\')',
         [(1, 'x'), (2, None), (None, None)])
    case(db, 'SELECT * FROM json_populate_recordset(NULL::pp, \'[{"a": 1, "b": "x"}, {"b": "q"}]\') WITH ORDINALITY',
         [(1, 'x', 1), (None, 'q', 2)])
    case(db, 'SELECT * FROM json_populate_recordset(NULL::pp, \'[{"a": 1}, {"b": "z"}]\') WITH ORDINALITY AS r (x, '
             'y, n)',
         [(1, None, 1), (None, 'z', 2)])
    case(db, 'SELECT * FROM json_populate_record(NULL::pp, \'{"a": 1}\') AS t (u, v) WHERE t.u = 1',
         [(1, None)])
    case(db, 'SELECT (json_populate_record(NULL::pp, \'{"a": 3}\')).a, json_populate_record(NULL::pp, \'{"a": 3, '
             '"b": "w"}\')::text, pg_typeof(json_populate_record(NULL::pp, \'{}\'))::text',
         [(3, '(3,w)', 'pp')])
    case(db, ("SELECT * FROM json_populate_record(NULL::pp, NULL), json_populate_record(ROW(1, 'k')::pp, NULL) AS "
              "b (c, d)"),
         [(None, None, 1, 'k')])
    case(db, "SELECT * FROM json_populate_recordset(NULL::pp, '[]'), jsonb_populate_recordset(NULL::pp, NULL)", [])
    case(db, ('SELECT b FROM json_populate_record(NULL::pp, \'{"b": {"z": [1, {"y" : null}]}}\') UNION ALL SELECT b '
              'FROM jsonb_populate_record(NULL::pp, \'{"b": {"z": [1, {"y" : null}]}}\') UNION ALL SELECT b FROM '
              'json_populate_record(NULL::pp, \'{"b": true}\') UNION ALL SELECT b FROM json_populate_record('
              'NULL::pp, \'{"b": "a\\nb\\u0041"}\')'),
         [('{"z": [1, {"y" : null}]}',), ('{"z": [1, {"y": null}]}',), ('true',), ('a\nbA',)])
    case(db, ('SELECT (json_populate_record(NULL::pp, \'{"a": " 12 "}\')).a, (json_populate_record(NULL::pp, \'{"a": '
              '-2147483648}\')).a, (json_populate_record(NULL::pp, \'{"a": "+5"}\')).a'),
         [(12, -2147483648, 5)])
    case(db, 'SELECT * FROM json_populate_record(NULL::pp, \'[1]\')', 'cannot call populate_composite on an array')
    case(db, "SELECT * FROM json_populate_record(NULL::pp, '5')", 'cannot call populate_composite on a scalar')
    case(db, "SELECT * FROM jsonb_populate_record(NULL::pp, 'null')", 'cannot call populate_composite on a scalar')
    state(db, 'SELECT * FROM json_populate_record(NULL::pp, \'{"a": "x"}\')', '22P02',
          'invalid input syntax for type integer: "x"')
    state(db, 'SELECT * FROM json_populate_record(NULL::pp, \'{"a": 1.5}\')', '22P02',
          'invalid input syntax for type integer: "1.5"')
    state(db, 'SELECT * FROM json_populate_record(NULL::pp, \'{"a": 1e2}\')', '22P02',
          'invalid input syntax for type integer: "1e2"')
    state(db, 'SELECT * FROM jsonb_populate_record(NULL::pp, \'{"a": true}\')', '22P02',
          'invalid input syntax for type integer: "true"')
    state(db, 'SELECT * FROM json_populate_record(NULL::pp, \'{"a": ""}\')', '22P02',
          'invalid input syntax for type integer: ""')
    state(db, 'SELECT * FROM json_populate_record(NULL::pp, \'{"a": 99999999999}\')', '22003',
          'value "99999999999" is out of range for type integer')
    state(db, 'SELECT * FROM json_populate_record(NULL::pp, \'{"a": 2147483648}\')', '22003',
          'value "2147483648" is out of range for type integer')
    state(db, 'SELECT * FROM json_populate_recordset(NULL::pp, \'{"a": 1}\')', '22023',
          'cannot call json_populate_recordset on an object')
    state(db, "SELECT * FROM json_populate_recordset(NULL::pp, '5')", '22023',
          'cannot call json_populate_recordset on a scalar')
    state(db, 'SELECT * FROM json_populate_recordset(NULL::pp, \'[{"a": 1}, 2]\')', '22023',
          'argument of json_populate_recordset must be an array of objects')
    state(db, 'SELECT * FROM jsonb_populate_recordset(NULL::pp, \'{"a": 1}\')', '22023',
          'cannot call jsonb_populate_recordset on a non-array')
    state(db, 'SELECT * FROM jsonb_populate_recordset(NULL::pp, \'[{"a": 1}, [2]]\')', '22023',
          'argument of jsonb_populate_recordset must be an array of objects')
    state(db, "SELECT jsonb_populate_record(1, '{}')", '42804',
          'first argument of jsonb_populate_record must be a row type')
    state(db, "SELECT json_populate_record(NULL::integer, '{}')", '42804',
          'first argument of json_populate_record must be a row type')
    state(db, 'SELECT * FROM json_populate_record(NULL::pp, \'{"a" 1}\')', '22P02',
          'invalid input syntax for type json')
    # Fields of a composite type, an array, a varchar, a numeric, json and jsonb.
    case(db, ('SELECT * FROM json_populate_record(NULL::qq, \'{"x": {"a": 1, "b": "q"}, "y": [1, "2", null], "z": '
              '"abc", "n": 1.234, "d": {"k": 1}, "j": [1,  2]}\')'),
         [((1, 'q'), [1, 2, None], 'abc', decimal.Decimal('1.23'), '{"k": 1}', '[1,  2]')])
    case(db, 'SELECT j FROM jsonb_populate_record(NULL::qq, \'{"j": [1,  2]}\')', [('[1, 2]',)])
    case(db, ('SELECT x, y FROM json_populate_record(NULL::qq, \'{"x": "(7,w)", "y": "{5,6}"}\') UNION ALL SELECT x, '
              'y FROM json_populate_record(NULL::qq, \'{"y": []}\')'),
         [((7, 'w'), [5, 6]), (None, [])])
    case(db, ('SELECT d, j FROM json_populate_record(NULL::qq, \'{"d": "str", "j": "str"}\') UNION ALL SELECT d, j '
              'FROM jsonb_populate_record(NULL::qq, \'{"d": null, "j": null}\')'),
         [('"str"', '"str"'), (None, None)])
    case(db, 'SELECT * FROM json_populate_record(NULL::qq, \'{"x": 5}\')', 'cannot call populate_composite on a scalar')
    case(db, 'SELECT * FROM json_populate_record(NULL::qq, \'{"x": [1]}\')',
         'cannot call populate_composite on an array')
    state(db, 'SELECT * FROM json_populate_record(NULL::qq, \'{"y": 5}\')', '22P02', 'expected JSON array')
    state(db, 'SELECT * FROM json_populate_record(NULL::qq, \'{"y": {"a": 1}}\')', '22P02', 'expected JSON array')
    state(db, 'SELECT * FROM json_populate_record(NULL::qq, \'{"y": [[1], 2]}\')', '22P02', 'expected JSON array')
    state(db, 'SELECT * FROM json_populate_record(NULL::qq, \'{"y": [1.5]}\')', '22P02',
          'invalid input syntax for type integer: "1.5"')
    state(db, 'SELECT * FROM json_populate_record(NULL::qq, \'{"z": "abcd"}\')', '22001')
    state(db, 'SELECT * FROM json_populate_record(NULL::qq, \'{"n": 12345}\')', '22003')
    # A domain's rules, an enumerated type's labels, nested bases.
    case(db, 'SELECT * FROM json_populate_record(NULL::rr, \'{"p": 3}\'), json_populate_record(NULL::rr, \'{"p": '
             'null}\') AS b (c, d)',
         [(3, None, None, None)])
    state(db, 'SELECT * FROM json_populate_record(NULL::rr, \'{"p": 0}\')', '23514', 'posint')
    case(db, ('SELECT * FROM json_populate_record(NULL::nest, \'{"p": {"a": 1}, "m": "happy", "t": ["x", "y\\"z", '
              'null], "js": [{"a" :  1}, "s", 2]}\')'),
         [((1, None), 'happy', ['x', 'y"z', None], ['{"a" :  1}', '"s"', '2'])])
    state(db, 'SELECT * FROM json_populate_record(NULL::nest, \'{"m": "angry"}\')', '22P02',
          'invalid input value for enum mood: "angry"')
    state(db, "SELECT 'angry'::mood", '22P02', 'invalid input value for enum mood: "angry"')
    case(db, ('SELECT p, m FROM json_populate_record(ROW(ROW(7, \'base\'), \'ok\', NULL, NULL)::nest, \'{"p": {"b": '
              '"new"}}\') UNION ALL SELECT p, m FROM json_populate_record(ROW(ROW(7, \'base\'), \'ok\', NULL, '
              'NULL)::nest, \'{"p": null}\')'),
         [((7, 'new'), 'ok'), (None, 'ok')])
    # A table's row type: rows to insert, a row of the table as the base.
    case(db, "CREATE TABLE items (id integer PRIMARY KEY, name text NOT NULL, tags text[], meta jsonb, "
             "price numeric(8,2))", [])
    case(db, ('INSERT INTO items SELECT * FROM json_populate_recordset(NULL::items, \'[{"id": 1, "name": "pen", '
              '"tags": ["a", "b"], "meta": {"c": 1}, "price": 1.5}, {"id": 2, "name": "ink", "price": "2.25"}]\')'),
         [])
    case(db, "SELECT * FROM items ORDER BY id",
         [(1, 'pen', ['a', 'b'], '{"c": 1}', decimal.Decimal('1.50')), (2, 'ink', None, None, decimal.Decimal('2.25'))])
    case(db, 'SELECT id, (json_populate_record(i, \'{"price": 9}\')).price, json_populate_record(i, \'{"name": '
             '"x"}\')::text FROM items i ORDER BY id',
         [(1, decimal.Decimal('9.00'), '(1,x,"{a,b}","{""c"": 1}",1.50)'), (2, decimal.Decimal('9.00'),
                                                                            '(2,x,,,2.25)')])
    case(db, "INSERT INTO items SELECT * FROM jsonb_populate_record(NULL::items, ?) RETURNING id, name",
         [(3, 'cap')], ['{"id": 3, "name": "cap"}'])
    case(db, "SELECT count(*) FROM json_populate_recordset(NULL::items, ?)", [(2,)],
         ['[{"id": 7}, {"id": 8}]'])
    # Laterally: each row's document.
    case(db, "CREATE TABLE docs (id integer, j json, jb jsonb)", [])
    case(db, ('INSERT INTO docs VALUES (1, \'{"a": 1, "b": "one"}\', \'{"a": 1, "b": "one"}\'), (2, \'{"a": 2}\', '
              '\'{"b": "two"}\')'), [])
    case(db, "SELECT d.id, r.* FROM docs d, json_populate_record(NULL::pp, d.j) AS r ORDER BY d.id",
         [(1, 1, 'one'), (2, 2, None)])
    case(db, "SELECT d.id, r.* FROM docs d, jsonb_populate_record(NULL::pp, d.jb) AS r ORDER BY d.id",
         [(1, 1, 'one'), (2, None, 'two')])
    case(db, "SELECT d.id, r.* FROM docs d CROSS JOIN LATERAL json_to_record(d.j) AS r (a int, b text) ORDER BY d.id",
         [(1, 1, 'one'), (2, 2, None)])
    case(db, ('SELECT d.id, r.a FROM docs d, json_populate_recordset(NULL::pp, (\'[\' || d.j::text || \', {"a": '
              '9}]\')::json) AS r ORDER BY d.id, r.a'),
         [(1, 1), (1, 9), (2, 2), (2, 9)])
    # json_to_record and its kin: members read as populate_record reads them.
    case(db, 'SELECT * FROM json_to_record(\'{"a":1,"a":2,"b":{"x" :  1}}\') AS x (a int, b json)',
         [(2, '{"x" :  1}')])
    case(db, 'SELECT * FROM jsonb_to_record(\'{"a":1,"a":2,"b":{"x" :  1}}\') AS x (a int, b json)',
         [(2, '{"x": 1}')])
    case(db, ('SELECT * FROM json_to_record(\'{"a":1, "b": {"a": 2, "b": "q"}, "c": "ab", "d": 1.555, "e": 5}\') AS '
              'x (a int, b pp, c char(3), d numeric(5,2), e posint)'),
         [(1, (2, 'q'), 'ab ', decimal.Decimal('1.56'), 5)])
    case(db, 'SELECT * FROM json_to_recordset(\'[{"a": {"k" : 1}}, {"a": null}]\') AS x (a json)',
         [('{"k" : 1}',), (None,)])
    state(db, 'SELECT * FROM json_to_recordset(\'{"a":1}\') AS x (a int)', '22023',
          'cannot call json_to_recordset on an object')
    state(db, "SELECT * FROM json_to_recordset('5') AS x (a int)", '22023', 'cannot call json_to_recordset on a scalar')
    state(db, "SELECT * FROM json_to_recordset('[1]') AS x (a int)", '22023',
          'argument of json_to_recordset must be an array of objects')
    state(db, 'SELECT * FROM jsonb_to_recordset(\'{"a": 1}\') AS x (a int)', '22023',
          'cannot call jsonb_to_recordset on a non-array')
    state(db, "SELECT * FROM jsonb_to_recordset('[1]') AS x (a int)", '22023',
          'argument of jsonb_to_recordset must be an array of objects')
    state(db, "SELECT * FROM json_to_record('[1]') AS x (a int)", '22023', 'cannot call populate_composite on an array')
    state(db, "SELECT * FROM jsonb_to_record('5') AS x (a int)", '22023', 'cannot call populate_composite on a scalar')
    state(db, 'SELECT * FROM json_to_record(\'{"a": 0}\') AS x (a posint)', '23514', 'posint')
    state(db, 'SELECT * FROM json_to_record(\'{"a": "abcd"}\') AS x (a varchar(3))', '22001')
    state(db, 'SELECT * FROM json_to_record(\'{"a": 1.5}\') AS x (a int)', '22P02',
          'invalid input syntax for type integer: "1.5"')
    db.close()
    # Many rows, read once each.
    db = dsadb.connect(memory_limit=256 << 20)
    case(db, "CREATE TABLE big (id integer PRIMARY KEY, v text, n numeric)", [])
    started = time.monotonic()
    case(db, ("INSERT INTO big SELECT * FROM json_populate_recordset(NULL::big, (SELECT json_agg(json_build_object("
              "'id', i, 'v', 'x' || i, 'n', i / 4.0)) FROM generate_series(1, 30000) AS g (i)))"), [])
    case(db, ("SELECT count(*), sum(r.id) FROM jsonb_populate_recordset(NULL::big, (SELECT jsonb_agg(to_jsonb(b)) "
              "FROM big b)) AS r"), [(30000, 450015000)])
    elapsed = time.monotonic() - started
    if elapsed > 30:
        raise AssertionError("json_populate_recordset of 30000 objects took %.1f s" % elapsed)
    case(db, "SELECT count(*), sum(n), max(v) FROM big", [(30000, decimal.Decimal('112503750.00'), 'x9999')])
    db.close()


def group_keys(dsadb):
    """GROUP BY a unique key under a WHERE that rejects the last rows (a
    group for each row it keeps, none of a rejected one), and GROUP BY an
    expression holding a subquery that the select list repeats, as
    PostgreSQL 17 groups them."""
    def state(db, sql, code):
        try:
            db.execute(sql)
            raise AssertionError(sql)
        except dsadb.Error as e:
            check(e.sqlstate, code, sql)
    db = dsadb.connect()
    case(db, "CREATE TABLE gk (id int PRIMARY KEY, b int)", [])
    case(db, "INSERT INTO gk VALUES (1, NULL), (2, 5), (3, 6)", [])
    case(db, "SELECT id, count(*) FROM gk WHERE b IS NULL GROUP BY id", [(1, 1)])
    case(db, "SELECT id, count(*) FROM gk WHERE b = 5 GROUP BY id", [(2, 1)])
    case(db, "SELECT id FROM gk WHERE b < 6 GROUP BY id", [(2,)])
    case(db, "SELECT id, max(b) FROM gk WHERE b IS NULL GROUP BY id", [(1, None)])
    case(db, "INSERT INTO gk SELECT i, CASE WHEN i % 7 = 0 THEN NULL ELSE i END FROM generate_series(4, 300) AS g (i)",
         [])
    case(db, "SELECT id, count(*) FROM gk WHERE b IS NULL AND id > 290 GROUP BY id", [(294, 1)])
    case(db, "SELECT count(*), sum(id) FROM (SELECT id FROM gk WHERE b IS NULL GROUP BY id) AS s", [(43, 6322)])
    case(db, "CREATE TABLE gs (k int, v int)", [])
    case(db, "INSERT INTO gs VALUES (1, 10), (1, 11), (2, 20), (5, 50)", [])
    case(db, ("SELECT (SELECT max(v) FROM gs WHERE gs.k = gk.id) AS m, count(*) FROM gk WHERE id <= 5 GROUP BY "
              "(SELECT max(v) FROM gs WHERE gs.k = gk.id) ORDER BY m NULLS LAST"),
         [(11, 1), (20, 1), (50, 1), (None, 2)])
    case(db, ("SELECT coalesce((SELECT max(v) FROM gs WHERE gs.k = gk.id), 0) + 1, count(*) FROM gk WHERE id <= 5 "
              "GROUP BY coalesce((SELECT max(v)  FROM gs\n WHERE gs.k = gk.id), 0) ORDER BY 1"),
         [(1, 2), (12, 1), (21, 1), (51, 1)])
    case(db, ("SELECT EXISTS (SELECT 1 FROM gs WHERE gs.k = gk.id) AS e, count(*) FROM gk GROUP BY EXISTS "
              "(SELECT 1 FROM gs WHERE gs.k = gk.id) ORDER BY e"),
         [(False, 297), (True, 3)])
    state(db, ("SELECT (SELECT max(v) FROM gs WHERE gs.k = gk.b), count(*) FROM gk GROUP BY (SELECT max(v) FROM gs "
               "WHERE gs.k = gk.id)"), "42803")
    db.close()


def infinite_datetimes(dsadb, work=None):
    """PostgreSQL's infinite dates and timestamps, 'infinity' and
    '-infinity': after and before every other value, kept by casts,
    arithmetic, date_trunc, date_bin and AT TIME ZONE, NULL for to_char,
    a time and a field like the month, a range bound with no successor,
    in JSON, arrays and indexes, written to the log and to a snapshot."""
    db = dsadb.connect()
    for sql in ("SET timestamptz_model = postgresql", "SET at_time_zone = postgresql",
                "SET interval_model = postgresql", "SET default_null_order = nulls_last_on_asc_first_on_desc"):
        run(db, sql)
    case(db, "SET TIME ZONE 'Europe/Rome'", [])
    case(db, "SELECT CAST('infinity'::timestamp AS TEXT), CAST('-infinity'::timestamp AS TEXT), "
             "CAST('infinity'::date AS TEXT), CAST('+infinity'::timestamptz AS TEXT), "
             "CAST(' -Infinity '::date AS TEXT), CAST(DATE 'infinity' AS TEXT), CAST(TIMESTAMPTZ '-infinity' AS TEXT)",
         [("infinity", "-infinity", "infinity", "infinity", "-infinity", "infinity", "-infinity")])
    case(db, "SELECT CAST(CAST('infinity'::date AS timestamp) AS TEXT), CAST(CAST('-infinity'::timestamptz AS date) "
             "AS TEXT), CAST(CAST('infinity'::timestamp AS timestamptz) AS TEXT), CAST('infinity'::timestamp AS time), "
             "CAST('-infinity'::timestamptz AS timetz)", [("infinity", "-infinity", "infinity", None, None)])
    case(db, "SELECT CAST('infinity'::timestamp + INTERVAL '1 day' AS TEXT), CAST('infinity'::date + 1 AS TEXT), "
             "CAST('-infinity'::timestamp - INTERVAL '1 year' AS TEXT), CAST('infinity'::date - 10 AS TEXT), "
             "CAST('-infinity'::date + INTERVAL '1 day' AS TEXT), CAST('infinity'::date + TIME '10:00' AS TEXT), "
             "CAST(INTERVAL '1 month' + '-infinity'::timestamptz AS TEXT)",
         [("infinity", "infinity", "-infinity", "infinity", "-infinity", "infinity", "-infinity")])
    case(db, "SELECT 'infinity'::date - DATE '2020-01-01'", "cannot subtract infinite dates")
    case(db, "SELECT '-infinity'::date - 'infinity'::date", "cannot subtract infinite dates")
    case(db, "SELECT 'infinity'::time", 'invalid input syntax for type time: "infinity"')
    case(db, "SELECT 'infinity'::timestamp > TIMESTAMP '9999-12-31 23:59:59', '-infinity'::date < DATE '0001-01-01', "
             "'infinity'::timestamp = 'infinity'::timestamptz, 'infinity'::date = 'infinity'::timestamp, "
             "'-infinity'::date < 'infinity'::date, CAST('infinity'::date AS timestamptz) > now()",
         [(True, True, True, True, True, True)])
    case(db, "SELECT isfinite('infinity'::timestamp), isfinite(DATE '2020-01-01'), isfinite('-infinity'::date), "
             "isfinite('infinity'::timestamptz), isfinite(TIMESTAMP '2020-01-01 10:00')",
         [(False, True, False, False, True)])
    case(db, "SELECT CAST(date_trunc('day', 'infinity'::timestamp) AS TEXT), CAST(date_trunc('month', "
             "'-infinity'::timestamptz) AS TEXT), CAST(date_trunc('year', 'infinity'::date) AS TEXT), "
             "CAST(date_bin(INTERVAL '1 hour', 'infinity'::timestamp, TIMESTAMP '2001-01-01') AS TEXT)",
         [("infinity", "-infinity", "infinity", "infinity")])
    case(db, "SELECT extract(month FROM 'infinity'::timestamp), extract(day FROM 'infinity'::date), "
             "extract(dow FROM '-infinity'::date), extract(hour FROM 'infinity'::timestamptz), "
             "extract(timezone FROM 'infinity'::timestamptz), date_part('minute', '-infinity'::timestamp)",
         [(None, None, None, None, None, None)])
    case(db, "SELECT to_char('infinity'::timestamp, 'YYYY'), to_char('-infinity'::date, 'YYYY-MM-DD'), "
             "to_char('infinity'::timestamptz, 'HH24 TZ')", [(None, None, None)])
    case(db, "SELECT CAST('infinity'::timestamptz AT TIME ZONE 'UTC' AS TEXT), CAST('-infinity'::timestamp AT TIME "
             "ZONE 'Asia/Tokyo' AS TEXT), CAST(timezone('America/New_York', 'infinity'::timestamptz) AS TEXT)",
         [("infinity", "-infinity", "infinity")])
    case(db, "SELECT CAST(daterange('2020-01-01', 'infinity', '[]') AS TEXT), CAST(tsrange('-infinity', "
             "'2020-01-01') AS TEXT), upper_inf(daterange('2020-01-01', 'infinity')), CAST(upper(daterange("
             "'2020-01-01', 'infinity')) AS TEXT), DATE '2030-01-01' <@ daterange('2020-01-01', 'infinity'), "
             "'infinity'::date <@ daterange('2020-01-01', 'infinity')",
         [("[2020-01-01,infinity]", '[-infinity,"2020-01-01 00:00:00")', False, "infinity", True, False)])
    case(db, "SELECT CAST(to_json('infinity'::timestamp) AS TEXT), CAST(to_jsonb('-infinity'::date) AS TEXT), "
             "CAST(ARRAY['infinity'::date, '-infinity'] AS TEXT), CAST(json_build_object('a', 'infinity'::timestamptz) "
             "AS TEXT)", [('"infinity"', '"-infinity"', "{infinity,-infinity}", '{"a" : "infinity"}')])
    try:
        db.execute("SELECT count(*) FROM generate_series(TIMESTAMP '9990-01-01', 'infinity'::timestamp, "
                   "INTERVAL '1 year')")
        raise AssertionError("a series to infinity")
    except dsadb.Error as e:
        check(e.sqlstate, "22008", "a series to infinity ends at the end of the years")
    case(db, "SELECT count(*) FROM generate_series('infinity'::timestamp, TIMESTAMP '2020-01-01', INTERVAL '1 year')",
         [(0,)])
    case(db, "SELECT count(*) FROM generate_series(TIMESTAMP '2020-01-01', '-infinity'::timestamp, INTERVAL '1 day')",
         [(0,)])
    case(db, "SELECT CAST(GREATEST(DATE '2020-01-01', 'infinity') AS TEXT), CAST(LEAST(TIMESTAMP '2020-01-01', "
             "'-infinity') AS TEXT)", [("infinity", "-infinity")])
    case(db, "CREATE TEMPORARY TABLE infd (id INTEGER PRIMARY KEY, d DATE, ts TIMESTAMP, tz TIMESTAMPTZ)", [])
    case(db, "CREATE INDEX infd_d ON infd (d)", [])
    case(db, "CREATE INDEX infd_ts ON infd (ts)", [])
    case(db, "INSERT INTO infd VALUES (1, 'infinity', 'infinity', 'infinity'), (2, '-infinity', '-infinity', "
             "'-infinity'), (3, '2020-01-01', '2020-01-01 10:00', '2020-01-01 10:00+00'), (4, '1999-12-31', "
             "'1999-12-31 23:59:59', '1999-12-31 23:59:59+00'), (5, NULL, NULL, NULL)", [])
    case(db, "SELECT id, CAST(d AS TEXT) FROM infd WHERE d > DATE '2000-01-01' ORDER BY d",
         [(3, "2020-01-01"), (1, "infinity")])
    case(db, "SELECT id FROM infd WHERE d < DATE '2000-01-01' ORDER BY d DESC", [(4,), (2,)])
    case(db, "SELECT id FROM infd WHERE d = 'infinity' OR ts = '-infinity' ORDER BY id", [(1,), (2,)])
    case(db, "SELECT id FROM infd WHERE ts BETWEEN '-infinity' AND '2000-01-01' ORDER BY id", [(2,), (4,)])
    case(db, "SELECT id FROM infd ORDER BY ts", [(2,), (4,), (3,), (1,), (5,)])
    case(db, "SELECT id FROM infd ORDER BY tz DESC", [(5,), (1,), (3,), (4,), (2,)])
    case(db, "SELECT CAST(min(d) AS TEXT), CAST(max(d) AS TEXT), CAST(min(tz) AS TEXT), CAST(max(tz) AS TEXT), "
             "count(*) FILTER (WHERE tz > now()) FROM infd", [("-infinity", "infinity", "-infinity", "infinity", 1)])
    case(db, "SELECT id, count(*) OVER (ORDER BY ts RANGE BETWEEN INTERVAL '1 day' PRECEDING AND CURRENT ROW) FROM "
             "infd ORDER BY id", [(1, 1), (2, 1), (3, 1), (4, 1), (5, 1)])
    case(db, "SELECT CAST(d AS TEXT), count(*) FROM infd GROUP BY d ORDER BY d NULLS FIRST",
         [(None, 1), ("-infinity", 1), ("1999-12-31", 1), ("2020-01-01", 1), ("infinity", 1)])
    case(db, "CREATE TEMPORARY TABLE infu (d DATE UNIQUE)", [])
    case(db, "INSERT INTO infu VALUES ('infinity'), ('-infinity')", [])
    case(db, "INSERT INTO infu VALUES ('infinity')", "duplicate key")
    db.close()
    if work is None:
        return
    path = os.path.join(work, "infinite")
    db = dsadb.connect(live=path)
    db.execute("CREATE TABLE kept (id INTEGER PRIMARY KEY, d DATE, ts TIMESTAMP, tz TIMESTAMPTZ, a DATE ARRAY, "
               "r daterange)")
    db.execute("INSERT INTO kept VALUES (1, 'infinity', 'infinity', '-infinity', ARRAY[CAST('infinity' AS DATE), "
               "DATE '2020-01-01'], daterange('2020-01-01', 'infinity')), (2, '-infinity', '2020-01-01', 'infinity', "
               "ARRAY[CAST('-infinity' AS DATE)], daterange('-infinity', '2020-01-01'))")
    query = "SELECT id, CAST(d AS TEXT), CAST(ts AS TEXT), CAST(tz AS TEXT), CAST(a AS TEXT), CAST(r AS TEXT) FROM kept"
    want = [(1, "infinity", "infinity", "-infinity", "{infinity,2020-01-01}", "[2020-01-01,infinity)"),
            (2, "-infinity", "2020-01-01 00:00:00", "infinity", "{-infinity}", "[-infinity,2020-01-01)")]
    check(db.execute(query + " ORDER BY id"), want, "infinite values written")
    db.close()
    db = dsadb.connect(live=path)
    check(db.execute(query + " ORDER BY id"), want, "infinite values read from the log")
    db.save(path + ".snapshot")
    db.close()
    db = dsadb.connect(load=path + ".snapshot")
    check(db.execute(query + " ORDER BY id"), want, "infinite values read from a snapshot")
    check(db.execute("SELECT id FROM kept WHERE d > DATE '2000-01-01'"), [(1,)], "an infinite date compared")
    db.close()


def unknown_literals(dsadb):
    """A quoted string with no type in a VALUES column or a set operation's
    item takes the type of the other rows or input, as PostgreSQL resolves
    an unknown literal: a date, a number, a boolean, an interval, a
    document; text when every one is such a string; 22P02 when it does not
    read as the type."""
    D = decimal.Decimal
    db = dsadb.connect()
    for sql in ("SET interval_model = postgresql", "SET timestamptz_model = postgresql"):
        run(db, sql)
    case(db, "SELECT CAST(x AS TEXT) FROM (VALUES (CAST('2020-01-01' AS DATE)), ('2021-02-03')) v(x) ORDER BY x",
         [("2020-01-01",), ("2021-02-03",)])
    case(db, "SELECT CAST(x AS TEXT) FROM (VALUES ('2020-01-01'), (CAST('2021-02-03' AS DATE))) v(x) ORDER BY x",
         [("2020-01-01",), ("2021-02-03",)])
    case(db, "SELECT x FROM (VALUES (TRUE), ('false')) v(x) ORDER BY x", [(False,), (True,)])
    case(db, "SELECT x + 1 FROM (VALUES ('1'), (CAST(2 AS INTEGER))) v(x) ORDER BY 1", [(2,), (3,)])
    case(db, "SELECT x * 2 FROM (VALUES (1.5), ('2.25')) v(x) ORDER BY 1", [(D("3.0"),), (D("4.50"),)])
    case(db, "SELECT CAST(x AS TEXT) FROM (VALUES (INTERVAL '1 day'), ('2 hours')) v(x) ORDER BY x",
         [("02:00:00",), ("1 day",)])
    case(db, "SELECT CAST(x -> 'a' AS TEXT) FROM (VALUES (CAST('{\"a\": 1}' AS JSONB)), ('{\"a\": 2}')) v(x) "
             "ORDER BY 1", [("1",), ("2",)])
    case(db, "SELECT x, y FROM (VALUES ('a', 1), ('b', '2')) v(x, y) ORDER BY y", [("a", 1), ("b", 2)])
    case(db, "SELECT x FROM (VALUES (1), ('x')) v(x)", "invalid input syntax")
    case(db, "SELECT 1 UNION SELECT '2' ORDER BY 1", [(1,), (2,)])
    case(db, "SELECT '1' UNION ALL SELECT 2 UNION ALL SELECT '3' ORDER BY 1", [(1,), (2,), (3,)])
    case(db, "SELECT CAST(x AS TEXT) FROM (SELECT CAST('2020-01-01' AS DATE) AS x UNION ALL SELECT '2021-01-01') s "
             "ORDER BY 1", [("2020-01-01",), ("2021-01-01",)])
    case(db, "SELECT CAST(x AS TEXT) FROM (SELECT '2020-01-01' AS x UNION SELECT CAST('2021-01-01' AS DATE) EXCEPT "
             "SELECT '2021-01-01') s", [("2020-01-01",)])
    case(db, "SELECT 'a' UNION SELECT 'b' ORDER BY 1", [("a",), ("b",)])
    case(db, "SELECT * FROM (SELECT 1 AS x UNION ALL SELECT '7') s WHERE x > 3", [(7,)])
    case(db, "SELECT 1, 'x' UNION SELECT '2', CAST(NULL AS TEXT) ORDER BY 1", [(1, "x"), (2, None)])
    case(db, "SELECT 'abc' UNION SELECT 1", "invalid input syntax")
    case(db, "CREATE TEMPORARY TABLE ul (d DATE, n INTEGER)", [])
    case(db, "INSERT INTO ul SELECT CAST('2020-05-05' AS DATE), 1 UNION ALL SELECT '2020-06-06', '2'", [])
    case(db, "SELECT CAST(d AS TEXT), n FROM ul ORDER BY n", [("2020-05-05", 1), ("2020-06-06", 2)])
    db.close()


def datetime_assignments(dsadb):
    """PostgreSQL's assignment casts that narrow a datetime: a timestamp
    stored into a DATE or TIME column (its date or time of day, in the
    session's zone when it has one, now() into a date), a timestamptz into
    a TIME WITH TIME ZONE column (the session's time and offset), and the
    time of an infinite one NULL; a time with a zone cast to a time keeps
    the time as written. Temporary functions are called by pg_temp's
    name."""
    db = dsadb.connect()
    for sql in ("SET timestamptz_model = postgresql", "SET at_time_zone = postgresql",
                "SET interval_model = postgresql"):
        run(db, sql)
    case(db, "SET TIME ZONE 'Asia/Tokyo'", [])
    case(db, "CREATE TEMPORARY TABLE da (id int, d date, t time, tz timetz, ts timestamp)", [])
    case(db, "INSERT INTO da (id, d, t, ts) VALUES (1, TIMESTAMP '2020-01-02 10:30:15.5', TIMESTAMP '2020-01-02 "
             "10:30:15.5', TIMESTAMP '2020-01-02 10:30:15.5')", [])
    case(db, "INSERT INTO da (id, d, t, tz) VALUES (2, TIMESTAMPTZ '2020-01-02 23:30:00+00', TIMESTAMPTZ "
             "'2020-01-02 23:30:00+00', TIMESTAMPTZ '2020-01-02 23:30:00+00')", [])
    case(db, "SELECT id, CAST(d AS TEXT), CAST(t AS TEXT), CAST(tz AS TEXT) FROM da ORDER BY id",
         [(1, "2020-01-02", "10:30:15.5", None), (2, "2020-01-03", "08:30:00", "08:30:00+09")])
    case(db, "UPDATE da SET d = ts + INTERVAL '14 hours', t = ts + INTERVAL '1 hour' WHERE id = 1", [])
    case(db, "INSERT INTO da (id, d) VALUES (3, now()), (4, CURRENT_TIMESTAMP), (5, LOCALTIMESTAMP)", [])
    case(db, "INSERT INTO da (id, t, d) VALUES (6, 'infinity'::timestamp, '-infinity'::timestamptz)", [])
    case(db, "INSERT INTO da (id, d) SELECT 7, ts FROM da WHERE id = 1", [])
    case(db, "SELECT id, CAST(d AS TEXT), CAST(t AS TEXT) FROM da WHERE id IN (1, 6, 7) ORDER BY id",
         [(1, "2020-01-03", "11:30:15.5"), (6, "-infinity", None), (7, "2020-01-02", None)])
    case(db, "SELECT count(*) FROM da WHERE id IN (3, 4, 5) AND d = CURRENT_DATE", [(3,)])
    case(db, "CREATE TEMPORARY TABLE dp (t time(0), d date NOT NULL)", [])
    case(db, "INSERT INTO dp VALUES (TIMESTAMP '2020-01-01 10:00:00.6', TIMESTAMP '2020-01-01 23:59:59.9')", [])
    case(db, "SELECT CAST(t AS TEXT), CAST(d AS TEXT) FROM dp", [("10:00:01", "2020-01-01")])
    case(db, "SELECT CAST(CAST(TIMESTAMPTZ '2020-01-02 23:30:00+00' AS TIMETZ) AS TEXT), CAST(CAST(TIMETZ "
             "'10:00+02' AS TIME) AS TEXT)", [("08:30:00+09", "10:00:00")])
    case(db, "DO $$ DECLARE d date; BEGIN d := TIMESTAMP '2020-05-05 12:00'; INSERT INTO da (id, d) VALUES (8, d); "
             "END $$", [])
    case(db, "SELECT CAST(d AS TEXT) FROM da WHERE id = 8", [("2020-05-05",)])
    case(db, "CREATE FUNCTION pg_temp.day_of() RETURNS date LANGUAGE plpgsql AS $$ BEGIN RETURN TIMESTAMP "
             "'2021-06-07 08:00'; END $$", [])
    case(db, "SELECT CAST(pg_temp.day_of() AS TEXT)", [("2021-06-07",)])
    case(db, "DROP FUNCTION pg_temp.day_of()", [])
    for sql in ("INSERT INTO da (id, tz) VALUES (9, TIMESTAMP '2020-01-01 10:00')",
                "INSERT INTO da (id, t) VALUES (9, DATE '2020-01-01')",
                "INSERT INTO dp (d) VALUES ('infinity'::timestamp - INTERVAL '1 day'), (TIME '10:00')"):
        try:
            db.execute(sql)
            raise AssertionError(sql)
        except dsadb.Error as e:
            check(e.sqlstate, "42804", sql)
    db.close()


def special_datetimes(dsadb):
    """PostgreSQL's special date and time input: epoch, allballs, and now,
    today, tomorrow and yesterday from the clock in the session's zone."""
    db = dsadb.connect()
    case(db, "SELECT 'epoch'::TIMESTAMP, 'epoch'::DATE, DATE 'epoch', ' Epoch '::TIMESTAMP, 'allballs'::TIME",
         [("1970-01-01 00:00:00", "1970-01-01", "1970-01-01", "1970-01-01 00:00:00", "00:00:00")])
    case(db, "SELECT 'epoch'::TIMESTAMP + 1700000000 * INTERVAL '1 second'", [("2023-11-14 22:13:20",)])
    case(db, "SELECT 'today'::DATE = CURRENT_DATE, 'tomorrow'::DATE = CURRENT_DATE + 1, "
             "'YESTERDAY'::DATE = CURRENT_DATE - 1, 'today'::TIMESTAMP = CAST(CURRENT_DATE AS TIMESTAMP)",
         [(True, True, True, True)])
    case(db, "SELECT 'now'::TIMESTAMPTZ >= now(), 'now'::TIMESTAMPTZ < now() + INTERVAL '1 minute', "
             "'now'::DATE = CURRENT_DATE", [(True, True, True)])
    case(db, "SET TIME ZONE 'Asia/Tokyo'", [])
    case(db, "SELECT 'epoch'::TIMESTAMPTZ, 'today'::TIMESTAMPTZ = CAST(CURRENT_DATE AS TIMESTAMPTZ)",
         [("1970-01-01 09:00:00+09:00", True)])
    case(db, "CREATE TABLE t (id INTEGER PRIMARY KEY, ts TIMESTAMPTZ DEFAULT 'now', d DATE DEFAULT 'today')", [])
    case(db, "INSERT INTO t (id) VALUES (1)", [])
    case(db, "SELECT ts >= now() - INTERVAL '1 minute', d = CURRENT_DATE FROM t", [(True, True)])
    case(db, "SELECT CAST('infinity'::TIMESTAMP AS TEXT)", [("infinity",)])
    case(db, "SELECT 'allballs'::DATE", "invalid")
    case(db, "SELECT 'today'::TIME", "invalid")
    case(db, "SELECT 'nowx'::TIMESTAMP", "invalid")
    db.close()


def custom_settings(dsadb):
    """PostgreSQL's custom settings (a name with a dot): SET, SET LOCAL,
    RESET, SHOW, set_config and current_setting, undone by ROLLBACK, and
    read by a row-level security policy, as multi-tenant schemas do."""
    db = dsadb.connect()
    for sql, want in (
            ("SET app.user = '5'", []),
            ("SELECT current_setting('app.user'), current_setting('APP.USER')", [("5", "5")]),
            ("SHOW app.user", [("5",)]), ("SET app.user TO 7", []), ("SELECT current_setting('app.user')", [("7",)]),
            ("SELECT set_config('app.user', '9', false), current_setting('app.user')", [("9", "9")]),
            ("BEGIN", []), ("SET LOCAL app.user = 'local'", []), ("SHOW app.user", [("local",)]), ("COMMIT", []),
            ("SHOW app.user", [("9",)]),
            ("BEGIN", []), ("SET app.user = 'rolled'", []), ("ROLLBACK", []), ("SHOW app.user", [("9",)]),
            ("BEGIN", []), ("SET SESSION app.user = 'kept'", []), ("COMMIT", []), ("SHOW app.user", [("kept",)]),
            ("BEGIN", []), ("SELECT set_config('app.user', 'mine', true)", [("mine",)]),
            ("SHOW app.user", [("mine",)]), ("COMMIT", []), ("SHOW app.user", [("kept",)]),
            ("BEGIN", []), ("SET app.fresh = 'x'", []), ("ROLLBACK", []), ("SHOW app.fresh", [("",)]),
            ("SET LOCAL app.user = 'outside'", []), ("SHOW app.user", [("kept",)]),
            ("SET my.a.b = -3", []), ("SHOW my.a.b", [("-3",)]),
            ("SET app.user = DEFAULT", []), ("SHOW app.user", [("",)]),
            ("SET app.z = 'q'", []), ("RESET app.z", []), ("SHOW app.z", [("",)]),
            ("SET app.z = 'q'", []), ("RESET ALL", []), ("SHOW app.z", [("",)]),
            ("SELECT current_setting('app.never', true)", [(None,)])):
        case(db, sql, want)
    case(db, "SELECT current_setting('app.never')", "unrecognized configuration parameter")
    # A policy per tenant, as PostgREST and Supabase write them.
    for sql in ("CREATE TABLE docs (id INTEGER PRIMARY KEY, tenant INTEGER, body TEXT)",
                "INSERT INTO docs VALUES (1, 1, 'a'), (2, 2, 'b'), (3, 1, 'c')",
                "ALTER TABLE docs ENABLE ROW LEVEL SECURITY",
                "CREATE POLICY tenant_rows ON docs USING (tenant = current_setting('app.tenant')::INTEGER)",
                "CREATE ROLE app_user", "GRANT SELECT, INSERT ON docs TO app_user", "CREATE USER web",
                "GRANT app_user TO web", "SET SESSION AUTHORIZATION 'web'", "SET ROLE app_user",
                "SET app.tenant = '1'"):
        case(db, sql, [])
    case(db, "SELECT id FROM docs ORDER BY id", [(1,), (3,)])
    case(db, "SELECT set_config('app.tenant', '2', false)", [("2",)])
    case(db, "SELECT id FROM docs ORDER BY id", [(2,)])
    case(db, "INSERT INTO docs VALUES (7, 1, 'x')", "row-level security")
    case(db, "INSERT INTO docs VALUES (8, 2, 'y')", [])
    case(db, "SELECT id FROM docs ORDER BY id", [(2,), (8,)])
    db.close()


def trigger_names(dsadb, cli, work):
    """Trigger names as PostgreSQL scopes them, within their tables: one
    name on many tables, DROP TRIGGER ... ON, CREATE OR REPLACE TRIGGER,
    COMMENT ON TRIGGER ... ON, and the functions their triggers need."""
    path = os.path.join(work, "trigger_names")
    db = dsadb.connect(live=path)
    for sql in ("CREATE TABLE posts (id INTEGER PRIMARY KEY, stamp TEXT)",
                "CREATE TABLE users (id INTEGER PRIMARY KEY, stamp TEXT)",
                "CREATE TABLE set_stamp (id INTEGER)",
                "CREATE FUNCTION stamp_row() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN "
                "NEW.stamp := TG_NAME || ' on ' || TG_TABLE_NAME; RETURN NEW; END $$",
                "CREATE TRIGGER set_stamp BEFORE INSERT OR UPDATE ON posts FOR EACH ROW EXECUTE FUNCTION stamp_row()",
                "CREATE TRIGGER set_stamp BEFORE INSERT OR UPDATE ON users FOR EACH ROW EXECUTE FUNCTION stamp_row()",
                "INSERT INTO posts VALUES (1, NULL)", "INSERT INTO users VALUES (1, NULL)"):
        case(db, sql, [])
    case(db, "CREATE TRIGGER set_stamp BEFORE DELETE ON users FOR EACH ROW EXECUTE FUNCTION stamp_row()",
         "trigger already exists")
    case(db, "SELECT stamp FROM posts", [("set_stamp on posts",)])
    case(db, "SELECT stamp FROM users", [("set_stamp on users",)])
    case(db, "SELECT DISTINCT trigger_name, event_object_table FROM information_schema.triggers ORDER BY 2",
         [("set_stamp", "posts"), ("set_stamp", "users")])
    case(db, "CREATE OR REPLACE TRIGGER set_stamp BEFORE UPDATE ON users FOR EACH ROW EXECUTE FUNCTION stamp_row()",
         [])
    case(db, "INSERT INTO users VALUES (2, NULL)", [])
    case(db, "SELECT id, stamp FROM users ORDER BY id", [(1, "set_stamp on users"), (2, None)])
    case(db, "COMMENT ON TRIGGER set_stamp ON users IS 'stamps users'", [])
    db.close()
    # Kept, and dumped, with their names and tables.
    db = dsadb.connect(live=path)
    case(db, "INSERT INTO posts VALUES (2, NULL)", [])
    case(db, "UPDATE users SET id = id", [])
    case(db, "SELECT stamp FROM posts WHERE id = 2", [("set_stamp on posts",)])
    case(db, "SELECT stamp FROM users ORDER BY id", [("set_stamp on users",), ("set_stamp on users",)])
    db.close()
    out = subprocess.run([cli, path, "--dump"], capture_output=True, text=True, stdin=subprocess.DEVNULL)
    check(out.returncode, 0, out.stderr)
    check(out.stdout.count('CREATE TRIGGER "set_stamp" '), 2, out.stdout)
    check('COMMENT ON TRIGGER "set_stamp" ON "users" IS' in out.stdout, True, out.stdout)
    restored = os.path.join(work, "trigger_names_restored")
    load_out = subprocess.run([cli, restored], input=out.stdout, capture_output=True, text=True)
    check(load_out.returncode, 0, load_out.stdout + load_out.stderr)
    db = dsadb.connect(live=restored)
    case(db, "INSERT INTO posts VALUES (3, NULL)", [])
    case(db, "SELECT stamp FROM posts WHERE id = 3", [("set_stamp on posts",)])
    case(db, "SELECT DISTINCT trigger_name, event_object_table FROM information_schema.triggers ORDER BY 2",
         [("set_stamp", "posts"), ("set_stamp", "users")])
    # DROP TRIGGER ... ON drops that table's; a function its triggers run stays.
    case(db, "DROP FUNCTION stamp_row()", "is used by trigger set_stamp")
    case(db, "DROP TRIGGER set_stamp ON posts", [])
    case(db, "DROP TRIGGER set_stamp ON posts", 'trigger "set_stamp" does not exist')
    case(db, "DROP TRIGGER IF EXISTS set_stamp ON posts", [])
    case(db, "SELECT DISTINCT event_object_table FROM information_schema.triggers", [("users",)])
    case(db, "DROP FUNCTION IF EXISTS stamp_row() CASCADE", [])
    case(db, "SELECT count(*) FROM information_schema.triggers", [(0,)])
    case(db, "SELECT count(*) FROM set_stamp", [(0,)])
    db.close()


def parameter_defaults(dsadb):
    """PostgreSQL's parameter defaults and named notation: DEFAULT or =
    in CREATE FUNCTION and CREATE PROCEDURE, name => value and name :=
    value in calls, and the catalogs that show them."""
    db = dsadb.connect()
    for sql in ("CREATE FUNCTION add_tax(amount numeric, rate numeric DEFAULT 0.25, extra numeric = 0) "
                "RETURNS numeric AS $$ SELECT amount * (1 + rate) + extra $$ LANGUAGE sql IMMUTABLE",
                "CREATE FUNCTION label(id int, prefix text DEFAULT 'item-') RETURNS text LANGUAGE plpgsql AS $$ "
                "BEGIN RETURN prefix || id; END $$",
                "CREATE TABLE ledger (who text, amount int)",
                "CREATE PROCEDURE book(who text, amount int DEFAULT 1) LANGUAGE plpgsql AS $$ "
                "BEGIN INSERT INTO ledger VALUES (who, amount); END $$"):
        case(db, sql, [])
    case(db, "SELECT add_tax(10), add_tax(10, 0.1), add_tax(10, extra => 1), add_tax(rate := 0, amount := 3)",
         [(decimal.Decimal("12.50"), decimal.Decimal("11.0"), decimal.Decimal("13.50"), decimal.Decimal("3"))])
    case(db, "SELECT label(7), label(id => 8, prefix => 'n')", [("item-7", "n8")])
    case(db, "CALL book('ann')", [])
    case(db, "CALL book(amount => 5, who => 'bob')", [])
    case(db, "SELECT * FROM ledger ORDER BY who", [("ann", 1), ("bob", 5)])
    case(db, "SELECT proname, pronargs, pronargdefaults, pg_get_expr(proargdefaults, 0), "
             "pg_get_function_arguments(oid), pg_get_function_identity_arguments(oid) "
             "FROM pg_proc WHERE proname IN ('add_tax', 'book') ORDER BY 1",
         [("add_tax", 3, 2, "0.25, 0", "amount numeric, rate numeric DEFAULT 0.25, extra numeric DEFAULT 0",
           "amount numeric, rate numeric, extra numeric"),
          ("book", 2, 1, "1", "who text, amount integer DEFAULT 1", "who text, amount integer")])
    case(db, "CREATE FUNCTION bad(a int DEFAULT 1, b int) RETURNS int AS 'SELECT a' LANGUAGE sql",
         "input parameters after one with a default value must also have defaults")
    case(db, "SELECT label()", "wrong number of function arguments")
    # Parameters without names, read as $1, $2 ...; $n for any parameter,
    # in SQL/PSM bodies too; SQL procedures with an AS body.
    for sql in ("CREATE FUNCTION add(integer, integer) RETURNS integer AS 'select $1 + $2;' LANGUAGE SQL "
                "IMMUTABLE RETURNS NULL ON NULL INPUT",
                "CREATE FUNCTION times(integer, by_ integer DEFAULT 2) RETURNS integer RETURN $1 * by_",
                "CREATE FUNCTION echo(word text) RETURNS text BEGIN ATOMIC RETURN $1 || word; END",
                "CREATE PROCEDURE book_two(text, int DEFAULT 7) LANGUAGE SQL AS $$ "
                "INSERT INTO ledger VALUES ($1, $2); INSERT INTO ledger VALUES ($1 || '2', $2 * 2); $$",
                "CREATE PROCEDURE grow(n int) AS 'UPDATE ledger SET amount = amount + n' LANGUAGE sql"):
        case(db, sql, [])
    case(db, "SELECT add(1, 2), add(NULL, 1), times(4), times(4, by_ => 3), echo('ab')", [(3, None, 8, 12, "abab")])
    case(db, "CALL book_two('cy')", [])
    case(db, "CALL grow(10)", [])
    case(db, "SELECT * FROM ledger ORDER BY who", [("ann", 11), ("bob", 15), ("cy", 17), ("cy2", 24)])
    case(db, "SELECT proname, pg_get_function_arguments(oid) FROM pg_proc WHERE proname IN ('add', 'book_two', "
             "'times') ORDER BY 1",
         [("add", "integer, integer"), ("book_two", "text, integer DEFAULT 7"),
          ("times", "integer, by_ integer DEFAULT 2")])
    case(db, "SELECT ordinal_position, parameter_name FROM information_schema.parameters "
             "WHERE specific_name = 'times' ORDER BY 1", [(1, None), (2, "by_")])
    db.close()


def trigger_states(dsadb, cli, work):
    """ALTER TABLE ... {DISABLE | ENABLE [REPLICA | ALWAYS]} TRIGGER {name |
    ALL | USER}: which triggers fire, under session_replication_role as
    PostgreSQL's do, rolled back, kept, dumped and listed in pg_trigger."""
    path = os.path.join(work, "trigger_states")
    db = dsadb.connect(live=path)
    for sql in ("CREATE TABLE gt (a INT PRIMARY KEY, b INT, c TEXT)",
                "CREATE TABLE log (what TEXT)",
                "CREATE FUNCTION mark() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN "
                "INSERT INTO log VALUES (TG_NAME); RETURN NEW; END $$",
                "CREATE FUNCTION stamp() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN "
                "NEW.c := TG_NAME; RETURN NEW; END $$",
                "CREATE TRIGGER t1 BEFORE INSERT ON gt FOR EACH ROW EXECUTE FUNCTION stamp()",
                "CREATE TRIGGER t2 AFTER UPDATE OF b, c ON gt FOR EACH ROW WHEN (NEW.b > 0) "
                "EXECUTE FUNCTION mark('x', 'it''s')",
                "CREATE TRIGGER t3 AFTER DELETE ON gt REFERENCING OLD TABLE AS gone FOR EACH STATEMENT "
                "EXECUTE FUNCTION mark()"):
        case(db, sql, [])

    def fired(sql):
        """The triggers that fired: those that log, and t1, which stamps
        the row it inserts."""
        db.execute("UPDATE gt SET c = 'a' WHERE c = 't1'")
        db.execute("DELETE FROM log")
        db.execute(sql)
        names = [r[0] for r in db.execute("SELECT what FROM log")]
        names += [r[0] for r in db.execute("SELECT c FROM gt WHERE c = 't1'")]
        return sorted(names)

    check(fired("INSERT INTO gt VALUES (1, 1, 'a')"), ["t1"], "fires")
    case(db, "ALTER TABLE gt DISABLE TRIGGER t1", [])
    check(fired("INSERT INTO gt VALUES (2, 1, 'a')"), [], "disabled")
    case(db, "SELECT tgname, tgenabled FROM pg_trigger ORDER BY tgname", [("t1", "D"), ("t2", "O"), ("t3", "O")])
    # Rolled back with its transaction.
    case(db, "BEGIN", [])
    case(db, "ALTER TABLE gt ENABLE TRIGGER t1", [])
    check(fired("INSERT INTO gt VALUES (3, 1, 'a')"), ["t1"], "enabled in the transaction")
    case(db, "ROLLBACK", [])
    check(fired("INSERT INTO gt VALUES (3, 1, 'a')"), [], "rolled back")
    # REPLICA fires only for a replica's session, ALWAYS for any, the
    # others only for an origin's.
    case(db, "ALTER TABLE gt ENABLE REPLICA TRIGGER t1", [])
    case(db, "ALTER TABLE gt ENABLE ALWAYS TRIGGER t3", [])
    check(fired("INSERT INTO gt VALUES (4, 1, 'a')"), [], "replica trigger at the origin")
    check(fired("UPDATE gt SET b = 2 WHERE a = 4"), ["t2"], "origin trigger at the origin")
    case(db, "SET session_replication_role = replica", [])
    case(db, "SHOW session_replication_role", [("replica",)])
    check(fired("INSERT INTO gt VALUES (5, 1, 'a')"), ["t1"], "replica trigger at a replica")
    check(fired("UPDATE gt SET b = 3 WHERE a = 5"), [], "origin trigger at a replica")
    check(fired("DELETE FROM gt WHERE a = 5"), ["t3"], "always trigger at a replica")
    case(db, "RESET session_replication_role", [])
    case(db, "SELECT current_setting('session_replication_role')", [("origin",)])
    check(fired("DELETE FROM gt WHERE a = 4"), ["t3"], "always trigger at the origin")
    case(db, "SET session_replication_role = 'bogus'", "invalid value for parameter")
    case(db, "SET session_replication_role = local", [])
    check(fired("UPDATE gt SET b = 4 WHERE a = 1"), ["t2"], "origin trigger in a local session")
    case(db, "SET session_replication_role = DEFAULT", [])
    case(db, "ALTER TABLE gt DISABLE TRIGGER nosuch", 'trigger "nosuch" for table "gt" does not exist')
    case(db, "ALTER TABLE gt DISABLE TRIGGER ALL", [])
    check(fired("UPDATE gt SET b = 5 WHERE a = 1"), [], "all disabled")
    case(db, "ALTER TABLE gt ENABLE TRIGGER USER", [])
    case(db, "SELECT tgname, tgenabled FROM pg_trigger ORDER BY tgname", [("t1", "O"), ("t2", "O"), ("t3", "O")])
    case(db, "ALTER TABLE gt DISABLE TRIGGER t2", [])
    case(db, "SELECT tgname, tgtype, tgnargs, tgattr, tgoldtable, tgrelid::regclass, tgfoid::regproc "
             "FROM pg_trigger ORDER BY tgname",
         [("t1", 7, 0, "", None, "gt", "stamp"), ("t2", 17, 2, "2 3", None, "gt", "mark"),
          ("t3", 8, 0, "", "gone", "gt", "mark")])
    case(db, "SELECT pg_get_triggerdef(oid) FROM pg_trigger WHERE tgname = 't1'",
         [("CREATE TRIGGER t1 BEFORE INSERT ON gt FOR EACH ROW EXECUTE FUNCTION stamp()",)])
    db.close()
    # Kept, and dumped with the states.
    db = dsadb.connect(live=path)
    case(db, "SELECT tgname, tgenabled FROM pg_trigger ORDER BY tgname", [("t1", "O"), ("t2", "D"), ("t3", "O")])
    check(fired("UPDATE gt SET b = 6 WHERE a = 1"), [], "kept disabled")
    db.close()
    out = subprocess.run([cli, path, "--dump"], capture_output=True, text=True, stdin=subprocess.DEVNULL)
    check(out.returncode, 0, out.stderr)
    check('ALTER TABLE "gt" DISABLE TRIGGER "t2";' in out.stdout, True, out.stdout)
    restored = os.path.join(work, "trigger_states_restored")
    load_out = subprocess.run([cli, restored], input=out.stdout, capture_output=True, text=True)
    check(load_out.returncode, 0, load_out.stdout + load_out.stderr)
    db = dsadb.connect(live=restored)
    case(db, "SELECT tgname, tgenabled FROM pg_trigger ORDER BY tgname", [("t1", "O"), ("t2", "D"), ("t3", "O")])
    db.close()


def create_as_execute(dsadb):
    """CREATE TABLE ... AS EXECUTE name (values): the prepared query's rows
    and names, as PostgreSQL makes them, its errors included."""
    db = dsadb.connect()
    db.execute("PREPARE q1(int) AS SELECT $1 * 2 AS d, 'x'::text AS t")
    db.execute("PREPARE q2 AS SELECT generate_series(1, 3) AS n")
    db.execute("PREPARE q4(text, int) AS SELECT $1 || '!' AS s, $2 AS n")
    db.execute("CREATE TABLE ct0(v int)")
    db.execute("PREPARE q3 AS INSERT INTO ct0 VALUES (9)")
    case(db, "CREATE TABLE ct1 AS EXECUTE q1(21)", [])
    case(db, "SELECT * FROM ct1", [(42, "x")])
    case(db, "CREATE TABLE ct2 (dd, tt) AS EXECUTE q1(5) WITH NO DATA", [])
    case(db, "SELECT * FROM ct2", [])
    case(db, "SELECT column_name, data_type FROM information_schema.columns WHERE table_name = 'ct2' "
             "ORDER BY ordinal_position", [("dd", "integer"), ("tt", "text")])
    case(db, "CREATE TEMP TABLE ct3 AS EXECUTE q1(1)", [])
    case(db, "SELECT * FROM ct3", [(2, "x")])
    case(db, "CREATE TABLE IF NOT EXISTS ct1 AS EXECUTE q1(1)", [])
    case(db, "SELECT * FROM ct1", [(42, "x")])
    case(db, "CREATE TABLE ct4 AS EXECUTE q2", [])
    case(db, "SELECT * FROM ct4 ORDER BY n", [(1,), (2,), (3,)])
    case(db, "CREATE TABLE ct9 AS EXECUTE q4('it''s', 7)", [])
    case(db, "SELECT * FROM ct9", [("it's!", 7)])
    for sql, state in (("CREATE TABLE ct5 AS EXECUTE q3", "42809"), ("CREATE TABLE ct6 AS EXECUTE nosuch", "26000"),
                       ("CREATE TABLE ct7 AS EXECUTE q1", "42601"), ("CREATE TABLE ct8 AS EXECUTE q1(1, 2)", "42601")):
        try:
            db.execute(sql)
            raise AssertionError(sql)
        except dsadb.Error as e:
            check(e.sqlstate, state, sql)
    # A statement prepared again after PREPARE changed the name's query.
    db.execute("DEALLOCATE q2")
    db.execute("PREPARE q2 AS SELECT 7 AS n")
    case(db, "CREATE TABLE ct10 AS EXECUTE q2", [])
    case(db, "SELECT * FROM ct10", [(7,)])
    db.close()


def input_checks(dsadb):
    """pg_input_is_valid and pg_input_error_info, which read text as a type
    without failing, and COLLATION FOR, as PostgreSQL 17 answers them; the
    messages and SQLSTATEs are dsadb's, those its CAST raises."""
    db = dsadb.connect()
    valid = (("42", "integer", True), ("42000000000", "integer", False), ("abc", "integer", False),
             ("  42  ", "integer", True), ("", "integer", False), ("42000000000", "bigint", True),
             ("2024-02-29", "date", True), ("2024-02-30", "date", False), ("2024-13-01", "date", False),
             ("true", "boolean", True), ("maybe", "boolean", False), ('{"a":1}', "jsonb", True),
             ('{"a":', "jsonb", False), ("12.5", "numeric(3,1)", True), ("12.55", "numeric(3,1)", True),
             ("123.5", "numeric(3,1)", False), ("abc", "varchar(3)", True), ("abc  ", "varchar(3)", True),
             ("abcdef", "varchar(3)", False), ("ab", "char(3)", True), ("abcd", "char(3)", False),
             ("{1,2,3}", "integer[]", True), ("{1,x,3}", "integer[]", False),
             ("a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11", "uuid", True), ("zz", "uuid", False),
             ("192.168.1.1", "inet", True), ("192.168.1.300", "inet", False), ("1 day", "interval", True),
             ("1 dy", "interval", False), ("\\x41", "bytea", True), ("\\xZZ", "bytea", False),
             ("$.a", "jsonpath", True), ("$.", "jsonpath", False), ("a & b", "tsquery", True),
             ("a & & b", "tsquery", False), ("x", "text", True), ("1", "int4", True), ("1", "INTEGER", True),
             ("1", "pg_catalog.int4", True), ("now", "timestamptz", True), ("1", "timestamp with time zone", False))
    for value, type_name, want in valid:
        case(db, "SELECT pg_input_is_valid('%s', '%s')" % (value.replace("'", "''"), type_name), [(want,)])
        case(db, "SELECT pg_input_is_valid(?, ?)", [(want,)], (value.replace("\\\\", "\\"), type_name))
    case(db, "SELECT pg_input_is_valid(NULL, 'integer'), pg_input_is_valid('1', NULL)", [(None, None)])
    case(db, "CREATE DOMAIN posint AS integer CHECK (VALUE > 0)", [])
    case(db, "SELECT pg_input_is_valid('5', 'posint'), pg_input_is_valid('-5', 'posint'), "
             "pg_input_is_valid('x', 'posint')", [(True, False, False)])
    case(db, "SELECT sql_error_code FROM pg_input_error_info('-5', 'posint')", [("23514",)])
    # The type's text names a type and nothing else.
    for type_name, state in (("nosuchtype", "42704"), ('"integer"', "42704"), ("", "42601"),
                             ("integer; DROP TABLE x", "42601"), ("integer) FROM t --", "42601"),
                             ("integer /*", "42601"), ("integer, 1", "42601")):
        try:
            db.execute("SELECT pg_input_is_valid('1', ?)", (type_name,))
            raise AssertionError(type_name)
        except dsadb.Error as e:
            check(e.sqlstate, state, type_name)
    case(db, "SELECT pg_input_is_valid('1', 'integer --'), pg_input_is_valid('1', 'integer /* c */')",
         [(True, True)])
    case(db, "SELECT CAST(1 AS nosuch)", 'type "nosuch" does not exist')
    case(db, 'SELECT 1::"no such"', 'type "no such" does not exist')
    # Its error, as CAST raises it: NULLs for a valid value.
    case(db, "SELECT * FROM pg_input_error_info('42', 'integer')", [(None, None, None, None)])
    case(db, "SELECT * FROM pg_input_error_info('42000000000', 'integer')",
         [('value "42000000000" is out of range for type integer', None, None, "22003")])
    case(db, "SELECT message, sql_error_code FROM pg_input_error_info('abcdef', 'varchar(3)')",
         [("VARCHAR character limit exceeded", "22001")])
    case(db, "SELECT sql_error_code FROM pg_input_error_info('$.', 'jsonpath')", [("42601",)])
    case(db, "SELECT pg_input_error_info.sql_error_code FROM pg_input_error_info('x', 'date')", [("22007",)])
    case(db, "SELECT c, m IS NULL FROM pg_input_error_info('x', 'boolean') AS e(m, d, h, c)", [("22018", False)])
    case(db, "SELECT * FROM pg_input_error_info(?, 'integer')", [(None, None, None, None)], ("7",))
    case(db, "SELECT sql_error_code FROM pg_input_error_info(?, ?)", [("22003",)], ("99999999999", "integer"))
    case(db, "SELECT * FROM pg_input_error_info('1')", "takes a value and the name of a type")
    case(db, "CREATE TABLE iv (id integer, v text, t text)", [])
    case(db, "INSERT INTO iv VALUES (1, '42', 'integer'), (2, 'x', 'integer'), (3, '2024-01-01', 'date'), "
             "(4, '2024-13-01', 'date'), (5, NULL, 'integer'), (6, 'true', 'boolean'), (7, '99999999999', 'bigint'), "
             "(8, '1e400', 'double precision'), (9, 'abcd', 'char(3)'), (10, '{1}', 'integer[]')", [])
    case(db, "SELECT id, pg_input_is_valid(v, t) FROM iv ORDER BY id",
         [(1, True), (2, False), (3, True), (4, False), (5, None), (6, True), (7, True), (8, False), (9, False),
          (10, True)])
    case(db, "SELECT id, e.message IS NULL, e.sql_error_code FROM iv, pg_input_error_info(iv.v, iv.t) AS e "
             "ORDER BY id",
         [(1, True, None), (2, False, "22018"), (3, True, None), (4, False, "22007"), (5, True, None),
          (6, True, None), (7, True, None), (8, False, "22003"), (9, False, "22001"), (10, True, None)])
    case(db, "SELECT id, e.sql_error_code FROM iv CROSS JOIN LATERAL pg_input_error_info(v, 'integer') e "
             "WHERE e.sql_error_code IS NOT NULL ORDER BY id",
         [(2, "22018"), (3, "22018"), (4, "22018"), (6, "22018"), (7, "22003"), (8, "22018"), (9, "22018"),
          (10, "22018")])
    case(db, "SELECT count(*) FROM iv WHERE pg_input_is_valid(v, 'integer')", [(1,)])
    # A failed check is no error: the transaction goes on.
    case(db, "BEGIN", [])
    case(db, "SELECT pg_input_is_valid('x', 'integer')", [(False,)])
    case(db, "INSERT INTO iv VALUES (11, '5', 'posint')", [])
    case(db, "COMMIT", [])
    case(db, "SELECT count(*) FROM iv", [(11,)])
    # A domain changed since: the check reads it again.
    case(db, "SELECT pg_input_is_valid('7', 'small')", "does not exist")
    case(db, "CREATE DOMAIN small AS integer CHECK (VALUE < 5)", [])
    case(db, "SELECT pg_input_is_valid('7', 'small')", [(False,)])
    case(db, "DROP DOMAIN small", [])
    case(db, "CREATE DOMAIN small AS integer CHECK (VALUE < 10)", [])
    case(db, "SELECT pg_input_is_valid('7', 'small')", [(True,)])
    # COLLATION FOR: none for an untyped string or NULL.
    case(db, "SELECT COLLATION FOR ('abc'), COLLATION FOR (NULL)", [(None, None)])
    case(db, "SELECT COLLATION FOR ('abc'::text), COLLATION FOR (NULL::text), COLLATION FOR (upper('a'))",
         [('"default"', '"default"', '"default"')])
    case(db, "SELECT COLLATION FOR ('a' COLLATE \"C\"), COLLATION FOR ('a' COLLATE \"C\" || 'b')",
         [('"C"', '"C"')])
    case(db, "SELECT COLLATION FOR ('a' COLLATE nocase), COLLATION FOR ('a' COLLATE unicode)",
         [('"nocase"', '"unicode"')])
    case(db, "SELECT COLLATION FOR (ARRAY['a']), COLLATION FOR (CAST('x' AS varchar(3)))",
         [('"default"', '"default"')])
    for sql, name in (("SELECT COLLATION FOR (1)", "integer"), ("SELECT COLLATION FOR (NULL::integer)", "integer"),
                      ("SELECT COLLATION FOR (ARRAY[1])", "integer[]"), ("SELECT COLLATION FOR (now())",
                                                                         "timestamp with time zone")):
        try:
            db.execute(sql)
            raise AssertionError(sql)
        except dsadb.Error as e:
            check((e.sqlstate, str(e)), ("42804", "collations are not supported by type " + name), sql)
    case(db, "CREATE TABLE cn (a text COLLATE nocase, b text, collation integer)", [])
    case(db, "INSERT INTO cn VALUES ('x', 'y', 1)", [])
    case(db, "SELECT COLLATION FOR (a), COLLATION FOR (b), collation FROM cn", [('"nocase"', '"default"', 1)])
    case(db, "SELECT collation FROM cn WHERE collation = 1 FOR UPDATE", [(1,)])
    db.close()


def newer_functions(dsadb):
    """PostgreSQL 16's and 17's random(min, max), array_shuffle,
    array_sample, width_bucket(operand, thresholds), date_trunc(field,
    timestamptz, zone), jsonb_set_lax, json_scalar, pg_column_size and
    pg_size_pretty, and setseed, as PostgreSQL 17 answers them."""
    def state(db, sql, code, text=None):
        try:
            db.execute(sql)
            raise AssertionError(sql)
        except dsadb.Error as e:
            check(e.sqlstate, code, sql)
            if text:
                check(text in str(e), True, (sql, str(e)))
    db = dsadb.connect()
    case(db, "SELECT random(1, 1), random(-5, -5), pg_typeof(random(1, 10)), pg_typeof(random(1::bigint, 10)), "
             "pg_typeof(random(1, 2.5))", [(1, -5, "integer", "bigint", "numeric")])
    case(db, "SELECT random(NULL, 1), random(1, NULL)", [(None, None)])
    state(db, "SELECT random(5, 1)", "22023", "lower bound must be less than or equal to upper bound")
    case(db, "SELECT scale(random(1.5, 2.25)), random(1.5, 1.5)", [(2, decimal.Decimal("1.5"))])
    draws = db.execute("SELECT random(1, 6) FROM generate_series(1, 600)")
    check(set(v for (v,) in draws), {1, 2, 3, 4, 5, 6}, "random(1, 6) reaches every value")
    draws = db.execute("SELECT random(-9223372036854775808, 9223372036854775807) FROM generate_series(1, 50)")
    check(len(set(v for (v,) in draws)) > 40, True, "random over every bigint")
    draws = db.execute("SELECT random(0.00, 0.03) FROM generate_series(1, 300)")
    check(set(v for (v,) in draws), {decimal.Decimal(x) for x in ("0.00", "0.01", "0.02", "0.03")},
          "random(0.00, 0.03) at scale 2")
    # setseed: the same numbers after the same seed.
    case(db, "SELECT setseed(0.5), setseed(-1), setseed(1), setseed(NULL)", [("", "", "", None)])
    db.execute("SELECT setseed(0.25)")
    first = db.execute("SELECT random(), random(1, 1000), gen_random_uuid() FROM generate_series(1, 3)")
    db.execute("SELECT setseed(0.25)")
    check(db.execute("SELECT random(), random(1, 1000), gen_random_uuid() FROM generate_series(1, 3)"), first,
          "setseed repeats the numbers")
    db.execute("SELECT setseed(-0.25)")
    check(db.execute("SELECT random(), random(1, 1000), gen_random_uuid() FROM generate_series(1, 3)") != first, True,
          "another seed, other numbers")
    state(db, "SELECT setseed(1.5)", "22023", "setseed parameter 1.5 is out of allowed range [-1,1]")
    case(db, "SELECT array_shuffle(ARRAY[1]), array_shuffle(ARRAY[]::int[]), array_shuffle(NULL::int[]), "
             "pg_typeof(array_shuffle(ARRAY['a','b']))", [([1], [], None, "text[]")])
    case(db, "SELECT array_sample(ARRAY[1,2,3], 0), array_sample(ARRAY[1,2,3], 3) @> ARRAY[1,2,3], "
             "cardinality(array_sample(ARRAY[1,2,3], 2)), array_sample(ARRAY[1,2,3], NULL)", [([], True, 2, None)])
    orders = set(tuple(v) for (v,) in db.execute("SELECT array_shuffle(ARRAY[1,2,3]) FROM generate_series(1, 200)"))
    check(len(orders), 6, "array_shuffle reaches every order")
    for n in (4, -1):
        state(db, "SELECT array_sample(ARRAY[1,2,3], %d)" % n, "22023", "sample size must be between 0 and 3")
    case(db, "SELECT width_bucket(5, ARRAY[1, 3, 5, 7]), width_bucket(0, ARRAY[1, 3]), width_bucket(9, ARRAY[1, 3]), "
             "width_bucket(3, ARRAY[1, 3]), width_bucket(2.5, ARRAY[1.0, 3.0])", [(3, 0, 2, 2, 1)])
    case(db, "SELECT width_bucket(NULL::int, ARRAY[1]), width_bucket(1, NULL::int[]), width_bucket(1, ARRAY[]::int[]), "
             "width_bucket(date '2024-06-01', ARRAY[date '2024-01-01', date '2025-01-01'])", [(None, None, 0, 1)])
    state(db, "SELECT width_bucket(1, ARRAY[1, NULL])", "22004", "thresholds array must not contain NULLs")
    case(db, "SELECT width_bucket(5.35, 0.024, 10.06, 5)", [(3,)])
    case(db, "SET TIME ZONE 'UTC'", [])
    case(db, "SELECT CAST(date_trunc('day', timestamptz '2024-01-01 12:00+00', 'Asia/Tokyo') AS text), "
             "CAST(date_trunc('hour', timestamptz '2024-01-01 12:34+00', 'UTC') AS text), "
             "CAST(date_trunc('month', timestamptz '2024-03-31 23:30+00', 'Europe/Rome') AS text)",
         [("2023-12-31 15:00:00+00:00", "2024-01-01 12:00:00+00:00", "2024-03-31 22:00:00+00:00")])
    case(db, "SELECT date_trunc('day', NULL::timestamptz, 'UTC'), date_trunc('day', timestamptz '2024-01-01', NULL)",
         [(None, None)])
    state(db, "SELECT date_trunc('day', timestamptz '2024-01-01 12:00+00', 'Nowhere/Zone')", "22023",
          'time zone "Nowhere/Zone" not recognized')
    case(db, "SELECT jsonb_set_lax('{\"a\":1}', '{a}', NULL)::text, "
             "jsonb_set_lax('{\"a\":1}', '{a}', NULL, true, 'delete_key')::text, "
             "jsonb_set_lax('{\"a\":1}', '{a}', NULL, true, 'return_target')::text, "
             "jsonb_set_lax('{\"a\":1}', '{b}', '2')::text",
         [('{"a": null}', "{}", '{"a": 1}', '{"a": 1, "b": 2}')])
    case(db, "SELECT jsonb_set_lax('{\"a\":1}', '{b}', NULL, false, 'use_json_null')::text, "
             "jsonb_set_lax(NULL, '{a}', '1')", [('{"a": 1}', None)])
    state(db, "SELECT jsonb_set_lax('{\"a\":1}', '{a}', NULL, true, 'raise_exception')", "22004",
          "JSON value must not be null")
    state(db, "SELECT jsonb_set_lax('{\"a\":1}', '{a}', NULL, true, 'nonsense')", "22023", "null_value_treatment")
    case(db, "SELECT json_scalar(1.5)::text, json_scalar('x')::text, json_scalar(true)::text, json_scalar(NULL), "
             "json_scalar(date '2024-01-02')::text", [("1.5", '"x"', "true", None, '"2024-01-02"')])
    case(db, "SELECT pg_column_size(1), pg_column_size(1::bigint), pg_column_size(1.5::float8), pg_column_size(true), "
             "pg_column_size('abc'::text), pg_column_size(repeat('x', 200)), pg_column_size(date '2024-01-01'), "
             "pg_column_size(NULL::int)", [(4, 8, 8, 1, 7, 204, 4, None)])
    case(db, "SELECT pg_column_size(1.5), pg_column_size(123456789.123), pg_column_size(10000::numeric), "
             "pg_column_size(0::numeric), pg_column_size(0.0001), pg_column_size(-1.5)",
         [(10, 14, 8, 6, 8, 10)])
    case(db, "SELECT pg_column_size('{\"a\":1}'::jsonb), pg_column_size('[1, \"ab\", true, null, "
             "{\"k\": [2.5]}]'::jsonb), pg_column_size('\"str\"'::jsonb), pg_column_size('12.5'::jsonb), "
             "pg_column_size('{\"b\":2,\"a\":{\"c\":\"x\"}}'::jsonb), pg_column_size('[]'::jsonb), "
             "pg_column_size('null'::jsonb)", [(28, 74, 15, 22, 52, 8, 12)])
    case(db, "SELECT pg_column_size(ARRAY[1,2,3]), pg_column_size(ARRAY['a','bc']), pg_column_size(ARRAY[1,NULL,3]), "
             "pg_column_size(ARRAY[]::int[]), pg_column_size(ARRAY[1::bigint]), pg_column_size('\\x0102'::bytea)",
         [(36, 40, 40, 16, 32, 6)])
    # A column's size as its row keeps it: a 1-byte header for short ones.
    case(db, "CREATE TABLE cs (t text, n numeric, a int[], j jsonb, b bytea, c char(5))", [])
    case(db, "INSERT INTO cs VALUES ('abc', 1.5, ARRAY[1,2,3], '{\"a\":1}', '\\x0102', 'z'), "
             "(repeat('x', 200), 123456789.123, ARRAY[1,NULL,3], '[1, \"ab\", true, null, {\"k\": [2.5]}]', "
             "NULL, NULL), (repeat('x', 126), 10000, ARRAY[]::int[], '\"str\"', NULL, NULL), "
             "(repeat('x', 127), 0, ARRAY[7], '12.5', NULL, NULL)", [])
    case(db, "SELECT pg_column_size(t), pg_column_size(n), pg_column_size(a), pg_column_size(j), pg_column_size(b), "
             "pg_column_size(c) FROM cs ORDER BY length(t)",
         [(4, 7, 33, 25, 3, 6), (127, 5, 13, 12, None, None), (131, 3, 25, 19, None, None),
          (204, 11, 37, 71, None, None)])
    case(db, "SELECT pg_size_pretty(0::bigint), pg_size_pretty(10239::bigint), pg_size_pretty(10240::bigint), "
             "pg_size_pretty(10751::bigint), pg_size_pretty(10752::bigint), pg_size_pretty(-10240::bigint)",
         [("0 bytes", "10239 bytes", "10 kB", "10 kB", "11 kB", "-10 kB")])
    case(db, "SELECT pg_size_pretty(10485247::bigint), pg_size_pretty(10485248::bigint), "
             "pg_size_pretty(20971519::bigint), pg_size_pretty(1099511627776::bigint), "
             "pg_size_pretty(9223372036854775807::bigint)", [("10239 kB", "10 MB", "20 MB", "1024 GB", "8192 PB")])
    case(db, "SELECT pg_size_pretty(1234.5::numeric), pg_size_pretty(12345678901234567890::numeric), "
             "pg_size_pretty(NULL::bigint), pg_size_pretty(1024::bigint * 1024 * 1024 * 1024 * 1024 * 10), "
             "pg_size_pretty(-1::bigint)", [("1234.5 bytes", "10965 PB", None, "10 PB", "-1 bytes")])
    db.close()


def deferrable_keys(dsadb, cli, work):
    """UNIQUE and PRIMARY KEY constraints DEFERRABLE [INITIALLY DEFERRED]:
    rows may share a key until their statement ends, or until COMMIT while
    the key is deferred, as in PostgreSQL 17: SET CONSTRAINTS, savepoints,
    lookups of the shared keys, ON CONFLICT's and foreign keys' refusals,
    the catalogs, ALTER CONSTRAINT, a reopening and a dump."""
    def state(db, sql, code, text=None):
        try:
            db.execute(sql)
            raise AssertionError(sql)
        except dsadb.Error as e:
            check(e.sqlstate, code, sql)
            if text:
                check(text in str(e), True, (sql, str(e)))
    path = os.path.join(work, "deferrable_keys")
    db = dsadb.connect(live=path)
    case(db, "CREATE TABLE d (id integer UNIQUE DEFERRABLE INITIALLY DEFERRED, v text)", [])
    case(db, "INSERT INTO d VALUES (1, 'a'), (2, 'b')", [])
    case(db, "BEGIN", [])
    case(db, "INSERT INTO d VALUES (1, 'dup')", [])
    case(db, "SELECT v FROM d WHERE id = 1 ORDER BY v", [("a",), ("dup",)])
    case(db, "SELECT v FROM d WHERE id IN (1, 2) ORDER BY v", [("a",), ("b",), ("dup",)])
    db.integrity_check()
    case(db, "DELETE FROM d WHERE v = 'a'", [])
    case(db, "SELECT v FROM d WHERE id = 1", [("dup",)])
    case(db, "COMMIT", [])
    case(db, "SELECT * FROM d ORDER BY id", [(1, "dup"), (2, "b")])
    db.integrity_check()
    case(db, "BEGIN", [])
    case(db, "INSERT INTO d VALUES (2, 'dup2')", [])
    state(db, "COMMIT", "23505", "d_id_key")
    case(db, "SELECT * FROM d ORDER BY id", [(1, "dup"), (2, "b")])
    # Outside a transaction a statement commits, so checks, at once.
    state(db, "INSERT INTO d VALUES (2, 'auto')", "23505")
    case(db, "INSERT INTO d VALUES (3, NULL), (NULL, 'n1'), (NULL, 'n2')", [])
    case(db, "SELECT count(*) FROM d", [(5,)])
    # Savepoints take back the rows waiting since.
    case(db, "BEGIN", [])
    case(db, "INSERT INTO d VALUES (1, 'x')", [])
    case(db, "SAVEPOINT s", [])
    case(db, "INSERT INTO d VALUES (1, 'y'), (3, 'z')", [])
    case(db, "SELECT count(*) FROM d WHERE id = 1", [(3,)])
    case(db, "ROLLBACK TO s", [])
    case(db, "SELECT v FROM d WHERE id = 1 ORDER BY v", [("dup",), ("x",)])
    case(db, "UPDATE d SET id = 4 WHERE v = 'x'", [])
    case(db, "COMMIT", [])
    case(db, "SELECT id, v FROM d WHERE id IS NOT NULL ORDER BY id", [(1, "dup"), (2, "b"), (3, None), (4, "x")])
    # DEFERRABLE INITIALLY IMMEDIATE: checked as the statement ends.
    case(db, "CREATE TABLE e (id integer PRIMARY KEY DEFERRABLE, v text)", [])
    case(db, "INSERT INTO e VALUES (1, 'a'), (2, 'b'), (3, 'c')", [])
    case(db, "UPDATE e SET id = id + 1", [])
    case(db, "UPDATE e SET id = CASE id WHEN 2 THEN 3 WHEN 3 THEN 2 ELSE id END", [])
    case(db, "SELECT * FROM e ORDER BY id", [(2, "b"), (3, "a"), (4, "c")])
    state(db, "INSERT INTO e VALUES (2, 'x')", "23505", "e_pkey")
    state(db, "INSERT INTO e VALUES (7, 'x'), (7, 'y')", "23505")
    case(db, "BEGIN", [])
    state(db, "UPDATE e SET id = 2 WHERE id = 3", "23505")
    case(db, "SET CONSTRAINTS e_pkey DEFERRED", [])
    case(db, "INSERT INTO e VALUES (2, 'x')", [])
    state(db, "SET CONSTRAINTS e_pkey IMMEDIATE", "23505")
    case(db, "UPDATE e SET id = 10 WHERE v = 'x'", [])
    case(db, "SET CONSTRAINTS ALL IMMEDIATE", [])
    state(db, "INSERT INTO e VALUES (10, 'y')", "23505")
    case(db, "SET CONSTRAINTS ALL DEFERRED", [])
    case(db, "INSERT INTO e VALUES (10, 'y')", [])
    case(db, "DELETE FROM e WHERE v = 'x'", [])
    case(db, "COMMIT", [])
    case(db, "SELECT * FROM e ORDER BY id", [(2, "b"), (3, "a"), (4, "c"), (10, "y")])
    for sql, code in (("SET CONSTRAINTS e_pkey DEFERRED", None), ("SET CONSTRAINTS nosuch DEFERRED", "42704")):
        case(db, "BEGIN", [])
        if code:
            state(db, sql, code, 'constraint "nosuch" does not exist')
        else:
            case(db, sql, [])
        case(db, "ROLLBACK", [])
    case(db, "CREATE TABLE f (id integer, CONSTRAINT fu UNIQUE (id) NOT DEFERRABLE INITIALLY IMMEDIATE)", [])
    case(db, "BEGIN", [])
    state(db, "SET CONSTRAINTS fu DEFERRED", "42809", 'constraint "fu" is not deferrable')
    case(db, "ROLLBACK", [])
    case(db, "CREATE TABLE g (id integer, CONSTRAINT gu UNIQUE (id) INITIALLY DEFERRED)", [])
    state(db, "CREATE TABLE h (id integer UNIQUE NOT DEFERRABLE INITIALLY DEFERRED)", "42601",
          "constraint declared INITIALLY DEFERRED must be DEFERRABLE")
    state(db, "CREATE TABLE ov (k integer, s date, e date, PERIOD FOR p (s, e), "
              "UNIQUE (k, p WITHOUT OVERLAPS) DEFERRABLE)", "0A000", "a WITHOUT OVERLAPS key cannot be DEFERRABLE")
    # A key that may wait decides no conflict, and no foreign key names it.
    for sql in ("INSERT INTO e VALUES (5, 'y') ON CONFLICT (id) DO NOTHING",
                "INSERT INTO e VALUES (5, 'y') ON CONFLICT DO NOTHING",
                "INSERT INTO e VALUES (5, 'y') ON CONFLICT ON CONSTRAINT e_pkey DO UPDATE SET v = 'z'"):
        state(db, sql, "55000", "ON CONFLICT does not support deferrable unique constraints")
    case(db, "CREATE TABLE u2 (a integer UNIQUE DEFERRABLE, b integer UNIQUE)", [])
    case(db, "INSERT INTO u2 VALUES (1, 1) ON CONFLICT (b) DO NOTHING", [])
    case(db, "INSERT INTO u2 VALUES (2, 1) ON CONFLICT (b) DO NOTHING", [])
    state(db, "INSERT INTO u2 VALUES (1, 2) ON CONFLICT (b) DO NOTHING", "23505", "u2_a_key")
    state(db, "CREATE TABLE r (eid integer REFERENCES e)", "55000",
          'cannot use a deferrable primary key for referenced table "e"')
    state(db, "CREATE TABLE r2 (did integer REFERENCES d (id))", "55000",
          'cannot use a deferrable unique constraint for referenced table "d"')
    # Waiting rows hold the table as PostgreSQL's pending trigger events do.
    for sql, verb in (("TRUNCATE d", "TRUNCATE"), ("ALTER TABLE d ADD COLUMN w integer", "ALTER TABLE"),
                      ("DROP TABLE d", "DROP TABLE")):
        case(db, "BEGIN", [])
        case(db, "INSERT INTO d VALUES (2, 'dup3')", [])
        state(db, sql, "55006", 'cannot %s "d" because it has pending trigger events' % verb)
        case(db, "ROLLBACK", [])
    case(db, "ALTER TABLE d ADD CONSTRAINT dv UNIQUE (v) DEFERRABLE INITIALLY DEFERRED", [])
    case(db, "BEGIN", [])
    case(db, "INSERT INTO d VALUES (7, 'b'), (8, 'b')", [])
    case(db, "DELETE FROM d WHERE id = 8", [])
    state(db, "COMMIT", "23505", "dv")
    case(db, "BEGIN", [])
    case(db, "INSERT INTO d VALUES (9, 'q'), (9, 'q2')", [])
    case(db, "UPDATE d SET id = 99 WHERE v = 'q2'", [])
    case(db, "COMMIT", [])
    catalogs = (
        ("SELECT conname, contype, condeferrable, condeferred, pg_get_constraintdef(oid) FROM pg_constraint "
         "WHERE conrelid IN ('d'::regclass, 'e'::regclass, 'g'::regclass) ORDER BY 1",
         [("d_id_key", "u", True, True, "UNIQUE (id) DEFERRABLE INITIALLY DEFERRED"),
          ("dv", "u", True, True, "UNIQUE (v) DEFERRABLE INITIALLY DEFERRED"),
          ("e_pkey", "p", True, False, "PRIMARY KEY (id) DEFERRABLE"),
          ("gu", "u", True, True, "UNIQUE (id) DEFERRABLE INITIALLY DEFERRED")]),
        ("SELECT indexrelid::regclass::text, indimmediate FROM pg_index "
         "WHERE indrelid IN ('d'::regclass, 'e'::regclass, 'f'::regclass) ORDER BY 1",
         [("d_id_key", False), ("dv", False), ("e_pkey", False), ("fu", True)]),
        ("SELECT constraint_name, is_deferrable, initially_deferred FROM information_schema.table_constraints "
         "WHERE table_name IN ('d', 'e', 'f') ORDER BY 1",
         [("d_id_key", "YES", "YES"), ("dv", "YES", "YES"), ("e_pkey", "YES", "NO"), ("fu", "NO", "NO")]))
    for sql, want in catalogs:
        case(db, sql, want)
    # ALTER CONSTRAINT: a foreign key's deferral, rolled back too.
    case(db, "CREATE TABLE fk1 (a integer, CONSTRAINT fk1f FOREIGN KEY (a) REFERENCES f (id))", [])
    deferral = "SELECT condeferrable, condeferred FROM pg_constraint WHERE conname = 'fk1f'"
    for clause, want in (("DEFERRABLE INITIALLY DEFERRED", (True, True)), ("NOT DEFERRABLE", (False, False)),
                         ("INITIALLY DEFERRED", (True, True)), ("DEFERRABLE INITIALLY IMMEDIATE", (True, False))):
        case(db, "ALTER TABLE fk1 ALTER CONSTRAINT fk1f " + clause, [])
        case(db, deferral, [want])
    case(db, "BEGIN", [])
    case(db, "ALTER TABLE fk1 ALTER CONSTRAINT fk1f INITIALLY DEFERRED", [])
    case(db, "INSERT INTO fk1 VALUES (42)", [])
    case(db, "ROLLBACK", [])
    case(db, deferral, [(True, False)])
    state(db, "INSERT INTO fk1 VALUES (42)", "23503")
    state(db, "ALTER TABLE fk1 ALTER CONSTRAINT nosuch DEFERRABLE", "42704",
          'constraint "nosuch" of relation "fk1" does not exist')
    state(db, "ALTER TABLE d ALTER CONSTRAINT d_id_key NOT DEFERRABLE", "42809",
          'constraint "d_id_key" of relation "d" is not a foreign key constraint')
    state(db, "ALTER TABLE fk1 ALTER CONSTRAINT fk1f NOT DEFERRABLE INITIALLY DEFERRED", "42601")
    db.close()
    # Kept by the store, and by its dump.
    db = dsadb.connect(live=path)
    for sql, want in catalogs:
        case(db, sql, want)
    case(db, deferral, [(True, False)])
    case(db, "BEGIN", [])
    case(db, "INSERT INTO d VALUES (1, 'again')", [])
    case(db, "SELECT count(*) FROM d WHERE id = 1", [(2,)])
    state(db, "COMMIT", "23505")
    case(db, "CHECKPOINT", [])
    db.close()
    db = dsadb.connect(live=path)
    for sql, want in catalogs:
        case(db, sql, want)
    db.close()
    out = subprocess.run([cli, path, "--dump"], capture_output=True, text=True, stdin=subprocess.DEVNULL)
    check(out.returncode, 0, out.stderr)
    check('UNIQUE ("id") DEFERRABLE INITIALLY DEFERRED' in out.stdout, True, out.stdout)
    check('PRIMARY KEY ("id") DEFERRABLE' in out.stdout, True, out.stdout)
    restored = os.path.join(work, "deferrable_keys_restored")
    load_out = subprocess.run([cli, restored], input=out.stdout, capture_output=True, text=True)
    check(load_out.returncode, 0, load_out.stdout + load_out.stderr)
    db = dsadb.connect(live=restored)
    for sql, want in catalogs:
        case(db, sql, want)
    case(db, deferral, [(True, False)])
    db.close()


def include_keys(dsadb, cli, work):
    """UNIQUE and PRIMARY KEY constraints and UNIQUE indexes with INCLUDE
    (columns), as PostgreSQL's dumps write covering keys: the key alone is
    unique, the names PostgreSQL 17 makes, pg_get_constraintdef, pg_index
    and pg_get_indexdef, after a reopening, a checkpoint and a dump."""
    def state(db, sql, code, text=None):
        try:
            db.execute(sql)
            raise AssertionError(sql)
        except dsadb.Error as e:
            check(e.sqlstate, code, sql)
            if text:
                check(text in str(e), True, (sql, str(e)))
    path = os.path.join(work, "include_keys")
    db = dsadb.connect(live=path)
    q = db.execute
    q("CREATE TABLE u (a integer, b integer, c text, d integer, UNIQUE (a) INCLUDE (b), "
      "CONSTRAINT u_pk PRIMARY KEY (c) INCLUDE (a, b), UNIQUE NULLS NOT DISTINCT (b, a) INCLUDE (c, d))")
    q("CREATE TABLE w2 (a integer, b integer, UNIQUE (a, b) INCLUDE (b))")
    q("CREATE TABLE v (id integer, x integer, y integer, PRIMARY KEY (id) INCLUDE (x))")
    q("ALTER TABLE v ADD CONSTRAINT v_y UNIQUE (y) INCLUDE (y)")
    q("ALTER TABLE v ADD UNIQUE (y) INCLUDE (x)")
    q("CREATE UNIQUE INDEX vx ON v (x) INCLUDE (y, id)")
    q("INSERT INTO u VALUES (1, 1, 'x', 1), (2, 1, 'y', 1)")
    state(db, "INSERT INTO u VALUES (1, 2, 'z', 2)", "23505", "u_a_b_key")
    state(db, "ALTER TABLE v ADD UNIQUE (y) INCLUDE (nope)", "42703", 'column "nope" named in key does not exist')
    state(db, "CREATE INDEX ON v (y) INCLUDE (nope)", "42703", 'column "nope" does not exist')
    state(db, "CREATE TABLE bad (a integer UNIQUE INCLUDE (a))", "42601")
    catalogs = [
        ("SELECT conname, conkey, contype, pg_get_constraintdef(oid) FROM pg_constraint "
         "WHERE conrelid IN ('u'::regclass, 'w2'::regclass, 'v'::regclass) ORDER BY conname",
         [("u_a_b_key", [1], "u", "UNIQUE (a) INCLUDE (b)"),
          ("u_b_a_c_d_key", [2, 1], "u", "UNIQUE NULLS NOT DISTINCT (b, a) INCLUDE (c, d)"),
          ("u_pk", [3], "p", "PRIMARY KEY (c) INCLUDE (a, b)"),
          ("v_pkey", [1], "p", "PRIMARY KEY (id) INCLUDE (x)"),
          ("v_y", [3], "u", "UNIQUE (y) INCLUDE (y)"),
          ("v_y_x_key", [3], "u", "UNIQUE (y) INCLUDE (x)"),
          ("w2_a_b_b1_key", [1, 2], "u", "UNIQUE (a, b) INCLUDE (b)")]),
        ("SELECT c.relname, i.indnatts, i.indnkeyatts, i.indkey::text FROM pg_index i "
         "JOIN pg_class c ON c.oid = i.indexrelid WHERE i.indrelid IN ('u'::regclass, 'v'::regclass) ORDER BY 1",
         [("u_a_b_key", 2, 1, "1 2"), ("u_b_a_c_d_key", 4, 2, "2 1 3 4"), ("u_pk", 3, 1, "3 1 2"),
          ("v_pkey", 2, 1, "1 2"), ("v_y", 2, 1, "3 3"), ("v_y_x_key", 2, 1, "3 2"), ("vx", 3, 1, "2 3 1")]),
        ("SELECT indexname, indexdef FROM pg_indexes WHERE indexname IN ('u_b_a_c_d_key', 'vx') ORDER BY 1",
         [("u_b_a_c_d_key", "CREATE UNIQUE INDEX u_b_a_c_d_key ON u USING btree (b, a) INCLUDE (c, d) "
                            "NULLS NOT DISTINCT"),
          ("vx", "CREATE UNIQUE INDEX vx ON v USING btree (x) INCLUDE (y, id)")]),
        ("SELECT constraint_name, column_name FROM information_schema.key_column_usage WHERE table_name = 'u' "
         "ORDER BY 1, ordinal_position", [("u_a_b_key", "a"), ("u_b_a_c_d_key", "b"), ("u_b_a_c_d_key", "a"),
                                          ("u_pk", "c")])]
    for sql, want in catalogs:
        case(db, sql, want)
    db.close()
    # Kept by the store's log, its checkpoint and its dump.
    db = dsadb.connect(live=path)
    for sql, want in catalogs:
        case(db, sql, want)
    state(db, "INSERT INTO u VALUES (2, 9, 'q', 3)", "23505", "u_a_b_key")
    case(db, "CHECKPOINT", [])
    db.close()
    db = dsadb.connect(live=path)
    for sql, want in catalogs:
        case(db, sql, want)
    db.close()
    out = subprocess.run([cli, path, "--dump"], capture_output=True, text=True, stdin=subprocess.DEVNULL)
    check(out.returncode, 0, out.stderr)
    check('UNIQUE ("a") INCLUDE ("b")' in out.stdout, True, out.stdout)
    check('PRIMARY KEY ("id") INCLUDE ("x")' in out.stdout, True, out.stdout)
    restored = os.path.join(work, "include_keys_restored")
    load_out = subprocess.run([cli, restored], input=out.stdout, capture_output=True, text=True)
    check(load_out.returncode, 0, load_out.stdout + load_out.stderr)
    db = dsadb.connect(live=restored)
    for sql, want in catalogs:
        case(db, sql, want)
    db.close()


def exclusion_constraints(dsadb, cli, work):
    """EXCLUDE [USING method] (column WITH op, ...) with =, <>, && and -|-:
    PostgreSQL's 23P01 for rows whose every operator holds, NULLs and
    empty ranges conflicting with nothing, the names PostgreSQL 17 makes,
    pg_constraint (contype x, conexclop) and pg_index, DO NOTHING's
    arbiters, after a reopening, a checkpoint and a dump."""
    def state(db, sql, code, text=None):
        try:
            db.execute(sql)
            raise AssertionError(sql)
        except dsadb.Error as e:
            check(e.sqlstate, code, (sql, str(e)))
            if text:
                check(text in str(e), True, (sql, str(e)))
    path = os.path.join(work, "exclusion_constraints")
    db = dsadb.connect(live=path)
    q = db.execute
    q("CREATE TABLE bk (room integer, during tsrange, EXCLUDE USING gist (room WITH =, during WITH &&))")
    q("CREATE TABLE bk3 (r int4range, x integer, EXCLUDE (x WITH =))")
    q("CREATE TABLE bk5 (r int4range, x integer, CONSTRAINT touch EXCLUDE USING gist (r WITH -|-))")
    q("CREATE TABLE bk6 (r int4range, x integer)")
    q("ALTER TABLE bk6 ADD EXCLUDE USING gist (r WITH &&, x WITH <>)")
    q("INSERT INTO bk VALUES (1, '[2020-01-01 10:00,2020-01-01 12:00)')")
    conflict = 'conflicting key value violates exclusion constraint "bk_room_during_excl"'
    state(db, "INSERT INTO bk VALUES (1, '[2020-01-01 11:00,2020-01-01 13:00)')", "23P01", conflict)
    q("INSERT INTO bk VALUES (2, '[2020-01-01 11:00,2020-01-01 13:00)')")
    q("INSERT INTO bk VALUES (1, '[2020-01-01 12:00,2020-01-01 13:00)')")
    q("INSERT INTO bk VALUES (1, NULL), (1, NULL), (NULL, '[2020-01-01 10:00,2020-01-01 12:00)')")
    q("INSERT INTO bk VALUES (3, 'empty'), (3, 'empty')")
    state(db, "UPDATE bk SET room = 1 WHERE room = 2", "23P01", conflict)
    state(db, "INSERT INTO bk VALUES (4, '[2020-01-01 10:00,2020-01-01 12:00)'), "
              "(4, '[2020-01-01 11:00,2020-01-01 11:30)')", "23P01", conflict)
    q("INSERT INTO bk3 VALUES ('[1,2)', 1)")
    state(db, "INSERT INTO bk3 VALUES ('[3,4)', 1)", "23P01", "bk3_x_excl")
    q("INSERT INTO bk5 VALUES ('[1,3)', 1), ('[4,6)', 2), ('[7,9)', 2)")
    state(db, "INSERT INTO bk5 VALUES ('[6,7)', 3)", "23P01", '"touch"')
    state(db, "INSERT INTO bk5 VALUES ('[3,4)', 3)", "23P01", '"touch"')
    q("INSERT INTO bk6 VALUES ('[1,5)', 1), ('[2,3)', 1)")
    state(db, "INSERT INTO bk6 VALUES ('[2,3)', 2)", "23P01", "bk6_r_x_excl")
    q("INSERT INTO bk6 VALUES ('[5,7)', 2)")
    # DO NOTHING: the constraint as its arbiter skips the row; another
    # arbiter leaves the constraint's conflict an error.
    q("INSERT INTO bk3 VALUES ('[5,6)', 1) ON CONFLICT DO NOTHING")
    q("INSERT INTO bk3 VALUES ('[5,6)', 1), ('[6,7)', 2), ('[7,8)', 2) ON CONFLICT ON CONSTRAINT bk3_x_excl DO NOTHING")
    state(db, "INSERT INTO bk3 VALUES ('[5,6)', 1) ON CONFLICT ON CONSTRAINT bk3_x_excl DO UPDATE SET x = 0", "42809")
    state(db, "INSERT INTO bk3 VALUES ('[5,6)', 1) ON CONFLICT (x) DO NOTHING", "42P10")
    q("CREATE TABLE u (a integer UNIQUE, b integer UNIQUE)")
    q("INSERT INTO u VALUES (1, 1)")
    state(db, "INSERT INTO u VALUES (2, 1) ON CONFLICT (a) DO NOTHING", "23505", "u_b_key")
    state(db, "INSERT INTO u VALUES (1, 2) ON CONFLICT ON CONSTRAINT u_b_key DO NOTHING", "23505", "u_a_key")
    q("INSERT INTO u VALUES (1, 2) ON CONFLICT (a) DO NOTHING")
    q("INSERT INTO u VALUES (3, 3), (4, 3) ON CONFLICT (b) DO NOTHING")
    case(db, "SELECT a, b FROM u ORDER BY a", [(1, 1), (3, 3)])
    state(db, "CREATE TABLE bad (r int4range, EXCLUDE USING gist (r WITH @>))", "0A000")
    state(db, "CREATE TABLE bad (x integer, EXCLUDE USING gist (x WITH &&))", "42883")
    state(db, "CREATE TABLE bad (r int4range, EXCLUDE USING gist (nope WITH &&))", "42703")
    rows = [
        ("SELECT room, during FROM bk ORDER BY room NULLS LAST, during NULLS FIRST",
         [(1, None), (1, None), (1, '["2020-01-01 10:00:00","2020-01-01 12:00:00")'),
          (1, '["2020-01-01 12:00:00","2020-01-01 13:00:00")'),
          (2, '["2020-01-01 11:00:00","2020-01-01 13:00:00")'), (3, "empty"), (3, "empty"),
          (None, '["2020-01-01 10:00:00","2020-01-01 12:00:00")')]),
        ("SELECT r, x FROM bk3 ORDER BY r", [("[1,2)", 1), ("[6,7)", 2)]),
        ("SELECT r, x FROM bk6 ORDER BY r, x", [("[1,5)", 1), ("[2,3)", 1), ("[5,7)", 2)])]
    catalogs = rows + [
        ("SELECT conname, contype, conkey, conexclop, pg_get_constraintdef(oid) FROM pg_constraint "
         "WHERE contype = 'x' ORDER BY conname",
         [("bk3_x_excl", "x", [2], [96], "EXCLUDE USING btree (x WITH =)"),
          ("bk6_r_x_excl", "x", [1, 2], [3888, 518], "EXCLUDE USING gist (r WITH &&, x WITH <>)"),
          ("bk_room_during_excl", "x", [1, 2], [96, 3888], "EXCLUDE USING gist (room WITH =, during WITH &&)"),
          ("touch", "x", [1], [3897], "EXCLUDE USING gist (r WITH -|-)")]),
        ("SELECT c.relname, i.indisunique, i.indisexclusion, i.indnatts FROM pg_index i "
         "JOIN pg_class c ON c.oid = i.indexrelid WHERE i.indisexclusion ORDER BY 1",
         [("bk3_x_excl", False, True, 1), ("bk6_r_x_excl", False, True, 2),
          ("bk_room_during_excl", False, True, 2), ("touch", False, True, 1)]),
        ("SELECT indexdef FROM pg_indexes WHERE indexname = 'bk_room_during_excl'",
         [("CREATE INDEX bk_room_during_excl ON bk USING gist (room, during)",)]),
        ("SELECT count(*) FROM information_schema.table_constraints WHERE table_name IN ('bk', 'bk6')", [(0,)])]
    for sql, want in catalogs:
        case(db, sql, want)
    db.close()
    # Kept by the store's log, its checkpoint and its dump.
    db = dsadb.connect(live=path)
    for sql, want in catalogs:
        case(db, sql, want)
    state(db, "INSERT INTO bk VALUES (1, '[2020-01-01 09:00,2020-01-01 10:30)')", "23P01", conflict)
    case(db, "CHECKPOINT", [])
    db.close()
    db = dsadb.connect(live=path)
    for sql, want in catalogs:
        case(db, sql, want)
    state(db, "INSERT INTO bk6 VALUES ('[6,8)', 1)", "23P01", "bk6_r_x_excl")
    db.close()
    out = subprocess.run([cli, path, "--dump"], capture_output=True, text=True, stdin=subprocess.DEVNULL)
    check(out.returncode, 0, out.stderr)
    check('CONSTRAINT "touch" EXCLUDE USING gist ("r" WITH -|-)' in out.stdout, True, out.stdout)
    restored = os.path.join(work, "exclusion_constraints_restored")
    load_out = subprocess.run([cli, restored], input=out.stdout, capture_output=True, text=True)
    check(load_out.returncode, 0, load_out.stdout + load_out.stderr)
    db = dsadb.connect(live=restored)
    for sql, want in catalogs:
        case(db, sql, want)
    state(db, "INSERT INTO bk5 VALUES ('[9,10)', 3)", "23P01", '"touch"')
    q = db.execute
    q("ALTER TABLE bk5 DROP CONSTRAINT touch")
    q("INSERT INTO bk5 VALUES ('[9,10)', 3)")
    case(db, "SELECT count(*) FROM pg_constraint WHERE conname = 'touch'", [(0,)])
    db.close()


def like_copies(dsadb):
    """CREATE TABLE (LIKE source INCLUDING ...): INDEXES copies the primary
    key, UNIQUE and EXCLUDE constraints and plain indexes under the names
    PostgreSQL 17 gives copies, IDENTITY the identity with its options,
    COMMENTS the column comments, ALL all of them; a copied key holds in
    the copy, a second primary key is 42P16, and CHECKs are named by the
    one column they read, as PostgreSQL names them."""
    def state(db, sql, code, text=None):
        try:
            db.execute(sql)
            raise AssertionError(sql)
        except dsadb.Error as e:
            check(e.sqlstate, code, (sql, str(e)))
            if text:
                check(text in str(e), True, (sql, str(e)))
    db = dsadb.connect()
    q = db.execute
    q("CREATE TABLE a (id integer PRIMARY KEY, x integer, y text, z int4range, g integer GENERATED ALWAYS AS "
      "(x * 2) STORED, CONSTRAINT myname UNIQUE (x), UNIQUE (y) INCLUDE (x), CHECK (x > 0), "
      "EXCLUDE USING gist (z WITH &&))")
    q("CREATE INDEX a_y_lower ON a (lower(y))")
    q("CREATE INDEX ON a (x, y)")
    q("COMMENT ON COLUMN a.x IS 'the x'")
    q("CREATE TABLE b (LIKE a INCLUDING ALL)")
    q("CREATE TABLE c (LIKE a INCLUDING INDEXES)")
    q("CREATE TABLE d (LIKE a INCLUDING CONSTRAINTS INCLUDING IDENTITY INCLUDING STORAGE INCLUDING COMMENTS "
      "INCLUDING STATISTICS INCLUDING COMPRESSION)")
    case(db, "SELECT conrelid::regclass::text, conname, contype FROM pg_constraint "
             "WHERE conrelid IN ('b'::regclass, 'c'::regclass, 'd'::regclass) ORDER BY 1, 2",
         [("b", "a_x_check", "c"), ("b", "b_pkey", "p"), ("b", "b_x_key", "u"), ("b", "b_y_x_key", "u"),
          ("b", "b_z_excl", "x"), ("c", "c_pkey", "p"), ("c", "c_x_key", "u"), ("c", "c_y_x_key", "u"),
          ("c", "c_z_excl", "x"), ("d", "a_x_check", "c")])
    case(db, "SELECT pg_get_constraintdef(oid) FROM pg_constraint WHERE conrelid = 'b'::regclass AND contype <> 'c' "
             "ORDER BY conname",
         [("PRIMARY KEY (id)",), ("UNIQUE (x)",), ("UNIQUE (y) INCLUDE (x)",), ("EXCLUDE USING gist (z WITH &&)",)])
    # Indexes on expressions are not copied here (PostgreSQL's b_lower_idx).
    case(db, "SELECT indexname FROM pg_indexes WHERE tablename = 'b' ORDER BY 1",
         [("b_pkey",), ("b_x_key",), ("b_x_y_idx",), ("b_y_x_key",), ("b_z_excl",)])
    case(db, "SELECT col_description('b'::regclass, 2), col_description('c'::regclass, 2), "
             "col_description('d'::regclass, 2)", [("the x", None, "the x")])
    q("INSERT INTO b (id, x, y, z) VALUES (1, 1, 'p', '[1,5)')")
    case(db, "SELECT g FROM b", [(2,)])
    state(db, "INSERT INTO b (id, x, y, z) VALUES (2, 1, 'q', '[6,7)')", "23505", "b_x_key")
    state(db, "INSERT INTO b (id, x, y, z) VALUES (1, 2, 'q', '[6,7)')", "23505")
    state(db, "INSERT INTO b (id, x, y, z) VALUES (2, 2, 'q', '[2,3)')", "23P01", "b_z_excl")
    state(db, "INSERT INTO b (id, x, y, z) VALUES (2, 0, 'q', '[6,7)')", "23514", "a_x_check")
    q("INSERT INTO d (id, x, y, z) VALUES (1, 1, 'p', '[1,5)'), (2, 1, 'p', '[1,5)')")
    state(db, "CREATE TABLE h (k integer, LIKE a INCLUDING INDEXES, PRIMARY KEY (k))", "42P16",
          'multiple primary keys for table "h" are not allowed')
    state(db, "CREATE TABLE h (a integer PRIMARY KEY, b integer PRIMARY KEY)", "42P16")
    q("CREATE TABLE e (id integer GENERATED ALWAYS AS IDENTITY (START WITH 10 INCREMENT BY 5), v text)")
    q("CREATE TABLE f (LIKE e INCLUDING IDENTITY)")
    q("CREATE TABLE g (LIKE e)")
    case(db, "INSERT INTO f (v) VALUES ('q'), ('r') RETURNING id", [(10,), (15,)])
    state(db, "INSERT INTO f (id, v) VALUES (1, 'q')", "428C9")
    state(db, "INSERT INTO g (v) VALUES ('q')", "23502")
    q("CREATE TABLE t4 (a integer, b integer, CHECK (a > 0), CHECK (a > b), CHECK (b > 0), CONSTRAINT named "
      "CHECK (b < 100), CHECK (a < 100), CHECK (true))")
    q("CREATE TABLE t5 (a integer CHECK (a > 0), b integer CHECK (b > a))")
    q("ALTER TABLE t5 ADD CHECK (a < 50)")
    q("ALTER TABLE t5 ADD CHECK (a < 60)")
    case(db, "SELECT conrelid::regclass::text, conname FROM pg_constraint WHERE conrelid IN ('t4'::regclass, "
             "'t5'::regclass) ORDER BY 1, 2",
         [("t4", "named"), ("t4", "t4_a_check"), ("t4", "t4_a_check1"), ("t4", "t4_b_check"), ("t4", "t4_check"),
          ("t4", "t4_check1"), ("t5", "t5_a_check"), ("t5", "t5_a_check1"), ("t5", "t5_a_check2"),
          ("t5", "t5_check")])
    db.close()


def integrity_errors(dsadb, cli, work):
    """Integrity errors as PostgreSQL 17 words them, with the fields its
    drivers read: dsadb.Error's detail, constraint, table, schema and
    column (None where an error has none), and psql's DETAIL line. NOT
    NULL is checked on the whole row, after BEFORE triggers: one may fill
    a column the statement leaves NULL, and one that sets NULL fails."""
    db = dsadb.connect()

    def fails(sql):
        try:
            db.execute(sql)
        except dsadb.Error as e:
            return (e.sqlstate, str(e), e.detail, e.constraint, e.table, e.schema, e.column)
        raise AssertionError(sql)

    db.execute("CREATE SCHEMA ie")
    db.execute("CREATE TABLE ie.k (id INTEGER PRIMARY KEY, a TEXT, b DATE, CONSTRAINT k_ab UNIQUE (a, b))")
    db.execute("INSERT INTO ie.k VALUES (1, 'x', DATE '2024-01-02')")
    check(fails("INSERT INTO ie.k VALUES (1, 'y', NULL)"),
          ("23505", 'duplicate key value violates unique constraint "k_pkey"', "Key (id)=(1) already exists.",
           "k_pkey", "k", "ie", None), "a primary key, in a schema")
    check(fails("INSERT INTO ie.k VALUES (2, 'x', DATE '2024-01-02')"),
          ("23505", 'duplicate key value violates unique constraint "k_ab"',
           "Key (a, b)=(x, 2024-01-02) already exists.", "k_ab", "k", "ie", None), "a composite key's values")
    db.execute("CREATE TABLE ie.v (id INTEGER, n TEXT NOT NULL, w INTEGER CHECK (w > 0))")
    check(fails("INSERT INTO ie.v VALUES (1, NULL, 1)"),
          ("23502", 'null value in column "n" of relation "v" violates not-null constraint',
           "Failing row contains (1, null, 1).", None, "v", "ie", "n"), "NOT NULL with the row")
    check(fails("INSERT INTO ie.v (id) VALUES (2)"),
          ("23502", 'null value in column "n" of relation "v" violates not-null constraint',
           "Failing row contains (2, null, null).", None, "v", "ie", "n"), "a column left out")
    check(db.execute("INSERT INTO ie.v (id) SELECT 1 WHERE false"), [], "no row, no error")
    check(fails("INSERT INTO ie.v VALUES (3, 'a', 0)"),
          ("23514", 'new row for relation "v" violates check constraint "v_w_check"',
           "Failing row contains (3, a, 0).", "v_w_check", "v", "ie", None), "CHECK with the row")
    db.execute("CREATE FUNCTION ie.fill() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN "
               "IF NEW.n IS NULL THEN NEW.n := 'filled'; END IF; IF NEW.n = 'drop' THEN NEW.n := NULL; END IF; "
               "RETURN NEW; END $$")
    db.execute("CREATE TRIGGER v_fill BEFORE INSERT OR UPDATE ON ie.v FOR EACH ROW EXECUTE FUNCTION ie.fill()")
    db.execute("INSERT INTO ie.v VALUES (4, NULL, 4)")
    db.execute("INSERT INTO ie.v (id, w) VALUES (5, 5)")
    db.execute("UPDATE ie.v SET n = NULL WHERE id = 4")
    check(db.execute("SELECT id, n FROM ie.v ORDER BY id"), [(4, "filled"), (5, "filled")], "a trigger fills NULLs")
    check(fails("UPDATE ie.v SET n = 'drop' WHERE id = 5"),
          ("23502", 'null value in column "n" of relation "v" violates not-null constraint',
           "Failing row contains (5, null, 5).", None, "v", "ie", "n"), "a trigger's NULL fails")
    db.execute("CREATE TABLE ie.p (id INTEGER PRIMARY KEY)")
    db.execute("CREATE TABLE ie.c (id INTEGER PRIMARY KEY, p INTEGER REFERENCES ie.p)")
    db.execute("INSERT INTO ie.p VALUES (7)")
    db.execute("INSERT INTO ie.c VALUES (1, 7)")
    check(fails("INSERT INTO ie.c VALUES (2, 8)"),
          ("23503", 'insert or update on table "c" violates foreign key constraint "c_p_fkey"',
           'Key (p)=(8) is not present in table "p".', "c_p_fkey", "c", "ie", None), "a missing parent")
    check(fails("DELETE FROM ie.p"),
          ("23503", 'update or delete on table "p" violates foreign key constraint "c_p_fkey" on table "c"',
           'Key (id)=(7) is still referenced from table "c".', "c_p_fkey", "c", "ie", None), "a parent in use")
    db.execute("INSERT INTO ie.v VALUES (6, 'a', 6)")
    check(fails("ALTER TABLE ie.v ADD CONSTRAINT v_big CHECK (w > 5)"),
          ("23514", 'check constraint "v_big" of relation "v" is violated by some row', None, "v_big", "v", "ie",
           None), "ADD CONSTRAINT over the rows")
    db.execute("CREATE TABLE ie.z (id INTEGER, q INTEGER)")
    db.execute("INSERT INTO ie.z VALUES (1, NULL), (1, 2)")
    check(fails("ALTER TABLE ie.z ALTER COLUMN q SET NOT NULL"),
          ("23502", 'column "q" of relation "z" contains null values', None, None, "z", "ie", "q"), "SET NOT NULL")
    check(fails("ALTER TABLE ie.z ADD COLUMN r INTEGER NOT NULL"),
          ("23502", 'column "r" of relation "z" contains null values', None, None, "z", "ie", "r"),
          "ADD COLUMN NOT NULL")
    check(fails("CREATE UNIQUE INDEX z_id ON ie.z (id)"),
          ("23505", 'could not create unique index "z_id"', "Key (id)=(1) is duplicated.", "z_id", "z", "ie", None),
          "CREATE UNIQUE INDEX over duplicates")
    db.execute("CREATE TABLE ie.d (id INTEGER PRIMARY KEY, u INTEGER UNIQUE DEFERRABLE INITIALLY DEFERRED)")
    db.execute("BEGIN")
    db.execute("INSERT INTO ie.d VALUES (1, 5), (2, 5)")
    check(fails("COMMIT"),
          ("23505", 'duplicate key value violates unique constraint "d_u_key"', "Key (u)=(5) already exists.",
           "d_u_key", "d", "ie", None), "a deferred key at COMMIT")
    check(fails("SELECT 1 / 0")[2:], (None, None, None, None, None), "no fields for other errors")
    # A long row or key: the detail is cut, the names kept whole.
    db.execute("CREATE TABLE ie.w (a TEXT, b TEXT, c TEXT, d TEXT, e INTEGER CHECK (e > 0), PRIMARY KEY (a, b, c, d))")
    for n in (7, 30, 31, 32, 33, 60, 300):
        long = "x" * n
        for e in (0, 1, 1):
            try:
                db.execute("INSERT INTO ie.w VALUES ('%s', '%s', '%s', '%s', %d)" % (long, long, long, long, e))
                continue
            except dsadb.Error as error:
                got = error
            check((got.constraint, got.table, got.schema), ("w_e_check" if e == 0 else "w_pkey", "w", "ie"),
                  ("names kept", n, e))
            check(got.detail.startswith("Failing row contains (" if e == 0 else "Key (a, b, c, d)=("), True,
                  ("a detail", n, got.detail))
            check(len(got.detail) < 192, True, ("a cut detail", n, len(got.detail)))
    script = "CREATE TABLE t (id INTEGER PRIMARY KEY);\nINSERT INTO t VALUES (1);\nINSERT INTO t VALUES (1);\n"
    done = subprocess.run([cli], input=script.encode(), capture_output=True)
    check('violates unique constraint "t_pkey"\nDETAIL:  Key (id)=(1) already exists.\n' in done.stderr.decode(),
          True, ("psql's DETAIL line", done.stderr))


def added_column_constraints(dsadb):
    """ADD COLUMN with PostgreSQL's column constraints (CHECK, UNIQUE,
    PRIMARY KEY, REFERENCES, named or not), each added after the column
    as ADD CONSTRAINT adds it, all or nothing; and a sequence default,
    SERIAL or an identity column numbering the rows there already."""
    db = dsadb.connect()
    case(db, "CREATE TABLE ac (id INTEGER PRIMARY KEY, v INTEGER)", [])
    case(db, "INSERT INTO ac VALUES (1, 10), (2, 20)", [])
    case(db, "CREATE TABLE ap (id INTEGER PRIMARY KEY)", [])
    case(db, "INSERT INTO ap VALUES (10), (20)", [])
    case(db, "ALTER TABLE ac ADD COLUMN a INTEGER DEFAULT 5 CHECK (a > 0)", [])
    case(db, "ALTER TABLE ac ADD COLUMN b INTEGER DEFAULT 0 CHECK (b > 0)",
         'check constraint "ac_b_check" of relation "ac" is violated by some row')
    case(db, "ALTER TABLE ac ADD COLUMN c TEXT UNIQUE", [])
    case(db, "ALTER TABLE ac ADD COLUMN d INTEGER DEFAULT 1 UNIQUE", 'could not create unique index "ac_d_key"')
    case(db, "ALTER TABLE ac ADD COLUMN e INTEGER CONSTRAINT e_pos CHECK (e > 0) CONSTRAINT e_key UNIQUE", [])
    case(db, "ALTER TABLE ac ADD COLUMN f INTEGER REFERENCES ap", [])
    case(db, "ALTER TABLE ac ADD COLUMN g INTEGER DEFAULT 99 REFERENCES ap (id) ON DELETE CASCADE",
         'violates foreign key constraint "ac_g_fkey"')
    case(db, "ALTER TABLE ac ADD COLUMN h INTEGER REFERENCES ap ON DELETE SET NULL ON UPDATE CASCADE", [])
    case(db, "ALTER TABLE ac ADD COLUMN i INTEGER CONSTRAINT i_nn NOT NULL DEFAULT 3", [])
    case(db, "ALTER TABLE ac ADD COLUMN j INTEGER CHECK (j > v)", [])
    case(db, "ALTER TABLE ac ADD k INTEGER UNIQUE DEFERRABLE INITIALLY DEFERRED, ADD l INTEGER CHECK (l < 0)", [])
    case(db, "SELECT conname, contype FROM pg_constraint WHERE conrelid = 'ac'::regclass ORDER BY conname",
         [("ac_a_check", "c"), ("ac_c_key", "u"), ("ac_check", "c"), ("ac_f_fkey", "f"), ("ac_h_fkey", "f"),
          ("ac_k_key", "u"), ("ac_l_check", "c"), ("ac_pkey", "p"), ("e_key", "u"), ("e_pos", "c")])
    case(db, "SELECT pg_get_constraintdef(oid) FROM pg_constraint WHERE conname = 'ac_h_fkey'",
         [("FOREIGN KEY (h) REFERENCES ap(id) ON UPDATE CASCADE ON DELETE SET NULL",)])
    case(db, "SELECT condeferrable, condeferred FROM pg_constraint WHERE conname = 'ac_k_key'", [(True, True)])
    case(db, "SELECT column_name, is_nullable FROM information_schema.columns WHERE table_name = 'ac' "
             "ORDER BY ordinal_position",
         [("id", "NO"), ("v", "YES"), ("a", "YES"), ("c", "YES"), ("e", "YES"), ("f", "YES"), ("h", "YES"),
          ("i", "NO"), ("j", "YES"), ("k", "YES"), ("l", "YES")])
    case(db, "ALTER TABLE ac ADD COLUMN IF NOT EXISTS c TEXT CONSTRAINT c_again UNIQUE", [])
    case(db, "SELECT count(*) FROM pg_constraint WHERE conname = 'c_again'", [(0,)])
    case(db, "ALTER TABLE ac ADD COLUMN y INTEGER PRIMARY KEY", 'multiple primary keys for table "ac"')
    case(db, "CREATE TABLE ak (v INTEGER)", [])
    case(db, "INSERT INTO ak VALUES (1)", [])
    case(db, "ALTER TABLE ak ADD COLUMN id INTEGER PRIMARY KEY", 'column "id" of relation "ak" contains null values')
    case(db, "ALTER TABLE ak ADD COLUMN id SERIAL PRIMARY KEY", [])
    case(db, "INSERT INTO ak (v) VALUES (2)", [])
    case(db, "SELECT v, id FROM ak ORDER BY v", [(1, 1), (2, 2)])
    case(db, "SELECT conname, contype FROM pg_constraint WHERE conrelid = 'ak'::regclass", [("ak_pkey", "p")])
    # Sequence defaults and identity columns number the rows there.
    case(db, "CREATE TABLE sr (v INTEGER)", [])
    case(db, "INSERT INTO sr VALUES (10), (20), (30)", [])
    case(db, "CREATE SEQUENCE sr_seq START WITH 7", [])
    case(db, "ALTER TABLE sr ADD COLUMN n INTEGER DEFAULT nextval('sr_seq')", [])
    case(db, "ALTER TABLE sr ADD COLUMN m BIGINT NOT NULL DEFAULT nextval('sr_seq') CHECK (m > 0)", [])
    case(db, "SELECT v, n, m FROM sr ORDER BY v", [(10, 7, 10), (20, 8, 11), (30, 9, 12)])
    case(db, "CREATE TABLE si (v TEXT)", [])
    case(db, "INSERT INTO si VALUES ('a'), ('b')", [])
    case(db, "ALTER TABLE si ADD COLUMN id INTEGER GENERATED ALWAYS AS IDENTITY (START WITH 100 INCREMENT BY 10) "
             "PRIMARY KEY", [])
    case(db, "INSERT INTO si (v) VALUES ('c')", [])
    case(db, "SELECT v, id FROM si ORDER BY v", [("a", 100), ("b", 110), ("c", 120)])
    case(db, "INSERT INTO si (id, v) VALUES (5, 'd')", "GENERATED ALWAYS")
    case(db, "SELECT is_identity, identity_generation FROM information_schema.columns WHERE table_name = 'si' "
             "AND column_name = 'id'", [("YES", "ALWAYS")])
    case(db, "CREATE TABLE sj (v TEXT)", [])
    case(db, "ALTER TABLE sj ADD COLUMN id BIGINT GENERATED BY DEFAULT AS IDENTITY", [])
    case(db, "INSERT INTO sj (v) VALUES ('x')", [])
    case(db, "SELECT * FROM sj", [("x", 1)])
    case(db, "ALTER TABLE sj ADD COLUMN k INTEGER DEFAULT 1 GENERATED BY DEFAULT AS IDENTITY",
         'both default and identity specified for column "k"')
    # All or nothing, and rolled back with the transaction.
    case(db, "CREATE TABLE sk (v INTEGER)", [])
    case(db, "INSERT INTO sk VALUES (1), (2)", [])
    case(db, "BEGIN", [])
    case(db, "ALTER TABLE sk ADD COLUMN id SERIAL", [])
    case(db, "SELECT v, id FROM sk ORDER BY v", [(1, 1), (2, 2)])
    case(db, "ROLLBACK", [])
    case(db, "SELECT * FROM sk ORDER BY v", [(1,), (2,)])
    case(db, "ALTER TABLE sk ADD COLUMN p INTEGER DEFAULT 1 REFERENCES nowhere", "nowhere")
    case(db, "SELECT * FROM sk ORDER BY v", [(1,), (2,)])
    # The fill is an UPDATE: a table with triggers takes no identity column
    # or SERIAL (a sequence default) while it has rows.
    case(db, "CREATE TABLE st (v INTEGER)", [])
    case(db, "INSERT INTO st VALUES (1)", [])
    case(db, "CREATE FUNCTION st_f() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN RETURN NEW; END $$", [])
    case(db, "CREATE TRIGGER st_t BEFORE UPDATE ON st FOR EACH ROW EXECUTE FUNCTION st_f()", [])
    case(db, "ALTER TABLE st ADD COLUMN id INTEGER GENERATED BY DEFAULT AS IDENTITY", "a table with triggers")
    case(db, "ALTER TABLE st ADD COLUMN id SERIAL", "a sequence default cannot fill")
    case(db, "ALTER TABLE st ADD COLUMN n INTEGER DEFAULT nextval('sr_seq')", "a sequence default cannot fill")
    case(db, "SELECT count(*) FROM information_schema.sequences WHERE sequence_name = 'st_id_seq'", [(0,)])


def serial_columns(dsadb, work):
    """SERIAL, BIGSERIAL and SMALLSERIAL as PostgreSQL 17 makes them: a
    sequence table_column_seq AS the column's type (seq1 when the name is
    taken, names cut to 63 bytes), the column NOT NULL DEFAULT nextval of
    it, the sequence OWNED BY the column; any number of them in a table,
    restarted by TRUNCATE ... RESTART IDENTITY, kept by a reopening."""
    path = os.path.join(work, "serial")
    db = dsadb.connect(live=path)
    case(db, "CREATE TABLE t (id serial PRIMARY KEY, n text)", [])
    case(db, "INSERT INTO t (n) VALUES ('a'), ('b')", [])
    case(db, "SELECT * FROM t ORDER BY id", [(1, "a"), (2, "b")])
    case(db, "SELECT column_name, column_default, is_nullable, is_identity, data_type FROM information_schema.columns "
             "WHERE table_name = 't' ORDER BY ordinal_position",
         [("id", "nextval('t_id_seq'::regclass)", "NO", "NO", "integer"), ("n", None, "YES", "NO", "text")])
    case(db, "SELECT pg_get_serial_sequence('t', 'id'), currval('t_id_seq')", [("public.t_id_seq", 2)])
    case(db, "CREATE TABLE t2 (a serial, b bigserial, c smallserial, d text)", [])
    case(db, "INSERT INTO t2 (d) VALUES ('x')", [])
    case(db, "SELECT * FROM t2", [(1, 1, 1, "x")])
    case(db, "SELECT sequence_name, data_type FROM information_schema.sequences ORDER BY sequence_name",
         [("t2_a_seq", "integer"), ("t2_b_seq", "bigint"), ("t2_c_seq", "smallint"), ("t_id_seq", "integer")])
    case(db, "CREATE SEQUENCE t3_id_seq", [])
    case(db, "CREATE TABLE t3 (id serial)", [])
    case(db, "SELECT pg_get_serial_sequence('t3', 'id')", [("public.t3_id_seq1",)])
    case(db, "CREATE TABLE t4 (id serial DEFAULT 5)", 'multiple default values specified for column "id"')
    case(db, "CREATE TABLE IF NOT EXISTS t2 (a serial)", [])
    case(db, "SELECT count(*) FROM information_schema.sequences WHERE sequence_name LIKE 't2%'", [(3,)])
    case(db, "TRUNCATE t2 RESTART IDENTITY", [])
    case(db, "INSERT INTO t2 (d) VALUES ('y')", [])
    case(db, "SELECT * FROM t2", [(1, 1, 1, "y")])
    case(db, "INSERT INTO t (id, n) VALUES (10, 'explicit')", [])
    case(db, "INSERT INTO t (n) VALUES ('d') RETURNING id", [(3,)])
    case(db, "SELECT setval('t_id_seq', 100)", [(100,)])
    case(db, "INSERT INTO t VALUES (DEFAULT, 'e') RETURNING id, n", [(101, "e")])
    case(db, "CREATE TABLE u (LIKE t INCLUDING ALL)", [])
    case(db, "INSERT INTO u (n) VALUES ('copy') RETURNING id", [(102,)])
    case(db, "SELECT attname, attidentity, atthasdef, attnotnull FROM pg_attribute WHERE attrelid = 't2'::regclass "
             "AND attnum > 0 ORDER BY attnum",
         [("a", "", True, True), ("b", "", True, True), ("c", "", True, True), ("d", "", False, False)])
    case(db, "SELECT d.deptype, c.relname FROM pg_depend d JOIN pg_class c ON c.oid = d.objid "
             "WHERE d.refobjid = 't'::regclass AND c.relkind = 'S'", [("a", "t_id_seq")])
    case(db, 'CREATE TABLE "Quoted Table" ("My Id" serial, v int)', [])
    case(db, """SELECT pg_get_serial_sequence('"Quoted Table"', 'My Id')""", [('public."Quoted Table_My Id_seq"',)])
    long_table, long_column = "abcdefghij" * 5, "klmnopqrstuvwxyzklmnopq"
    case(db, "CREATE TABLE %s (%s serial)" % (long_table, long_column), [])
    case(db, "SELECT pg_get_serial_sequence('%s', '%s')" % (long_table, long_column),
         [("public.abcdefghijabcdefghijabcdefghijabcde_klmnopqrstuvwxyzklmnopq_seq",)])
    case(db, "ALTER TABLE t RENAME COLUMN id TO tid", [])
    case(db, "SELECT pg_get_serial_sequence('t', 'tid')", [("public.t_id_seq",)])
    db.close()
    db = dsadb.connect(live=path)
    case(db, "INSERT INTO t (n) VALUES ('reopened') RETURNING tid", [(103,)])
    case(db, "INSERT INTO t2 (d) VALUES ('z') RETURNING a, b, c", [(2, 2, 2)])
    case(db, "DROP TABLE u", [])
    case(db, "ALTER TABLE t DROP COLUMN tid", [])
    case(db, "SELECT count(*) FROM information_schema.sequences WHERE sequence_name = 't_id_seq'", [(0,)])
    case(db, "DROP TABLE t2", [])
    case(db, "SELECT count(*) FROM information_schema.sequences WHERE sequence_name LIKE 't2%'", [(0,)])
    case(db, "CREATE TEMP TABLE tt (id serial, v int)", [])
    case(db, "INSERT INTO tt (v) VALUES (1)", [])
    case(db, "SELECT * FROM tt", [(1, 1)])
    db.close()


def composite_types(dsadb, cli, work):
    """CREATE TYPE name AS (fields): columns of it, ROW (...) and (a, b)
    values, record literals in and out as PostgreSQL's record_in and
    record_out read and write them, casts, (value).field and (value).*,
    comparisons, sorting and grouping field by field, IS NULL of every
    field, to_jsonb, pg_typeof, the catalogs (pg_type, pg_class,
    pg_attribute, information_schema), the errors PostgreSQL 17 gives,
    and a reopening and a dump that keep them."""
    path = os.path.join(work, "composite")
    db = dsadb.connect(live=path)
    case(db, "CREATE TYPE pair AS (a integer, b text)", [])
    case(db, "CREATE TYPE pair AS (x int)", 'type "pair" already exists')
    case(db, "CREATE TYPE dup AS (a int, a text)", 'column "a" specified more than once')
    case(db, "CREATE TYPE empty AS ()", [])
    case(db, "SELECT typname, typtype, typcategory FROM pg_type WHERE typname IN ('pair', 'empty') ORDER BY 1",
         [("empty", "c", "C"), ("pair", "c", "C")])
    case(db, "SELECT relname, relkind, relnatts FROM pg_class WHERE relname IN ('pair', 'empty') ORDER BY 1",
         [("empty", "c", 0), ("pair", "c", 2)])
    case(db, "SELECT attname, atttypid::regtype::text FROM pg_attribute WHERE attrelid = 'pair'::regclass "
             "AND attnum > 0 ORDER BY attnum", [("a", "integer"), ("b", "text")])
    case(db, "CREATE TABLE ct (id integer PRIMARY KEY, p pair)", [])
    case(db, "SELECT column_name, data_type, udt_name FROM information_schema.columns WHERE table_name = 'ct' "
             "ORDER BY ordinal_position", [("id", "integer", "int4"), ("p", "USER-DEFINED", "pair")])
    case(db, "INSERT INTO ct VALUES (1, ROW(1, 'x')), (2, (2, 'y')::pair), (3, '(3,z)'), (4, NULL), "
             "(5, ROW(NULL, NULL)), (6, '(,)')", [])
    case(db, "SELECT id, p::text FROM ct ORDER BY id",
         [(1, "(1,x)"), (2, "(2,y)"), (3, "(3,z)"), (4, None), (5, "(,)"), (6, "(,)")])
    case(db, "SELECT id, (p).a, (p).b FROM ct ORDER BY id",
         [(1, 1, "x"), (2, 2, "y"), (3, 3, "z"), (4, None, None), (5, None, None), (6, None, None)])
    case(db, "SELECT (p).* FROM ct ORDER BY id",
         [(1, "x"), (2, "y"), (3, "z"), (None, None), (None, None), (None, None)])
    case(db, "SELECT p::text FROM ct WHERE (p).a > 1 ORDER BY id", [("(2,y)",), ("(3,z)",)])
    case(db, "SELECT ROW(1, 'x')::pair = (1, 'x')::pair, ROW(1, 'x')::pair < ROW(2, 'a')::pair", [(True, True)])
    case(db, "SELECT p IS NULL, p IS NOT NULL FROM ct ORDER BY id",
         [(False, True), (False, True), (False, True), (True, False), (True, False), (True, False)])
    case(db, "SELECT pg_typeof(p)::text, pg_typeof(ROW(1, 'x'))::text FROM ct LIMIT 1", [("pair", "record")])
    case(db, "SELECT ROW(1, 'x')::text, (ROW(1, 2)).f2", [("(1,x)", 2)])
    case(db, "SELECT '(1,\"a b\")'::pair::text, '(1,\"a\\\"b\")'::pair::text, '(1,\"a,b\")'::pair::text, "
             "'(1,)'::pair::text, '(1,\"\")'::pair::text",
         [('(1,"a b")', '(1,"a""b")', '(1,"a,b")', "(1,)", '(1,"")')])
    case(db, "SELECT ('(1,x)'::pair).b", [("x",)])
    case(db, "SELECT '(1,x,3)'::pair", 'malformed record literal: "(1,x,3)"')
    case(db, "SELECT '(1)'::pair", 'malformed record literal: "(1)"')
    case(db, "SELECT 'junk'::pair", 'malformed record literal: "junk"')
    case(db, "SELECT ROW(1, 2, 3)::pair", "cannot cast type record to pair")
    case(db, "SELECT ROW('5', 'q')::pair::text, ROW(1.5, 'q')::pair::text", [("(5,q)", "(2,q)")])
    case(db, "INSERT INTO ct VALUES (7, ROW(1, 2, 3))", "cannot cast type record to pair")
    case(db, "SELECT id FROM ct ORDER BY ct.p NULLS LAST, id", [(1,), (2,), (3,), (5,), (6,), (4,)])
    case(db, "SELECT p::text, count(*) FROM ct GROUP BY p ORDER BY 1 NULLS LAST",
         [("(,)", 2), ("(1,x)", 1), ("(2,y)", 1), ("(3,z)", 1), (None, 1)])
    case(db, "SELECT count(DISTINCT p) FROM ct", [(4,)])
    case(db, "UPDATE ct SET p = ROW(10, 'u') WHERE id = 4", [])
    case(db, "UPDATE ct SET p = '(11,v)' WHERE id = 5", [])
    case(db, "SELECT id FROM ct WHERE p = ROW(11, 'v')::pair OR p = ROW(10, 'u')::pair ORDER BY id", [(4,), (5,)])
    case(db, "SELECT to_jsonb(p) FROM ct WHERE id = 1", [('{"a": 1, "b": "x"}',)])
    case(db, "SELECT p FROM ct WHERE id = 2", [((2, "y"),)])
    case(db, "SELECT (1).a", "column notation .a applied to type integer, which is not a composite type")
    case(db, "SELECT ((1, 2)::pair).z", 'column "z" not found in data type pair')
    # Nested types, their fields read through each, a reopening.
    case(db, "CREATE TYPE pt AS (x integer, y integer)", [])
    case(db, "CREATE TYPE seg AS (a pt, b pt, tags text[], at date)", [])
    case(db, "CREATE TABLE sg (id integer PRIMARY KEY, s seg, d pt DEFAULT ROW(0, 0))", [])
    case(db, "INSERT INTO sg (id, s) VALUES (1, ROW(ROW(1, 2), ROW(3, 4), ARRAY['p,q', 'r'], DATE '2024-01-02'))", [])
    case(db, "INSERT INTO sg VALUES (2, '(\"(5,6)\",\"(7,8)\",{r},2020-02-29)', '(9,9)')", [])
    case(db, "SELECT ((s).a).x, (s).b.y, (s).tags, d::text FROM sg ORDER BY id",
         [(1, 4, ["p,q", "r"], "(0,0)"), (5, 8, ["r"], "(9,9)")])
    case(db, "SELECT s::text FROM sg ORDER BY s DESC",
         [('("(5,6)","(7,8)",{r},2020-02-29)',), ('("(1,2)","(3,4)","{""p,q"",r}",2024-01-02)',)])
    case(db, "CREATE TABLE arr (ps pt[])", "arrays of composite types are not supported")
    case(db, "DROP TYPE pt", "cannot drop type pt because other objects depend on it")
    case(db, "DROP DOMAIN pair", '"pair" is not a domain')
    case(db, "DROP TABLE pair", '"pair" is not a table')
    case(db, "DROP TYPE nosuch", 'type "nosuch" does not exist')
    db.close()
    db = dsadb.connect(live=path)
    case(db, "SELECT id, p::text FROM ct WHERE id < 3 ORDER BY id", [(1, "(1,x)"), (2, "(2,y)")])
    case(db, "SELECT ((s).a).y, d::text FROM sg ORDER BY id", [(2, "(0,0)"), (6, "(9,9)")])
    case(db, "INSERT INTO sg (id) VALUES (3)", [])
    case(db, "SELECT d::text FROM sg WHERE id = 3", [("(0,0)",)])
    text = db.dump()
    check('CREATE TYPE "seg" AS (a pt, b pt, tags text[], at date);' in text, True, "the dump's type")
    db.close()
    again = os.path.join(work, "composite.db")
    done = subprocess.run([cli, "--save", again], input=text.encode(), capture_output=True)
    assert done.returncode == 0, done.stderr.decode(errors="replace")
    db = dsadb.connect(load=again)
    case(db, "SELECT s::text, d::text FROM sg ORDER BY id",
         [('("(1,2)","(3,4)","{""p,q"",r}",2024-01-02)', "(0,0)"), ('("(5,6)","(7,8)",{r},2020-02-29)', "(9,9)"),
          (None, "(0,0)")])
    check(db.dump(), text, "the dump of the loaded dump")
    db.close()
    db = dsadb.connect(live=path)
    case(db, "DROP TABLE sg", [])
    case(db, "DROP TYPE seg", [])
    case(db, "DROP TYPE pt", [])
    case(db, "DROP TABLE ct", [])
    case(db, "DROP TYPE pair", [])
    case(db, "DROP TYPE empty", [])
    case(db, "SELECT count(*) FROM pg_type WHERE typtype = 'c'", [(0,)])
    db.close()


def composite_routines(dsadb):
    """Composite values in changes, rows and routines, as PostgreSQL 17
    has them: SET c.f = v in UPDATE, ON CONFLICT and MERGE (two fields of
    one column in one SET), a FROM item's whole row (t, t.* in an
    expression) of its row type, a table's row type as a CAST names it,
    functions that return or take a composite type (SQL and PL/pgSQL;
    f(x) in FROM gives its fields), and PL/pgSQL variables of a composite
    or a table's row type, or records, alone."""
    db = dsadb.connect()
    case(db, "CREATE TYPE pair AS (a integer, b text)", [])
    case(db, "CREATE TABLE ct (id integer PRIMARY KEY, p pair, q pair, n text)", [])
    case(db, "INSERT INTO ct VALUES (1, ROW(1, 'x'), NULL, 'one'), (2, NULL, ROW(5, 'v'), NULL)", [])
    case(db, "UPDATE ct SET p.b = 'w' WHERE id = 1", [])
    case(db, "UPDATE ct SET p.a = 7 WHERE id = 2", [])
    case(db, "SELECT id, p::text, q::text FROM ct ORDER BY id", [(1, "(1,w)", None), (2, "(7,)", "(5,v)")])
    case(db, "UPDATE ct SET p.a = (p).a + 1, p.b = 'both', q.a = 9 WHERE id = 1", [])
    case(db, "SELECT id, p::text, q::text FROM ct ORDER BY id", [(1, "(2,both)", "(9,)"), (2, "(7,)", "(5,v)")])
    case(db, "UPDATE ct SET p.z = 1",
         'cannot assign to field "z" of column "p" because there is no such column in data type pair')
    case(db, "UPDATE ct SET id.z = 1",
         'cannot assign to field "z" of column "id" because its type integer is not a composite type')
    case(db, "INSERT INTO ct VALUES (1, ROW(0, 'c'), NULL, NULL) ON CONFLICT (id) DO UPDATE SET q.b = (excluded.p).b",
         [])
    case(db, "MERGE INTO ct t USING (VALUES (2, 'merged')) s (k, v) ON t.id = s.k "
             "WHEN MATCHED THEN UPDATE SET p.b = s.v", [])
    case(db, "SELECT id, p::text, q::text FROM ct ORDER BY id",
         [(1, "(2,both)", "(9,c)"), (2, "(7,merged)", "(5,v)")])
    # Whole rows.
    case(db, "SELECT ct::text FROM ct ORDER BY id", [('(1,"(2,both)","(9,c)",one)',), ('(2,"(7,merged)","(5,v)",)',)])
    case(db, "SELECT (ct.*)::text FROM ct WHERE id = 2", [('(2,"(7,merged)","(5,v)",)',)])
    case(db, "SELECT (ct).n, ((ct).p).b, pg_typeof(ct)::text FROM ct ORDER BY id",
         [("one", "both", "ct"), (None, "merged", "ct")])
    case(db, "SELECT to_jsonb(ct) FROM ct WHERE id = 1",
         [('{"n": "one", "p": {"a": 2, "b": "both"}, "q": {"a": 9, "b": "c"}, "id": 1}',)])
    case(db, "SELECT x::text, pg_typeof(x)::text FROM (SELECT 1 AS a, 'q' AS b) x", [("(1,q)", "record")])
    case(db, "SELECT (SELECT q FROM (SELECT 1, 'f') AS q)::text", [("(1,f)",)])
    case(db, "SELECT a.id FROM ct a JOIN ct b ON a = b ORDER BY 1", [(1,), (2,)])
    case(db, "SELECT count(DISTINCT ct) FROM ct WHERE ct IS NOT NULL", [(1,)])
    case(db, "UPDATE ct SET n = 'uno' WHERE id = 1 RETURNING ct::text", [('(1,"(2,both)","(9,c)",uno)',)])
    # Functions.
    case(db, "CREATE FUNCTION mkpair(x integer) RETURNS pair LANGUAGE sql AS $$ SELECT x, 'f'::text $$", [])
    case(db, "CREATE FUNCTION mkq(x integer) RETURNS pair LANGUAGE sql AS $$ SELECT x, 'q' FROM ct LIMIT 1 $$", [])
    case(db, "CREATE FUNCTION f2(x integer) RETURNS pair LANGUAGE sql AS $$ SELECT ROW(x, 'g')::pair $$", [])
    case(db, "CREATE FUNCTION f5(v pair) RETURNS integer LANGUAGE sql AS $$ SELECT (v).a * 10 $$", [])
    case(db, "CREATE FUNCTION f9(v pair) RETURNS text LANGUAGE sql RETURN v.b", [])
    case(db, "SELECT mkpair(5)::text, (mkpair(6)).b, pg_typeof(mkpair(1))::text, mkq(3)::text, f2(4)::text",
         [("(5,f)", "f", "pair", "(3,q)", "(4,g)")])
    case(db, "SELECT f5(p), f9(p) FROM ct ORDER BY id", [(20, "both"), (70, "merged")])
    case(db, "SELECT * FROM mkpair(7)", [(7, "f")])
    case(db, "SELECT m.b, m.a FROM mkpair(8) m", [("f", 8)])
    case(db, "SELECT * FROM mkpair(9) AS m (x, y)", [(9, "f")])
    case(db, "SELECT * FROM mkpair(10) WITH ORDINALITY", [(10, "f", 1)])
    case(db, "SELECT ct.id, m.* FROM ct, mkpair(ct.id * 10) m ORDER BY 1", [(1, 10, "f"), (2, 20, "f")])
    case(db, "CREATE FUNCTION p1(x integer) RETURNS pair LANGUAGE plpgsql AS $$ DECLARE r pair; "
             "BEGIN r := ROW(x, 'pl'); RETURN r; END $$", [])
    case(db, "CREATE FUNCTION p2(k integer) RETURNS text LANGUAGE plpgsql AS $$ DECLARE r pair; "
             "BEGIN SELECT (p).* INTO r FROM ct WHERE id = k; RETURN (r).b || r.a; END $$", [])
    case(db, "CREATE FUNCTION p3(k integer) RETURNS text LANGUAGE plpgsql AS $$ DECLARE r ct; "
             "BEGIN SELECT * INTO r FROM ct WHERE id = k; RETURN r.n || r.id; END $$", [])
    case(db, "CREATE FUNCTION p4(v pair) RETURNS text LANGUAGE plpgsql AS $$ BEGIN RETURN v.b; END $$", [])
    case(db, "SELECT p1(4)::text, (p1(5)).b, p2(2), p3(1), p4(ROW(3, 'arg')::pair)",
         [("(4,pl)", "pl", "merged7", "uno1", "arg")])
    case(db, "ALTER TYPE pair ADD VALUE 'x'", "pair is not an enum")
    # A table's row type: CAST names it, its hidden columns (an index's
    # expression) no field.
    case(db, "CREATE TABLE ex (id integer PRIMARY KEY, n text)", [])
    case(db, "CREATE INDEX ex_lower ON ex (lower(n))", [])
    case(db, "INSERT INTO ex VALUES (1, 'One')", [])
    case(db, "ALTER TABLE ex ADD COLUMN z integer DEFAULT 7", [])
    case(db, "SELECT (ROW(2, 'x', 3)::ex)::text, ('(3,y,)'::ex).n, pg_typeof(ROW(2, 'x', 3)::ex)::text",
         [("(2,x,3)", "y", "ex")])
    case(db, "SELECT ex::text, (ex).z, to_jsonb(ex)::text FROM ex", [("(1,One,7)", 7, '{"n": "One", "z": 7, "id": 1}')])
    case(db, "SELECT * FROM (SELECT (ROW(2, 'x', 3)::ex).*) q", [(2, "x", 3)])
    case(db, "SELECT ROW(2)::ex", "cannot cast type record to ex")
    case(db, "SELECT CAST(1 AS ex)", "cannot cast type integer to ex")
    case(db, "CREATE FUNCTION e3() RETURNS text LANGUAGE plpgsql AS $$ DECLARE r ex; BEGIN r := ROW(5, 'five', 6); "
             "RETURN r::text || r.n || to_jsonb(r)::text || pg_typeof(r)::text; END $$", [])
    case(db, "SELECT e3()", [('(5,five,6)five{"n": "five", "z": 6, "id": 5}ex',)])
    # The rows of queries and WITH: their fields named as their columns.
    case(db, "SELECT (x).a, (x).b, pg_typeof(x)::text FROM (SELECT 1 AS a, 'q' AS b) x", [(1, "q", "record")])
    case(db, "WITH w AS (SELECT 1 AS a, 'q' AS b) SELECT to_jsonb(w)::text, (w).a FROM w", [('{"a": 1, "b": "q"}', 1)])
    case(db, "SELECT (y.ex).id, (y.ex).n FROM (SELECT ex FROM ex) y", [(1, "One")])
    case(db, "SELECT (x).z FROM (SELECT 1 AS a) x", 'column "z" not found in data type record')
    # Record variables alone, a FOR loop's row too.
    case(db, "CREATE FUNCTION w1() RETURNS text LANGUAGE plpgsql AS $$ DECLARE r record; t text := ''; BEGIN "
             "SELECT id, n INTO r FROM ex; t := r::text || to_jsonb(r)::text || (r IS NULL)::text; "
             "FOR r IN SELECT id * 2 AS d FROM ex LOOP t := t || r::text; END LOOP; RETURN t; END $$", [])
    case(db, "SELECT lower(w1())", [('(1,one){"n": "one", "id": 1}false(2)',)])
    # No arrays of composite types yet.
    case(db, "SELECT array_agg(x) FROM (SELECT 1 AS a) x", "arrays of composite types are not supported")
    case(db, "SELECT ARRAY[ROW(1, 'x')]", "arrays of composite types are not supported")
    case(db, "SELECT ARRAY(SELECT x FROM (SELECT 1 AS a) x)", "arrays of composite types are not supported")


def column_changes_after_rows(dsadb, work):
    """A migration's transaction: add a column, fill it, then SET NOT NULL
    and the defaults, after the table's rows changed, as PostgreSQL
    allows; the log replays it, ROLLBACK undoes it. A change of the rows'
    layout (ADD, DROP or SET DATA TYPE) after them is still 55000."""
    path = os.path.join(work, "after_rows")
    db = dsadb.connect(live=path)
    case(db, "CREATE TABLE ar (id INTEGER PRIMARY KEY, a INTEGER, b TEXT)", [])
    case(db, "INSERT INTO ar VALUES (1, NULL, 'x'), (2, 5, NULL)", [])
    case(db, "BEGIN", [])
    case(db, "ALTER TABLE ar ADD COLUMN c INTEGER", [])
    case(db, "UPDATE ar SET a = 0 WHERE a IS NULL", [])
    case(db, "UPDATE ar SET c = id * 10", [])
    case(db, "ALTER TABLE ar ALTER COLUMN a SET NOT NULL", [])
    case(db, "ALTER TABLE ar ALTER COLUMN c SET NOT NULL", [])
    case(db, "ALTER TABLE ar ALTER COLUMN c SET DEFAULT 7", [])
    case(db, "ALTER TABLE ar ALTER COLUMN b SET DEFAULT 'none'", [])
    case(db, "INSERT INTO ar (id, a) VALUES (3, 1)", [])
    case(db, "ALTER TABLE ar ALTER COLUMN b DROP DEFAULT", [])
    case(db, "COMMIT", [])
    db.close()
    db = dsadb.connect(live=path)
    case(db, "SELECT * FROM ar ORDER BY id", [(1, 0, "x", 10), (2, 5, None, 20), (3, 1, "none", 7)])
    case(db, "SELECT column_name, is_nullable, column_default FROM information_schema.columns "
             "WHERE table_name = 'ar' ORDER BY ordinal_position",
         [("id", "NO", None), ("a", "NO", None), ("b", "YES", None), ("c", "NO", "7")])
    case(db, "BEGIN", [])
    case(db, "UPDATE ar SET b = 'set' WHERE b IS NULL", [])
    case(db, "ALTER TABLE ar ALTER COLUMN b SET NOT NULL", [])
    case(db, "ALTER TABLE ar ALTER COLUMN a DROP NOT NULL", [])
    case(db, "ROLLBACK", [])
    case(db, "SELECT column_name, is_nullable FROM information_schema.columns WHERE table_name = 'ar' "
             "ORDER BY ordinal_position", [("id", "NO"), ("a", "NO"), ("b", "YES"), ("c", "NO")])
    case(db, "BEGIN", [])
    case(db, "UPDATE ar SET b = NULL", [])
    case(db, "ALTER TABLE ar ALTER COLUMN b SET NOT NULL", 'column "b" of relation "ar" contains null values')
    case(db, "ROLLBACK", [])
    case(db, "BEGIN", [])
    case(db, "INSERT INTO ar VALUES (9, 9, 'nine', 90)", [])
    case(db, "ALTER TABLE ar ALTER COLUMN c TYPE BIGINT", "alter a table's columns before its rows")
    case(db, "ROLLBACK", [])
    case(db, "SELECT count(*) FROM ar", [(3,)])
    db.close()


def drop_dependents(dsadb, work):
    """DROP COLUMN as PostgreSQL 17's: the table's own CHECKs that read
    the column, keys (primary, UNIQUE, EXCLUDE), indexes and foreign keys
    on it go with it; another table's foreign key, a view or a generated
    column needs CASCADE (2BP01 without), which drops it too. DROP
    CONSTRAINT ... CASCADE drops the foreign keys that need the key. All
    of it rolls back."""
    def state(db, sql, code, text=None):
        try:
            db.execute(sql)
            raise AssertionError(sql)
        except dsadb.Error as e:
            check(e.sqlstate, code, (sql, str(e)))
            if text:
                check(text in str(e), True, (sql, str(e)))
    db = dsadb.connect()
    q = db.execute
    q("CREATE TABLE t (id integer PRIMARY KEY, a integer, b integer, c text, d integer, r int4range, "
      "UNIQUE (a, b), CHECK (b > 0), CHECK (c <> ''), CHECK (a < d), EXCLUDE USING gist (r WITH &&))")
    q("CREATE INDEX t_c ON t (c)")
    q("CREATE INDEX t_cd ON t (c, d)")
    q("INSERT INTO t VALUES (1, 1, 1, 'x', 2, '[1,2)')")
    q("BEGIN")
    q("ALTER TABLE t DROP COLUMN b")
    q("ALTER TABLE t DROP COLUMN c")
    case(db, "SELECT conname, contype FROM pg_constraint WHERE conrelid = 't'::regclass ORDER BY 1",
         [("t_check", "c"), ("t_pkey", "p"), ("t_r_excl", "x")])
    q("ROLLBACK")
    case(db, "SELECT count(*) FROM pg_constraint WHERE conrelid = 't'::regclass", [(6,)])
    q("ALTER TABLE t DROP COLUMN b")
    q("ALTER TABLE t DROP COLUMN c")
    q("ALTER TABLE t DROP COLUMN r")
    case(db, "SELECT conname, contype FROM pg_constraint WHERE conrelid = 't'::regclass ORDER BY 1",
         [("t_check", "c"), ("t_pkey", "p")])
    case(db, "SELECT indexname FROM pg_indexes WHERE tablename = 't' ORDER BY 1", [("t_pkey",)])
    q("INSERT INTO t VALUES (2, 1, 3)")
    q("ALTER TABLE t DROP COLUMN id")
    q("INSERT INTO t VALUES (1, 5), (1, 5)")
    case(db, "SELECT count(*) FROM pg_constraint WHERE conrelid = 't'::regclass", [(1,)])
    q("CREATE TABLE p (k integer PRIMARY KEY, u integer UNIQUE, w integer)")
    q("CREATE TABLE ch (x integer REFERENCES p (u), y integer REFERENCES p, z integer)")
    message = "cannot drop column u of table p because other objects depend on it"
    state(db, "ALTER TABLE p DROP COLUMN u", "2BP01", message)
    q("ALTER TABLE p DROP COLUMN u CASCADE")
    case(db, "SELECT conname FROM pg_constraint WHERE conrelid = 'ch'::regclass ORDER BY 1", [("ch_y_fkey",)])
    q("ALTER TABLE ch DROP COLUMN y")
    case(db, "SELECT count(*) FROM pg_constraint WHERE conrelid = 'ch'::regclass", [(0,)])
    q("CREATE TABLE c2 (x integer REFERENCES p)")
    state(db, "ALTER TABLE p DROP CONSTRAINT p_pkey", "2BP01",
          "cannot drop constraint p_pkey on table p because other objects depend on it")
    q("ALTER TABLE p DROP CONSTRAINT p_pkey CASCADE")
    case(db, "SELECT count(*) FROM pg_constraint WHERE conrelid IN ('p'::regclass, 'c2'::regclass)", [(0,)])
    q("CREATE TABLE gg (id integer, a integer, g integer GENERATED ALWAYS AS (a * 2) STORED, "
      "h integer GENERATED ALWAYS AS (a + 1) STORED UNIQUE, CHECK (g > 0))")
    q("INSERT INTO gg (id, a) VALUES (1, 1), (2, 2)")
    state(db, "ALTER TABLE gg DROP COLUMN a", "2BP01", "cannot drop column a of table gg because other objects")
    q("ALTER TABLE gg DROP COLUMN a CASCADE")
    case(db, "SELECT * FROM gg ORDER BY id", [(1,), (2,)])
    case(db, "SELECT count(*) FROM pg_constraint WHERE conrelid = 'gg'::regclass", [(0,)])
    q("CREATE TABLE vv (a integer, b integer, c integer)")
    q("CREATE VIEW vview AS SELECT a FROM vv")
    q("ALTER TABLE vv DROP COLUMN b")
    state(db, "ALTER TABLE vv DROP COLUMN a", "2BP01", "cannot drop column a of table vv because other objects")
    q("ALTER TABLE vv DROP COLUMN a CASCADE")
    case(db, "SELECT count(*) FROM information_schema.views WHERE table_name = 'vview'", [(0,)])
    db.close()
    # A table made, constrained and cut down in one transaction: the log
    # keeps it as it ends, without the constraints that went.
    path = os.path.join(work, "drop_dependents")
    db = dsadb.connect(live=path)
    q = db.execute
    q("BEGIN")
    q("CREATE TABLE t7 (a integer, b integer, c integer, id integer PRIMARY KEY)")
    q("ALTER TABLE t7 ADD UNIQUE (c)")
    q("ALTER TABLE t7 ADD CHECK (c > 0)")
    q("ALTER TABLE t7 ADD UNIQUE (a)")
    q("ALTER TABLE t7 ADD FOREIGN KEY (b) REFERENCES t7 (id)")
    q("ALTER TABLE t7 DROP COLUMN b")
    q("ALTER TABLE t7 DROP COLUMN c")
    q("COMMIT")
    db.close()
    db = dsadb.connect(live=path)
    case(db, "SELECT conname FROM pg_constraint WHERE conrelid = 't7'::regclass ORDER BY 1",
         [("t7_a_key",), ("t7_pkey",)])
    state(db, "INSERT INTO t7 VALUES (1, 1), (1, 2)", "23505", "t7_a_key")
    db.close()


def multirange_types(dsadb, cli, work):
    """int4multirange, int8multirange, nummultirange, datemultirange,
    tsmultirange and tstzmultirange columns, casts and constructors hold
    PostgreSQL's text ({range,...}, canonical: sorted, merged, no empty
    ranges), compare as multiranges, take @>, <@, &&, <<, >>, &<, &>, -|-,
    +, * and -, lower, upper and the other functions, range_merge,
    multirange(), unnest, range_agg and range_intersect_agg as
    PostgreSQL 17's do, and are kept by the log, a checkpoint and a
    dump."""
    def state(db, sql, code, text=None):
        try:
            db.execute(sql)
            raise AssertionError(sql)
        except dsadb.Error as e:
            check(e.sqlstate, code, (sql, str(e)))
            if text:
                check(text in str(e), True, (sql, str(e)))
    db = dsadb.connect()
    q = db.execute
    q("SET TIME ZONE 'UTC'")
    for sql, want in [
            ("SELECT '{[3,5), [1,3), empty, [7,9], (10,12)}'::int4multirange::text, '{}'::int4multirange::text, "
             "'{ }'::int4multirange::text", [("{[1,5),[7,10),[11,12)}", "{}", "{}")]),
            ("SELECT '  { [1.5,2.5) , [2,3) }  '::nummultirange::text, '{[1.10,2.200), [2.2,3)}'::nummultirange::text",
             [("{[1.5,3)}", "{[1.10,3)}")]),
            ("SELECT '{[\"2020-01-01 10:00\",\"2020-01-01 12:00\")}'::tsmultirange::text, "
             "'{[2020-01-01,2020-01-05), [2020-01-05,2020-01-07)}'::datemultirange::text, "
             "'{(,5), [10,)}'::int8multirange::text",
             [('{["2020-01-01 10:00:00","2020-01-01 12:00:00")}', "{[2020-01-01,2020-01-07)}", "{(,5),[10,)}")]),
            ("SELECT int4multirange()::text, int4multirange(int4range(1, 3), int4range(2, 6))::text, "
             "multirange(int4range(1, 2))::text, '[1,5)'::int4range::int4multirange::text, "
             "'empty'::int4range::int4multirange::text", [("{}", "{[1,6)}", "{[1,2)}", "{[1,5)}", "{}")]),
            ("SELECT '{[1,3), [5,7)}'::int4multirange @> 2, '{[1,3), [5,7)}'::int4multirange @> 4, "
             "'{[1,3), [5,7)}'::int4multirange @> '[5,6)'::int4range, "
             "'{[1,3), [5,7)}'::int4multirange @> '{[1,2), [5,6)}'::int4multirange, "
             "2 <@ '{[1,3)}'::int4multirange, '{[1,2)}'::int4multirange <@ '[0,3)'::int4range",
             [(True, False, True, True, True, True)]),
            ("SELECT '{[1,3), [5,7)}'::int4multirange && '[3,5)'::int4range, "
             "'{[1,3)}'::int4multirange && '{[2,4)}'::int4multirange, "
             "'{[1,3), [5,7)}'::int4multirange -|- '[3,5)'::int4range, "
             "'{[1,3)}'::int4multirange << '{[5,7)}'::int4multirange, '{[5,7)}'::int4multirange >> '[1,3)'::int4range, "
             "'{[1,3)}'::int4multirange &< '[2,7)'::int4range, '{[3,9)}'::int4multirange &> '[2,7)'::int4range",
             [(False, True, False, True, True, True, True)]),
            ("SELECT ('{[1,3)}'::int4multirange + '{[2,5), [8,9)}'::int4multirange)::text, "
             "('{[1,6)}'::int4multirange * '{[2,3), [5,9)}'::int4multirange)::text, "
             "('{[1,10)}'::int4multirange - '{[2,3), [5,6)}'::int4multirange)::text, "
             "('{[1.5,2.5)}'::nummultirange - '{[2,2.25]}'::nummultirange)::text",
             [("{[1,5),[8,9)}", "{[2,3),[5,6)}", "{[1,2),[3,5),[6,10)}", "{[1.5,2),(2.25,2.5)}")]),
            ("SELECT lower('{[1,3), [5,7)}'::int4multirange), upper('{[1,3), [5,7)}'::int4multirange), "
             "isempty('{}'::int4multirange), lower_inc('{[1,3)}'::int4multirange), "
             "upper_inc('{[1,3)}'::nummultirange), lower_inf('{(,3)}'::int4multirange), "
             "lower('{}'::int4multirange), range_merge('{[1,3), [5,7)}'::int4multirange)::text, "
             "range_merge('{}'::int4multirange)::text",
             [(1, 7, True, True, False, True, None, "[1,7)", "empty")]),
            ("SELECT '{[1,3)}'::int4multirange = '{[1,2], [3,3)}'::int4multirange, "
             "'{}'::int4multirange < '{[1,2)}'::int4multirange, "
             "'{[1,3)}'::int4multirange < '{[1,3), [5,6)}'::int4multirange, "
             "'{[1,3), [5,6)}'::int4multirange < '{[1,4)}'::int4multirange", [(True, True, True, True)]),
            ("SELECT x::text, n FROM unnest('{[1,3), [5,7)}'::int4multirange) WITH ORDINALITY AS u(x, n)",
             [("[1,3)", 1), ("[5,7)", 2)]),
            ("SELECT pg_typeof(x) FROM unnest('{[1,3)}'::int4multirange) x", [("int4range",)]),
            ("SELECT range_agg(r)::text, range_intersect_agg(r)::text FROM (VALUES ('[1,3)'::int4range), "
             "('[2,5)'), (NULL), ('[2,9)')) v(r)", [("{[1,9)}", "[2,3)")]),
            ("SELECT range_agg(r)::text FROM (VALUES ('[1,3)'::int4range)) v(r) WHERE false", [(None,)]),
            ("SELECT pg_typeof('{}'::int4multirange), pg_typeof(range_agg('[1,2)'::numrange)), "
             "pg_typeof('{}'::tstzmultirange)", [("int4multirange", "nummultirange", "tstzmultirange")]),
            ("SELECT oid, typname, typtype FROM pg_type WHERE typname LIKE '%multirange' AND typtype = 'm' "
             "ORDER BY oid",
             [(4451, "int4multirange", "m"), (4532, "nummultirange", "m"), (4533, "tsmultirange", "m"),
              (4534, "tstzmultirange", "m"), (4535, "datemultirange", "m"), (4536, "int8multirange", "m")])]:
        case(db, sql, want)
    for sql, code in [("SELECT '{[1,3)'::int4multirange", "22P02"), ("SELECT '[1,3)'::int4multirange", "22P02"),
                      ("SELECT '{[1,3)} x'::int4multirange", "22P02"),
                      ("SELECT '{[1,3) [5,7)}'::int4multirange", "22P02"),
                      ("SELECT '{[1,3),}'::int4multirange", "22P02"), ("SELECT '{[3,1)}'::int4multirange", "22000"),
                      ("SELECT '{[1,a)}'::int4multirange", "22P02"),
                      ("SELECT int4multirange(int4range(1, 3), NULL)", "22004")]:
        state(db, sql, code)
    db.close()
    path = os.path.join(work, "multirange_types")
    db = dsadb.connect(live=path)
    q = db.execute
    q("SET TIME ZONE 'UTC'")
    q("CREATE TABLE mt (id integer, m int4multirange, n nummultirange, z tstzmultirange, "
      "EXCLUDE USING gist (m WITH &&))")
    long_text = "{" + ",".join("[%d,%d)" % (g, g + 1) for g in range(2000, 2600, 3)) + "}"
    q("INSERT INTO mt VALUES (1, '{[1,3), [2,7)}', '{[1.0,2.50)}', '{[2020-01-01 10:00+00,)}'), "
      "(2, '{}', NULL, '{}'), (3, '{[1000,1001)}', '{(,1)}', NULL)")
    q("INSERT INTO mt (id, m) VALUES (4, '%s')" % long_text)
    state(db, "INSERT INTO mt (id, m) VALUES (5, '{[6,8)}')", "23P01", "mt_m_excl")
    rows = [("SELECT id, m::text, n::text, z::text FROM mt WHERE id < 4 ORDER BY id",
             [(1, "{[1,7)}", "{[1.0,2.50)}", '{["2020-01-01 10:00:00+00",)}'), (2, "{}", None, "{}"),
              (3, "{[1000,1001)}", "{(,1)}", None)]),
            ("SELECT length(m::text), m @> 2003, m @> 2002, m = %s FROM mt WHERE id = 4" % repr(long_text),
             [(len(long_text), True, False, True)]),
            ("SELECT id FROM mt WHERE m && '{[0,2), [999,1000]}'::int4multirange ORDER BY id", [(1,), (3,)])]
    for sql, want in rows:
        case(db, sql, want)
    db.close()
    db = dsadb.connect(live=path)
    for sql, want in rows:
        case(db, sql, want)
    case(db, "CHECKPOINT", [])
    db.close()
    db = dsadb.connect(live=path)
    for sql, want in rows:
        case(db, sql, want)
    db.close()
    out = subprocess.run([cli, path, "--dump"], capture_output=True, text=True, stdin=subprocess.DEVNULL)
    check(out.returncode, 0, out.stderr)
    restored = os.path.join(work, "multirange_types_restored")
    load_out = subprocess.run([cli, restored], input=out.stdout, capture_output=True, text=True)
    check(load_out.returncode, 0, load_out.stdout + load_out.stderr)
    db = dsadb.connect(live=restored)
    db.execute("SET TIME ZONE 'UTC'")
    for sql, want in rows:
        case(db, sql, want)
    state(db, "INSERT INTO mt (id, m) VALUES (5, '{[6,8)}')", "23P01", "mt_m_excl")
    db.close()


def main():
    dsadb = load(sys.argv[1])
    cli = sys.argv[2]
    work = tempfile.mkdtemp(prefix="dsadb-pg-")
    try:
        sequence_defaults(dsadb)
        changing_with(dsadb)
        json_rows(dsadb)
        json_layouts(dsadb)
        json_reads(dsadb)
        json_values(dsadb)
        migrations(dsadb)
        structure_sample(dsadb, cli, work)
        contrib_functions(dsadb)
        network_addresses(dsadb)
        json_table(dsadb)
        builtin_functions(dsadb)
        merge_returning(dsadb)
        merge_by_source(dsadb)
        statement_trigger_events(dsadb)
        rows_from(dsadb)
        relation_sizes(dsadb)
        json_query_types(dsadb)
        fuzzystrmatch_codes(dsadb)
        before_trigger_writes(dsadb)
        smallint_types(dsadb)
        numeric_statistics(dsadb)
        integer_input(dsadb)
        text_kept_types(dsadb)
        range_types(dsadb)
        multirange_types(dsadb, cli, work)
        type_names(dsadb)
        recursive_reads(dsadb)
        computed_defaults(dsadb, work)
        statement_forms(dsadb, work)
        out_parameters(dsadb)
        conflict_targets(dsadb)
        variadic_calls(dsadb)
        migration_transactions(dsadb, work)
        alter_table_forms(dsadb)
        constraint_renames(dsadb, work)
        empty_select_lists(dsadb)
        parenthesized_joins(dsadb)
        set_functions(dsadb)
        select_list_calls(dsadb)
        numeric_series(dsadb)
        array_sets(dsadb)
        array_functions(dsadb)
        operators(dsadb)
        numeric_power(dsadb)
        numeric_math(dsadb)
        numeric_results(dsadb)
        zone_fields(dsadb)
        grouped_set_calls(dsadb)
        json_records(dsadb)
        json_populate(dsadb)
        group_keys(dsadb)
        unknown_literals(dsadb)
        datetime_assignments(dsadb)
        special_datetimes(dsadb)
        infinite_datetimes(dsadb, work)
        custom_settings(dsadb)
        trigger_names(dsadb, cli, work)
        create_as_execute(dsadb)
        trigger_states(dsadb, cli, work)
        input_checks(dsadb)
        newer_functions(dsadb)
        deferrable_keys(dsadb, cli, work)
        include_keys(dsadb, cli, work)
        exclusion_constraints(dsadb, cli, work)
        like_copies(dsadb)
        drop_dependents(dsadb, work)
        column_changes_after_rows(dsadb, work)
        composite_types(dsadb, cli, work)
        composite_routines(dsadb)
        integrity_errors(dsadb, cli, work)
        added_column_constraints(dsadb)
        serial_columns(dsadb, work)
        parameter_defaults(dsadb)
        drivers(dsadb)
        jdbc_keys(dsadb)
        persistence(dsadb, work)
        expression_defaults(dsadb)
        bytea_text(dsadb)
        replica_identity(dsadb, cli, work)
        ownership(dsadb)
        identities(dsadb)
        sample(dsadb, cli, work)
        cli_details(cli, work)
    finally:
        shutil.rmtree(work, ignore_errors=True)
    print("PostgreSQL compatibility checks passed: %d" % CHECKS[0])


if __name__ == "__main__":
    main()
