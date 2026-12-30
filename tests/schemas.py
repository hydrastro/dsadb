"""Schemas (SQL:2023 4.20, 11.1, 11.2, 19.6): CREATE SCHEMA with its
elements, DROP SCHEMA RESTRICT and CASCADE, SET SCHEMA, and qualified names
in every position.

Random workloads create, change, query and drop tables in several schemas
through qualified and unqualified names, switching the default schema with
SET SCHEMA, and are compared with SQLite holding one attached database per
schema: a model resolves each unqualified name (the default schema's table
if it has one, else public's) and SQLite runs the fully qualified
statement. The same statement texts recur across SET SCHEMA, so the
module's cached statements must find the new tables. Transactions roll
back DDL with the model, and some rounds are reopened from the live log, a
loaded snapshot and the paged reader. Then the rules: stored definitions
(views, functions, triggers, assertions, domains) read names in their own
schema, schema elements and their atomicity, CASCADE across schemas,
information_schema, persistence of schemas, and the SQLSTATEs.
"""
import copy
import glob
import importlib.util
import os
import random
import sqlite3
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

SCHEMAS = ["s1", "s2", "s3"]
NAMES = ["t0", "t1", "t2"]
WORDS = ["a", "b", "ab", "", None]


def expect_error(db, sql, status, state, fragment="", args=()):
    try:
        db.execute(sql, args) if args else db.execute(sql)
    except dsadb.Error as error:
        assert error.status == status, (sql, error.status, str(error))
        assert error.sqlstate == state, (sql, error.sqlstate, str(error))
        assert fragment in str(error), (sql, str(error))
        return
    raise AssertionError("no error: " + sql)


class World:
    """Which tables each schema has, and the default schema."""

    def __init__(self):
        self.schemas = {"public"}
        self.tables = {"public": set()}
        self.default = "public"

    def resolve(self, name):
        if self.default != "public" and name in self.tables.get(self.default, ()):
            return self.default
        return "public"

    def exists(self, schema, name):
        return schema in self.schemas and name in self.tables[schema]


def lite_name(schema, name):
    return ("main" if schema == "public" else schema) + "." + name


class Run:
    def __init__(self, rng, ours, lite):
        self.rng = rng
        self.ours = ours
        self.lite = lite
        self.world = World()
        self.saved = None
        self.statements = self.queries = self.errors = 0

    def reference(self):
        """A table reference: (text for us, schema it means, name). Mostly
        an existing table, in any spelling that names it."""
        rng, world = self.rng, self.world
        existing = sorted((s, n) for s in world.schemas for n in world.tables[s])
        if existing and rng.random() < 0.8:
            schema, name = rng.choice(existing)
            forms = ["qualified", "catalog"]
            if world.resolve(name) == schema:
                forms += ["bare", "bare"]
            form = rng.choice(forms)
            if form == "bare":
                return name, schema, name
            if form == "catalog":
                return "dsadb.%s.%s" % (schema, name), schema, name
            return "%s.%s" % (schema, name), schema, name
        name = rng.choice(NAMES)
        form = rng.randrange(4)
        if form == 0:
            return name, world.resolve(name), name
        schema = rng.choice(["public"] + SCHEMAS)
        if form == 1 and schema == "public":
            return "public." + name, "public", name
        if form == 2:
            return "dsadb.%s.%s" % (schema, name), schema, name
        return "%s.%s" % (schema, name), schema, name

    def populate(self):
        """Schemas and tables to start from, some as schema elements."""
        rng, world = self.rng, self.world
        for schema in ["public"] + SCHEMAS:
            names = [n for n in NAMES if rng.random() < 0.6]
            if schema != "public":
                world.schemas.add(schema)
                world.tables[schema] = set()
                if rng.random() < 0.5:
                    self.both("CREATE SCHEMA %s" % schema + "".join(
                        " CREATE TABLE %s (k INTEGER, v INTEGER, w TEXT)" % n for n in names), None)
                    for name in names:
                        self.lite.execute("CREATE TABLE %s (k INTEGER, v INTEGER, w TEXT)"
                                          % lite_name(schema, name))
                    world.tables[schema] = set(names)
                    continue
                self.both("CREATE SCHEMA %s" % schema, None)
            for name in names:
                self.both("CREATE TABLE %s.%s (k INTEGER, v INTEGER, w TEXT)" % (schema, name),
                          "CREATE TABLE %s (k INTEGER, v INTEGER, w TEXT)" % lite_name(schema, name))
                world.tables[schema].add(name)
        for _ in range(rng.randrange(10, 40)):
            text, schema, name = self.reference()
            if self.world.exists(schema, name):
                args = (rng.randrange(20), rng.randrange(-50, 50), rng.choice(WORDS))
                self.both("INSERT INTO %s VALUES (?, ?, ?)" % text,
                          "INSERT INTO %s VALUES (?, ?, ?)" % lite_name(schema, name), args)

    def both(self, ours_sql, lite_sql, args=(), fails=None):
        """Run a change on both sides, or expect our error (status, state)."""
        self.statements += 1
        if fails:
            expect_error(self.ours, ours_sql, fails[0], fails[1], args=args)
            self.errors += 1
            return
        self.ours.execute(ours_sql, args) if args else self.ours.execute(ours_sql)
        if lite_sql:
            self.lite.execute(lite_sql, args)

    def missing(self, schema):
        """Why a reference into schema fails before its table is looked up."""
        if schema not in self.world.schemas:
            return ("NOT_FOUND", "3F000")
        return ("NOT_FOUND", "42P01")

    def compare(self, ours_sql, lite_sql, fails=None):
        self.queries += 1
        if fails:
            expect_error(self.ours, ours_sql, fails[0], fails[1])
            self.errors += 1
            return
        got = self.ours.execute(ours_sql)
        expected = [tuple(r) for r in self.lite.execute(lite_sql)]
        assert got == expected, (ours_sql, got, expected, self.world.default)

    def step(self, nested=False):
        rng, world = self.rng, self.world
        kind = rng.randrange(100)
        if kind < 6:
            schema = rng.choice(["public"] + SCHEMAS)
            if schema in world.schemas:
                self.both("SET SCHEMA %s" % (schema if rng.random() < 0.5 else "'%s'" % schema), None)
                world.default = schema
            else:
                self.both("SET SCHEMA %s" % schema, None, fails=("NOT_FOUND", "3F000"))
        elif kind < 12:
            schema = rng.choice(SCHEMAS)
            if schema in world.schemas:
                self.both("CREATE SCHEMA %s" % schema, None, fails=("CONSTRAINT", "42P06"))
                return
            elements = rng.sample(NAMES, rng.randrange(3))
            sql = "CREATE SCHEMA %s" % schema
            if rng.random() < 0.3:
                sql = "CREATE SCHEMA IF NOT EXISTS %s" % schema
            sql += "".join(" CREATE TABLE %s (k INTEGER, v INTEGER, w TEXT)" % n for n in elements)
            self.both(sql, None)
            world.schemas.add(schema)
            world.tables[schema] = set(elements)
            for name in elements:
                self.lite.execute("CREATE TABLE %s (k INTEGER, v INTEGER, w TEXT)" % lite_name(schema, name))
        elif kind < 14:
            schema = rng.choice(SCHEMAS)
            cascade = rng.random() < 0.6
            sql = "DROP SCHEMA %s%s" % (schema, " CASCADE" if cascade else rng.choice(["", " RESTRICT"]))
            if schema not in world.schemas:
                self.both(sql, None, fails=("NOT_FOUND", "3F000"))
            elif world.tables[schema] and not cascade:
                self.both(sql, None, fails=("CONSTRAINT", "2BP01"))
            else:
                self.both(sql, None)
                for name in world.tables[schema]:
                    self.lite.execute("DROP TABLE %s" % lite_name(schema, name))
                world.schemas.discard(schema)
                del world.tables[schema]
        elif kind < 24:
            name = rng.choice(NAMES)
            if rng.random() < 0.5:
                text, schema = name, world.default
            else:
                schema = rng.choice(["public"] + SCHEMAS)
                text = "%s.%s" % (schema, name)
            sql = "CREATE TABLE %s (k INTEGER, v INTEGER, w TEXT)" % text
            if schema not in world.schemas:
                self.both(sql, None, fails=("NOT_FOUND", "3F000"))
            elif name in world.tables[schema]:
                self.both(sql, None, fails=("CONSTRAINT", "42P07"))
            else:
                self.both(sql, "CREATE TABLE %s (k INTEGER, v INTEGER, w TEXT)" % lite_name(schema, name))
                world.tables[schema].add(name)
        elif kind < 28:
            text, schema, name = self.reference()
            sql = "DROP TABLE %s" % text
            if world.exists(schema, name):
                self.both(sql, "DROP TABLE %s" % lite_name(schema, name))
                world.tables[schema].discard(name)
            else:
                self.both(sql, None, fails=self.missing(schema))
        elif kind < 50:
            text, schema, name = self.reference()
            args = (rng.randrange(20), rng.randrange(-50, 50), rng.choice(WORDS))
            sql = "INSERT INTO %s VALUES (?, ?, ?)" % text
            if world.exists(schema, name):
                self.both(sql, "INSERT INTO %s VALUES (?, ?, ?)" % lite_name(schema, name), args)
            else:
                self.both(sql, None, args, fails=self.missing(schema))
        elif kind < 56:
            text, schema, name = self.reference()
            m = rng.randrange(2, 5)
            tail = " SET v = v + 1 WHERE k %% %d = 0" % m
            if world.exists(schema, name):
                self.both("UPDATE " + text + tail, "UPDATE " + lite_name(schema, name) + tail)
            else:
                self.both("UPDATE " + text + tail, None, fails=self.missing(schema))
        elif kind < 60:
            text, schema, name = self.reference()
            tail = " WHERE k %% %d = 1" % rng.randrange(3, 7)
            if world.exists(schema, name):
                self.both("DELETE FROM " + text + tail, "DELETE FROM " + lite_name(schema, name) + tail)
            else:
                self.both("DELETE FROM " + text + tail, None, fails=self.missing(schema))
        elif kind < 63 and not nested:
            self.transaction()
        else:
            self.query()

    def query(self):
        rng, world = self.rng, self.world
        form = rng.randrange(6)
        a_text, a_schema, a_name = self.reference()
        a_ok = world.exists(a_schema, a_name)
        fails = None if a_ok else self.missing(a_schema)
        if form == 0:
            self.compare("SELECT k, v, w FROM %s ORDER BY k, v, w" % a_text,
                         "SELECT k, v, w FROM %s ORDER BY k, v, w" % lite_name(a_schema, a_name), fails)
        elif form == 1:
            self.compare("SELECT COUNT(*), SUM(v), MIN(w) FROM %s" % a_text,
                         "SELECT COUNT(*), SUM(v), MIN(w) FROM %s" % lite_name(a_schema, a_name), fails)
        elif form in (2, 3):
            b_text, b_schema, b_name = self.reference()
            # An unknown schema fails while the statement is read, before
            # an unknown table of a known schema is looked up.
            if a_schema not in world.schemas or b_schema not in world.schemas:
                fails = ("NOT_FOUND", "3F000")
            elif not fails and not world.exists(b_schema, b_name):
                fails = self.missing(b_schema)
            if form == 2:
                ours = ("SELECT x.k, x.v, y.v FROM %s AS x JOIN %s AS y ON x.k = y.k ORDER BY 1, 2, 3"
                        % (a_text, b_text))
                lite = ("SELECT x.k, x.v, y.v FROM %s AS x JOIN %s AS y ON x.k = y.k ORDER BY 1, 2, 3"
                        % (lite_name(a_schema, a_name), lite_name(b_schema, b_name)))
            else:
                ours = "SELECT k FROM %s WHERE k IN (SELECT k FROM %s) ORDER BY 1" % (a_text, b_text)
                lite = ("SELECT k FROM %s WHERE k IN (SELECT k FROM %s) ORDER BY 1"
                        % (lite_name(a_schema, a_name), lite_name(b_schema, b_name)))
            self.compare(ours, lite, fails)
        elif form == 4:
            # schema.table.column, the table's bare name, and catalog.schema.table.column.
            schema = rng.choice(["public"] + SCHEMAS)
            name = rng.choice(NAMES)
            ours = ("SELECT %s.%s.k, %s.v, dsadb.%s.%s.w FROM %s.%s ORDER BY 1, 2, 3"
                    % (schema, name, name, schema, name, schema, name))
            lite = "SELECT k, v, w FROM %s ORDER BY 1, 2, 3" % lite_name(schema, name)
            self.compare(ours, lite, None if world.exists(schema, name) else self.missing(schema))
        else:
            # A WITH query hides any table of its name, in every schema.
            name = rng.choice(NAMES)
            self.queries += 1
            got = self.ours.execute("WITH %s AS (SELECT 7 AS k) SELECT k FROM %s" % (name, name))
            assert got == [(7,)], got

    def transaction(self):
        rng = self.rng
        self.both("BEGIN", "BEGIN")
        saved = copy.deepcopy(self.world)
        for _ in range(rng.randrange(1, 8)):
            self.step(nested=True)
        if rng.random() < 0.5:
            self.both("ROLLBACK", "ROLLBACK")
            default = self.world.default
            self.world = saved
            # SET SCHEMA is the session's, not the transaction's.
            self.world.default = default
        else:
            self.both("COMMIT", "COMMIT")


def workload(rng, rounds, folder):
    statements = queries = errors = reopened = 0
    for round_number in range(rounds):
        live = os.path.join(folder, "live%d" % round_number) if round_number % 5 == 0 else None
        ours = dsadb.connect(live=live) if live else dsadb.connect(sort_memory=rng.choice([0, 512]))
        lite = sqlite3.connect(":memory:", isolation_level=None)
        for schema in SCHEMAS:
            lite.execute("ATTACH DATABASE ':memory:' AS %s" % schema)
        run = Run(rng, ours, lite)
        run.populate()
        for _ in range(rng.randrange(60, 220)):
            run.step()
        statements += run.statements
        queries += run.queries
        errors += run.errors
        if round_number % 5 == 0:
            # The same tables from the live log, a loaded snapshot and the paged reader.
            snap = os.path.join(folder, "round%d.snap" % round_number)
            expected = {}
            for schema in sorted(run.world.schemas):
                for name in sorted(run.world.tables[schema]):
                    expected[(schema, name)] = [tuple(r) for r in lite.execute(
                        "SELECT k, v, w FROM %s ORDER BY k, v, w" % lite_name(schema, name))]
            ours.save(snap)
            ours.close()
            for opened in (dsadb.connect(live=live), dsadb.connect(load=snap), dsadb.connect(snapshot=snap)):
                listed = opened.execute("SELECT table_schema, table_name FROM information_schema.tables "
                                        "ORDER BY 1, 2")
                assert listed == sorted(expected), (listed, sorted(expected))
                schemas = opened.execute("SELECT schema_name FROM information_schema.schemata ORDER BY 1")
                assert schemas == [(s,) for s in sorted(run.world.schemas | {"information_schema"})], schemas
                for (schema, name), rows in expected.items():
                    got = opened.execute("SELECT k, v, w FROM %s.%s ORDER BY k, v, w" % (schema, name))
                    assert got == rows, (schema, name)
                opened.integrity_check()
                opened.close()
                reopened += 1
        else:
            ours.close()
        lite.close()
    return statements, queries, errors, reopened


def rules(folder):
    db = dsadb.connect()
    checks = 0

    # Stored definitions read names in their own schema first, then public,
    # whatever the session's default schema is.
    for sql in ["CREATE TABLE t (a INTEGER)", "INSERT INTO t VALUES (1)",
                "CREATE SCHEMA app", "CREATE TABLE app.t (a INTEGER)", "INSERT INTO app.t VALUES (10), (20)",
                "CREATE TABLE app.log (m TEXT)", "CREATE TABLE only_public (z INTEGER)",
                "INSERT INTO only_public VALUES (5)",
                "CREATE VIEW app.v AS SELECT a FROM t",
                "CREATE VIEW app.mixed AS SELECT t.a, only_public.z FROM t, only_public",
                "CREATE VIEW pv AS SELECT a FROM t",
                "CREATE FUNCTION app.total() RETURNS INTEGER RETURN (SELECT SUM(a) FROM t)",
                "CREATE SEQUENCE app.q START WITH 100",
                "CREATE DOMAIN app.small AS INTEGER CHECK (VALUE < 50)",
                "CREATE TRIGGER app.note AFTER INSERT ON app.t FOR EACH ROW INSERT INTO log VALUES ('row')",
                "CREATE ASSERTION app.cap CHECK ((SELECT COUNT(*) FROM t) < 6)",
                # log is only app's: the definitions find it from public.
                "CREATE VIEW app.logged AS SELECT m FROM log",
                "CREATE FUNCTION app.lines() RETURNS INTEGER RETURN (SELECT COUNT(*) FROM log)"]:
        db.execute(sql)
    for default in ["public", "app"]:
        db.execute("SET SCHEMA " + default)
        assert db.execute("SELECT a FROM app.v ORDER BY a") == [(10,), (20,)]
        assert db.execute("SELECT a, z FROM app.mixed ORDER BY a") == [(10, 5), (20, 5)]
        assert db.execute("SELECT a FROM public.pv") == [(1,)]
        assert db.execute("SELECT app.total()") == [(30,)]
        checks += 4
    assert db.execute("SELECT total(), CURRENT_SCHEMA") == [(30, "app")]
    assert db.execute("SELECT COUNT(*) FROM t") == [(2,)]
    assert db.execute("SELECT COUNT(*) FROM only_public") == [(1,)]
    db.execute("SET SCHEMA public")
    assert db.execute("SELECT COUNT(*) FROM t") == [(1,)]
    assert db.execute("SELECT CURRENT_SCHEMA") == [("public",)]
    # The trigger writes app.log, the assertion counts app.t, from public.
    db.execute("INSERT INTO app.t VALUES (30)")
    assert db.execute("SELECT COUNT(*) FROM app.log") == [(1,)]
    assert db.execute("SELECT m, app.lines() FROM app.logged") == [("row", 1)]
    expect_error(db, "CREATE VIEW nolog AS SELECT m FROM log", "NOT_FOUND", "42P01")
    expect_error(db, "INSERT INTO app.t VALUES (1), (2), (3)", "CONSTRAINT", "23000", "assertion app.cap")
    assert db.execute("SELECT COUNT(*) FROM app.t") == [(3,)]
    assert db.execute("SELECT NEXT VALUE FOR app.q, nextval('app.q')") == [(100, 101)]
    assert db.execute("SELECT CAST(7 AS app.small)") == [(7,)]
    expect_error(db, "SELECT CAST(70 AS app.small)", "CONSTRAINT", "23514", "small_check")
    expect_error(db, "SELECT CAST(7 AS nowhere.small)", "NOT_FOUND", "3F000")
    # A table's row type, as PostgreSQL's (pg_compat.py's composite_routines).
    expect_error(db, "SELECT CAST(7 AS app.t)", "TYPE", "42846", "cannot cast type integer to app.t")
    expect_error(db, "SELECT CAST(7 AS app.nosuch)", "NOT_FOUND", "42704", 'type "app.nosuch" does not exist')
    db.execute("CREATE TABLE app.typed (x app.small)")
    expect_error(db, "INSERT INTO app.typed VALUES (99)", "CONSTRAINT", "23514")
    checks += 14

    # Columns and stars with their schema: s.t.c, catalog.s.t.c, s.t.*.
    assert db.execute("SELECT app.t.a, dsadb.app.t.a, t.a FROM app.t ORDER BY 1") == \
        [(10, 10, 10), (20, 20, 20), (30, 30, 30)]
    assert db.execute("SELECT app.t.* FROM app.t ORDER BY 1") == [(10,), (20,), (30,)]
    expect_error(db, "SELECT * FROM app.t, public.t", "TYPE", "42804", "duplicate table qualifier")
    assert db.execute("SELECT x.a, y.a FROM app.t AS x, public.t AS y ORDER BY 1") == \
        [(10, 1), (20, 1), (30, 1)]
    expect_error(db, "SELECT nowhere.t.a FROM app.t", "NOT_FOUND", "3F000")
    expect_error(db, "SELECT a FROM elsewhere.app.t", "NOT_FOUND", "3D000")
    expect_error(db, "SELECT nowhere.f(1)", "NOT_FOUND", "3F000")
    expect_error(db, "SELECT app.nofunction(1)", "SYNTAX", "42883")
    assert db.execute("SELECT dsadb.app.total()") == [(60,)]
    checks += 9

    # A WITH query hides tables of its name in the default schema too.
    db.execute("SET SCHEMA app")
    assert db.execute("WITH t AS (SELECT 5 AS a) SELECT a FROM t") == [(5,)]
    db.execute("SET SCHEMA public")
    checks += 1

    # Names: no '.', at most 63 bytes with the schema, the fixed schemas.
    expect_error(db, 'CREATE TABLE "a.b" (x INTEGER)', "SYNTAX", "42601", "cannot contain '.'")
    expect_error(db, 'CREATE TABLE app."a.b" (x INTEGER)', "SYNTAX", "42601", "cannot contain '.'")
    expect_error(db, 'CREATE SCHEMA "a.b"', "SYNTAX", "42601", "cannot contain '.'")
    expect_error(db, "CREATE SCHEMA " + "s" * 63, "LIMIT", "54000")
    db.execute("CREATE SCHEMA " + "s" * 60)
    db.execute("CREATE TABLE %s.ab (x INTEGER)" % ("s" * 60))
    expect_error(db, "CREATE TABLE %s.abc (x INTEGER)" % ("s" * 60), "LIMIT", "54000", "63 bytes")
    db.execute("DROP SCHEMA %s CASCADE" % ("s" * 60))
    for fixed in ["public", "information_schema", "module"]:
        expect_error(db, "CREATE SCHEMA " + fixed, "CONSTRAINT", "42P06")
        expect_error(db, "DROP SCHEMA " + fixed, "CONSTRAINT", "42000", "cannot be dropped")
    expect_error(db, "CREATE SCHEMA app", "CONSTRAINT", "42P06")
    db.execute("CREATE SCHEMA IF NOT EXISTS app")
    expect_error(db, "SET SCHEMA nowhere", "NOT_FOUND", "3F000")
    expect_error(db, "SET SCHEMA information_schema", "TYPE", "42804")
    expect_error(db, "CREATE TABLE information_schema.x (a INTEGER)", "TYPE", "42804")
    expect_error(db, "DROP SCHEMA nowhere", "NOT_FOUND", "3F000")
    db.execute("DROP SCHEMA IF EXISTS nowhere")
    expect_error(db, "SELECT * FROM app", "NOT_FOUND", "42P01")
    expect_error(db, 'SELECT * FROM "app."', "TYPE", "42804", "a schema is not a table")
    expect_error(db, 'DROP TABLE "app."', "CONSTRAINT", "42000", "use DROP SCHEMA")
    checks += 22

    # DROP SCHEMA: RESTRICT refuses objects; CASCADE takes dependents in
    # other schemas too, all or nothing.
    expect_error(db, "DROP SCHEMA app", "CONSTRAINT", "2BP01", "not empty")
    expect_error(db, "DROP SCHEMA app RESTRICT", "CONSTRAINT", "2BP01")
    db.execute("CREATE VIEW reads_app AS SELECT a FROM app.t")
    db.execute("CREATE SCHEMA keyed")
    db.execute("CREATE TABLE keyed.parent (id INTEGER PRIMARY KEY)")
    db.execute("CREATE TABLE keyed.child (pid INTEGER REFERENCES keyed.parent)")
    db.execute("CREATE TABLE outside (pid INTEGER REFERENCES keyed.parent)")
    db.execute("CREATE DOMAIN keyed.code AS INTEGER")
    db.execute("CREATE TABLE coded (c keyed.code)")
    # A column of another schema still has the domain: nothing is dropped.
    expect_error(db, "DROP SCHEMA keyed CASCADE", "CONSTRAINT", "2BP01",
                 "cannot drop type keyed.code because other objects depend on it")
    assert db.execute("SELECT COUNT(*) FROM information_schema.tables WHERE table_schema = 'keyed'") == [(2,)]
    assert db.execute("SELECT COUNT(*) FROM information_schema.referential_constraints") == [(2,)]
    db.execute("DROP TABLE coded")
    # CASCADE drops the foreign key of another schema's table, as DROP
    # TABLE ... CASCADE does, and keeps the table.
    db.execute("DROP SCHEMA keyed CASCADE")
    assert db.execute("SELECT COUNT(*) FROM information_schema.referential_constraints") == [(0,)]
    db.execute("INSERT INTO outside VALUES (99)")
    db.execute("DROP TABLE outside")
    db.execute("DROP SCHEMA app CASCADE")
    assert db.execute("SELECT table_schema, table_name FROM information_schema.tables ORDER BY 1, 2") == \
        [("public", "only_public"), ("public", "pv"), ("public", "t")]
    assert db.execute("SELECT schema_name FROM information_schema.schemata ORDER BY 1") == \
        [("information_schema",), ("public",)]
    expect_error(db, "SELECT * FROM app.t", "NOT_FOUND", "3F000")
    checks += 8

    # CREATE SCHEMA's elements run in the new schema, in one transaction
    # with it; any failure leaves nothing.
    db.execute("CREATE SCHEMA shop AUTHORIZATION ann "
               "CREATE TABLE item (id INTEGER PRIMARY KEY, price INTEGER CHECK (price > 0)) "
               "CREATE TABLE sale (item_id INTEGER REFERENCES item, n INTEGER) "
               "CREATE VIEW revenue AS SELECT SUM(price * n) AS total FROM item JOIN sale ON item.id = item_id "
               "CREATE SEQUENCE ids "
               "CREATE INDEX sale_n ON sale (n) "
               "CREATE TRIGGER stamp AFTER INSERT ON sale FOR EACH ROW BEGIN ATOMIC "
               "UPDATE item SET price = price + 0 WHERE id = NEW.item_id; END "
               "CREATE FUNCTION twice(x INTEGER) RETURNS INTEGER RETURN 2 * x")
    db.execute("INSERT INTO shop.item VALUES (NEXT VALUE FOR shop.ids, 5), (NEXT VALUE FOR shop.ids, 7)")
    db.execute("INSERT INTO shop.sale VALUES (1, 3), (2, 1)")
    assert db.execute("SELECT total, shop.twice(total) FROM shop.revenue") == [(22, 44)]
    assert db.execute("SELECT schema_owner FROM information_schema.schemata WHERE schema_name = 'shop'") == \
        [("ann",)]
    expect_error(db, "CREATE SCHEMA broken CREATE TABLE a (x INTEGER) CREATE VIEW b AS SELECT nope FROM a",
                 "NOT_FOUND", "42703")
    expect_error(db, "CREATE SCHEMA broken CREATE TABLE a (x INTEGER) CREATE TABLE a (y INTEGER)",
                 "CONSTRAINT", "42P07")
    assert db.execute("SELECT COUNT(*) FROM information_schema.schemata WHERE schema_name = 'broken'") == [(0,)]
    assert db.execute("SELECT COUNT(*) FROM information_schema.tables WHERE table_schema = 'broken'") == [(0,)]
    # GRANT is a schema element too (11.1).
    db.execute("CREATE SCHEMA g CREATE TABLE a (x INTEGER) GRANT SELECT ON a TO bob")
    assert db.execute("SELECT table_schema, table_name, grantee FROM information_schema.table_privileges "
                      "WHERE table_schema = 'g'") == [("g", "a", "bob")]
    db.execute("DROP SCHEMA g CASCADE")
    assert db.execute("SELECT COUNT(*) FROM information_schema.table_privileges WHERE table_schema = 'g'") == [(0,)]
    expect_error(db, "CREATE SCHEMA k CREATE SCHEMA j", "SYNTAX", "42601")
    expect_error(db, "CREATE SCHEMA k DEFAULT CHARACTER SET EBCDIC", "TYPE", "22021")
    db.execute("CREATE SCHEMA AUTHORIZATION bob")
    db.execute("CREATE SCHEMA k DEFAULT CHARACTER SET UTF8")
    assert db.execute("SELECT schema_name, schema_owner FROM information_schema.schemata "
                      "WHERE schema_name IN ('bob', 'k') ORDER BY 1") == [("bob", "bob"), ("k", "dsadb")]
    checks += 10

    # information_schema reports each object's schema and bare name.
    assert db.execute("SELECT table_schema, table_name, table_type FROM information_schema.tables "
                      "WHERE table_schema = 'shop' ORDER BY 2") == \
        [("shop", "item", "BASE TABLE"), ("shop", "revenue", "VIEW"), ("shop", "sale", "BASE TABLE")]
    assert db.execute("SELECT constraint_schema, table_name, constraint_name FROM "
                      "information_schema.table_constraints WHERE table_schema = 'shop' ORDER BY 2, 3") == \
        [("shop", "item", "item_pkey"), ("shop", "item", "item_price_check"), ("shop", "sale", "sale_item_id_fkey")]
    assert db.execute("SELECT constraint_schema, unique_constraint_schema FROM "
                      "information_schema.referential_constraints") == [("shop", "shop")]
    assert db.execute("SELECT trigger_schema, trigger_name, event_object_schema, event_object_table "
                      "FROM information_schema.triggers") == [("shop", "stamp", "shop", "sale")]
    assert db.execute("SELECT routine_schema, routine_name FROM information_schema.routines") == \
        [("shop", "twice")]
    assert db.execute("SELECT sequence_schema, sequence_name FROM information_schema.sequences") == \
        [("shop", "ids")]
    # Across schemas: a trigger and a foreign key of public on shop's table.
    db.execute("CREATE TRIGGER watch AFTER DELETE ON shop.item FOR EACH ROW INSERT INTO t VALUES (0)")
    db.execute("CREATE TABLE pub_ref (id INTEGER REFERENCES shop.item)")
    assert db.execute("SELECT trigger_schema, event_object_schema, event_object_table FROM "
                      "information_schema.triggers WHERE trigger_name = 'watch'") == [("public", "shop", "item")]
    assert db.execute("SELECT constraint_schema, unique_constraint_schema, unique_constraint_name FROM "
                      "information_schema.referential_constraints WHERE constraint_schema = 'public'") == \
        [("public", "shop", "item_pkey")]
    db.execute("DROP TABLE pub_ref")
    db.execute("DROP TRIGGER watch")
    db.execute("CREATE SCHEMA types")
    db.execute("CREATE DOMAIN types.cents AS INTEGER")
    db.execute("CREATE TABLE priced (c types.cents)")
    assert db.execute("SELECT table_schema, domain_schema, domain_name FROM information_schema.columns "
                      "WHERE table_name = 'priced'") == [("public", "types", "cents")]
    assert db.execute("SELECT domain_schema, domain_name FROM information_schema.domains") == \
        [("types", "cents")]
    checks += 10

    # Unqualified domains and sequences of the default schema; a joined
    # table's default alias and a function's result column are bare names.
    db.execute("SET SCHEMA types")
    db.execute("CREATE SEQUENCE seq START WITH 7")
    assert db.execute("SELECT nextval('seq'), NEXT VALUE FOR seq") == [(7, 8)]
    db.execute("CREATE TABLE typed2 (c cents)")
    assert db.execute("SELECT table_schema, domain_schema, domain_name FROM information_schema.columns "
                      "WHERE table_name = 'typed2'") == [("types", "types", "cents")]
    db.execute("SET SCHEMA public")
    expect_error(db, "SELECT nextval('seq')", "NOT_FOUND", "42P01")
    assert db.execute("SELECT t.a, item.price FROM public.t JOIN shop.item ON item.id = t.a") == [(1, 5)]
    db.execute("CREATE VIEW named AS SELECT shop.twice(1)")
    assert db.execute("SELECT column_name FROM information_schema.columns WHERE table_name = 'named'") == \
        [("twice",)]
    db.execute("DROP VIEW named")
    # A statement naming a schema is prepared again once the schema goes.
    db.execute("CREATE SCHEMA brief")
    expect_error(db, "DROP TABLE brief.never", "NOT_FOUND", "42P01")
    expect_error(db, "INSERT INTO brief.never VALUES (1)", "NOT_FOUND", "42P01")
    db.execute("DROP SCHEMA brief")
    expect_error(db, "DROP TABLE brief.never", "NOT_FOUND", "3F000")
    expect_error(db, "INSERT INTO brief.never VALUES (1)", "NOT_FOUND", "3F000")
    checks += 10

    # A renamed table stays in its schema; indexes are the database's.
    db.execute("ALTER TABLE shop.sale RENAME TO sales")
    assert db.execute("SELECT COUNT(*) FROM shop.sales") == [(2,)]
    expect_error(db, "ALTER TABLE shop.sales RENAME TO \"x.y\"", "SYNTAX", "42601")
    db.execute("DROP INDEX shop.sale_n")
    checks += 3

    # A schema is no view: dropping a table its entry's text mentions (the
    # owner's name) leaves it.
    db.execute("CREATE SCHEMA owned")
    db.execute("CREATE TABLE dsadb (a INTEGER)")
    db.execute("DROP TABLE dsadb RESTRICT")
    db.execute("CREATE TABLE dsadb (a INTEGER)")
    db.execute("DROP TABLE dsadb CASCADE")
    assert db.execute("SELECT COUNT(*) FROM information_schema.schemata WHERE schema_name = 'owned'") == [(1,)]
    checks += 2

    # Transactions undo CREATE and DROP SCHEMA; SET SCHEMA is the session's.
    db.execute("BEGIN")
    db.execute("CREATE SCHEMA temp_s")
    db.execute("CREATE TABLE temp_s.x (a INTEGER)")
    db.execute("SET SCHEMA temp_s")
    db.execute("DROP SCHEMA shop CASCADE")
    db.execute("ROLLBACK")
    assert db.execute("SELECT CURRENT_SCHEMA") == [("temp_s",)]
    expect_error(db, "CREATE TABLE y (a INTEGER)", "NOT_FOUND", "3F000")
    assert db.execute("SELECT COUNT(*) FROM shop.sales") == [(2,)]
    db.execute("SET SCHEMA shop")
    assert db.execute("SELECT COUNT(*) FROM sales") == [(2,)]
    db.execute("SET SCHEMA public")
    checks += 4

    # Temporary tables: CREATE's go to the default schema, DECLARE's to
    # MODULE; READ ONLY may change them; cursors read the default schema.
    db.execute("SET SCHEMA shop")
    db.execute("CREATE TEMPORARY TABLE scratch (a INTEGER)")
    db.execute("DECLARE LOCAL TEMPORARY TABLE declared (a INTEGER)")
    assert db.execute("SELECT table_schema, table_name FROM information_schema.tables "
                      "WHERE table_type <> 'BASE TABLE' AND table_type <> 'VIEW' ORDER BY 2") == \
        [("public", "declared"), ("shop", "scratch")]
    assert db.execute("SELECT COUNT(*) FROM MODULE.declared") == [(0,)]
    db.execute("DECLARE c CURSOR FOR SELECT price FROM item ORDER BY price")
    db.execute("OPEN c")
    assert db.execute("FETCH NEXT FROM c") == [(5,)]
    db.execute("CLOSE c")
    db.execute("SET SCHEMA public")
    checks += 3

    # SET SCHEMA and SET SESSION AUTHORIZATION prepare cached statements again.
    db.execute("CREATE SCHEMA other")
    db.execute("CREATE TABLE other.t (a INTEGER)")
    for default, expected in [("public", 1), ("other", 0), ("public", 1)]:
        db.execute("SET SCHEMA " + default)
        assert db.execute("SELECT COUNT(*) FROM t") == [(expected,)]
        assert db.execute("SELECT CURRENT_SCHEMA") == [(default,)]
    db.execute("SET SCHEMA other")
    assert db.execute("SELECT COUNT(*) FROM only_public") == [(1,)]
    db.execute("CREATE TABLE other.only_public (z INTEGER)")
    assert db.execute("SELECT COUNT(*) FROM only_public") == [(0,)]
    db.execute("SET SCHEMA public")
    for user in ["ann", "bob"]:
        db.execute("SET SESSION AUTHORIZATION '%s'" % user)
        assert db.execute("SELECT CURRENT_USER") == [(user,)]
    checks += 10
    db.close()

    # Schemas and their objects outlive the session: live log, snapshot, pages.
    live = os.path.join(folder, "rules")
    snap = os.path.join(folder, "rules.snap")
    db = dsadb.connect(live=live)
    db.execute("CREATE SCHEMA kept CREATE TABLE r (a INTEGER) CREATE VIEW w AS SELECT a + 1 AS b FROM r")
    db.execute("CREATE SCHEMA unused AUTHORIZATION zoe")
    db.execute("INSERT INTO kept.r VALUES (1), (2)")
    db.execute("CREATE SCHEMA gone")
    db.execute("DROP SCHEMA gone")
    db.save(snap)
    db.close()
    for opened in (dsadb.connect(live=live), dsadb.connect(load=snap), dsadb.connect(snapshot=snap)):
        assert opened.execute("SELECT schema_name, schema_owner FROM information_schema.schemata "
                              "ORDER BY 1") == \
            [("information_schema", "dsadb"), ("kept", "dsadb"), ("public", "dsadb"), ("unused", "zoe")]
        assert opened.execute("SELECT b FROM kept.w ORDER BY b") == [(2,), (3,)]
        opened.execute("SET SCHEMA kept")
        assert opened.execute("SELECT b FROM w ORDER BY b") == [(2,), (3,)]
        opened.integrity_check()
        opened.close()
        checks += 3
    return checks


def main():
    rng = random.Random(int(os.environ.get("DSADB_SEED", "1717")))
    rounds = int(os.environ.get("DSADB_SCHEMA_ROUNDS", "200"))
    with tempfile.TemporaryDirectory() as folder:
        statements, queries, errors, reopened = workload(rng, rounds, folder)
        checks = rules(folder)
    print("schemas: %d statements and %d queries over %d rounds compared with SQLite (%d expected errors), "
          "%d reopened databases, %d rule checks" % (statements, queries, rounds, errors, reopened, checks))


if __name__ == "__main__":
    main()
