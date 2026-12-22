#!/usr/bin/env python3
"""Indexes on expressions, UNIQUE indexes with WHERE, and generated
columns added to existing tables.

ALTER TABLE ... ADD COLUMN ... GENERATED ALWAYS AS (e) computes the
column for the rows already there; dropping a generated column works and
rolls back. CREATE [UNIQUE] INDEX on one expression keeps the expression's
value in a hidden generated column: the index is used for equalities on
the expression (EXPLAIN), stays current through every write, enforces
uniqueness, and the column is invisible to statements, SELECT *, INSERT
without a column list, MERGE, information_schema and dumps. A UNIQUE ...
WHERE constrains only the rows its condition keeps. Random rounds compare
indexed lookups with the same queries over an unindexed copy while rows
change; the database is reloaded from its live log, a checkpoint, a saved
snapshot and its own dump.

Usage: expression_indexes.py DSADB_MODULE.so DSADB_CLI [ROUNDS]
"""
import importlib.util
import os
import random
import shutil
import subprocess
import sys
import tempfile


def load(path, name="dsadb"):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


CHECKS = [0]


def check(got, want, context):
    CHECKS[0] += 1
    assert got == want, (context, got, want)


def run(db, sql):
    try:
        return db.execute(sql)
    except Exception as e:  # dsadb.Error
        return ("error", str(e))


def case(db, sql, want):
    got = run(db, sql)
    if isinstance(want, str):
        assert isinstance(got, tuple) and got[0] == "error" and want in got[1], (sql, got, want)
        CHECKS[0] += 1
    else:
        check(got, want, sql)


def plan(db, sql):
    return db.execute("EXPLAIN " + sql)[0][0]


def generated_columns(dsadb):
    db = dsadb.connect()
    case(db, "CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER, b TEXT)", [])
    case(db, "INSERT INTO t VALUES (1, 2, 'x'), (2, 3, NULL)", [])
    case(db, "ALTER TABLE t ADD COLUMN g INTEGER GENERATED ALWAYS AS (a * 2) STORED", [])
    case(db, "ALTER TABLE t ADD COLUMN h TEXT AS (upper(b))", [])
    case(db, "SELECT * FROM t ORDER BY id", [(1, 2, "x", 4, "X"), (2, 3, None, 6, None)])
    case(db, "INSERT INTO t (id, a, b) VALUES (3, 10, 'z')", [])
    case(db, "UPDATE t SET a = 100 WHERE id = 1", [])
    case(db, "SELECT id, g, h FROM t ORDER BY id", [(1, 200, "X"), (2, 6, None), (3, 20, "Z")])
    case(db, "INSERT INTO t (id, a, b, g) VALUES (9, 1, 'x', 5)", "a generated column takes only DEFAULT")
    case(db, "ALTER TABLE t ADD COLUMN k INTEGER GENERATED ALWAYS AS (g + 1)", "cannot read generated columns")
    case(db, "ALTER TABLE t ADD COLUMN k INTEGER GENERATED ALWAYS AS (nope + 1)", "unknown column")
    case(db, "ALTER TABLE t ADD COLUMN k INTEGER GENERATED ALWAYS AS (a / 0)", "division by zero")
    case(db, "ALTER TABLE t ADD COLUMN k INTEGER DEFAULT 1 GENERATED ALWAYS AS (a)", "takes no DEFAULT")
    case(db, "ALTER TABLE t ADD COLUMN k INTEGER GENERATED ALWAYS AS IDENTITY", "ADD GENERATED ... AS IDENTITY")
    case(db, "SELECT column_name FROM information_schema.columns WHERE table_name = 't' ORDER BY ordinal_position",
         [("id",), ("a",), ("b",), ("g",), ("h",)])
    case(db, "BEGIN", [])
    case(db, "ALTER TABLE t ADD COLUMN m INTEGER GENERATED ALWAYS AS (a + 1)", [])
    case(db, "SELECT id, m FROM t ORDER BY id", [(1, 101), (2, 4), (3, 11)])
    case(db, "ROLLBACK", [])
    case(db, "SELECT * FROM t WHERE id = 1", [(1, 100, "x", 200, "X")])
    # Dropping a generated column, and undoing it.
    case(db, "BEGIN", [])
    case(db, "ALTER TABLE t DROP COLUMN g", [])
    case(db, "SELECT * FROM t WHERE id = 1", [(1, 100, "x", "X")])
    case(db, "ROLLBACK", [])
    case(db, "UPDATE t SET a = 7 WHERE id = 1", [])
    case(db, "SELECT g FROM t WHERE id = 1", [(14,)])
    case(db, "ALTER TABLE t DROP COLUMN g", [])
    case(db, "UPDATE t SET b = 'w' WHERE id = 1", [])
    case(db, "SELECT * FROM t WHERE id = 1", [(1, 7, "w", "W")])
    case(db, "ALTER TABLE t DROP COLUMN b", "column is used by a generated column")
    shown = db.execute("SHOW CREATE TABLE t")[0][1]
    check('"h" TEXT GENERATED ALWAYS AS (upper(b))' in shown, True, shown)
    db.close()


def expression_index(dsadb):
    db = dsadb.connect()
    case(db, "CREATE TABLE u (id INTEGER PRIMARY KEY, email TEXT, deleted BOOLEAN, n INTEGER)", [])
    case(db, "INSERT INTO u VALUES (1, 'A@x', FALSE, 1), (2, 'b@x', TRUE, 2)", [])
    case(db, "CREATE UNIQUE INDEX u_email ON u (lower(email))", [])
    case(db, "INSERT INTO u VALUES (3, 'a@X', FALSE, 3)", "duplicate key violates UNIQUE constraint u_email")
    case(db, "UPDATE u SET email = 'B@X' WHERE id = 1", "duplicate key violates UNIQUE constraint u_email")
    case(db, "INSERT INTO u VALUES (3, 'c@x', FALSE, 3)", [])
    case(db, "INSERT INTO u VALUES (4, NULL, FALSE, 4), (5, NULL, FALSE, 5)", [])
    check(plan(db, "SELECT * FROM u WHERE lower(email) = 'b@x'"), "SEARCH USING UNIQUE KEY u_email", "plan")
    case(db, "SELECT id FROM u WHERE lower(email) = 'b@x'", [(2,)])
    case(db, "SELECT id FROM u WHERE 'a@x' = lower(email) AND n > 0", [(1,)])
    check(plan(db, "SELECT * FROM u WHERE upper(email) = 'B@X'"), "SCAN TABLE", "another expression")
    # Invisible: SELECT *, INSERT without names, information_schema, names.
    case(db, "SELECT * FROM u WHERE id = 1", [(1, "A@x", False, 1)])
    case(db, "INSERT INTO u VALUES (6, 'd@x', NULL, 6)", [])
    case(db, "SELECT column_name, ordinal_position FROM information_schema.columns WHERE table_name = 'u' "
             "ORDER BY ordinal_position", [("id", 1), ("email", 2), ("deleted", 3), ("n", 4)])
    case(db, "SELECT index_name, column_name, ordinal_position FROM information_schema.indexes "
             "WHERE table_name = 'u' ORDER BY 1, 3", [("u_email", None, 1)])
    case(db, 'SELECT ".ix1" FROM u', "unknown column")
    case(db, 'UPDATE u SET ".ix1" = 1', "unknown")
    case(db, 'INSERT INTO u (id, ".ix1") VALUES (9, 1)', "unknown target column")
    case(db, 'CREATE TABLE bad (".x" INTEGER)', "cannot begin with '.'")
    case(db, 'ALTER TABLE u ADD COLUMN ".x" INTEGER', "cannot begin with '.'")
    case(db, 'ALTER TABLE u RENAME COLUMN n TO ".n"', "cannot begin with '.'")
    case(db, "CREATE TABLE copy1 AS SELECT * FROM u", [])
    case(db, "SELECT column_name FROM information_schema.columns WHERE table_name = 'copy1' ORDER BY ordinal_position",
         [("id",), ("email",), ("deleted",), ("n",)])
    case(db, "CREATE TABLE copy2 (LIKE u)", [])
    case(db, "SELECT count(*) FROM information_schema.columns WHERE table_name = 'copy2'", [(4,)])
    case(db, "MERGE INTO u USING (VALUES (7, 'e@x')) AS s (i, e) ON u.id = s.i "
             "WHEN NOT MATCHED THEN INSERT VALUES (s.i, s.e, FALSE, 7)", [])
    case(db, "SELECT id FROM u WHERE lower(email) = 'e@x'", [(7,)])
    case(db, "SELECT * FROM u NATURAL JOIN copy1 WHERE id = 1", [(1, "A@x", False, 1)])
    # Its source column stays as long as it does.
    case(db, "ALTER TABLE u DROP COLUMN email", "column is used by an index on an expression")
    case(db, "ALTER TABLE u RENAME COLUMN email TO mail", "column is used by an index on an expression")
    shown = db.execute("SHOW CREATE TABLE u")[0][1]
    check(shown.endswith('CREATE UNIQUE INDEX "u_email" ON "u" (lower(email))'), True, shown)
    check(".ix" in shown, False, shown)
    # Several parts, one expression; and the ones not built.
    case(db, "CREATE INDEX u_two ON u (n, upper(email))", [])
    check(plan(db, "SELECT * FROM u WHERE upper(email) = 'A@X' AND n = 1"), "SEARCH USING INDEX u_two", "two parts")
    case(db, "SELECT id FROM u WHERE upper(email) = 'A@X' AND n = 1", [(1,)])
    case(db, "CREATE INDEX u_many ON u (lower(email), upper(email))", [])
    case(db, "CREATE UNIQUE INDEX u_bad ON u (lower(email), upper(email))", "more than one expression")
    case(db, "CREATE INDEX u_dec ON u ((n / 2.5))", [])
    case(db, "CREATE UNIQUE INDEX u_bad ON u ((n / 2.5))", "this type is not supported")
    case(db, "SELECT count(*) FROM information_schema.indexes WHERE index_name IN ('u_many', 'u_dec')", [(0,)])
    case(db, "CREATE INDEX u_email ON u (upper(email))", "index name already exists")
    case(db, "CREATE INDEX IF NOT EXISTS u_email ON u (upper(email))", [])
    case(db, "CREATE INDEX ON u ((n * 2))", [])
    case(db, "SELECT index_name FROM information_schema.indexes WHERE index_name LIKE 'u_expr%'", [("u_expr_idx",)])
    check(plan(db, "SELECT * FROM u WHERE n * 2 = 4"), "SEARCH USING INDEX u_expr_idx", "unnamed")
    # DROP INDEX takes the hidden column; both roll back.
    case(db, "BEGIN", [])
    case(db, "DROP INDEX u_email", [])
    case(db, "INSERT INTO u VALUES (8, 'A@X', FALSE, 8)", [])
    case(db, "ROLLBACK", [])
    case(db, "INSERT INTO u VALUES (8, 'A@X', FALSE, 8)", "duplicate key")
    case(db, "BEGIN", [])
    case(db, "CREATE INDEX u_n ON u ((n + 1))", [])
    case(db, "ROLLBACK", [])
    case(db, "SELECT count(*) FROM information_schema.indexes WHERE index_name = 'u_n'", [(0,)])
    case(db, "DROP INDEX u_email", [])
    case(db, "INSERT INTO u VALUES (8, 'A@X', FALSE, 8)", [])
    check(plan(db, "SELECT * FROM u WHERE lower(email) = 'b@x'"), "SCAN TABLE", "dropped")
    case(db, "ALTER TABLE u RENAME COLUMN email TO mail", "column is used by an index on an expression")
    case(db, "DROP INDEX u_two", [])
    case(db, "ALTER TABLE u RENAME COLUMN email TO mail", [])
    # Views over the table, partitions, temporary and versioned tables.
    case(db, "CREATE TABLE g2 (id INTEGER, r TEXT)", [])
    case(db, "CREATE INDEX g2i ON g2 (lower(r))", [])
    case(db, "CREATE VIEW g2v AS SELECT * FROM g2 WHERE id > 0 WITH CHECK OPTION", [])
    case(db, "INSERT INTO g2v VALUES (1, 'X')", [])
    case(db, "INSERT INTO g2v VALUES (-1, 'X')", "WITH CHECK OPTION")
    case(db, "UPDATE g2v SET r = 'Y' WHERE id = 1", [])
    case(db, "SELECT * FROM g2v WHERE lower(r) = 'y'", [(1, "Y")])
    case(db, "CREATE TABLE pp (id INTEGER, region TEXT) PARTITION BY LIST (region)", [])
    case(db, "CREATE TABLE pp_eu PARTITION OF pp FOR VALUES IN ('eu')", [])
    case(db, "INSERT INTO pp VALUES (1, 'eu')", [])
    case(db, "CREATE INDEX pp_l ON pp (upper(region))", [])
    case(db, "INSERT INTO pp_eu VALUES (2, 'eu')", [])
    check(plan(db, "SELECT * FROM pp WHERE upper(region) = 'EU'"), "SEARCH USING INDEX pp_l", "partitioned")
    case(db, "SELECT * FROM pp_eu ORDER BY id", [(1, "eu"), (2, "eu")])
    case(db, "CREATE TEMPORARY TABLE tt (a TEXT)", [])
    case(db, "CREATE UNIQUE INDEX tt_l ON tt (lower(a))", [])
    case(db, "INSERT INTO tt VALUES ('X')", [])
    case(db, "INSERT INTO tt VALUES ('x')", "duplicate key")
    case(db, "CREATE TABLE h (id INTEGER PRIMARY KEY, name TEXT, s TIMESTAMP(6) GENERATED ALWAYS AS ROW START, "
             "e TIMESTAMP(6) GENERATED ALWAYS AS ROW END, PERIOD FOR SYSTEM_TIME (s, e)) WITH SYSTEM VERSIONING", [])
    case(db, "CREATE UNIQUE INDEX h_name ON h (lower(name))", "system-versioned table is not supported")
    db.close()


def partial_unique(dsadb):
    db = dsadb.connect()
    case(db, "CREATE TABLE p (id INTEGER PRIMARY KEY, code TEXT, gone BOOLEAN)", [])
    case(db, "INSERT INTO p VALUES (1, 'a', TRUE), (2, 'a', TRUE), (3, 'a', FALSE)", [])
    case(db, "CREATE UNIQUE INDEX p_live ON p (code) WHERE NOT gone", [])
    case(db, "INSERT INTO p VALUES (4, 'a', FALSE)", "duplicate key violates UNIQUE constraint p_live")
    case(db, "INSERT INTO p VALUES (4, 'a', TRUE), (5, 'b', FALSE), (6, 'a', NULL)", [])
    case(db, "UPDATE p SET gone = FALSE WHERE id = 1", "duplicate key")
    case(db, "UPDATE p SET gone = TRUE WHERE id = 3", [])
    case(db, "UPDATE p SET gone = FALSE WHERE id = 1", [])
    case(db, "SELECT id FROM p WHERE NOT gone ORDER BY id", [(1,), (5,)])
    case(db, "CREATE UNIQUE INDEX p_bad ON p (code) WHERE gone", "duplicate key")
    case(db, "CREATE UNIQUE INDEX p_lower ON p (lower(code)) WHERE id > 4", [])
    case(db, "INSERT INTO p VALUES (7, 'B', FALSE)", "duplicate key")
    case(db, "INSERT INTO p VALUES (7, 'B', TRUE)", "duplicate key violates UNIQUE constraint p_lower")
    case(db, "INSERT INTO p VALUES (0, 'B', TRUE)", [])
    case(db, "SELECT index_name, column_name, ordinal_position FROM information_schema.indexes "
             "WHERE table_name = 'p' AND index_name <> 'pk_p' ORDER BY 1, 3",
         [("p_live", "code", 1), ("p_lower", None, 1)])
    shown = db.execute("SHOW CREATE TABLE p")[0][1]
    check('CREATE UNIQUE INDEX "p_live" ON "p" (code) WHERE NOT gone' in shown, True, shown)
    check('CREATE UNIQUE INDEX "p_lower" ON "p" (lower(code)) WHERE id > 4' in shown, True, shown)
    db.close()


def random_rounds(dsadb, rounds, rng):
    words = ["Ann", "ann", "BOB", "bob", "Cy", "cy", "dee", "DEE", "e", "", None]
    for r in range(rounds):
        db = dsadb.connect()
        db.execute("CREATE TABLE r (id INTEGER PRIMARY KEY, a INTEGER, b TEXT)")
        db.execute("CREATE TABLE plain (id INTEGER PRIMARY KEY, a INTEGER, b TEXT)")
        rows = []
        for i in range(rng.randrange(20, 60)):
            rows.append((i, rng.choice([None] + list(range(-5, 15))), rng.choice(words)))
        for t in ("r", "plain"):
            db.executemany("INSERT INTO %s VALUES (?, ?, ?)" % t, rows)
        db.execute("CREATE INDEX r_lower ON r (lower(b))")
        db.execute("CREATE INDEX r_mod ON r ((a % 7))")
        db.execute("CREATE INDEX r_mix ON r (a, (b || '!'))")
        next_id = 1000
        for step in range(40):
            kind = rng.randrange(5)
            if kind == 0:
                sql = "INSERT INTO %%s VALUES (%d, %s, %s)" % (
                    next_id, rng.choice(["NULL", str(rng.randrange(-5, 15))]),
                    rng.choice(["NULL", "'%s'" % rng.choice(words[:-1])]))
                next_id += 1
            elif kind == 1:
                sql = "UPDATE %%s SET b = %s WHERE a = %d" % (
                    rng.choice(["NULL", "'%s'" % rng.choice(words[:-1])]), rng.randrange(-5, 15))
            elif kind == 2:
                sql = "DELETE FROM %%s WHERE a = %d" % rng.randrange(-5, 15)
            elif kind == 3:
                sql = "UPDATE %%s SET a = a + 1 WHERE lower(b) = '%s'" % rng.choice(["ann", "bob", "cy"])
            else:
                sql = None
            if sql:
                for t in ("r", "plain"):
                    db.execute(sql % t)
            word = rng.choice(["ann", "bob", "cy", "dee", "e", "", "zz"])
            m = rng.randrange(-6, 7)
            a = rng.randrange(-5, 15)
            for q, needle in [("SELECT id FROM %s WHERE lower(b) = '" + word + "' ORDER BY id", "r_lower"),
                              ("SELECT id FROM %s WHERE a %% 7 = " + str(m) + " ORDER BY id", "r_mod"),
                              ("SELECT id FROM %s WHERE a = " + str(a) + " AND b || '!' = '" + word + "!' ORDER BY id",
                               "r_mix")]:
                check(db.execute(q % "r"), db.execute(q % "plain"), q)
                check(needle in plan(db, q % "r"), True, q)
        db.close()


def catalog(db):
    """The logical keys and predicates survive each form of reopen."""
    case(db, "SELECT c.relname, c.relnatts, i.indnatts, i.indnkeyatts, i.indkey, i.indoption, "
         "pg_get_expr(i.indexprs, i.indrelid), pg_get_expr(i.indpred, i.indrelid), "
         "pg_get_indexdef(c.oid, 1, FALSE), pg_get_indexdef(c.oid, 2, FALSE) "
         "FROM pg_index i JOIN pg_class c ON c.oid=i.indexrelid "
         "WHERE c.relname IN ('t_email','t_live') ORDER BY 1",
         [("t_email", 1, 1, 1, "0", "0", "lower(email)", None, "lower(email)", None),
          ("t_live", 1, 1, 1, "2", "0", None, "NOT gone", "email", None)])
    case(db, "SELECT c.relname, a.attnum, a.attname, a.attgenerated FROM pg_class c JOIN pg_attribute a "
         "ON c.oid=a.attrelid WHERE c.relname IN ('t_email','t_live') ORDER BY 1,2",
         [("t_email", 1, "expr", ""), ("t_live", 1, "email", "")])


def catalog_parts(dsadb):
    db = dsadb.connect()
    db.execute("CREATE TABLE t (a INT, b TEXT, c INT)")
    # Neither a comma nor a delimiter inside SQL text ends a key or condition.
    key = "lower(coalesce(b, '), WHERE ('))"
    pred = "(a > 0 OR c > 2) AND b <> ') THEN (fake)'"
    db.execute("CREATE UNIQUE INDEX mixed ON t (c, %s, a) WHERE %s" % (key, pred))
    case(db, "SELECT i.indkey, i.indoption, i.indnkeyatts, i.indexprs, i.indpred, "
         "pg_get_indexdef(c.oid, 1, FALSE), pg_get_indexdef(c.oid, 2, FALSE), pg_get_indexdef(c.oid, 3, FALSE) "
         "FROM pg_index i JOIN pg_class c ON c.oid=i.indexrelid WHERE c.relname='mixed'",
         [("3 0 1", "0 0 0", 3, key, pred, "c", key, "a")])
    case(db, "SELECT column_name FROM information_schema.indexes WHERE index_name='mixed' ORDER BY ordinal_position",
         [("c",), (None,), ("a",)])
    key = "lower(coalesce(b, '%s'))" % ("x" * 2500)
    db.execute("CREATE INDEX long_key ON t (%s)" % key)
    ddl = "CREATE INDEX long_key ON t USING btree (%s)" % key
    case(db, "SELECT pg_get_indexdef(oid), pg_get_indexdef(oid, 1, FALSE) FROM pg_class WHERE relname='long_key'",
         [(ddl, key)])
    case(db, "SELECT indexdef FROM pg_indexes WHERE indexname='long_key'", [(ddl,)])
    db.close()


def persistence(dsadb, cli, work):
    live = os.path.join(work, "live")
    db = dsadb.connect(live=live)
    for sql in ["CREATE TABLE t (id INTEGER PRIMARY KEY, email TEXT, gone BOOLEAN)",
                "INSERT INTO t VALUES (1, 'A@x', FALSE), (2, 'b@x', FALSE)",
                "CREATE UNIQUE INDEX t_email ON t (lower(email))",
                "CREATE UNIQUE INDEX t_live ON t (email) WHERE NOT gone",
                "ALTER TABLE t ADD COLUMN g TEXT GENERATED ALWAYS AS (upper(email))",
                "INSERT INTO t (id, email, gone) VALUES (3, 'c@x', FALSE)"]:
        db.execute(sql)
    db.close()
    for reopen in range(3):
        db = dsadb.connect(live=live)
        catalog(db)
        case(db, "INSERT INTO t (id, email, gone) VALUES (9, 'A@X', TRUE)", "duplicate key")
        case(db, "INSERT INTO t (id, email, gone) VALUES (%d, 'n%d@x', FALSE)" % (10 + reopen, reopen), [])
        check(plan(db, "SELECT * FROM t WHERE lower(email) = 'c@x'"), "SEARCH USING UNIQUE KEY t_email", "replayed")
        if reopen == 1:
            db.execute("CHECKPOINT")
        db.close()
    db = dsadb.connect(live=live)
    check(db.execute("SELECT id, g FROM t ORDER BY id"),
          [(1, "A@X"), (2, "B@X"), (3, "C@X"), (10, "N0@X"), (11, "N1@X"), (12, "N2@X")], "rows")
    text = db.dump()
    snap = os.path.join(work, "saved.db")
    db.save(snap)
    db.close()
    check('CREATE UNIQUE INDEX "t_email" ON "t" (lower(email))' in text, True, "dump")
    check('CREATE UNIQUE INDEX "t_live" ON "t" (email) WHERE NOT gone' in text, True, "dump")
    check(".ix" in text, False, "no hidden column in the dump")
    for source in ("snapshot", "dump"):
        if source == "snapshot":
            db = dsadb.connect(load=snap)
        else:
            again = os.path.join(work, "again.db")
            done = subprocess.run([cli, "--save", again], input=text.encode(), capture_output=True)
            assert done.returncode == 0, done.stderr.decode(errors="replace")
            db = dsadb.connect(load=again)
            check(db.dump(), text, "the dump of the loaded dump")
        catalog(db)
        case(db, "INSERT INTO t (id, email, gone) VALUES (20, 'B@X', TRUE)", "duplicate key")
        case(db, "INSERT INTO t (id, email, gone) VALUES (20, 'q@x', TRUE), (21, 'Q@x', TRUE)", "duplicate key")
        case(db, "INSERT INTO t (id, email, gone) VALUES (20, 'q@x', TRUE)", [])
        check(plan(db, "SELECT * FROM t WHERE lower(email) = 'q@x'"), "SEARCH USING UNIQUE KEY t_email", source)
        case(db, "SELECT id, g FROM t WHERE lower(email) = 'q@x'", [(20, "Q@X")])
        db.close()


def main():
    dsadb = load(sys.argv[1])
    cli = sys.argv[2]
    rounds = int(sys.argv[3]) if len(sys.argv) > 3 else 20
    rng = random.Random(7)
    work = tempfile.mkdtemp(prefix="dsadb-exprindex-")
    try:
        generated_columns(dsadb)
        expression_index(dsadb)
        partial_unique(dsadb)
        catalog_parts(dsadb)
        random_rounds(dsadb, rounds, rng)
        persistence(dsadb, cli, work)
    finally:
        shutil.rmtree(work, ignore_errors=True)
    print("expression index checks passed: %d (%d random rounds)" % (CHECKS[0], rounds))


if __name__ == "__main__":
    main()
