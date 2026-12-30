#!/usr/bin/env python3
"""Atomic logical CLI restores of late named UNIQUE indexes and constraints."""
from pathlib import Path
import sqlite3
import sys
import tempfile

from dump_expratomic import run


ORDINARY = """
CREATE TABLE items(id INTEGER PRIMARY KEY, code TEXT, version INTEGER);
INSERT INTO items VALUES (1,'alpha',1),(2,'alpha',2),(3,NULL,1),(4,NULL,1);
CREATE UNIQUE INDEX "Code Version" ON items (code,version);
CREATE INDEX recent_items ON items (version);
"""
LOOKUP = "SELECT id,code,version FROM items WHERE code='alpha' ORDER BY id"

TABLES = """CREATE TABLE a_leaf(id INTEGER PRIMARY KEY, parent_b INT, parent_a INT);
CREATE TABLE z_parent(id INTEGER PRIMARY KEY, a INT, b INT, leader INT);
CREATE TABLE m_tree(id INTEGER PRIMARY KEY, ancestor INT);
CREATE TABLE sibling(id INTEGER PRIMARY KEY, leaf INT REFERENCES a_leaf(id));
"""
GRAPH_ROWS = """INSERT INTO a_leaf VALUES (1,9,7),(2,18,14),(3,NULL,NULL);
INSERT INTO z_parent VALUES (100,7,9,1),(200,14,18,NULL);
INSERT INTO m_tree VALUES (11,10),(10,NULL);
INSERT INTO sibling VALUES (31,1);
"""
FK_SETUP = TABLES + GRAPH_ROWS + """
CREATE UNIQUE INDEX "Parent Key" ON z_parent(a,b);
ALTER TABLE a_leaf ADD CONSTRAINT "Leaf Parent" FOREIGN KEY(parent_b,parent_a)
    REFERENCES z_parent(b,a) MATCH FULL ON DELETE CASCADE;
ALTER TABLE z_parent ADD CONSTRAINT elected_leader FOREIGN KEY(leader)
    REFERENCES a_leaf(id) DEFERRABLE INITIALLY DEFERRED;
ALTER TABLE m_tree ADD CONSTRAINT ancestor_key FOREIGN KEY(ancestor) REFERENCES m_tree(id);
"""
SQLITE_FK_SETUP = """
PRAGMA foreign_keys=ON;
BEGIN;
CREATE TABLE a_leaf(id INTEGER PRIMARY KEY, parent_b INT, parent_a INT,
    FOREIGN KEY(parent_b,parent_a) REFERENCES z_parent(b,a) ON DELETE CASCADE DEFERRABLE INITIALLY DEFERRED);
CREATE TABLE z_parent(id INTEGER PRIMARY KEY, a INT, b INT, leader INT,
    FOREIGN KEY(leader) REFERENCES a_leaf(id) DEFERRABLE INITIALLY DEFERRED);
CREATE UNIQUE INDEX "Parent Key" ON z_parent(a,b);
CREATE TABLE m_tree(id INTEGER PRIMARY KEY, ancestor INT REFERENCES m_tree(id) DEFERRABLE INITIALLY DEFERRED);
CREATE TABLE sibling(id INTEGER PRIMARY KEY, leaf INT REFERENCES a_leaf(id));
""" + GRAPH_ROWS + "COMMIT;"
FK_LOOKUP = """SELECT a_leaf.id,z_parent.id FROM a_leaf JOIN z_parent
 ON a_leaf.parent_b=z_parent.b AND a_leaf.parent_a=z_parent.a ORDER BY a_leaf.id"""


def oracle_rows(setup, query):
    with sqlite3.connect(":memory:") as oracle:
        oracle.executescript(setup)
        return [tuple(map(str, row)) for row in oracle.execute(query)]


def tabular(data):
    return [tuple(row.decode().split("\t")) for row in data.splitlines()[1:]]


def atomic_restore(cli, destination, backup, mode, fails=None):
    if mode == "file":
        return run(cli, "--database", destination, "-X", "-1", "-v",
                   "ON_ERROR_STOP=1", "-f", backup, fails=fails)
    return run(cli, "--database", destination,
               sql=b"BEGIN;\n" + backup.read_bytes() + b"\nCOMMIT;\n", fails=fails)


def unique_probes(cli, work):
    source = work / "unique-source"
    run(cli, "--database", source, sql=ORDINARY)
    export = run(cli, "--database", source, "--dump")
    assert export.index(b'INSERT INTO "items"') < export.index(b'CREATE UNIQUE INDEX "Code Version"')
    backup = work / "ordinary.sql"
    backup.write_bytes(export)
    expected = oracle_rows(ORDINARY, LOOKUP)
    assert expected == [("1", "alpha", "1"), ("2", "alpha", "2")]
    for mode in ("file", "stdin"):
        target = work / ("unique-" + mode)
        atomic_restore(cli, target, backup, mode)
        args = ("--database", target)
        assert tabular(run(cli, *args, "-e", LOOKUP)) == expected
        assert run(cli, *args, "--dump") == export
        run(cli, *args, "-e", "INSERT INTO items VALUES (8,'alpha',2)", fails="23505")
        assert run(cli, *args, "--integrity-check").strip() == b"integrity_check: ok"
    # Invalid archived row must fail when the late index is built, even
    # after earlier statements produced complete data and schema objects.
    invalid = export.replace(b'CREATE UNIQUE INDEX',
                             b"INSERT INTO items VALUES (8,'alpha',2);\nCREATE UNIQUE INDEX", 1)
    assert invalid != export
    backup.write_bytes(invalid)
    for mode in ("file", "stdin"):
        target = work / ("unique-failed-" + mode)
        args = ("--database", target)
        run(cli, *args, "-e", "CREATE TABLE sentinel(id INT); INSERT INTO sentinel VALUES (12)")
        atomic_restore(cli, target, backup, mode, fails="23505")
        assert run(cli, *args, "-e", "SELECT id FROM sentinel").endswith(b"12\n")
        assert run(cli, *args, "-e", "SELECT * FROM items", fails="42P01") == b""


def chronology(cli, work):
    # The earlier CREATE WAL image must *not* pre-enforce indexes that
    # appeared later in its transaction. The first pair temporarily
    # duplicates a key; an UPDATE fixes it before the first index build.
    # A savepoint rolls back a DROP and another rolls back an ADD. The
    # final DROP/recreate uses the very same index name.
    path = work / "unique-wal"
    args = ("--database", path)
    run(cli, *args, sql="""
      BEGIN;
      CREATE TABLE earlier(id INTEGER PRIMARY KEY, code TEXT);
      CREATE INDEX expr ON earlier (LOWER(code));
      INSERT INTO earlier VALUES (1,'same'), (2,'same');
      UPDATE earlier SET code='other' WHERE id=2;
      CREATE UNIQUE INDEX uq ON earlier(code);
      SAVEPOINT before_drop;
      DROP INDEX uq;
      INSERT INTO earlier VALUES (3,'same');
      ROLLBACK TO before_drop;
      SAVEPOINT before_add;
      CREATE UNIQUE INDEX undone ON earlier(code,id);
      ROLLBACK TO before_add;
      DROP INDEX uq;
      INSERT INTO earlier VALUES (3,'same');
      DELETE FROM earlier WHERE id=1;
      CREATE UNIQUE INDEX uq ON earlier(code);
      ALTER TABLE earlier RENAME TO later;
      COMMIT;
    """)
    assert tabular(run(cli, *args, "-e", "SELECT id,code FROM later ORDER BY id")) == [
        ("2", "other"), ("3", "same")
    ]
    export = run(cli, *args, "--dump")
    assert export.count(b'CREATE UNIQUE INDEX "uq"') == 1
    assert b'"undone"' not in export and b'CREATE INDEX "expr"' in export
    run(cli, *args, "-e", "INSERT INTO later VALUES (4,'same')", fails="23505")
    assert run(cli, *args, "--integrity-check").strip() == b"integrity_check: ok"


def foreign_probes(cli, work):
    source = work / "foreign-source"
    run(cli, "--database", source, sql=FK_SETUP)
    export = run(cli, "--database", source, "--dump")
    assert export.index(b'CREATE TABLE "a_leaf"') < export.index(b'CREATE TABLE "z_parent"')
    assert export.rindex(b"INSERT INTO ") < export.index(b'CREATE UNIQUE INDEX "Parent Key"')
    assert export.index(b'CREATE UNIQUE INDEX "Parent Key"') < export.index(b'ALTER TABLE')
    assert b"MATCH FULL ON DELETE CASCADE" in export and b"DEFERRABLE INITIALLY DEFERRED" in export
    assert export == run(cli, "--database", source, "--dump")
    expected = oracle_rows(SQLITE_FK_SETUP, FK_LOOKUP)
    assert expected == [("1", "100"), ("2", "200")]
    backup = work / "foreign.sql"
    backup.write_bytes(export)
    for mode in ("file", "stdin"):
        target = work / ("foreign-" + mode)
        args = ("--database", target)
        atomic_restore(cli, target, backup, mode)
        assert tabular(run(cli, *args, "-e", FK_LOOKUP)) == expected
        assert run(cli, *args, "--dump") == export
        assert run(cli, *args, "--integrity-check").strip() == b"integrity_check: ok"
        # Fails at ADD/COMMIT and after actual live reopen, not just
        # while working with the connection that installed the DDL.
        run(cli, *args, "-e", "INSERT INTO a_leaf VALUES (9,9,99)", fails="23503")
        run(cli, *args, "-e", "INSERT INTO a_leaf VALUES (9,NULL,7)", fails="23503")
        run(cli, *args, "-e", "INSERT INTO z_parent VALUES (300,17,19,99)", fails="23503")
        run(cli, *args, "-e", "INSERT INTO m_tree VALUES (9,99)", fails="23503")
        run(cli, *args, "-e", 'DROP INDEX "Parent Key"', fails="other objects depend on it")
        # Rules still work on an indexed checkpoint read through paged
        # mode. Writer-support for paged ALTER is not asserted here.
        run(cli, *args, "--vacuum-indexed")
        assert run(cli, "--paged", *args, "--dump") == export
        assert tabular(run(cli, "--paged", *args, "-e", FK_LOOKUP)) == expected
        run(cli, *args, "-e", "DELETE FROM z_parent WHERE id=200")
        assert tabular(run(cli, *args, "-e", FK_LOOKUP)) == expected[:1]
        assert run(cli, *args, "--integrity-check").strip() == b"integrity_check: ok"
    # Inject a deliberately invalid backup row before the foreign keys
    # are installed. This must fail constraint validation even though a
    # preexisting table, all data, and the unique target are readable.
    invalid = export.replace(b'ALTER TABLE "a_leaf"',
                             b'INSERT INTO a_leaf VALUES(9,9,99);\nALTER TABLE "a_leaf"', 1)
    assert invalid != export
    backup.write_bytes(invalid)
    for mode in ("file", "stdin"):
        target = work / ("foreign-failed-" + mode)
        args = ("--database", target)
        run(cli, *args, "-e", "CREATE TABLE sentinel(id INT); INSERT INTO sentinel VALUES (12)")
        atomic_restore(cli, target, backup, mode, fails="23503")
        assert run(cli, *args, "-e", "SELECT id FROM sentinel").endswith(b"12\n")
        assert run(cli, *args, "-e", "SELECT * FROM a_leaf", fails="42P01") == b""
        assert b'"Parent Key"' not in run(cli, *args, "--dump")
        backup.write_bytes(export)
        atomic_restore(cli, target, backup, mode)
        assert tabular(run(cli, *args, "-e", FK_LOOKUP)) == expected
        backup.write_bytes(invalid)


def foreign_chronology(cli, work):
    path = work / "foreign-wal"
    args = ("--database", path)
    run(cli, *args, sql="""
      BEGIN;
      CREATE TABLE common_parent(id INTEGER PRIMARY KEY);
      CREATE TABLE child_old(id INTEGER PRIMARY KEY,
          anchor INT CONSTRAINT inline_parent REFERENCES common_parent(id), parent_id INT);
      INSERT INTO common_parent VALUES (8),(2);
      INSERT INTO child_old VALUES (1,8,2);
      CREATE TABLE parent_before(id INTEGER PRIMARY KEY);
      INSERT INTO parent_before VALUES (2);
      ALTER TABLE parent_before RENAME TO parent_old;
      SAVEPOINT before_fk;
      ALTER TABLE child_old ADD CONSTRAINT discarded FOREIGN KEY(parent_id) REFERENCES common_parent(id) DEFERRABLE;
      ROLLBACK TO before_fk;
      ALTER TABLE child_old ADD CONSTRAINT added_parent FOREIGN KEY(parent_id) REFERENCES parent_old(id);
      ALTER TABLE parent_old RENAME TO parent_middle;
      CREATE TABLE parent_old(id INTEGER PRIMARY KEY);
      INSERT INTO parent_old VALUES (9);
      ALTER TABLE parent_middle RENAME TO parent_final;
      ALTER TABLE common_parent RENAME TO common_final;
      CREATE TABLE common_parent(id INTEGER PRIMARY KEY);
      INSERT INTO common_parent VALUES (9);
      ALTER TABLE child_old RENAME TO child_final;
      COMMIT;
    """)
    export = run(cli, *args, "--dump")
    assert b'"discarded"' not in export
    assert b'"inline_parent"' in export and b'"added_parent"' in export
    assert b'REFERENCES "parent_final"' in export and b'REFERENCES "common_final"' in export
    assert b'REFERENCES "parent_old"' not in export and b'REFERENCES "common_parent"' not in export
    assert tabular(run(cli, *args, "-e", "SELECT * FROM child_final")) == [("1", "8", "2")]
    run(cli, *args, "-e", "INSERT INTO child_final VALUES (2,9,2)", fails="23503")
    run(cli, *args, "-e", "INSERT INTO child_final VALUES (2,8,9)", fails="23503")
    assert run(cli, *args, "--integrity-check").strip() == b"integrity_check: ok"


def reference_privileges(cli, work):
    path = work / "foreign-privileges"
    args = ("--database", path)
    run(cli, *args, sql="""
      CREATE ROLE archivist;
      CREATE SCHEMA archive AUTHORIZATION archivist;
      CREATE TABLE protected_parent(id INTEGER PRIMARY KEY, hidden INT UNIQUE);
      INSERT INTO protected_parent VALUES(1,9);
    """)
    body = """SET SESSION AUTHORIZATION 'archivist';
      BEGIN;
      CREATE TABLE archive.child(id INTEGER PRIMARY KEY, ref INT);
      INSERT INTO archive.child VALUES(1,1);
      ALTER TABLE archive.child ADD CONSTRAINT referencing FOREIGN KEY(ref)
          REFERENCES protected_parent(id);
      COMMIT;
    """
    run(cli, *args, sql=body, fails="42501")
    assert run(cli, *args, "-e", "SELECT id FROM archive.child", fails="42P01") == b""
    run(cli, *args, "-e", "GRANT REFERENCES (id) ON protected_parent TO archivist")
    run(cli, *args, sql=body.replace("protected_parent(id)", "protected_parent(hidden)"), fails="42501")
    run(cli, *args, sql=body)
    run(cli, *args, "-e", "INSERT INTO archive.child VALUES(2,9)", fails="23503")
    assert run(cli, *args, "--integrity-check").strip() == b"integrity_check: ok"


def distinguish_drop_kinds(cli, work):
    # The grammar permits an index and a later CHECK or foreign key
    # sharing a name. DROP WAL must replay the specific object, not the
    # first object with that string.
    setup = """BEGIN;
      CREATE TABLE parent(id INTEGER PRIMARY KEY);
      CREATE TABLE child(id INTEGER PRIMARY KEY, ref INT, flag INT);
      INSERT INTO parent VALUES (8);
      INSERT INTO child VALUES (1,8,1);
      CREATE UNIQUE INDEX shared ON child(ref);
      ALTER TABLE child ADD CONSTRAINT shared FOREIGN KEY(ref) REFERENCES parent(id);
      CREATE INDEX also_shared ON child(flag);
      COMMIT;
      ALTER TABLE child ADD CONSTRAINT also_shared CHECK (flag>0);
    """
    for drop_index in (False, True):
        path = work / ("drop-index" if drop_index else "drop-constraint")
        args = ("--database", path)
        run(cli, *args, sql=setup)
        if drop_index:
            run(cli, *args, "-e", "DROP INDEX shared; DROP INDEX also_shared")
            export = run(cli, *args, "--dump")
            assert b'ADD CONSTRAINT "shared"' in export and b'CHECK (flag>0)' in export
            assert b'CREATE UNIQUE INDEX "shared"' not in export and b'CREATE INDEX "also_shared"' not in export
            run(cli, *args, "-e", "INSERT INTO child VALUES (2,8,1)")
            run(cli, *args, "-e", "INSERT INTO child VALUES (3,99,1)", fails="23503")
            run(cli, *args, "-e", "INSERT INTO child VALUES (3,8,0)", fails="violates check constraint")
        else:
            run(cli, *args, "-e", "ALTER TABLE child DROP CONSTRAINT shared; "
                "ALTER TABLE child DROP CONSTRAINT also_shared")
            export = run(cli, *args, "--dump")
            assert b'CREATE UNIQUE INDEX "shared"' in export and b'CREATE INDEX "also_shared"' in export
            assert b'ADD CONSTRAINT "shared"' not in export and b'CHECK (flag>0)' not in export
            run(cli, *args, "-e", "INSERT INTO child VALUES (2,99,0)")
            run(cli, *args, "-e", "INSERT INTO child VALUES (3,99,0)", fails="23505")
        assert run(cli, *args, "--integrity-check").strip() == b"integrity_check: ok"


def colliding_checks(cli, work):
    # CHECK and ordinary index names intentionally have distinct
    # namespaces for ALTER. Build the indexes before adding the checks.
    setup = """CREATE TABLE check_order(id INTEGER PRIMARY KEY, ref INT, code TEXT);
      CREATE INDEX "Same Name" ON check_order(ref);
      CREATE UNIQUE INDEX "Code Name" ON check_order(code);
      ALTER TABLE check_order ADD CONSTRAINT "Same Name" CHECK (ref>0);
      ALTER TABLE check_order ADD CONSTRAINT "Code Name" CHECK (code<>'bad');
      ALTER TABLE check_order ADD CONSTRAINT ordinary CHECK (id>0);
      INSERT INTO check_order VALUES (1,5,'yes'),(2,5,'also');
    """
    source = work / "checks-source"
    run(cli, "--database", source, sql=setup)
    export = run(cli, "--database", source, "--dump")
    assert b'CONSTRAINT "ordinary" CHECK (id>0)' in export
    assert export.index(b'CONSTRAINT "ordinary"') < export.index(b"INSERT INTO")
    assert export.index(b'CREATE INDEX "Same Name"') < export.index(b'ADD CONSTRAINT "Same Name"')
    assert export.index(b'CREATE UNIQUE INDEX "Code Name"') < export.index(b'ADD CONSTRAINT "Code Name"')
    display = run(cli, "--database", source, "-e", "SHOW CREATE TABLE check_order")
    show = display.splitlines()[1].split(b"\t", 1)[1].replace(b"\\n", b"\n")
    assert show.index(b'CREATE INDEX "Same Name"') < show.index(b'ADD CONSTRAINT "Same Name"')
    assert show.index(b'CREATE UNIQUE INDEX "Code Name"') < show.index(b'ADD CONSTRAINT "Code Name"')
    backup = work / "checks.sql"
    backup.write_bytes(export)
    for mode in ("file", "stdin"):
        target = work / ("checks-" + mode)
        atomic_restore(cli, target, backup, mode)
        args = ("--database", target)
        assert run(cli, *args, "--dump") == export
        assert tabular(run(cli, *args, "-e", "SELECT id,ref,code FROM check_order ORDER BY id")) == [
            ("1", "5", "yes"), ("2", "5", "also")
        ]
        run(cli, *args, "-e", "INSERT INTO check_order VALUES (3,0,'okay')", fails="23514")
        run(cli, *args, "-e", "INSERT INTO check_order VALUES (3,9,'bad')", fails="23514")
        run(cli, *args, "-e", "INSERT INTO check_order VALUES (3,9,'yes')", fails="23505")
        run(cli, *args, "-e", "INSERT INTO check_order VALUES (3,5,'okay')")
        assert run(cli, *args, "--integrity-check").strip() == b"integrity_check: ok"
    # Restore SHOW CREATE as a whole in a fresh transaction; an empty
    # table still retains both types of check and both indexes.
    stage = work / "check-show-create"
    run(cli, "--database", stage, sql=b"BEGIN;\n" + show + b";\nCOMMIT;")
    assert b'ADD CONSTRAINT "Same Name"' in run(cli, "--database", stage, "--dump")
    run(cli, "--database", stage, "-e", "INSERT INTO check_order VALUES (3,0,'okay')", fails="23514")

    invalid = export.replace(b'ALTER TABLE "check_order"',
        b"INSERT INTO check_order VALUES (9,0,'bad');\n" + b'ALTER TABLE "check_order"', 1)
    assert invalid != export
    backup.write_bytes(invalid)
    failed = work / "checks-failed"
    args = ("--database", failed)
    run(cli, *args, "-e", "CREATE TABLE sentinel(id INT); INSERT INTO sentinel VALUES (12)")
    atomic_restore(cli, failed, backup, "file", fails="23514")
    assert run(cli, *args, "-e", "SELECT id FROM sentinel").endswith(b"12\n")
    assert run(cli, *args, "-e", "SELECT * FROM check_order", fails="42P01") == b""
    # A table created in the transaction takes the CHECK, kept as it
    # reopens.
    run(cli, *args, sql="""BEGIN; CREATE TABLE ordinary_check(id INT);
        ALTER TABLE ordinary_check ADD CONSTRAINT invalid_here CHECK (id>0); COMMIT;""")
    run(cli, *args, "-e", "INSERT INTO ordinary_check VALUES (0)", fails="23514")
    assert b"invalid_here" in run(cli, *args, "--dump")


def colliding_subquery_check(cli, work):
    # While WAL replays the late check it must also arm the cached
    # flag for checking subsequent writes to other tables.
    path = work / "cross-check-wal"
    args = ("--database", path)
    run(cli, *args, sql="""
      BEGIN;
      CREATE TABLE guard_values(ref INT);
      INSERT INTO guard_values VALUES (1);
      CREATE TABLE actual_values(ref INT);
      CREATE INDEX guard_present ON actual_values(ref);
      INSERT INTO actual_values VALUES (1);
      SAVEPOINT before_check;
      ALTER TABLE actual_values ADD CONSTRAINT guard_present CHECK (ref>0) NOT ENFORCED;
      ROLLBACK TO before_check;
      ALTER TABLE actual_values ADD CONSTRAINT guard_present CHECK ((SELECT COUNT(*) FROM guard_values)>0);
      COMMIT;
    """)
    export = run(cli, *args, "--dump")
    assert b"COUNT(*) FROM guard_values" in export and b"NOT ENFORCED" not in export
    run(cli, *args, "-e", "DELETE FROM guard_values", fails="23514")
    assert run(cli, *args, "-e", "SELECT ref FROM guard_values").endswith(b"1\n")


def main(cli):
    with tempfile.TemporaryDirectory(prefix="dsadb-dump-constraints-") as folder:
        work = Path(folder)
        unique_probes(cli, work)
        chronology(cli, work)
        foreign_probes(cli, work)
        foreign_chronology(cli, work)
        reference_privileges(cli, work)
        distinguish_drop_kinds(cli, work)
        colliding_checks(cli, work)
        colliding_subquery_check(cli, work)
    print("Atomic UNIQUE/foreign key/CHECK restore: CLI modes, SQLite, cycles/cascade, grants, rollback and exact WAL replay passed")


if __name__ == "__main__":
    main(str(Path(sys.argv[1]).resolve()))
