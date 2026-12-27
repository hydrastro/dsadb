#!/usr/bin/env python3
"""BEGIN [NOT] ATOMIC ... END as a statement of its own.

A compound statement runs once, as a procedure without a name would: its
variables, loops and handlers work; its unqualified names resolve in the
session's schema; it is one statement, so a failure undoes all of it,
inside a transaction too. The shell keeps a block's semicolons, and a
CQL batch's until APPLY BATCH, while BEGIN alone still starts a
transaction.

Usage: blocks.py DSADB_MODULE.so DSADB_BINARY
"""
import importlib.util
import subprocess
import sys

CHECKS = [0]


def load(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def check(ok, what):
    CHECKS[0] += 1
    assert ok, what


def main():
    dsadb = load(sys.argv[1])
    binary = sys.argv[2]
    db = dsadb.connect()
    db.execute("CREATE SCHEMA s")
    db.execute("CREATE TABLE s.t (a INTEGER PRIMARY KEY, b TEXT)")
    db.execute("SET SCHEMA s")
    db.execute("BEGIN ATOMIC INSERT INTO t VALUES (1, 'x'); INSERT INTO t VALUES (2, 'y'); END")
    check(db.execute("SELECT a FROM s.t ORDER BY a") == [(1,), (2,)], "names in the session's schema")
    try:
        db.execute("BEGIN ATOMIC INSERT INTO t VALUES (3, 'x'); INSERT INTO t VALUES (2, 'dup'); END")
        check(False, "a duplicate key fails the block")
    except dsadb.Error as e:
        check("duplicate" in str(e), str(e))
    check(db.execute("SELECT count(*) FROM s.t") == [(2,)], "a failed block leaves nothing")
    db.execute("BEGIN NOT ATOMIC DECLARE n INTEGER DEFAULT 0; WHILE n < 3 DO SET n = n + 1; "
               "INSERT INTO t VALUES (10 + n, 'w'); END WHILE; END")
    check(db.execute("SELECT count(*) FROM s.t WHERE a > 10") == [(3,)], "a loop")
    db.execute("BEGIN ATOMIC DECLARE CONTINUE HANDLER FOR SQLSTATE '23505' BEGIN END; "
               "INSERT INTO t VALUES (1, 'again'); INSERT INTO t VALUES (20, 'after'); END")
    check(db.execute("SELECT b FROM s.t WHERE a IN (1, 20) ORDER BY a") == [("x",), ("after",)], "a handler")
    db.execute("BEGIN")
    db.execute("BEGIN ATOMIC INSERT INTO t VALUES (30, 'in'); END")
    check(db.execute("SELECT count(*) FROM s.t WHERE a = 30") == [(1,)], "inside a transaction")
    db.execute("ROLLBACK")
    check(db.execute("SELECT count(*) FROM s.t WHERE a = 30") == [(0,)], "rolled back with it")
    # Parameters: each ? its own, each $name one however often written;
    # markers in strings and comments are text.
    db.execute("BEGIN ATOMIC INSERT INTO t VALUES (?, ?); INSERT INTO t VALUES (? + 1, 'q'); END", (40, "p", 40))
    check(db.execute("SELECT a, b FROM s.t WHERE a >= 40 ORDER BY a") == [(40, "p"), (41, "q")], "? markers")
    db.execute("BEGIN ATOMIC INSERT INTO t VALUES ($k, $v); INSERT INTO t VALUES ($k + 1, $v || '!'); END",
               {"k": 50, "v": "n"})
    check(db.execute("SELECT a, b FROM s.t WHERE a >= 50 ORDER BY a") == [(50, "n"), (51, "n!")], "$name markers")
    db.execute("BEGIN ATOMIC INSERT INTO t VALUES (60, $$a ? and $x$$); INSERT INTO t VALUES (61, $q$? $y$q$); "
               "INSERT INTO t VALUES (62, E'it\\'s ? $z'); /* ? $w */ INSERT INTO t VALUES (?, '?'); -- ? $u\nEND",
               (63,))
    check(db.execute("SELECT b FROM s.t WHERE a >= 60 ORDER BY a") == [("a ? and $x",), ("? $y",), ("it's ? $z",),
                                                                        ("?",)], "markers in strings and comments")
    db.execute("BEGIN ATOMIC CREATE TABLE u (x INTEGER); COMMENT ON TABLE u IS 'made in a block'; END")
    check(db.execute("SELECT count(*) FROM information_schema.tables WHERE table_name = 'u'") == [(1,)], "DDL")
    for bad, fragment in (("BEGIN ATOMIC INSERT INTO t VALUES (1; END", "expected"),
                          ("BEGIN ATOMIC SELECT 1; END", "INTO"),
                          ("BEGIN ATOMIC COMMIT; END", "transactions")):
        try:
            db.execute(bad)
            check(False, bad)
        except dsadb.Error as e:
            check(fragment in str(e), (bad, str(e)))
    # BEGIN alone, and with its modes, still starts a transaction.
    for begin in ("BEGIN", "BEGIN TRANSACTION", "BEGIN WORK", "BEGIN NOT DEFERRABLE", "BEGIN ISOLATION LEVEL "
                  "SERIALIZABLE"):
        db.execute(begin)
        db.execute("COMMIT")
        CHECKS[0] += 1
    db.close()
    # The shell: a block's semicolons and a CQL batch's stay in one statement.
    script = "\n".join([
        "CREATE TABLE t (a INTEGER PRIMARY KEY);",
        "BEGIN ATOMIC",
        "  INSERT INTO t VALUES (1);",
        "  INSERT INTO t VALUES (2);",
        "END;",
        "BEGIN NOT ATOMIC INSERT INTO t VALUES (3); END;",
        "BEGIN;",
        "INSERT INTO t VALUES (4);",
        "COMMIT;",
        "SET language = cql;",
        "CREATE TABLE c (k int PRIMARY KEY, v int);",
        "BEGIN BATCH",
        "  INSERT INTO c (k, v) VALUES (1, 1);",
        "  UPDATE c SET v = 2 WHERE k = 1;",
        "  INSERT INTO c (k, v) VALUES (2, 5)",
        "APPLY BATCH;",
        "BEGIN UNLOGGED BATCH INSERT INTO c (k, v) VALUES (3, 9); APPLY BATCH;",
        "SELECT k, v FROM c;",
        "SET language = sql;",
        "SELECT count(*) FROM t;",
    ])
    out = subprocess.run([binary, "-X", "-q", "-A", "-t"], input=script, capture_output=True, text=True,
                         timeout=60)
    check(out.returncode == 0 and not out.stderr, ("the shell", out.returncode, out.stderr))
    lines = [line for line in out.stdout.splitlines() if line.strip()]
    check(lines[-4:] == ["1|2", "2|5", "3|9", "4"], ("the shell's results", lines))
    print("blocks: %d checks passed" % CHECKS[0])


if __name__ == "__main__":
    main()
