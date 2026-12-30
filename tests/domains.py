#!/usr/bin/env python3
"""Domains (CREATE, ALTER and DROP DOMAIN; columns, CASTs and parameters).

Random domains over INTEGER and TEXT, with defaults, NOT NULL and CHECK
constraints, type the columns of two tables. Three databases run the same
random statements: an in-memory database, a live one that is closed and
opened again (sometimes after CHECKPOINT) between statements, and SQLite,
where each column carries its domain's constraints and default directly.
INSERT, UPDATE and DELETE must succeed or fail together and leave the same
rows. ALTER DOMAIN (SET or DROP DEFAULT, ADD or DROP CONSTRAINT, SET or DROP
NOT NULL), ALTER TABLE ADD COLUMN of a domain and ALTER COLUMN SET or DROP
DEFAULT are mirrored in SQLite by rebuilding the tables, which also checks
the stored rows as ALTER DOMAIN must. CAST to a domain is compared with
the domain's conditions evaluated by SQLite. The live database must give
the in-memory one's exact results and messages throughout. Fixed cases
cover errors, the information schema, prepared statements, functions with
domain parameters and results, and the ROLLBACK of domain changes."""
import ctypes as C
import os
import random
import shutil
import sqlite3
import sys
import tempfile

from windows import Engine

INT_CHECKS = [
    ("VALUE > %d", lambda r: (r.randint(-3, 3),)),
    ("VALUE < %d", lambda r: (r.randint(5, 12),)),
    ("VALUE <> %d", lambda r: (r.randint(0, 9),)),
    ("VALUE BETWEEN %d AND %d", lambda r: (r.randint(-3, 1), r.randint(6, 12))),
    ("VALUE IS NULL OR VALUE > %d", lambda r: (r.randint(-1, 4),)),
    ("ABS(VALUE) %% 3 <> %d", lambda r: (r.randint(0, 2),)),
]
TEXT_CHECKS = [
    ("VALUE <> ''", lambda r: ()),
    ("VALUE LIKE 'a%%'", lambda r: ()),
    ("VALUE >= '%s'", lambda r: (r.choice(["a", "ab", "b"]),)),
    ("{len}(VALUE) <= %d", lambda r: (r.randint(1, 3),)),
]
INT_VALUES = list(range(-3, 13))
CATALOG = [
    "SELECT * FROM information_schema.domains ORDER BY domain_name",
    "SELECT * FROM information_schema.domain_constraints ORDER BY constraint_name",
    "SELECT * FROM information_schema.check_constraints ORDER BY constraint_name",
    "SELECT table_name, column_name, data_type, column_default, is_nullable, domain_name "
    "FROM information_schema.columns ORDER BY table_name, ordinal_position",
]
# Domains no column uses: their types' parameters must survive the log.
SPARE = [
    "CREATE DOMAIN spare_v AS VARCHAR(3) DEFAULT 'ab' CHECK (VALUE <> 'x')",
    "CREATE DOMAIN spare_n AS DECIMAL(6,2) DEFAULT 1.25 NOT NULL",
    "CREATE DOMAIN spare_t AS TIMESTAMP(3) DEFAULT CURRENT_TIMESTAMP",
    "CREATE DOMAIN spare_c AS CHAR(2) DEFAULT 'q'",
]
TEXT_VALUES = ["", "a", "ab", "abc", "abcd", "b", "ba", "zz"]


def literal(value):
    if value is None:
        return "NULL"
    if isinstance(value, int):
        return str(value)
    return "'%s'" % value


class LiveEngine(Engine):
    def __init__(self, library, path):
        Engine.__init__(self, library)
        lib = self.lib
        lib.db_open_live.argtypes = [C.c_void_p, C.c_char_p, C.POINTER(C.c_void_p)]
        lib.db_open_live.restype = C.c_int
        lib.db_integrity_check.argtypes = [C.c_void_p]
        lib.db_integrity_check.restype = C.c_int
        assert lib.db_close(self.db) == 0
        self.path = path
        self.open()

    def open(self):
        self.db = C.c_void_p()
        assert self.lib.db_open_live(None, self.path.encode(), C.byref(self.db)) == 0

    def reopen(self, checkpoint):
        if checkpoint:
            assert self.run("CHECKPOINT") == []
        assert self.lib.db_close(self.db) == 0
        self.open()
        assert self.lib.db_integrity_check(self.db) == 0


class Domain:
    def __init__(self, name, base, default, not_null, checks):
        self.name, self.base, self.default, self.not_null = name, base, default, not_null
        self.checks = checks          # [(name, condition with VALUE)]

    def definition(self):
        sql = "CREATE DOMAIN %s AS %s" % (self.name, self.base)
        if self.default is not None:
            sql += " DEFAULT " + literal(self.default)
        if self.not_null:
            sql += " NOT NULL"
        for name, cond in self.checks:
            sql += " CONSTRAINT %s CHECK (%s)" % (name, cond)
        return sql


class Column:
    def __init__(self, name, base, domain, default, not_null):
        self.name, self.base, self.domain = name, base, domain
        self.default, self.not_null = default, not_null   # own DEFAULT: None or ("v", value)


class Model:
    """The schema as SQLite sees it: each domain expanded into its columns."""

    def __init__(self):
        self.domains = {}
        self.tables = {}              # name -> [Column]
        self.counter = 0

    def name(self, prefix):
        self.counter += 1
        return "%s%d" % (prefix, self.counter)

    def sqlite_column(self, col):
        d = self.domains.get(col.domain) if col.domain else None
        sql = '"%s" %s' % (col.name, col.base)
        default = col.default
        if default is None and d is not None and d.default is not None:
            default = ("v", d.default)
        if default is not None:
            sql += " DEFAULT " + literal(default[1])
        if col.not_null or (d is not None and d.not_null):
            sql += " NOT NULL"
        for _, cond in (d.checks if d else []):
            sql += " CHECK (%s)" % sqlite_condition(cond, '"%s"' % col.name)
        return sql

    def sqlite_table(self, name, columns):
        return 'CREATE TABLE "%s" (id INTEGER PRIMARY KEY, %s)' % (
            name, ", ".join(self.sqlite_column(c) for c in columns))


def sqlite_condition(cond, operand):
    return cond.replace("VALUE", operand).replace("{len}", "LENGTH")


def dsa_condition(cond):
    return cond.replace("{len}", "CHAR_LENGTH")


def rebuild(lite, model, tables):
    """Recreate tables in SQLite with the model's definitions, keeping rows."""
    lite.execute("SAVEPOINT rebuild")
    try:
        for name in tables:
            columns = model.tables[name]
            lite.execute('ALTER TABLE "%s" RENAME TO old_t' % name)
            lite.execute(model.sqlite_table(name, columns))
            old = [r[1] for r in lite.execute("PRAGMA table_info(old_t)")]
            kept = [c for c in old if c in ["id"] + [col.name for col in columns]]
            lite.execute('INSERT INTO "%s" (%s) SELECT %s FROM old_t' % (
                name, ", ".join('"%s"' % c for c in kept), ", ".join('"%s"' % c for c in kept)))
            lite.execute("DROP TABLE old_t")
    except sqlite3.Error:
        lite.execute("ROLLBACK TO rebuild")
        lite.execute("RELEASE rebuild")
        return False
    lite.execute("RELEASE rebuild")
    return True


def make_domain(rng, model):
    base = rng.choice(["INTEGER", "INTEGER", "TEXT"])
    pool = INT_CHECKS if base == "INTEGER" else TEXT_CHECKS
    values = INT_VALUES if base == "INTEGER" else TEXT_VALUES
    name = model.name("d")
    checks = []
    for _ in range(rng.choice([0, 1, 1, 2])):
        template, args = rng.choice(pool)
        checks.append((model.name("c"), template % args(rng)))
    default = rng.choice(values) if rng.random() < 0.5 else None
    return Domain(name, base, default, rng.random() < 0.25, checks)


def make_column(rng, model, name):
    if model.domains and rng.random() < 0.8:
        d = model.domains[rng.choice(sorted(model.domains))]
        base, domain = d.base, d.name
    else:
        base, domain = rng.choice(["INTEGER", "TEXT"]), None
    values = INT_VALUES if base == "INTEGER" else TEXT_VALUES
    default = ("v", rng.choice(values)) if rng.random() < 0.3 else None
    return Column(name, base, domain, default, rng.random() < 0.1)


def dsa_column(col):
    sql = '"%s" %s' % (col.name, col.domain or col.base)
    if col.default is not None:
        sql += " DEFAULT " + literal(col.default[1])
    if col.not_null:
        sql += " NOT NULL"
    return sql


def value_for(rng, col):
    if rng.random() < 0.15:
        return None
    return rng.choice(INT_VALUES if col.base == "INTEGER" else TEXT_VALUES)


class Runner:
    def __init__(self, library, rng, path):
        self.rng = rng
        self.mem = Engine(library)
        self.live = LiveEngine(library, path)
        self.lite = sqlite3.connect(":memory:", isolation_level=None)
        self.lite.execute("PRAGMA case_sensitive_like = ON")
        self.model = Model()
        self.next_id = 1
        self.transaction = False
        self.saved = None
        self.stats = {"ok": 0, "error": 0, "reopen": 0, "cast": 0, "alter": 0}

    def both(self, sql):
        a = self.mem.run(sql)
        b = self.live.run(sql)
        assert a == b, (sql, a, b)
        return a

    def lite_ok(self, sql, params=()):
        try:
            self.lite.execute(sql, params)
            return True
        except sqlite3.Error:
            return False

    def compare(self, label):
        for sql in CATALOG:
            self.both(sql)
        for name in sorted(self.model.tables):
            cols = ", ".join('"%s"' % c.name for c in self.model.tables[name])
            sql = 'SELECT id, %s FROM "%s" ORDER BY id' % (cols, name)
            mine = self.both(sql)
            theirs = [tuple(r) for r in self.lite.execute(sql)]
            assert mine == theirs, (label, name, mine, theirs)

    def statement(self, sql_dsa, sql_lite):
        result = self.both(sql_dsa)
        expected = self.lite_ok(sql_lite)
        ok = not (isinstance(result, tuple) and result[0] == "error")
        assert ok == expected, (sql_dsa, result, expected)
        self.stats["ok" if ok else "error"] += 1
        return ok

    def setup(self):
        for sql in SPARE:
            assert self.both(sql) == [], sql
        for _ in range(3):
            d = make_domain(self.rng, self.model)
            assert self.both(d.definition().replace("{len}", "CHAR_LENGTH")) == []
            self.model.domains[d.name] = d
        for t in ("t1", "t2"):
            columns = [make_column(self.rng, self.model, "c%d" % i) for i in range(1, self.rng.randint(2, 4) + 1)]
            self.model.tables[t] = columns
            sql = 'CREATE TABLE "%s" (id INTEGER PRIMARY KEY, %s)' % (t, ", ".join(dsa_column(c) for c in columns))
            assert self.both(sql) == [], sql
            self.lite.execute(self.model.sqlite_table(t, columns))

    def write(self):
        rng = self.rng
        table = rng.choice(sorted(self.model.tables))
        columns = self.model.tables[table]
        kind = rng.random()
        if kind < 0.55:
            chosen = [c for c in columns if rng.random() < 0.6]
            rows = []
            for _ in range(rng.choice([1, 1, 2, 3])):
                rows.append("(%d%s)" % (self.next_id, "".join(", " + literal(value_for(rng, c)) for c in chosen)))
                self.next_id += 1
            target = "(id%s)" % "".join(', "%s"' % c.name for c in chosen)
            sql = 'INSERT INTO "%s" %s VALUES %s' % (table, target, ", ".join(rows))
            self.statement(sql, sql)
        elif kind < 0.85:
            col = rng.choice(columns)
            if rng.random() < 0.5:
                expr = literal(value_for(rng, col))
            else:
                expr = '"%s" + 1' % col.name if col.base == "INTEGER" else "\"%s\" || 'a'" % col.name
            where = "id %% %d = %d" % (rng.randint(2, 4), rng.randint(0, 1))
            sql = 'UPDATE "%s" SET "%s" = %s WHERE %s' % (table, col.name, expr, where)
            self.statement(sql, sql)
        else:
            sql = 'DELETE FROM "%s" WHERE id %% %d = %d' % (table, rng.randint(3, 6), rng.randint(0, 2))
            self.statement(sql, sql)

    def using(self, domain):
        return [t for t, cols in self.model.tables.items() if any(c.domain == domain for c in cols)]

    def alter_domain(self):
        rng = self.rng
        d = self.model.domains[rng.choice(sorted(self.model.domains))]
        values = INT_VALUES if d.base == "INTEGER" else TEXT_VALUES
        old = (d.default, d.not_null, list(d.checks))
        action = rng.randint(0, 5)
        if action == 0:
            d.default = rng.choice(values)
            sql = "ALTER DOMAIN %s SET DEFAULT %s" % (d.name, literal(d.default))
        elif action == 1:
            d.default = None
            sql = "ALTER DOMAIN %s DROP DEFAULT" % d.name
        elif action == 2:
            template, args = rng.choice(INT_CHECKS if d.base == "INTEGER" else TEXT_CHECKS)
            check = (self.model.name("c"), template % args(rng))
            d.checks.append(check)
            sql = "ALTER DOMAIN %s ADD CONSTRAINT %s CHECK (%s)" % (d.name, check[0], dsa_condition(check[1]))
        elif action == 3 and d.checks:
            check = rng.choice(d.checks)
            d.checks.remove(check)
            sql = "ALTER DOMAIN %s DROP CONSTRAINT %s" % (d.name, check[0])
        elif action == 4:
            d.not_null = True
            sql = "ALTER DOMAIN %s SET NOT NULL" % d.name
        else:
            d.not_null = False
            sql = "ALTER DOMAIN %s DROP NOT NULL" % d.name
        result = self.both(sql)
        ok = result == []
        expected = rebuild(self.lite, self.model, self.using(d.name))
        if not expected:
            d.default, d.not_null, d.checks = old
        assert ok == expected, (sql, result)
        if not ok:
            assert result[1] == -8, (sql, result)
        self.stats["alter"] += ok

    def alter_table(self):
        rng = self.rng
        table = rng.choice(sorted(self.model.tables))
        columns = self.model.tables[table]
        if rng.random() < 0.5 and len(columns) < 6:
            col = make_column(rng, self.model, self.model.name("x"))
            col.not_null = False
            sql = 'ALTER TABLE "%s" ADD COLUMN %s' % (table, dsa_column(col))
            columns.append(col)
        else:
            col = rng.choice(columns)
            old = col.default
            if rng.random() < 0.5:
                col.default = ("v", value_for(rng, col))
                sql = 'ALTER TABLE "%s" ALTER COLUMN "%s" SET DEFAULT %s' % (table, col.name, literal(col.default[1]))
            else:
                col.default = None
                sql = 'ALTER TABLE "%s" ALTER COLUMN "%s" DROP DEFAULT' % (table, col.name)
            result = self.both(sql)
            assert result == [], (sql, result)
            # A default is checked when used, as in SQLite.
            assert rebuild(self.lite, self.model, [table]), sql
            return
        result = self.both(sql)
        ok = result == []
        expected = rebuild(self.lite, self.model, [table])
        if not expected:
            columns.pop()
        assert ok == expected, (sql, result)

    def cast(self):
        rng = self.rng
        d = self.model.domains[rng.choice(sorted(self.model.domains))]
        value = rng.choice(INT_VALUES if d.base == "INTEGER" else TEXT_VALUES) if rng.random() < 0.9 else None
        result = self.both("SELECT CAST(%s AS %s)" % (literal(value), d.name))
        fails = value is None and d.not_null
        for _, cond in d.checks:
            if not fails and value is not None:
                got = self.lite.execute("SELECT %s" % sqlite_condition(cond, ":v"), {"v": value}).fetchone()[0]
                fails = got == 0
        if fails:
            assert result[0] == "error" and result[1] == -8, (d.definition(), value, result)
        else:
            assert result == [(value,)], (d.definition(), value, result)
        self.stats["cast"] += 1

    def step(self):
        rng = self.rng
        roll = rng.random()
        if not self.transaction and roll < 0.08:
            self.both("BEGIN")
            self.lite.execute("BEGIN")
            self.transaction = True
        elif self.transaction and roll < 0.14:
            end = rng.choice(["COMMIT", "ROLLBACK"])
            self.both(end)
            self.lite.execute(end)
            self.transaction = False
            if end == "ROLLBACK":
                self.model = self.saved
        elif roll < 0.25:
            self.alter_domain()
        elif roll < 0.32 and not self.transaction:
            self.alter_table()
        elif roll < 0.42:
            self.cast()
        else:
            self.write()
        if self.transaction and self.saved is None:
            pass
        if not self.transaction:
            self.saved = clone(self.model)
            if rng.random() < 0.12:
                self.live.reopen(rng.random() < 0.3)
                self.stats["reopen"] += 1
        self.compare("step")


def clone(model):
    copy = Model()
    copy.counter = model.counter
    for name, d in model.domains.items():
        copy.domains[name] = Domain(d.name, d.base, d.default, d.not_null, list(d.checks))
    for name, cols in model.tables.items():
        copy.tables[name] = [Column(c.name, c.base, c.domain, c.default, c.not_null) for c in cols]
    return copy


def random_rounds(library):
    totals = {}
    for seed in range(int(os.environ.get("DOMAIN_ROUNDS", "30"))):
        path = tempfile.mkdtemp(prefix="dsadb-domains-")
        try:
            runner = Runner(library, random.Random(9000 + seed), path)
            runner.setup()
            runner.saved = clone(runner.model)
            for _ in range(90):
                runner.step()
            if runner.transaction:
                runner.both("COMMIT")
                runner.lite.execute("COMMIT")
            runner.live.reopen(True)
            runner.compare("end")
            for key, value in runner.stats.items():
                totals[key] = totals.get(key, 0) + value
            runner.live.lib.db_close(runner.live.db)
        finally:
            shutil.rmtree(path)
    return totals


def expect(engine, sql, expected):
    got = engine.run(sql)
    if isinstance(expected, int):
        assert isinstance(got, tuple) and got[0] == "error" and got[1] == expected, (sql, got)
    elif isinstance(expected, str):
        assert isinstance(got, tuple) and got[0] == "error" and expected in got[2], (sql, got)
    else:
        assert got == expected, (sql, got, expected)


def fixed(library):
    e = Engine(library)
    cases = [
        ("CREATE DOMAIN pos AS INTEGER DEFAULT 1 NOT NULL CHECK (VALUE > 0)", []),
        ("CREATE DOMAIN label AS VARCHAR(4) DEFAULT 'none' CHECK (VALUE <> '')", []),
        ("CREATE DOMAIN pos AS TEXT", 'type "pos" already exists'),
        ("CREATE DOMAIN integer AS TEXT", "a built-in type has this name"),
        ("CREATE DOMAIN x AS pos", "unknown column type"),
        ("CREATE DOMAIN x AS INTEGER CHECK (y > 0)", -7),
        ("CREATE DOMAIN x AS INTEGER CHECK ((SELECT 1) > 0)", "subquery"),
        ("CREATE DOMAIN x AS INTEGER CHECK (VALUE + 1)", "BOOLEAN"),
        ("CREATE DOMAIN x AS INTEGER DEFAULT 'a'", -5),
        ("CREATE DOMAIN x AS INTEGER NOT NULL NULL", "conflicting"),
        ("CREATE DOMAIN x AS INTEGER NULL NOT NULL", "conflicting"),
        ("CREATE DOMAIN x AS INTEGER CONSTRAINT a CHECK (VALUE > 0) CONSTRAINT a CHECK (VALUE < 9)",
         "duplicate constraint name"),
        ("CREATE DOMAIN x AS INTEGER CHECK (VALUE > ?)", -5),
        ("CREATE TABLE t (id INTEGER PRIMARY KEY, a pos, b label, c pos DEFAULT 5)", []),
        ("INSERT INTO t (id) VALUES (1)", []),
        ("SELECT * FROM t", [(1, 1, "none", 5)]),
        ("INSERT INTO t (id, a) VALUES (2, 0)", "value for domain pos violates check constraint pos_check"),
        ("INSERT INTO t (id, a) VALUES (2, NULL)", "domain pos does not allow null values"),
        ("INSERT INTO t (id, b) VALUES (2, 'toolong')", -8),
        ("UPDATE t SET c = -1", "pos_check"),
        ("SELECT CAST(3 AS pos), CAST('ab' AS label)", [(3, "ab")]),
        ("SELECT CAST(-3 AS pos)", "pos_check"),
        ("SELECT CAST(NULL AS label)", [(None,)]),
        ("SELECT TRY_CAST(3 AS pos)", "TRY_CAST cannot target a domain"),
        ("CREATE TABLE w (x INTEGER CHECK (CAST(x AS pos) > 0))", "CHECK cannot cast to a domain"),
        ("CREATE TABLE w (x pos GENERATED ALWAYS AS IDENTITY)", "cannot have a domain type"),
        ("SELECT * FROM pos", "a domain is not a table"),
        ("INSERT INTO pos VALUES (1)", "a domain is not a table"),
        ("DROP TABLE pos", "a domain; use DROP DOMAIN"),
        ("DROP VIEW pos", "a domain; use DROP DOMAIN"),
        ("ALTER TABLE pos RENAME TO p2", "a domain is not a table"),
        ("ALTER TABLE pos ADD COLUMN z INTEGER", "a domain is not a table"),
        ("CREATE TRIGGER tr INSTEAD OF INSERT ON pos FOR EACH ROW DELETE FROM t", -5),
        ("DROP DOMAIN t", '"t" is not a domain'),
        ("DROP DOMAIN pos", "cannot drop type pos because other objects depend on it"),
        ("DROP DOMAIN pos CASCADE", "DROP ... CASCADE needs a table, a view, a sequence or a function"),
        ("CREATE TABLE w (x t)", "unknown column type"),
        ("SELECT CAST(1 AS t)", 'cannot cast type integer to t'),
        ("SELECT CAST(1 AS nosuch)", 'type "nosuch" does not exist'),
        ("CREATE DOMAIN x AS INTEGER CONSTRAINT n DEFAULT 5", "expected CHECK, NOT NULL or NULL"),
        ("CREATE DOMAIN x AS INTEGER CHECK (VALUE > 0) " + " ".join("CHECK (VALUE <> %d)" % i for i in range(32)),
         "too many domain constraints"),
        ('CREATE DOMAIN q AS INTEGER CONSTRAINT "a""b" CHECK (VALUE > 0)', []),
        ("SELECT CAST(4 AS q)", [(4,)]),
        ("SELECT constraint_name FROM information_schema.domain_constraints WHERE domain_name = 'q'", [('a"b',)]),
        ("CREATE DOMAIN sm AS SMALLINT CHECK (VALUE <> 0)", []),
        ("CREATE DOMAIN money AS DECIMAL(6,2) DEFAULT 0.5", []),
        ("CREATE TABLE m (id INTEGER PRIMARY KEY, s sm, v money)", []),
        ("INSERT INTO m VALUES (1, 40000, 1)", "smallint out of range"),
        ("INSERT INTO m VALUES (1, 4, 1.236)", []),
        ("INSERT INTO m (id) VALUES (2)", []),
        ("SELECT CAST(v AS TEXT) FROM m ORDER BY id", [("1.24",), ("0.50",)]),
        ("SELECT data_type, numeric_precision, numeric_scale FROM information_schema.columns "
         "WHERE table_name = 'm' AND column_name <> 'id' ORDER BY ordinal_position",
         [("smallint", 16, 0), ("decimal", 6, 2)]),
        ("DROP TABLE m", []),
        ("DROP DOMAIN q", []),
        ("DROP DOMAIN sm", []),
        ("DROP DOMAIN money", []),
        ("CREATE DOMAIN fd AS INTEGER", []),
        ("CREATE FUNCTION ff(x INTEGER) RETURNS fd RETURN x", []),
        ("DROP DOMAIN fd", "domain fd is used by function ff"),
        ("DROP FUNCTION ff", []),
        ("CREATE FUNCTION fg(y INTEGER, x fd) RETURNS INTEGER RETURN x", []),
        ("DROP DOMAIN fd", "domain fd is used by function fg"),
        ("DROP FUNCTION fg", []),
        ("DROP DOMAIN fd", []),
        ("DROP DOMAIN IF EXISTS nothing", []),
        ("ALTER DOMAIN nothing SET DEFAULT 1", -7),
        ("ALTER DOMAIN pos RENAME TO p2", "cannot be renamed"),
        ("ALTER DOMAIN pos ADD CHECK (VALUE < 3)", 'column "c" of table "t" contains values that violate'),
        ("ALTER DOMAIN pos ADD CHECK (VALUE < 9)", []),
        ("ALTER DOMAIN pos ADD CHECK (VALUE <> 7) NOT VALID", "NOT VALID"),
        ("ALTER DOMAIN pos DROP CONSTRAINT nothing", -7),
        ("ALTER DOMAIN pos DROP CONSTRAINT IF EXISTS nothing", []),
        ("ALTER DOMAIN pos RENAME CONSTRAINT pos_check1 TO below", []),
        ("ALTER DOMAIN pos RENAME CONSTRAINT below TO pos_check", "duplicate constraint name"),
        ("SELECT constraint_name, domain_name FROM information_schema.domain_constraints ORDER BY 1",
         [("below", "pos"), ("label_check", "label"), ("pos_check", "pos")]),
        ("SELECT constraint_name, check_clause FROM information_schema.check_constraints ORDER BY 1",
         [("below", "VALUE < 9"), ("label_check", "VALUE <> ''"), ("pos_check", "VALUE > 0")]),
        ("SELECT domain_name, data_type, character_maximum_length, numeric_precision, domain_default, "
         "is_nullable FROM information_schema.domains ORDER BY 1",
         [("label", "character varying", 4, None, "'none'", "YES"), ("pos", "integer", None, 32, "1", "NO")]),
        ("SELECT column_name, data_type, column_default, domain_name FROM information_schema.columns "
         "WHERE table_name = 't' ORDER BY ordinal_position",
         [("id", "integer", None, None), ("a", "integer", None, "pos"), ("b", "character varying", None, "label"),
          ("c", "integer", "5", "pos")]),
        # A domain's default applies to its columns without one; a change of
        # the domain's default reaches them, a column's own default wins.
        ("ALTER DOMAIN pos SET DEFAULT 4", []),
        ("INSERT INTO t (id) VALUES (2)", []),
        ("ALTER TABLE t ALTER COLUMN c DROP DEFAULT", []),
        ("INSERT INTO t (id) VALUES (3)", []),
        ("ALTER TABLE t ALTER COLUMN a SET DEFAULT 2", []),
        ("INSERT INTO t (id) VALUES (4)", []),
        ("SELECT * FROM t ORDER BY id", [(1, 1, "none", 5), (2, 4, "none", 5), (3, 4, "none", 4),
                                         (4, 2, "none", 4)]),
        ("ALTER DOMAIN pos DROP DEFAULT", []),
        ("INSERT INTO t (id) VALUES (5)", "domain pos does not allow null values"),
        ("ALTER DOMAIN pos DROP NOT NULL", []),
        ("INSERT INTO t (id) VALUES (5)", []),
        ("SELECT a, c FROM t WHERE id = 5", [(2, None)]),
        ("ALTER DOMAIN pos SET NOT NULL", 'column "c" of table "t" contains null values'),
        ("UPDATE t SET b = DEFAULT, c = DEFAULT WHERE id = 5", []),
        ("SELECT b, c FROM t WHERE id = 5", [("none", None)]),
        # ADD COLUMN fills existing rows with a value the domain must accept.
        ("ALTER TABLE t ADD COLUMN d pos DEFAULT 0", "pos_check"),
        ("ALTER TABLE t ADD COLUMN d label DEFAULT ''", "label_check"),
        ("ALTER TABLE t ADD COLUMN d label", []),
        ("SELECT COUNT(*) FROM t WHERE d = 'none'", [(5,)]),
        ("ALTER TABLE t DROP COLUMN d", []),
        # ROLLBACK restores the domain and the default its columns take.
        ("BEGIN", []),
        ("ALTER DOMAIN label SET DEFAULT 'tmp'", []),
        ("ALTER DOMAIN label ADD CONSTRAINT short CHECK (CHAR_LENGTH(VALUE) < 4)", "contains values"),
        ("INSERT INTO t (id) VALUES (6)", []),
        ("SELECT b FROM t WHERE id = 6", [("tmp",)]),
        ("ROLLBACK", []),
        ("INSERT INTO t (id) VALUES (6)", []),
        ("SELECT b FROM t WHERE id = 6", [("none",)]),
        # Functions: domain parameters and results are checked.
        ("CREATE FUNCTION dec(x pos) RETURNS pos RETURN x - 1", []),
        ("SELECT dec(5)", [(4,)]),
        ("SELECT dec(1)", "pos_check"),
        ("SELECT dec(0)", "pos_check"),
        ("CREATE FUNCTION inc(x pos) RETURNS INTEGER RETURN x + 10", []),
        ("SELECT inc(-5)", "pos_check"),
        ("DROP FUNCTION inc", []),
        ("SELECT parameter_name, data_type FROM information_schema.parameters", [("x", "integer")]),
        ("CREATE VIEW v AS SELECT CAST(a AS pos) AS p FROM t WHERE id < 3", []),
        ("SELECT * FROM v ORDER BY p", [(1,), (4,)]),
        ("SELECT CAST(a AS pos) AS g, COUNT(*) FROM t GROUP BY CAST(a AS pos) ORDER BY g",
         [(1, 1), (2, 3), (4, 2)]),
        ("MERGE INTO t USING (SELECT 50 AS id, -2 AS v) AS s ON t.id = s.id "
         "WHEN NOT MATCHED THEN INSERT (id, a) VALUES (s.id, s.v)", "pos_check"),
        ("MERGE INTO t USING (SELECT 1 AS id) AS s ON t.id = s.id WHEN MATCHED THEN UPDATE SET a = -7", "pos_check"),
        ("MERGE INTO t USING (SELECT 1 AS id) AS s ON t.id = s.id WHEN MATCHED THEN UPDATE SET a = 1", []),
        ("INSERT INTO t (id, a) VALUES (1, 3) ON CONFLICT (id) DO UPDATE SET a = -1", "pos_check"),
        ("INSERT INTO t (id, a) VALUES (1, 3) ON CONFLICT (id) DO UPDATE SET a = 1", []),
        ("CREATE DOMAIN huge AS INTEGER CHECK (VALUE > 100)", []),
        ("SELECT CAST(a AS huge) FROM t GROUP BY CAST(a AS pos)", -5),
        ("DROP DOMAIN huge", []),
        ("CREATE TABLE p (k INTEGER PRIMARY KEY)", []),
        ("INSERT INTO p VALUES (1), (2), (3)", []),
        ("CREATE TABLE ch (id INTEGER PRIMARY KEY, k pos REFERENCES p (k) ON DELETE SET DEFAULT)", []),
        ("ALTER DOMAIN pos SET DEFAULT 2", []),
        ("INSERT INTO ch VALUES (1, 3)", []),
        ("DELETE FROM p WHERE k = 3", []),
        ("SELECT * FROM ch", [(1, 2)]),
        ("ALTER DOMAIN pos ADD CHECK (VALUE <> 2)", "column"),
        # Referential actions write rows the child's domains must accept.
        ("CREATE TABLE ch2 (id INTEGER PRIMARY KEY, k pos REFERENCES p (k) ON UPDATE CASCADE)", []),
        ("INSERT INTO ch2 VALUES (1, 1)", []),
        ("UPDATE p SET k = -5 WHERE k = 1", "pos_check"),
        ("UPDATE p SET k = 7 WHERE k = 1", []),
        ("SELECT * FROM ch2", [(1, 7)]),
        ("DROP TABLE ch2", []),
        ("EXPLAIN SELECT CAST(1 AS pos)", [("CONSTANT ROW",)]),
        # A domain's clock default gives the statement's time.
        ("CREATE DOMAIN today AS DATE DEFAULT CURRENT_DATE", []),
        ("CREATE TABLE days (id INTEGER PRIMARY KEY, d today)", []),
        ("INSERT INTO days (id) VALUES (1)", []),
        ("SELECT d = CURRENT_DATE FROM days", [(True,)]),
        ("ALTER TABLE days ADD COLUMN e today", []),
        ("SELECT e = CURRENT_DATE FROM days", [(True,)]),
        ("ALTER DOMAIN today SET DEFAULT DATE '2020-02-02'", []),
        ("INSERT INTO days (id) VALUES (2)", []),
        ("ALTER DOMAIN today SET DEFAULT CURRENT_DATE", []),
        ("INSERT INTO days (id) VALUES (3)", []),
        ("SELECT id, d = CURRENT_DATE, CAST(d AS TEXT) < '2021' FROM days ORDER BY id",
         [(1, True, False), (2, False, True), (3, True, False)]),
        ("DROP TABLE days", []),
        ("DROP DOMAIN today", []),
        ("DROP VIEW v", []),
        ("DROP FUNCTION dec", []),
        ("DROP TABLE ch", []),
        ("DROP TABLE t", []),
        ("DROP DOMAIN pos", []),
        ("DROP DOMAIN label RESTRICT", []),
        ("SELECT COUNT(*) FROM information_schema.domains", [(0,)]),
    ]
    for sql, expected in cases:
        expect(e, sql, expected)
    # The information schema in full for domains of several types; domains
    # are not tables.
    for sql in SPARE + ["CREATE DOMAIN spare_i AS INTERVAL DAY TO SECOND(2) CONSTRAINT pos_i CHECK "
                        "(VALUE > INTERVAL '0' SECOND)", "CREATE TABLE s (id INTEGER PRIMARY KEY, v spare_v)"]:
        assert e.run(sql) == [], sql
    expect(e, "SELECT * FROM information_schema.domains WHERE domain_name LIKE 'spare%' ORDER BY domain_name", [
        ("dsadb", "public", "spare_c", "character", 2, None, None, None, None, "'q '", "YES"),
        ("dsadb", "public", "spare_i", "interval", None, None, None, None, 2, None, "YES"),
        ("dsadb", "public", "spare_n", "decimal", None, 6, 10, 2, None, "1.25", "NO"),
        ("dsadb", "public", "spare_t", "timestamp without time zone", None, None, None, None, 3,
         "CURRENT_TIMESTAMP", "YES"),
        ("dsadb", "public", "spare_v", "character varying", 3, None, None, None, None, "'ab'", "YES")])
    expect(e, "SELECT * FROM information_schema.domain_constraints WHERE domain_name LIKE 'spare%' ORDER BY 3", [
        ("dsadb", "public", "pos_i", "dsadb", "public", "spare_i", "NO", "NO"),
        ("dsadb", "public", "spare_v_check", "dsadb", "public", "spare_v", "NO", "NO")])
    expect(e, "SELECT * FROM information_schema.columns WHERE table_name = 's' ORDER BY ordinal_position", [
        ("dsadb", "public", "s", "id", 1, None, "NO", "integer", None, 32, 2, 0, None, None, None, None,
         "NO", None, "NEVER", None, None, "1", None, None, None, None, None, "dsadb", "pg_catalog", "int4"),
        ("dsadb", "public", "s", "v", 2, None, "YES", "character varying", 3, None, None, None, None,
         "dsadb", "public", "spare_v", "NO", None, "NEVER", None, None, "2", None, None, None, None, None,
         "dsadb", "pg_catalog", "varchar")])
    expect(e, "SELECT COUNT(*) FROM information_schema.tables WHERE table_name LIKE 'spare%'", [(0,)])
    expect(e, "SELECT COUNT(*) FROM information_schema.views WHERE table_name LIKE 'spare%'", [(0,)])
    expect(e, "SELECT COUNT(*) FROM information_schema.routines WHERE routine_name LIKE 'spare%'", [(0,)])
    # A failed cast reports where it is.
    assert e.run("CREATE DOMAIN neg AS INTEGER CHECK (VALUE < 0)") == []
    sql = "SELECT 1, CAST(5 AS neg)"
    assert e.run(sql)[1] == -8
    assert e.lib.db_last_error(e.db).contents.offset == sql.index("CAST")
    return len(cases)


def prepared(library):
    """Statements depend on the domains they compiled; a change prepares them again."""
    e = Engine(library)
    lib = e.lib
    lib.db_bind_integer.argtypes = [C.c_void_p, C.c_int, C.c_long]
    lib.db_bind_integer.restype = C.c_int
    lib.db_reset.argtypes = [C.c_void_p]
    lib.db_reset.restype = None
    assert e.run("CREATE DOMAIN pos AS INTEGER CHECK (VALUE > 0)") == []
    assert e.run("CREATE TABLE t (id INTEGER PRIMARY KEY, a pos)") == []
    stmts = []
    for sql in ["INSERT INTO t VALUES (?, ?)", "SELECT CAST(? AS pos)"]:
        s = C.c_void_p()
        assert lib.db_prepare(e.db, sql.encode(), C.byref(s)) == 0
        stmts.append(s)
    ins, cast = stmts
    assert lib.db_bind_integer(ins, 1, 1) == 0 and lib.db_bind_integer(ins, 2, 5) == 0
    assert lib.db_execute(ins) == 0
    lib.db_reset(ins)
    assert e.run("ALTER DOMAIN pos ADD CHECK (VALUE < 10)") == []
    assert lib.db_bind_integer(ins, 1, 2) == 0 and lib.db_bind_integer(ins, 2, 50) == 0
    assert lib.db_execute(ins) == -10
    assert lib.db_bind_integer(cast, 1, 50) == 0
    assert lib.db_execute(cast) == -10
    # ALTER DOMAIN computes the new definition from the one it read.
    alter = C.c_void_p()
    assert lib.db_prepare(e.db, b"ALTER DOMAIN pos SET DEFAULT 5", C.byref(alter)) == 0
    stmts.append(alter)
    assert e.run("ALTER DOMAIN pos ADD CONSTRAINT big CHECK (VALUE < 1000)") == []
    assert lib.db_execute(alter) == -10
    assert e.run("SELECT constraint_name FROM information_schema.domain_constraints ORDER BY 1") == \
        [("big",), ("pos_check",), ("pos_check1",)]
    for s in stmts:
        lib.db_finalize(s)
    assert e.run("INSERT INTO t VALUES (2, 50)")[1] == -8
    return 2


def huge(library):
    """A definition is stored in at most a mebibyte."""
    e = Engine(library)
    assert e.run("CREATE DOMAIN big AS TEXT") == []
    filler = "x" * 60000
    for i in range(20):
        result = e.run("ALTER DOMAIN big ADD CHECK (VALUE <> '%s%d')" % (filler, i))
        if result != []:
            assert result[1] == -3 and "domain definition too long" in result[2], result
            assert i == 17, i
            return 1
    raise AssertionError("no limit")


def corrupt(library):
    """A stored domain must parse and agree with its column's type code."""
    import zlib
    e = Engine(library)
    lib = e.lib
    lib.db_save_snapshot.argtypes = [C.c_void_p, C.c_char_p]
    lib.db_save_snapshot.restype = C.c_int
    lib.db_open_snapshot.argtypes = [C.c_void_p, C.c_char_p, C.POINTER(C.c_void_p)]
    lib.db_open_snapshot.restype = C.c_int
    assert e.run("CREATE DOMAIN dd AS INTEGER DEFAULT 4 CHECK (VALUE > 0)") == []
    assert e.run("CREATE TABLE t (id INTEGER PRIMARY KEY, a dd)") == []
    assert e.run("INSERT INTO t (id) VALUES (1)") == []
    path = tempfile.mktemp(prefix="dsadb-domain-", suffix=".snap")
    try:
        assert lib.db_save_snapshot(e.db, path.encode()) == 0
        image = bytearray(open(path, "rb").read())
        variants = [
            (b"\x05value\x01", b"\x05value\x03"),           # the column says TEXT
            (b"DOMAIN INTEGER", b"DOMAIN INTEGOR"),         # the definition does not parse
            (b"\x02dd\x01", b"\x02zz\x01"),                 # a column of an unknown domain
            (b"\x02dd\x01", b"\x02dd\x02"),                 # an invalid inherited-default byte
        ]
        for old, new in variants:
            at = image.find(old)
            assert at >= 0 and image.find(old, at + 1) < 0, old
            bad = bytearray(image)
            bad[at:at + len(old)] = new
            for page in range(0, len(bad), 4096):
                crc = zlib.crc32(bytes(bad[page:page + 4092])) & 0xFFFFFFFF
                bad[page + 4092:page + 4096] = crc.to_bytes(4, "little")
            open(path, "wb").write(bytes(bad))
            db = C.c_void_p()
            assert lib.db_open_snapshot(None, path.encode(), C.byref(db)) == -13, new
        open(path, "wb").write(bytes(image))
        db = C.c_void_p()
        assert lib.db_open_snapshot(None, path.encode(), C.byref(db)) == 0
        assert lib.db_close(db) == 0
    finally:
        os.remove(path)
    return len(variants)


def main(library):
    totals = random_rounds(library)
    count = fixed(library)
    prepared(library)
    corrupt(library)
    huge(library)
    print("domain rounds passed: %d writes applied, %d refused, %d ALTER DOMAIN applied, %d CASTs, "
          "%d reopens; %d fixed cases" % (totals["ok"], totals["error"], totals["alter"], totals["cast"],
                                          totals["reopen"], count))


if __name__ == "__main__":
    main(os.path.abspath(sys.argv[1]))
