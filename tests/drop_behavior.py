#!/usr/bin/env python3
"""DROP TABLE and DROP VIEW ... RESTRICT | CASCADE.

RESTRICT refuses to drop a table or view that a view, a trigger of another
table, a foreign key of another table or an assertion needs; CASCADE drops
those views, triggers and assertions and the foreign keys. A view or
trigger needs a dropped object when it mentions it and no longer compiles
without it. Without RESTRICT or CASCADE, DROP keeps its old behaviour:
views and triggers may be left behind. Fixed cases cover chains of views,
INSTEAD OF triggers, rollback, versioned tables and persistence."""
import ctypes as C
import os
import shutil
import sys
import tempfile

from windows import Engine


def expect(e, sql, expected):
    got = e.run(sql)
    if isinstance(expected, str):
        assert isinstance(got, tuple) and expected in got[2], (sql, got)
    else:
        assert got == expected, (sql, got, expected)


def catalog(e):
    tables = e.run("SELECT table_name FROM information_schema.tables ORDER BY 1")
    triggers = e.run("SELECT trigger_name FROM information_schema.triggers ORDER BY 1")
    return [r[0] for r in tables], [r[0] for r in triggers]


def fixed(library):
    e = Engine(library)
    count = [0]

    def case(sql, expected):
        expect(e, sql, expected)
        count[0] += 1

    # Chains of views.
    case("CREATE TABLE t (a INTEGER, b INTEGER)", [])
    case("CREATE VIEW v AS SELECT a FROM t", [])
    case("CREATE VIEW w AS SELECT a FROM v WHERE a > 0", [])
    case("CREATE VIEW x AS SELECT COUNT(*) AS n FROM w", [])
    case("CREATE VIEW named_t AS SELECT 1 AS t", [])
    case('CREATE VIEW "named""q" AS SELECT 1 AS t', [])
    case('CREATE VIEW "quoted""t" AS SELECT b FROM t', [])
    case("DROP TABLE t RESTRICT", "view")
    case("DROP VIEW v RESTRICT", "view w depends on v; use DROP ... CASCADE")
    case("DROP VIEW w RESTRICT", "view x depends on w")
    case("DROP VIEW x RESTRICT", [])
    case("BEGIN", [])
    case("DROP VIEW v CASCADE", [])
    assert catalog(e)[0] == ['named"q', "named_t", 'quoted"t', "t"], catalog(e)
    case("ROLLBACK", [])
    assert catalog(e)[0] == ['named"q', "named_t", 'quoted"t', "t", "v", "w"], catalog(e)
    case("DROP TABLE t CASCADE", [])
    assert catalog(e)[0] == ['named"q', "named_t"], catalog(e)
    case("SELECT * FROM named_t", [(1,)])
    case('DROP VIEW "named""q"', [])
    case("DROP TABLE t CASCADE", "unknown table")
    case("DROP TABLE IF EXISTS t CASCADE", [])
    case("DROP VIEW IF EXISTS gone RESTRICT", [])
    for sql in ["DROP TRIGGER g CASCADE", "DROP DOMAIN d CASCADE", "DROP ASSERTION a CASCADE"]:
        case(sql, "DROP ... CASCADE needs a table, a view, a sequence or a function")
    case("DROP FUNCTION f CASCADE", "unknown table")
    # A sequence's CASCADE drops the column defaults that draw from it.
    case("CREATE SEQUENCE sd", [])
    case("CREATE TABLE sdt (id INTEGER DEFAULT nextval('sd'), v INTEGER)", [])
    case("DROP SEQUENCE sd", "sequence sd is used by the default of column id of table sdt")
    case("DROP SEQUENCE sd RESTRICT", "sequence sd is used by the default of column id of table sdt")
    case("INSERT INTO sdt (v) VALUES (1)", [])
    case("DROP SEQUENCE sd CASCADE", [])
    case("INSERT INTO sdt (v) VALUES (2)", [])
    case("SELECT id, v FROM sdt ORDER BY v", [(1, 1), (None, 2)])
    case("DROP TABLE sdt", [])
    case("DROP INDEX i CASCADE", "DROP INDEX ... CASCADE is not supported")
    # Without a behaviour, DROP leaves views behind as before.
    case("CREATE TABLE u (a INTEGER)", [])
    case("CREATE VIEW uv AS SELECT a FROM u", [])
    case("DROP TABLE u", [])
    case("SELECT * FROM uv", "unknown table")
    # Foreign keys of other tables: refused, or dropped with the table.
    case("CREATE TABLE p (id INTEGER PRIMARY KEY)", [])
    case("CREATE TABLE c (pid INTEGER CONSTRAINT c_p REFERENCES p, n INTEGER, CONSTRAINT c_unique UNIQUE (pid), "
         "CONSTRAINT c_self FOREIGN KEY (n) REFERENCES c (pid))", [])
    case("CREATE TABLE c2 (pid INTEGER REFERENCES p)", [])
    case("CREATE TABLE p2 (id INTEGER PRIMARY KEY, parent INTEGER REFERENCES p2)", [])
    case("CREATE TABLE twice (a INTEGER REFERENCES p, b INTEGER REFERENCES p)", [])
    case("INSERT INTO p VALUES (1)", [])
    case("INSERT INTO c VALUES (1, NULL)", [])
    case("DROP TABLE p RESTRICT", "table is referenced by a foreign key of another table")
    case("DROP TABLE p", "table is referenced by a foreign key of another table")
    case("DROP TABLE p CASCADE", [])
    case("SELECT constraint_name FROM information_schema.table_constraints WHERE table_name = 'c' ORDER BY 1",
         [("c_self",), ("c_unique",)])
    case("INSERT INTO c VALUES (5, NULL)", [])
    case("INSERT INTO c VALUES (6, 7)", "foreign key")
    case("INSERT INTO c2 VALUES (9)", [])
    case("INSERT INTO twice VALUES (8, 9)", [])
    # A view broken before does not stop an unrelated RESTRICT.
    case("DROP TABLE p2 RESTRICT", [])
    case("DROP VIEW uv", [])
    # A table with a key of its own, made and dropped in one transaction.
    case("BEGIN", [])
    case("CREATE TABLE selfish (id INTEGER PRIMARY KEY, up INTEGER REFERENCES selfish)", [])
    case("DROP TABLE selfish CASCADE", [])
    case("COMMIT", [])
    # Triggers of other tables, INSTEAD OF triggers of dropped views, assertions.
    case("CREATE TABLE q (a INTEGER)", [])
    case("CREATE TABLE log (a INTEGER)", [])
    case("CREATE TRIGGER copy AFTER INSERT ON log FOR EACH ROW INSERT INTO q VALUES (NEW.a)", [])
    case("CREATE TRIGGER own AFTER INSERT ON q FOR EACH ROW INSERT INTO log VALUES (0)", [])
    case("CREATE TRIGGER mentions AFTER INSERT ON log FOR EACH ROW WHEN (NEW.a = 99) "
         "INSERT INTO log VALUES (98)", [])
    case("CREATE VIEW qv AS SELECT a FROM q", [])
    case("CREATE TRIGGER qv_insert INSTEAD OF INSERT ON qv FOR EACH ROW INSERT INTO log VALUES (NEW.a)", [])
    case("CREATE ASSERTION small CHECK ((SELECT COUNT(*) FROM q) < 100)", [])
    case("DROP TABLE q RESTRICT", "q is used by assertion small")
    case("DROP ASSERTION small", [])
    case("DROP TABLE q RESTRICT", "depends on q")
    case("CREATE ASSERTION small CHECK ((SELECT COUNT(*) FROM q) < 100)", [])
    case("DROP TABLE q CASCADE", [])
    assert catalog(e) == (["c", "c2", "log", "named_t", "twice"], ["mentions"]), catalog(e)
    case("SELECT COUNT(*) FROM information_schema.assertions", [(0,)])
    case("INSERT INTO log VALUES (1)", [])
    case("SELECT COUNT(*) FROM log", [(1,)])
    # A versioned table goes with its history.
    case("CREATE TABLE hist (a INTEGER, s TIMESTAMP GENERATED ALWAYS AS ROW START, "
         "e TIMESTAMP GENERATED ALWAYS AS ROW END, PERIOD FOR SYSTEM_TIME (s, e)) WITH SYSTEM VERSIONING", [])
    case("CREATE VIEW hv AS SELECT a FROM hist FOR SYSTEM_TIME ALL", [])
    case("DROP TABLE hist RESTRICT", "view hv depends on hist")
    case("DROP TABLE hist CASCADE", [])
    case('SELECT COUNT(*) FROM "hist$history"', "unknown table")
    case("SELECT * FROM hv", "unknown table")
    return count[0]


def live(library):
    """The dropped foreign keys, views, triggers and tables stay dropped
    after the log is replayed and after a checkpoint."""
    e = Engine(library)
    lib = e.lib
    lib.db_open_live.argtypes = [C.c_void_p, C.c_char_p, C.POINTER(C.c_void_p)]
    lib.db_open_live.restype = C.c_int
    assert lib.db_close(e.db) == 0
    e.db = None
    path = tempfile.mkdtemp(prefix="dsadb-drop-")
    try:
        def reopen():
            if e.db:
                assert lib.db_close(e.db) == 0
            e.db = C.c_void_p()
            assert lib.db_open_live(None, path.encode(), C.byref(e.db)) == 0
        reopen()
        for sql in ["CREATE TABLE p (id INTEGER PRIMARY KEY)", "CREATE TABLE c (pid INTEGER REFERENCES p)",
                    "INSERT INTO p VALUES (1)", "INSERT INTO c VALUES (1)", "CREATE VIEW pv AS SELECT id FROM p",
                    "CREATE VIEW cv AS SELECT pid FROM c", "CREATE TABLE log (a INTEGER)",
                    "CREATE TRIGGER t1 AFTER INSERT ON log FOR EACH ROW INSERT INTO p VALUES (NEW.a)"]:
            expect(e, sql, [])
        reopen()
        expect(e, "DROP TABLE p CASCADE", [])
        for step in range(2):
            reopen()
            assert catalog(e) == (["c", "cv", "log"], []), catalog(e)
            expect(e, "INSERT INTO c VALUES (%d)" % (step + 7), [])
            expect(e, "INSERT INTO log VALUES (%d)" % step, [])
            if step == 0:
                expect(e, "CHECKPOINT", [])
        expect(e, "SELECT pid FROM cv ORDER BY 1", [(1,), (7,), (8,)])
        assert lib.db_close(e.db) == 0
        e.db = None
    finally:
        shutil.rmtree(path)
    return 3


def main():
    library = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else "../build/libdsadb.so")
    count = fixed(library) + live(library)
    print("DROP ... RESTRICT and CASCADE checks passed: %d" % count)


if __name__ == "__main__":
    main()
