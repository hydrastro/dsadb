"""Transactional catalog, row identity and metadata checks via the public CLI."""
from pathlib import Path
import tempfile
import random
import sqlite3
import subprocess
import sys

cli = sys.argv[1]


def run(args, sql, error=None):
    p = subprocess.run([cli, *map(str, args), "-e", sql], capture_output=True, text=True)
    if error:
        assert p.returncode and error in p.stderr, (sql, p)
    else:
        assert not p.returncode, (sql, p)
    return p.stdout.splitlines()


with tempfile.TemporaryDirectory() as root:
    live = ["--database", Path(root)/"live"]
    snapshot = Path(root)/"export.snap"
    names = "SELECT table_name FROM information_schema.tables ORDER BY table_name"
    run(live, """BEGIN; CREATE TABLE public.t(k INTEGER PRIMARY KEY,name VARCHAR(9) DEFAULT 'O''Neil');
        INSERT INTO t(k) VALUES(3),(5); ALTER TABLE t RENAME TO first_name;
        ALTER TABLE first_name RENAME COLUMN k TO id; UPDATE first_name SET id=9 WHERE id=5;
        ALTER TABLE first_name RENAME TO second_name; ALTER TABLE second_name RENAME TO t;
        ALTER TABLE t RENAME name TO label; COMMIT;""")
    query = "SELECT ROW_ID() AS rid,id,label FROM public.t ORDER BY rid"
    initial = ["rid\tid\tlabel", "1\t3\tO'Neil", "2\t9\tO'Neil"]
    assert run(live, query) == initial
    assert run(live, names) == ["table_name", "t"]
    assert run(live, """SELECT column_name,data_type,column_default,character_maximum_length,
            is_nullable,numeric_precision FROM information_schema.columns ORDER BY ordinal_position""")[1:] == [
        "id\tinteger\tNULL\tNULL\tNO\t32", "label\tcharacter varying\t'O''Neil'\t9\tYES\tNULL"]
    assert run(live, """SELECT t.table_name,k.column_name,c.constraint_type FROM information_schema.tables t
        JOIN information_schema.key_column_usage k USING(table_name)
        JOIN information_schema.table_constraints c ON c.constraint_name=k.constraint_name""")[1:] == [
            "t\tid\tPRIMARY KEY"]
    assert run(live, "TABLE information_schema.tables")[1:] == ["dsadb\tpublic\tt\tBASE TABLE\tYES"]
    run(live, """BEGIN; SAVEPOINT keep; DROP TABLE t; CREATE TABLE t(x BOOLEAN);
        INSERT INTO t VALUES(TRUE); ALTER TABLE t RENAME COLUMN x TO y;
        ROLLBACK TO keep; ALTER TABLE t RENAME TO scratch; ROLLBACK TO keep; COMMIT;""")
    assert run(live, query) == initial
    run(live, """BEGIN; DELETE FROM t WHERE id=3; TRUNCATE t RESTART IDENTITY;
        INSERT INTO t(id) VALUES(15); TRUNCATE t; DROP TABLE t; ROLLBACK;""")
    assert run(live, query) == initial
    assert run(live, "TRUNCATE public.t CONTINUE IDENTITY; INSERT INTO t(id) VALUES(7); "+query)[-1] == "3\t7\tO'Neil"
    run(live, "DELETE FROM t; VACUUM; TRUNCATE TABLE t RESTART IDENTITY;")
    assert run(live, "INSERT INTO t(id) VALUES(99); "+query)[-1] == "1\t99\tO'Neil"
    run(live, """BEGIN; ALTER TABLE t RENAME TO past; ALTER TABLE past RENAME COLUMN id TO pk;
        INSERT INTO past(pk) VALUES(4),(4) ON CONFLICT(pk) DO UPDATE SET label='updated';
        CREATE TABLE t(pk DECIMAL(8,3),day DATE DEFAULT CURRENT_DATE,daytime TIME(2));
        DROP TABLE past; COMMIT; CHECKPOINT; VACUUM;""")
    assert run(live, """SELECT column_name, numeric_precision,numeric_precision_radix,numeric_scale,
        datetime_precision,column_default FROM information_schema.columns ORDER BY ordinal_position""")[1:] == [
        "pk\t8\t10\t3\tNULL\tNULL","day\tNULL\tNULL\tNULL\t0\tCURRENT_DATE","daytime\tNULL\tNULL\tNULL\t2\tNULL"]
    for stmt, code in [("DROP TABLE missing","NOT_FOUND"),("ALTER TABLE t RENAME TO t","CONSTRAINT"),
                       ("ALTER TABLE t RENAME missing TO next","NOT_FOUND"),("ALTER TABLE t RENAME pk TO day","CONSTRAINT"),
                       ("SELECT ROW_ID() FROM information_schema.tables","TYPE"),
                       ("SELECT ROW_ID(c) FROM t JOIN information_schema.columns c ON TRUE", "TYPE"),
                       ("DROP TABLE information_schema.tables","TYPE"),("SELECT * FROM other.t","NOT_FOUND")]:
        run(live, stmt, code)
    run(live, "DROP TABLE IF EXISTS missing; CREATE TABLE \"T.1\"(x INTEGER); ALTER TABLE \"T.1\" RENAME TO \"T.2\";")
    run([*live, "--save", snapshot], "CHECKPOINT;")
    assert run(["--load", snapshot], names) == ["table_name", "T.2", "t"]
    run(live, """CREATE TABLE meta(n TEXT); INSERT INTO meta(n)
        SELECT column_name FROM information_schema.columns WHERE table_name='t';""")
    assert run(live, "TABLE meta ORDER BY n")[1:] == ["day", "daytime", "pk"]
    run(live,"DROP TABLE t; DROP TABLE \"T.2\"; DROP TABLE meta; VACUUM;")
    assert run(live, names) == ["table_name"]

def schema_oracle(root):
    rng = random.Random(202320)
    ref = sqlite3.connect(":memory:", isolation_level=None)
    live = ["--database", root/"schema-oracle"]
    serial = 0

    def tables():
        return [r[0] for r in ref.execute("SELECT name FROM sqlite_master WHERE type='table' ORDER BY name")]

    for trial in range(32):
        statements = []
        def apply(sql, equivalent=None):
            ref.execute(equivalent or sql)
            statements.append(sql)
        apply("BEGIN")
        for step in range(8):
            if step == 3:
                apply("SAVEPOINT mid")
            names = tables()
            serial += 1
            name = rng.choice(names) if names else None
            op = rng.randrange(7)
            if not names or (op == 0 and len(names) < 5):
                apply(f"CREATE TABLE t{serial}(k INTEGER PRIMARY KEY, v INTEGER)")
            elif op == 1 and len(names) > 1:
                apply(f"DROP TABLE {name}")
            elif op == 2:
                apply(f"ALTER TABLE {name} RENAME TO t{serial}")
            elif op == 3:
                value_col = ref.execute(f"PRAGMA table_info({name})").fetchall()[1][1]
                apply(f"ALTER TABLE {name} RENAME COLUMN {value_col} TO v{serial}")
            elif op == 4:
                apply(f"TRUNCATE TABLE {name} RESTART IDENTITY", f"DELETE FROM {name}")
            else:
                apply(f"INSERT INTO {name} VALUES({serial},{serial % 19})")
        if trial % 3 == 0:
            apply("ROLLBACK TO mid")
        apply("ROLLBACK" if trial % 5 == 0 else "COMMIT")
        run(live, ";".join(statements))
        if trial % 7 == 0:
            run(live, "VACUUM")
        assert run(live, "SELECT table_name FROM information_schema.tables ORDER BY table_name")[1:] == tables()
        for name in tables():
            cursor = ref.execute(f"SELECT * FROM {name} ORDER BY k")
            expected = ["\t".join(col[0] for col in cursor.description)]
            expected.extend("\t".join(map(str,row)) for row in cursor)
            assert run(live, f"TABLE {name} ORDER BY k") == expected
    ref.close()


with tempfile.TemporaryDirectory() as root:
    schema_oracle(Path(root))
print("Transactional DDL, metadata joins, truncate recovery and 32 SQLite schema histories passed")
