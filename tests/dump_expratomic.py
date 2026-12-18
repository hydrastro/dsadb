#!/usr/bin/env python3
"""Verify expression/partial index dump ordering and live -1 restore."""
from pathlib import Path
import sqlite3
import subprocess
import sys
import tempfile


SETUP = """
CREATE SCHEMA idxqa;
CREATE DOMAIN idxqa.quantity AS INTEGER CHECK (VALUE >= 0);
CREATE FUNCTION idxqa.fold_code(x TEXT) RETURNS TEXT IMMUTABLE RETURN LOWER(x);
CREATE TABLE idxqa.devices(
    id INTEGER PRIMARY KEY,
    code TEXT NOT NULL,
    active BOOLEAN NOT NULL,
    amount idxqa.quantity);
CREATE UNIQUE INDEX active_code ON idxqa.devices (code) WHERE active;
CREATE INDEX normalized_code ON idxqa.devices (LOWER(code));
CREATE INDEX code_length ON idxqa.devices (CHAR_LENGTH(code));
CREATE INDEX amount_plain ON idxqa.devices (amount);
INSERT INTO idxqa.devices VALUES
    (1,'Alpha',TRUE,3),(2,'ALPHA',TRUE,8),(3,'Alpha',FALSE,2),(4,'Beta',TRUE,1);
CREATE VIEW idxqa.visible AS SELECT id,idxqa.fold_code(code) AS folded FROM idxqa.devices WHERE active;
"""
QUERY = """SELECT id, LOWER(code), amount FROM idxqa.devices
WHERE LOWER(code) = 'alpha' ORDER BY id"""
PLAN = "EXPLAIN SELECT id FROM idxqa.devices WHERE LOWER(code) = 'alpha'"
PARTIAL_CHECK = "INSERT INTO idxqa.devices VALUES (90,'Alpha',TRUE,1)"
LENGTH_PLAN = "EXPLAIN SELECT id FROM idxqa.devices WHERE CHAR_LENGTH(code)=5"


def run(cli, *args, sql=None, fails=None):
    if isinstance(sql, str):
        sql = sql.encode()
    # No SQL means an empty script: with --integrity-check or VACUUM a piped
    # stdin is read first, and the caller's stdin may never close.
    result = subprocess.run([cli, *map(str, args)], input=sql if sql is not None else b"", capture_output=True,
                            timeout=30)
    if fails:
        assert result.returncode in (1, 3) and fails.encode() in result.stderr, (args, fails, result)
    else:
        assert result.returncode == 0 and not result.stderr, (args, result.stderr, result.stdout[-2000:])
    return result.stdout


def probe(cli, path):
    oracle = sqlite3.connect(":memory:")
    try:
        oracle.executescript("""CREATE TABLE devices(id,code,active,amount);
            INSERT INTO devices VALUES(1,'Alpha',1,3),(2,'ALPHA',1,8),(3,'Alpha',0,2),(4,'Beta',1,1);""")
        expected = [tuple(map(str, row)) for row in oracle.execute(
            "SELECT id,LOWER(code),amount FROM devices WHERE LOWER(code)='alpha' ORDER BY id")]
    finally:
        oracle.close()
    args = ("--database", path)
    actual = run(cli, *args, "-e", QUERY)
    assert [tuple(line.decode().split("\t")) for line in actual.splitlines()[1:]] == expected, actual
    assert b"normalized_code" in run(cli, *args, "-e", PLAN)
    assert b"code_length" in run(cli, *args, "-e", LENGTH_PLAN)
    assert b"idxqa" in run(cli, *args, "--dump")  # verifies a second closed/reopened handle
    run(cli, *args, "-e", PARTIAL_CHECK, fails="23505")
    assert run(cli, *args, "--integrity-check").strip() == b"integrity_check: ok"


def order(export):
    table = export.index(b'CREATE TABLE "idxqa"."devices"')
    function = export.index(b'CREATE FUNCTION "idxqa"."fold_code"')
    rows = export.index(b'INSERT INTO "idxqa"."devices"')
    plain = export.index(b'CREATE INDEX "amount_plain"')
    for needle in (b'CREATE UNIQUE INDEX "active_code"', b'CREATE INDEX "normalized_code"',
                   b'CREATE INDEX "code_length"'):
        position = export.index(needle)
        assert table < position < rows < plain
        assert function < position
    assert b'".ix' not in export


def savepoints(cli, work):
    path = work / "savepoint"
    args = ("--database", path)
    run(cli, *args, sql="""BEGIN;
      CREATE TABLE fresh(id INTEGER PRIMARY KEY,label TEXT);
      CREATE INDEX retained ON fresh (LOWER(label));
      SAVEPOINT inner_edit;
      CREATE UNIQUE INDEX undone ON fresh (CHAR_LENGTH(label));
      ROLLBACK TO inner_edit;
      CREATE INDEX again ON fresh (CHAR_LENGTH(label));
      INSERT INTO fresh VALUES(1,'Row'),(2,'Two');
      COMMIT;""")
    export = run(cli, *args, "--dump")
    assert b'CREATE INDEX "retained"' in export and b'CREATE INDEX "again"' in export
    assert b'CREATE UNIQUE INDEX "undone"' not in export
    assert run(cli, *args, "-e", "SELECT id FROM fresh WHERE CHAR_LENGTH(label)=3 ORDER BY id").endswith(b"1\n2\n")
    assert run(cli, *args, "--integrity-check").strip() == b"integrity_check: ok"
    # Preserve the guard: neither a pending write nor a previously
    # published table's layout/DML combination is newly supported.
    run(cli, *args, sql="""BEGIN; CREATE TABLE late(id INTEGER PRIMARY KEY, label TEXT);
       INSERT INTO late VALUES(1,'Row');
       CREATE INDEX late_index ON late (LOWER(label)); COMMIT;""",
        fails="make an expression index before other changes")
    assert run(cli, *args, "-e", "SELECT COUNT(*) FROM information_schema.tables WHERE table_name='late'").endswith(b"0\n")


def main(cli):
    with tempfile.TemporaryDirectory(prefix="dsadb-expr-dump-") as folder:
        work = Path(folder)
        source = work / "original"
        run(cli, "--database", source, sql=SETUP)
        export = run(cli, "--database", source, "--dump")
        order(export)
        assert run(cli, "--database", source, "--dump") == export
        path = work / "backup.sql"
        path.write_bytes(export)
        target = work / "restore-file"
        run(cli, "--database", target, "-X", "-1", "-f", path)
        probe(cli, target)
        assert run(cli, "--database", target, "--dump") == export
        target = work / "restore-stdin"
        run(cli, "--database", target, sql=b"BEGIN;\n" + export + b"\nCOMMIT;\n")
        probe(cli, target)
        assert run(cli, "--database", target, "--dump") == export
        failed = work / "restore-failed"
        run(cli, "--database", failed, "-e", "CREATE TABLE sentinel(id INT); INSERT INTO sentinel VALUES (12)")
        path.write_bytes(export + b"\nINSERT INTO idxqa.devices VALUES(90,'Alpha',TRUE,1);\n")
        run(cli, "--database", failed, "-X", "-1", "-v", "ON_ERROR_STOP=1", "-f", path, fails="23505")
        assert run(cli, "--database", failed, "-e", "SELECT id FROM sentinel").endswith(b"12\n")
        assert run(cli, "--database", failed, "-e",
                   "SELECT COUNT(*) FROM information_schema.tables WHERE table_schema='idxqa'").endswith(b"0\n")
        savepoints(cli, work)
    print("Atomic expression-index dumps: order, two CLI restore modes, live replay, partial uniqueness and savepoint/late rollback passed")


if __name__ == "__main__":
    main(str(Path(sys.argv[1]).resolve()))
