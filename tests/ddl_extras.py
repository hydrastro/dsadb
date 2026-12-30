"""Schema statements added in 0.90.0, checked against models and CAST.

  * character type spellings (NCHAR, NATIONAL CHARACTER [VARYING], NVARCHAR,
    CLOB, NCLOB, CHARACTER LARGE OBJECT, CHARACTER SET, CHARACTERS units);
  * SET SESSION CHARACTERISTICS AS TRANSACTION;
  * DECLARE LOCAL TEMPORARY TABLE;
  * CHECK ... NOT ENFORCED;
  * ALTER COLUMN ... SET DATA TYPE, randomized against CAST;
  * ALTER COLUMN ... DROP EXPRESSION;
  * DROP COLUMN ... RESTRICT | CASCADE;
  * information_schema.columns identity and generation columns.
"""
import glob
import importlib.util
import os
import random
import sys
import tempfile
from decimal import Decimal


def load_module(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


HERE = os.path.dirname(os.path.abspath(__file__))
dsadb = load_module(sys.argv[1] if len(sys.argv) > 1 else
                    glob.glob(os.path.join(HERE, "..", "build", "python", "dsadb*.so"))[0])


def expect_error(db, sql, kind, text=""):
    try:
        db.execute(sql)
    except dsadb.Error as error:
        message = str(error)
        assert text in message, (sql, message)
        if kind:
            assert error.status == kind, (sql, error.status, message)
        return message
    raise AssertionError("expected an error: " + sql)


def character_types():
    db = dsadb.connect()
    spellings = {
        "CHAR(4)": ("character", 4), "CHARACTER(4)": ("character", 4), "NCHAR(4)": ("character", 4),
        "NATIONAL CHARACTER(4)": ("character", 4), "NATIONAL CHAR(4)": ("character", 4),
        "VARCHAR(4)": ("character varying", 4), "NVARCHAR(4)": ("character varying", 4),
        "CHAR VARYING(4)": ("character varying", 4), "CHARACTER VARYING(4)": ("character varying", 4),
        "NCHAR VARYING(4)": ("character varying", 4), "NATIONAL CHARACTER VARYING(4)": ("character varying", 4),
        "NATIONAL CHAR VARYING(4)": ("character varying", 4), "VARCHAR(4 CHARACTERS)": ("character varying", 4),
        "VARCHAR(4) CHARACTER SET UTF8": ("character varying", 4), "CHAR(4) CHARACTER SET utf8": ("character", 4),
        "CLOB": ("character varying", None), "CLOB(10M)": ("character varying", None),
        "NCLOB(2 K)": ("character varying", None), "CHARACTER LARGE OBJECT": ("character varying", None),
        "CHAR LARGE OBJECT(100)": ("character varying", None),
        "NATIONAL CHARACTER LARGE OBJECT(5 G)": ("character varying", None),
        "TEXT": ("character varying", None),
    }
    for i, (spelling, (kind, width)) in enumerate(sorted(spellings.items())):
        name = "c%d" % i
        db.execute("CREATE TABLE %s (v %s)" % (name, spelling))
        got = db.execute("SELECT data_type, character_maximum_length FROM information_schema.columns "
                         "WHERE table_name = '%s'" % name)
        assert got[0][0] in (kind, "text") and got[0][1] == width, (spelling, got)
        db.execute("INSERT INTO %s VALUES ('ab')" % name)
        value = db.execute("SELECT v FROM %s" % name)[0][0]
        expected = "ab  " if kind == "character" else "ab"
        assert value == expected, (spelling, value)
        if width:
            expect_error(db, "INSERT INTO %s VALUES ('abcdefgh')" % name, "", "limit")
    # MySQL's character sets are read as UTF-8, which holds their
    # characters; an unknown one is refused.
    db.execute("CREATE TABLE latin (v VARCHAR(3) CHARACTER SET LATIN1)")
    expect_error(db, "CREATE TABLE bad1 (v VARCHAR(3) CHARACTER SET EBCDIC)", "TYPE", "UTF-8")
    expect_error(db, "CREATE TABLE bad2 (v VARCHAR(3 OCTETS))", "TYPE", "characters")
    expect_error(db, "CREATE TABLE bad3 (v NATIONAL VARCHAR(3))", "SYNTAX")
    db.close()
    return len(spellings)


def session_characteristics():
    db = dsadb.connect()
    db.execute("CREATE TABLE t (a INTEGER)")
    db.execute("SET SESSION CHARACTERISTICS AS TRANSACTION ISOLATION LEVEL SERIALIZABLE, READ ONLY")
    expect_error(db, "INSERT INTO t VALUES (1)", "STATE", "READ ONLY")
    assert db.execute("SELECT COUNT(*) FROM t") == [(0,)]
    db.execute("BEGIN")
    expect_error(db, "INSERT INTO t VALUES (1)", "STATE", "READ ONLY")
    db.execute("ROLLBACK")
    db.execute("START TRANSACTION READ WRITE")
    db.execute("INSERT INTO t VALUES (1)")
    db.execute("COMMIT")
    db.execute("BEGIN")
    db.execute("SET TRANSACTION READ WRITE")
    db.execute("INSERT INTO t VALUES (2)")
    db.execute("COMMIT")
    db.execute("SET SESSION CHARACTERISTICS AS TRANSACTION READ WRITE")
    db.execute("INSERT INTO t VALUES (3)")
    assert db.execute("SELECT a FROM t ORDER BY a") == [(1,), (2,), (3,)]
    # The isolation level is remembered too: default_transaction_isolation.
    assert db.execute("SHOW default_transaction_isolation") == [("serializable",)]
    db.execute("SET SESSION CHARACTERISTICS AS TRANSACTION ISOLATION LEVEL READ COMMITTED")
    assert db.execute("SHOW default_transaction_isolation") == [("read committed",)]
    db.execute("INSERT INTO t VALUES (4)")
    # SET TRANSACTION outside a transaction sets the next one's mode (17.2):
    # an explicit one, or the next autocommit statement.
    db.execute("SET TRANSACTION READ ONLY")
    db.execute("SET TIME ZONE '+01:00'")      # a session statement starts no transaction
    db.execute("SET TIME ZONE LOCAL")
    expect_error(db, "INSERT INTO t VALUES (5)", "STATE", "READ ONLY")
    db.execute("INSERT INTO t VALUES (5)")
    # A READ ONLY transaction may still change temporary tables (14.11),
    # so cursors open in one.
    db.execute("CREATE LOCAL TEMPORARY TABLE scratch (a INTEGER)")
    db.execute("BEGIN READ ONLY")
    db.execute("INSERT INTO scratch VALUES (1), (2)")
    db.execute("UPDATE scratch SET a = a + 10")
    db.execute("DECLARE ro CURSOR FOR SELECT a FROM scratch ORDER BY a")
    db.execute("OPEN ro")
    assert db.execute("FETCH NEXT FROM ro") == [(11,)]
    db.execute("CLOSE ro")
    expect_error(db, "INSERT INTO t VALUES (99)", "STATE", "READ ONLY")
    expect_error(db, "CREATE TABLE never (a INTEGER)", "STATE", "READ ONLY")
    expect_error(db, "DROP TABLE t", "STATE", "READ ONLY")
    db.execute("DROP TABLE scratch")
    db.execute("COMMIT")
    db.execute("SET TRANSACTION ISOLATION LEVEL SERIALIZABLE, READ ONLY")
    db.execute("BEGIN")
    expect_error(db, "INSERT INTO t VALUES (6)", "STATE", "READ ONLY")
    db.execute("ROLLBACK")
    db.execute("BEGIN")
    db.execute("INSERT INTO t VALUES (6)")
    db.execute("COMMIT")
    assert db.execute("SELECT COUNT(*) FROM t") == [(6,)]
    # SET SESSION AUTHORIZATION and SET ROLE name the session's user and role.
    assert db.execute("SELECT CURRENT_USER, SESSION_USER, CURRENT_ROLE") == [("dsadb", "dsadb", None)]
    db.execute("CREATE ROLE analyst")
    db.execute("GRANT analyst TO alice")
    db.execute("SET SESSION AUTHORIZATION 'alice'")
    expect_error(db, "SET ROLE auditor", "DENIED")
    db.execute("SET ROLE analyst")
    assert db.execute("SELECT CURRENT_USER, SESSION_USER, CURRENT_ROLE, SYSTEM_USER") == \
        [("alice", "alice", "analyst", "dsadb")]
    db.execute("SET ROLE NONE")
    assert db.execute("SELECT CURRENT_ROLE") == [(None,)]
    expect_error(db, "SET SESSION AUTHORIZATION ''", "RANGE")
    db.close()
    return 22


def declared_temporary():
    db = dsadb.connect()
    db.execute("DECLARE LOCAL TEMPORARY TABLE MODULE.scratch (id INTEGER PRIMARY KEY, v TEXT)")
    db.execute("DECLARE LOCAL TEMPORARY TABLE keep (id INTEGER) ON COMMIT PRESERVE ROWS")
    assert db.execute("SELECT table_name, table_type FROM information_schema.tables "
                      "WHERE table_name IN ('scratch', 'keep') ORDER BY 1") == \
        [("keep", "LOCAL TEMPORARY"), ("scratch", "LOCAL TEMPORARY")]
    db.execute("INSERT INTO module.scratch VALUES (1, 'x')")
    assert db.execute("SELECT COUNT(*) FROM scratch") == [(0,)]
    db.execute("BEGIN")
    db.execute("INSERT INTO scratch VALUES (1, 'x')")
    db.execute("INSERT INTO keep VALUES (1)")
    assert db.execute("SELECT COUNT(*) FROM MODULE.scratch") == [(1,)]
    db.execute("COMMIT")
    assert db.execute("SELECT COUNT(*) FROM scratch") == [(0,)]
    assert db.execute("SELECT COUNT(*) FROM keep") == [(1,)]
    expect_error(db, "DECLARE GLOBAL TEMPORARY TABLE g (a INTEGER)", "SYNTAX")
    db.close()
    return 6


def not_enforced(folder):
    checks = 0
    live = os.path.join(folder, "enforced")
    snap = os.path.join(folder, "enforced.snap")
    db = dsadb.connect(live=live)
    db.execute("CREATE TABLE t (a INTEGER CHECK (a > 0) NOT ENFORCED NOT NULL, b INTEGER CHECK (b > 0) ENFORCED, "
               "c INTEGER, CONSTRAINT c_small CHECK (c < 10) NOT ENFORCED)")
    db.execute("INSERT INTO t VALUES (-1, 1, 50)")
    expect_error(db, "INSERT INTO t VALUES (1, -1, 0)", "CONSTRAINT", "t_b_check")
    expect_error(db, "INSERT INTO t VALUES (NULL, 1, 0)", "CONSTRAINT", "violates not-null constraint")
    # Added NOT ENFORCED, existing rows are not checked either.
    db.execute("ALTER TABLE t ADD CONSTRAINT never CHECK (a > 1000) NOT ENFORCED")
    expect_error(db, "ALTER TABLE t ADD CONSTRAINT now CHECK (a > 1000)", "CONSTRAINT", "now")
    db.execute("UPDATE t SET a = -5, c = 99")
    expect_error(db, "CREATE TABLE f (x INTEGER REFERENCES t (a) NOT ENFORCED)", "SYNTAX", "CHECK")
    expect_error(db, "CREATE TABLE f (x INTEGER CHECK (y > 0) NOT ENFORCED)", "")
    expected = [("c_small", "CHECK", "NO"), ("never", "CHECK", "NO"), ("t_a_check", "CHECK", "NO"),
                ("t_b_check", "CHECK", "YES")]
    query = ("SELECT constraint_name, constraint_type, enforced FROM information_schema.table_constraints "
             "WHERE table_name = 't' ORDER BY 1")
    assert db.execute(query) == expected, db.execute(query)
    clauses = db.execute("SELECT constraint_name, check_clause FROM information_schema.check_constraints ORDER BY 1")
    assert clauses == [("c_small", "c < 10"), ("never", "a > 1000"), ("t_a_check", "a > 0"),
                       ("t_b_check", "b > 0")], clauses
    db.save(snap)
    db.close()
    for opened in (dsadb.connect(live=live), dsadb.connect(load=snap)):
        assert opened.execute(query) == expected
        opened.execute("INSERT INTO t VALUES (-9, 2, 100)")
        expect_error(opened, "INSERT INTO t VALUES (9, -2, 0)", "CONSTRAINT", "t_b_check")
        assert opened.execute("SELECT COUNT(*) FROM t") == [(2,)]
        opened.integrity_check()
        opened.close()
        checks += 4
    # A constraint that is not enforced can be dropped like any other.
    db = dsadb.connect()
    db.execute("CREATE TABLE u (a INTEGER, CONSTRAINT k CHECK (a > 0) NOT ENFORCED)")
    db.execute("ALTER TABLE u DROP CONSTRAINT k")
    assert db.execute("SELECT COUNT(*) FROM information_schema.check_constraints") == [(0,)]
    db.close()
    return checks + 10


TYPES = ["INTEGER", "BIGINT", "SMALLINT", "DECIMAL(9,2)", "DECIMAL(6,0)", "DOUBLE PRECISION", "TEXT",
         "VARCHAR(4)", "CHAR(6)", "DATE", "TIMESTAMP", "BOOLEAN"]


def sample(kind, rng):
    if kind in ("INTEGER", "BIGINT", "SMALLINT"):
        return rng.choice(["0", "1", "-7", "123", "40000", "-32768", "99999"])
    if kind.startswith("DECIMAL"):
        return rng.choice(["0", "1.25", "-3.5", "99.99", "1234.5"])
    if kind == "DOUBLE PRECISION":
        return rng.choice(["0", "1.5", "-2.25", "1e3", "12345.678"])
    if kind in ("TEXT", "VARCHAR(4)", "CHAR(6)"):
        return rng.choice(["'12'", "'-4'", "'abc'", "'1.5'", "'true'", "'2021-03-04'", "'x'", "''"])
    if kind == "DATE":
        return rng.choice(["DATE '2020-01-02'", "DATE '1999-12-31'"])
    if kind == "TIMESTAMP":
        return rng.choice(["TIMESTAMP '2020-01-02 03:04:05'", "TIMESTAMP '2001-02-03 00:00:00'"])
    return rng.choice(["TRUE", "FALSE"])


def unbounded(kind):
    return "TEXT" if kind.startswith("VARCHAR") or kind.startswith("CHAR(") else kind


def data_type_changes(rounds, rng):
    """SET DATA TYPE converts every value as CAST would, except that a
    string too long for the new width fails instead of being cut."""
    changed = failed = 0
    for _ in range(rounds):
        source, target = rng.choice(TYPES), rng.choice(TYPES)
        db = dsadb.connect()
        db.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v %s)" % source)
        values = []
        for i in range(rng.randint(0, 6)):
            literal = sample(source, rng) if rng.random() < 0.85 else "NULL"
            try:
                db.execute("INSERT INTO t VALUES (%d, %s)" % (i, literal))
                values.append(i)
            except dsadb.Error:
                pass
        before = db.execute("SELECT id, v FROM t ORDER BY id")
        expected = None
        try:
            casted = db.execute("SELECT id, CAST(v AS %s) FROM t ORDER BY id" % target)
            wide = db.execute("SELECT id, CAST(v AS %s) FROM t ORDER BY id" % unbounded(target))
            expected = casted
            if target.startswith("VARCHAR") or target.startswith("CHAR("):
                for (i, a), (_, b) in zip(casted, wide):
                    if a is not None and b is not None and a.rstrip() != b.rstrip():
                        expected = None
        except dsadb.Error:
            expected = None
        try:
            db.execute("ALTER TABLE t ALTER COLUMN v SET DATA TYPE %s" % target)
            got = db.execute("SELECT id, v FROM t ORDER BY id")
            ok = True
        except dsadb.Error:
            ok = False
            got = db.execute("SELECT id, v FROM t ORDER BY id")
            assert got == before, (source, target, before, got)
        if expected is not None and not ok:
            # The CAST worked; only a value the typing rules refuse may fail.
            if not (source == "BOOLEAN" or target == "BOOLEAN"):
                raise AssertionError((source, target, before, expected))
        if ok:
            if expected is not None:
                assert got == expected, (source, target, before, got, expected)
            changed += 1
            # The new type is the declared one: inserts and information_schema agree.
            db.execute("INSERT INTO t VALUES (100, NULL)")
            db.integrity_check()
        else:
            failed += 1
        db.close()
    return changed, failed


def data_type_rules(folder):
    db = dsadb.connect()
    db.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER DEFAULT 7 CHECK (a < 100), "
               "b TEXT UNIQUE, c INTEGER, d INTEGER GENERATED ALWAYS AS (c + 1), "
               "e INTEGER GENERATED BY DEFAULT AS IDENTITY)")
    db.execute("CREATE INDEX t_c ON t (c)")
    db.execute("INSERT INTO t (id, a, b, c) VALUES (1, 50, 'x', 1)")
    expect_error(db, "ALTER TABLE t ALTER COLUMN id SET DATA TYPE BIGINT", "CONSTRAINT", "primary key")
    expect_error(db, "ALTER TABLE t ALTER COLUMN b SET DATA TYPE VARCHAR(5)", "CONSTRAINT", "UNIQUE")
    expect_error(db, "ALTER TABLE t ALTER COLUMN c SET DATA TYPE BIGINT", "CONSTRAINT", "index")
    expect_error(db, "ALTER TABLE t ALTER COLUMN d SET DATA TYPE BIGINT", "CONSTRAINT", "generated")
    expect_error(db, "ALTER TABLE t ALTER COLUMN e SET DATA TYPE BIGINT", "CONSTRAINT", "identity")
    # The default converts with the values, and CHECK constraints are recompiled.
    db.execute("ALTER TABLE t ALTER COLUMN a SET DATA TYPE DECIMAL(6,2)")
    assert db.execute("SELECT column_default FROM information_schema.columns "
                      "WHERE table_name = 't' AND column_name = 'a'") == [("7.00",)]
    expect_error(db, "INSERT INTO t (id, a, b, c) VALUES (2, 100.5, 'y', 2)", "CONSTRAINT", "t_a_check")
    db.execute("UPDATE t SET a = 99.5")
    expect_error(db, "ALTER TABLE t ALTER COLUMN a SET DATA TYPE INTEGER", "CONSTRAINT", "t_a_check")
    assert db.execute("SELECT a FROM t") == [(Decimal("99.50"),)]
    expect_error(db, "ALTER TABLE t ALTER COLUMN a SET DATA TYPE DATE", "TYPE")
    db.execute("CREATE DOMAIN small AS INTEGER CHECK (VALUE < 5)")
    expect_error(db, "ALTER TABLE t ALTER COLUMN a SET DATA TYPE small", "TYPE", "domain")
    db.execute("CREATE TABLE p (k INTEGER PRIMARY KEY)")
    db.execute("CREATE TABLE f (x INTEGER REFERENCES p (k), y INTEGER)")
    expect_error(db, "ALTER TABLE f ALTER COLUMN x SET DATA TYPE BIGINT", "CONSTRAINT", "FOREIGN KEY")
    # Inside a transaction: undone by ROLLBACK, kept by COMMIT.
    db.execute("INSERT INTO f VALUES (NULL, 5)")
    db.execute("BEGIN")
    db.execute("ALTER TABLE f ALTER COLUMN y TYPE VARCHAR(3)")
    assert db.execute("SELECT y FROM f") == [("5",)]
    db.execute("ROLLBACK")
    assert db.execute("SELECT y FROM f") == [(5,)]
    db.execute("BEGIN")
    db.execute("ALTER TABLE f ALTER COLUMN y SET DATA TYPE BIGINT")
    db.execute("COMMIT")
    assert db.execute("SELECT data_type FROM information_schema.columns "
                      "WHERE table_name = 'f' AND column_name = 'y'") == [("bigint",)]
    db.close()
    # The change is logged and saved.
    live = os.path.join(folder, "types")
    snap = os.path.join(folder, "types.snap")
    db = dsadb.connect(live=live)
    db.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, a TEXT DEFAULT '12', b INTEGER)")
    db.execute("INSERT INTO t VALUES (1, '3', 4), (2, NULL, 5)")
    db.execute("ALTER TABLE t ALTER COLUMN a SET DATA TYPE INTEGER")
    db.execute("ALTER TABLE t ALTER COLUMN b SET DATA TYPE DECIMAL(5,1)")
    db.execute("INSERT INTO t (id) VALUES (3)")
    expected = db.execute("SELECT * FROM t ORDER BY id")
    assert expected == [(1, 3, Decimal("4.0")), (2, None, Decimal("5.0")), (3, 12, None)], expected
    db.save(snap)
    db.close()
    for opened in (dsadb.connect(live=live), dsadb.connect(load=snap)):
        assert opened.execute("SELECT * FROM t ORDER BY id") == expected
        opened.execute("INSERT INTO t (id, b) VALUES (4, 1.25)")
        assert opened.execute("SELECT a, b FROM t WHERE id = 4") == [(12, Decimal("1.3"))]
        opened.integrity_check()
        opened.close()
    return 24


def drop_expression(folder):
    live = os.path.join(folder, "expression")
    db = dsadb.connect(live=live)
    db.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER, g INTEGER GENERATED ALWAYS AS (a * 2))")
    db.execute("INSERT INTO t (id, a) VALUES (1, 5)")
    expect_error(db, "INSERT INTO t VALUES (2, 1, 1)", "CONSTRAINT")
    query = ("SELECT is_generated, generation_expression FROM information_schema.columns "
             "WHERE table_name = 't' AND column_name = 'g'")
    assert db.execute(query) == [("ALWAYS", "a * 2")]
    db.execute("BEGIN")
    db.execute("ALTER TABLE t ALTER COLUMN g DROP EXPRESSION")
    db.execute("INSERT INTO t VALUES (2, 1, 1)")
    db.execute("ROLLBACK")
    expect_error(db, "INSERT INTO t VALUES (2, 1, 1)", "CONSTRAINT")
    db.execute("ALTER TABLE t ALTER COLUMN g DROP EXPRESSION")
    assert db.execute(query) == [("NEVER", None)]
    db.execute("INSERT INTO t VALUES (2, 1, 1)")
    db.execute("UPDATE t SET a = 100 WHERE id = 1")
    assert db.execute("SELECT * FROM t ORDER BY id") == [(1, 100, 10), (2, 1, 1)]
    expect_error(db, "ALTER TABLE t ALTER COLUMN g DROP EXPRESSION", "CONSTRAINT", "not a generated")
    db.execute("ALTER TABLE t ALTER COLUMN g DROP EXPRESSION IF EXISTS")
    db.execute("ALTER TABLE t ALTER COLUMN a DROP EXPRESSION IF EXISTS")
    db.close()
    db = dsadb.connect(live=live)
    assert db.execute(query) == [("NEVER", None)]
    db.execute("INSERT INTO t VALUES (3, 1, 7)")
    assert db.execute("SELECT g FROM t WHERE id = 3") == [(7,)]
    db.integrity_check()
    db.close()
    db = dsadb.connect()
    db.execute("CREATE TABLE v (id INTEGER PRIMARY KEY, s TIMESTAMP GENERATED ALWAYS AS ROW START, "
               "e TIMESTAMP GENERATED ALWAYS AS ROW END, PERIOD FOR SYSTEM_TIME (s, e)) WITH SYSTEM VERSIONING")
    expect_error(db, "ALTER TABLE v ALTER COLUMN s DROP EXPRESSION", "", "system")
    db.close()
    return 12


def drop_column_behavior(folder):
    checks = 0
    db = dsadb.connect()
    db.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER, b INTEGER, c INTEGER)")
    db.execute("CREATE VIEW vb AS SELECT b FROM t")
    db.execute("CREATE VIEW va AS SELECT a FROM t")
    db.execute("CREATE VIEW vstar AS SELECT * FROM t")
    db.execute("CREATE VIEW vv AS SELECT * FROM vb")
    for sql in ("ALTER TABLE t DROP COLUMN b", "ALTER TABLE t DROP COLUMN b RESTRICT"):
        expect_error(db, sql, "CONSTRAINT", "cannot drop column b of table t because other objects depend on it")
        checks += 1
    # A view's * stands for the columns it had when it was created.
    expect_error(db, "ALTER TABLE t DROP COLUMN c RESTRICT", "CONSTRAINT", "cannot drop column c of table t")
    db.execute("BEGIN")
    db.execute("ALTER TABLE t DROP COLUMN b CASCADE")
    assert db.execute("SELECT table_name FROM information_schema.views ORDER BY 1") == [("va",)]
    db.execute("ROLLBACK")
    assert db.execute("SELECT table_name FROM information_schema.views ORDER BY 1") == \
        [("va",), ("vb",), ("vstar",), ("vv",)]
    db.execute("CREATE TRIGGER tr AFTER UPDATE ON t FOR EACH ROW BEGIN ATOMIC "
               "UPDATE t SET a = 0 WHERE FALSE; END")
    expect_error(db, "ALTER TABLE t DROP COLUMN a RESTRICT", "CONSTRAINT", "cannot drop column a of table t")
    db.close()
    checks += 4
    # Rows changed earlier in the transaction keep the columns as they are;
    # dropped constraints and indexes do not.
    db = dsadb.connect()
    db.execute("CREATE TABLE s (id INTEGER PRIMARY KEY, a INTEGER CONSTRAINT pos CHECK (a > 0), b INTEGER)")
    db.execute("CREATE INDEX s_a ON s (a)")
    db.execute("INSERT INTO s VALUES (1, 1, 1)")
    db.execute("BEGIN")
    db.execute("INSERT INTO s VALUES (2, 2, 2)")
    expect_error(db, "ALTER TABLE s DROP COLUMN b", "STATE", "columns before its rows")
    expect_error(db, "ALTER TABLE s ALTER COLUMN b SET DATA TYPE BIGINT", "STATE", "columns before its rows")
    db.execute("ROLLBACK")
    db.execute("BEGIN")
    db.execute("ALTER TABLE s DROP CONSTRAINT pos")
    db.execute("DROP INDEX s_a")
    db.execute("ALTER TABLE s DROP COLUMN a")
    db.execute("ROLLBACK")
    expect_error(db, "INSERT INTO s VALUES (3, -1, 0)", "CONSTRAINT", "pos")
    db.execute("BEGIN")
    db.execute("ALTER TABLE s DROP CONSTRAINT pos")
    db.execute("DROP INDEX s_a")
    db.execute("ALTER TABLE s DROP COLUMN a")
    db.execute("COMMIT")
    assert db.execute("SELECT * FROM s") == [(1, 1)]
    db.close()
    checks += 5
    # CASCADE drops the constraints, indexes and foreign keys using the column.
    live = os.path.join(folder, "cascade")
    db = dsadb.connect(live=live)
    db.execute("CREATE TABLE p (id INTEGER PRIMARY KEY, k INTEGER UNIQUE, z INTEGER, w INTEGER, "
               "CHECK (z > k), CHECK (w > 0))")
    db.execute("CREATE TABLE child (x INTEGER REFERENCES p (k), y INTEGER REFERENCES p (id))")
    db.execute("CREATE INDEX p_kz ON p (k, z)")
    db.execute("CREATE UNIQUE INDEX p_wk ON p (w, k)")
    db.execute("CREATE INDEX p_w ON p (w)")
    db.execute("CREATE VIEW pk AS SELECT k FROM p")
    db.execute("INSERT INTO p VALUES (1, 2, 3, 4)")
    db.execute("INSERT INTO child VALUES (2, 1)")
    expect_error(db, "ALTER TABLE p DROP COLUMN k", "CONSTRAINT")
    db.execute("ALTER TABLE p DROP COLUMN k CASCADE")
    assert db.execute("SELECT * FROM p") == [(1, 3, 4)]
    constraints = db.execute("SELECT constraint_name, constraint_type FROM information_schema.table_constraints "
                             "ORDER BY 1")
    # p's key, w's CHECK and the child's key to p's id remain.
    assert [kind for _, kind in constraints] == ["FOREIGN KEY", "PRIMARY KEY", "CHECK"], constraints
    assert db.execute("SELECT DISTINCT index_name FROM information_schema.indexes ORDER BY 1") == [("p_w",)]
    assert db.execute("SELECT COUNT(*) FROM information_schema.views") == [(0,)]
    db.execute("INSERT INTO child VALUES (99, 1)")
    expect_error(db, "INSERT INTO child VALUES (1, 99)", "CONSTRAINT")
    expect_error(db, "INSERT INTO p VALUES (2, 1, -1)", "CONSTRAINT")
    db.execute("INSERT INTO p VALUES (2, 1, 4)")
    db.close()
    db = dsadb.connect(live=live)
    assert db.execute("SELECT * FROM p ORDER BY id") == [(1, 3, 4), (2, 1, 4)]
    assert db.execute("SELECT DISTINCT index_name FROM information_schema.indexes ORDER BY 1") == [("p_w",)]
    db.integrity_check()
    db.close()
    checks += 10
    return checks


def generated_columns_info():
    db = dsadb.connect()
    db.execute("CREATE TABLE q (id INTEGER GENERATED ALWAYS AS IDENTITY, b BIGINT, "
               "x INTEGER GENERATED ALWAYS AS (b + 1), y TEXT)")
    db.execute("CREATE TABLE r (id BIGINT GENERATED BY DEFAULT AS IDENTITY PRIMARY KEY)")
    got = db.execute("SELECT table_name, column_name, is_identity, identity_generation, is_generated, "
                     "generation_expression FROM information_schema.columns "
                     "WHERE table_name IN ('q', 'r') ORDER BY table_name, ordinal_position")
    assert got == [("q", "id", "YES", "ALWAYS", "NEVER", None), ("q", "b", "NO", None, "NEVER", None),
                   ("q", "x", "NO", None, "ALWAYS", "b + 1"), ("q", "y", "NO", None, "NEVER", None),
                   ("r", "id", "YES", "BY DEFAULT", "NEVER", None)], got
    db.close()
    return 1


def main():
    rng = random.Random(int(os.environ.get("DSADB_SEED", "9090")))
    rounds = int(os.environ.get("DSADB_DDL_ROUNDS", "600"))
    with tempfile.TemporaryDirectory() as folder:
        counts = {
            "character types": character_types(),
            "session characteristics": session_characteristics(),
            "declared temporary": declared_temporary(),
            "not enforced": not_enforced(folder),
            "data type rules": data_type_rules(folder),
            "drop expression": drop_expression(folder),
            "drop column": drop_column_behavior(folder),
            "column information": generated_columns_info(),
        }
        changed, failed = data_type_changes(rounds, rng)
    print("schema extras: %s; SET DATA TYPE %d converted, %d refused, compared with CAST" %
          (", ".join("%d %s" % (n, k) for k, n in counts.items()), changed, failed))


if __name__ == "__main__":
    main()
