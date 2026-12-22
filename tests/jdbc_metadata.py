"""Exercise pgJDBC DatabaseMetaData against a disposable DSADB server.

Needs Java, JPype and the driver jar. Run each driver version in a new
process with python3 tests/jdbc_metadata.py PROGRAM POSTGRESQL_JAR.
"""
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path

import jpype


def rows(result, names):
    try:
        fields = names.split()
        answer = []
        while result.next():
            answer.append(tuple(result.getString(field) for field in fields))
        return answer
    finally:
        result.close()


def check(got, expected, label):
    if got != expected:
        raise AssertionError((label, got, expected))


def migrate(con):
    """Apply missing objects using metadata, then repeat with a fresh connection."""
    meta = con.getMetaData()
    statement = con.createStatement()
    applied = []

    def apply(sql):
        statement.execute(sql)
        applied.append(sql)

    try:
        for name, definition in [
                ("parent", "a int, b int, c int, s text, CONSTRAINT parent_pk PRIMARY KEY(b,a)"),
                ("child", "u int, v int, CONSTRAINT child_fk FOREIGN KEY(u,v) REFERENCES parent(a,b) "
                          "ON UPDATE CASCADE ON DELETE RESTRICT")]:
            if not rows(meta.getTables(None, "public", name, None), "TABLE_NAME"):
                apply("CREATE TABLE %s (%s)" % (name, definition))
        existing = rows(meta.getIndexInfo(None, "public", "parent", False, False), "INDEX_NAME")
        for name, ddl in [("only_positive", "CREATE UNIQUE INDEX only_positive ON parent(s) WHERE c > 0"),
                          ("folded", "CREATE INDEX folded ON parent(lower(s))")]:
            if (name,) not in existing:
                apply(ddl)
    finally:
        statement.close()
    return applied


def verify(con):
    meta = con.getMetaData()
    check(rows(meta.getTables(None, "public", "pare_t", None), "TABLE_NAME TABLE_TYPE"),
          [("parent", "TABLE")], "table pattern")
    check(rows(meta.getColumns(None, "public", "parent", "%"), "COLUMN_NAME TYPE_NAME NULLABLE"),
          [("a", "int4", "0"), ("b", "int4", "0"), ("c", "int4", "1"), ("s", "text", "1")],
          "columns")
    fields = "PK_NAME PKCOLUMN_NAME FK_NAME FKCOLUMN_NAME KEY_SEQ UPDATE_RULE DELETE_RULE"
    expected = [("parent_pk", "a", "child_fk", "u", "1", "0", "1"),
                ("parent_pk", "b", "child_fk", "v", "2", "0", "1")]
    check(rows(meta.getImportedKeys(None, "public", "child"), fields), expected, "imported keys")
    check(rows(meta.getExportedKeys(None, "public", "parent"), fields), expected, "exported keys")
    check(rows(meta.getCrossReference(None, "public", "parent", None, "public", "child"), fields),
          expected, "cross reference")
    for unique in (False, True):
        keys = rows(meta.getIndexInfo(None, "public", "parent", unique, False),
                    "INDEX_NAME ORDINAL_POSITION COLUMN_NAME ASC_OR_DESC FILTER_CONDITION")
        got = [(name, pos, col, order, pred.strip("()") if pred else None) for name, pos, col, order, pred in keys]
        want = [("only_positive", "1", "s", "A", "c > 0"), ("parent_pk", "1", "b", "A", None),
                ("parent_pk", "2", "a", "A", None)]
        if not unique:
            want.append(("folded", "1", "lower(s)", "A", None))
        check(got, want, "index keys and predicates")
    pattern = con.prepareStatement("SELECT 'a_b' OPERATOR(pg_catalog.~~) ?")
    try:
        for value, expected in [(r"a\_b", True), ("a%b", True), (r"a\%b", False)]:
            pattern.setString(1, value)
            result = pattern.executeQuery()
            try:
                check(result.next() and result.getBoolean(1), expected, "escaped pattern " + value)
            finally:
                result.close()
    finally:
        pattern.close()


def run(port, user):
    manager = jpype.JClass("java.sql.DriverManager")
    for mode in ("extended", "simple"):
        url = ("jdbc:postgresql://127.0.0.1:%d/postgres?sslmode=disable&preferQueryMode=%s&prepareThreshold=1"
               % (port, mode))
        for turn in range(2):
            con = manager.getConnection(url, user, "")
            try:
                ddl = migrate(con)
                check(len(ddl), 4 if mode == "extended" and not turn else 0, ("migration", mode, turn, ddl))
                verify(con)
                print("pgJDBC %s %s, pass %d, %d schema changes, metadata OK" %
                      (con.getMetaData().getDriverVersion(), mode, turn + 1, len(ddl)))
            finally:
                con.close()


def main(program, jar):
    with tempfile.TemporaryDirectory() as work, socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
        sock.close()
        server = subprocess.Popen([program, "--database", str(Path(work) / "db"), "--serve", "--host",
                                   "127.0.0.1", "--port", str(port), "--no-socket", "--auth", "trust"])
        try:
            deadline = time.monotonic() + 10
            while True:
                if server.poll() is not None:
                    raise RuntimeError("server exited during startup")
                try:
                    socket.create_connection(("127.0.0.1", port), timeout=0.2).close()
                    break
                except OSError:
                    if time.monotonic() >= deadline:
                        raise
                    time.sleep(0.05)
            jpype.startJVM(classpath=[str(Path(jar).resolve())], convertStrings=True)
            jpype.JClass("org.postgresql.Driver")
            run(port, "postgres")
        finally:
            server.terminate()
            try:
                server.wait(timeout=10)
            except subprocess.TimeoutExpired:
                server.kill()
                server.wait()
                raise


if __name__ == "__main__":
    main(*sys.argv[1:])
