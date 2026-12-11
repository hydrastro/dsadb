"""SQL-level dynamic statements: PREPARE, EXECUTE [USING], EXECUTE
IMMEDIATE and DEALLOCATE (SQL:2023 20.6 to 20.10).

Random statements run three ways on three connections, directly, through
PREPARE and EXECUTE ... USING, and through EXECUTE IMMEDIATE with the
values written into the text, and the three end states and results must
agree with SQLite's. Then the rules: replacing and deallocating names,
statements cached by the Python module preparing again, parameters left
to the caller, nesting limits, transactions, paged readers and SQLSTATEs.
"""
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


def expect_error(db, sql, params, status, state, fragment=""):
    try:
        db.execute(sql, params)
    except dsadb.Error as error:
        assert error.status == status, (sql, error.status, str(error))
        assert error.sqlstate == state, (sql, error.sqlstate, str(error))
        assert fragment in str(error), (sql, str(error))
        return
    raise AssertionError("no error: " + sql)


def literal(v):
    if v is None:
        return "NULL"
    if isinstance(v, str):
        return "'" + v.replace("'", "''") + "'"
    return str(v)


TEMPLATES = [
    ("INSERT INTO t VALUES (?, ?, ?)", lambda r: (r.randrange(500), r.randrange(-50, 50), r.choice(["a", "b'c", "", None]))),
    ("UPDATE t SET n = n + ? WHERE id % 7 = ?", lambda r: (r.randrange(1, 5), r.randrange(7))),
    ("DELETE FROM t WHERE n < ?", lambda r: (r.randrange(-60, -20),)),
    ("SELECT id, n, s FROM t WHERE n BETWEEN ? AND ? ORDER BY id", lambda r: (r.randrange(-50, 0), r.randrange(0, 50))),
    ("SELECT COUNT(*), SUM(n) FROM t WHERE s = ? OR id > ?", lambda r: (r.choice(["a", "b'c", ""]), r.randrange(500))),
    ("SELECT s, COUNT(*) FROM t GROUP BY s HAVING COUNT(*) > ? ORDER BY s", lambda r: (r.randrange(3),)),
]


def differential(rng, steps):
    engines = [dsadb.connect() for _ in range(3)]
    lite = sqlite3.connect(":memory:", isolation_level=None)
    for db in engines:
        db.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, n INTEGER, s TEXT)")
    lite.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, n INTEGER, s TEXT)")
    direct, prepared, immediate = engines
    for i, (sql, _) in enumerate(TEMPLATES):
        prepared.execute("PREPARE s%d FROM %s" % (i, literal(sql)))
    compared = 0
    for _ in range(steps):
        i = rng.randrange(len(TEMPLATES))
        sql, make = TEMPLATES[i]
        params = make(rng)
        outcomes = []
        try:
            expected = [tuple(r) for r in lite.execute(sql, params).fetchall()]
        except sqlite3.IntegrityError:
            expected = "error"
        texts = sql
        for value in params:
            texts = texts.replace("?", literal(value), 1)
        for db, text, args in ((direct, sql, params),
                               (prepared, "EXECUTE s%d USING %s" % (i, ", ".join(literal(v) for v in params)), ()),
                               (immediate, "EXECUTE IMMEDIATE " + literal(texts), ())):
            try:
                outcomes.append(db.execute(text, args))
            except dsadb.Error:
                outcomes.append("error")
        if sql.startswith("SELECT"):
            assert outcomes == [expected] * 3, (sql, params, outcomes, expected)
        else:
            assert outcomes[0] == outcomes[1] == outcomes[2] and (outcomes[0] == "error") == (expected == "error"), \
                (sql, params, outcomes, expected)
        compared += 1
    final = [tuple(r) for r in lite.execute("SELECT * FROM t ORDER BY id")]
    for db in engines:
        assert db.execute("SELECT * FROM t ORDER BY id") == final
        db.close()
    lite.close()
    return compared


def rules(folder):
    db = dsadb.connect()
    checks = 0
    db.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)")
    db.execute("INSERT INTO t VALUES (1, 'a'), (2, 'b')")
    # PREPARE checks its statement then; a name replaced is replaced.
    expect_error(db, "PREPARE bad FROM 'SELEC 1'", (), "SYNTAX", "42601")
    expect_error(db, "PREPARE bad FROM 'SELECT * FROM missing'", (), "NOT_FOUND", "42P01")
    expect_error(db, "EXECUTE bad", (), "NOT_FOUND", "26000", "unknown prepared statement")
    db.execute("PREPARE q FROM 'SELECT COUNT(*) FROM t'")
    assert db.execute("EXECUTE q") == [(2,)]
    db.execute("INSERT INTO t VALUES (3, 'c')")
    assert db.execute("EXECUTE q") == [(3,)]
    db.execute("PREPARE q AS SELECT v FROM t WHERE id >= ? ORDER BY id;")
    # The module's cached EXECUTE q prepares again and runs the new text.
    assert db.execute("EXECUTE q", (2,)) == [("b",), ("c",)]
    assert db.execute("EXECUTE q USING 3") == [("c",)]
    assert db.execute("EXECUTE q USING 1 + 1") == [("b",), ("c",)]
    expect_error(db, "EXECUTE q USING 1, 2", (), "SYNTAX", "07001", "one value per parameter")
    expect_error(db, "EXECUTE q USING ?", (1,), "SYNTAX", "07001", "not parameters")
    try:
        db.execute("EXECUTE q USING 1", (1,))
        raise AssertionError("USING leaves no parameters")
    except dsadb.Error:
        pass
    db.execute("PREPARE typed (INTEGER, VARCHAR(5)) AS INSERT INTO t VALUES (?, ?)")
    db.execute("EXECUTE typed USING 4, 'd'")
    assert db.execute("SELECT v FROM t WHERE id = 4") == [("d",)]
    checks += 12
    # DEALLOCATE one name or all.
    db.execute("DEALLOCATE PREPARE typed")
    expect_error(db, "EXECUTE typed USING 5, 'e'", (), "NOT_FOUND", "26000")
    expect_error(db, "DEALLOCATE typed", (), "NOT_FOUND", "26000")
    db.execute("DEALLOCATE ALL")
    expect_error(db, "EXECUTE q USING 1", (), "NOT_FOUND", "26000")
    checks += 4
    # EXECUTE IMMEDIATE: any statement, no parameters.
    db.execute("EXECUTE IMMEDIATE 'CREATE TABLE made (x INTEGER)'")
    db.execute("EXECUTE IMMEDIATE 'INSERT INTO made VALUES (1), (2)';")
    assert db.execute("EXECUTE IMMEDIATE 'SELECT SUM(x) FROM made'") == [(3,)]
    expect_error(db, "EXECUTE IMMEDIATE 'SELECT ?'", (), "SYNTAX", "07001", "takes no parameters")
    expect_error(db, "EXECUTE IMMEDIATE X'00'", (), "SYNTAX", "42601")
    expect_error(db, "EXECUTE IMMEDIATE 'SELECT 1' EXTRA", (), "SYNTAX", "42601")
    checks += 6
    # Nesting: a statement may EXECUTE another, to a limit.
    db.execute("PREPARE one FROM 'SELECT 1'")
    db.execute("PREPARE two FROM 'EXECUTE one'")
    assert db.execute("EXECUTE two") == [(1,)]
    db.execute("PREPARE one FROM 'EXECUTE two'")
    expect_error(db, "EXECUTE two", (), "LIMIT", "54001", "nested too deeply")
    checks += 2
    # Names belong to the connection, outside transactions.
    db.execute("BEGIN")
    db.execute("PREPARE kept FROM 'SELECT 42'")
    db.execute("ROLLBACK")
    assert db.execute("EXECUTE kept") == [(42,)]
    db.execute("BEGIN")
    db.execute("EXECUTE IMMEDIATE 'INSERT INTO made VALUES (10)'")
    db.execute("ROLLBACK")
    assert db.execute("SELECT SUM(x) FROM made") == [(3,)]
    other = dsadb.connect()
    expect_error(other, "EXECUTE kept", (), "NOT_FOUND", "26000")
    other.close()
    # A cached EXECUTE of a name deallocated since fails as a new one would.
    db.execute("DEALLOCATE kept")
    expect_error(db, "EXECUTE kept", (), "NOT_FOUND", "26000")
    # A chain of names nests eight statements deep.
    db.execute("PREPARE c0 FROM 'SELECT 7'")
    for depth in range(1, 8):
        db.execute("PREPARE c%d FROM 'EXECUTE c%d'" % (depth, depth - 1))
    assert db.execute("EXECUTE c7") == [(7,)]
    expect_error(db, "PREPARE c8 FROM 'EXECUTE c7'", (), "LIMIT", "54001", "nested too deeply")
    checks += 5
    # A paged reader prepares and executes queries.
    snap = os.path.join(folder, "dynamic.snap")
    db.save(snap)
    reader = dsadb.connect(snapshot=snap)
    reader.execute("PREPARE r FROM 'SELECT v FROM t WHERE id = ?'")
    assert reader.execute("EXECUTE r USING 4") == [("d",)]
    expect_error(reader, "EXECUTE IMMEDIATE 'DELETE FROM t'", (), "STATE", "25006")
    reader.execute("DEALLOCATE r")
    reader.close()
    checks += 3
    db.close()
    return checks


def main():
    rng = random.Random(int(os.environ.get("DSADB_SEED", "2020")))
    steps = int(os.environ.get("DSADB_DYNAMIC_STEPS", "1500"))
    with tempfile.TemporaryDirectory() as folder:
        compared = differential(rng, steps)
        checks = rules(folder)
    print("dynamic SQL: %d statements run directly, through EXECUTE ... USING and EXECUTE IMMEDIATE, "
          "compared with SQLite; %d rule checks" % (compared, checks))


if __name__ == "__main__":
    main()
