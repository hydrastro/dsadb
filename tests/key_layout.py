#!/usr/bin/env python3
"""Key layouts: a table's partition key and clustering order (key_layout.c).

CREATE TABLE ... WITH (partition_key = '(...)', clustering_order = '(...)')
records which first primary key columns form the partition key and which
clustering columns descend, IF NOT EXISTS too when it makes the table. SHOW CREATE TABLE (and dumps) write it back,
and what it writes creates the same layout again. The layout follows
RENAME of the table and of its columns, goes with DROP, survives a live
reopen, and is CQL's view of a table made in SQL. Names out of order,
unknown names, a table without a primary key, and changes after CREATE
are refused.

Usage: key_layout.py DSADB_MODULE.so
"""
import importlib.util
import os
import shutil
import sys
import tempfile

CHECKS = [0]


def load(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def check(ok, what):
    CHECKS[0] += 1
    assert ok, what


def ddl(db, name):
    return db.execute("SHOW CREATE TABLE " + name)[0][1]


def fails(db, dsadb, sql, fragment):
    try:
        db.execute(sql)
    except dsadb.Error as e:
        check(fragment in str(e), (sql, str(e)))
        return
    check(False, ("accepted", sql))


def main():
    dsadb = load(sys.argv[1])
    directory = tempfile.mkdtemp(prefix="dsadb-layout-")
    try:
        live = os.path.join(directory, "db")
        db = dsadb.connect(live=live)
        db.execute("CREATE TABLE r (sensor INTEGER, day DATE, at TIMESTAMP, v DOUBLE PRECISION, "
                   "PRIMARY KEY (sensor, day, at)) WITH (partition_key = '(sensor, day)', clustering_order = "
                   "'(at DESC)')")
        text = ddl(db, "r")
        check(text.endswith("WITH (partition_key = '(sensor, day)', clustering_order = '(at DESC)')"), text)
        db.execute('CREATE TABLE "Mixed" ("A b" INTEGER, c TEXT, d INTEGER, PRIMARY KEY ("A b", c, d)) '
                   "WITH (storage = row, partition_key = '\"A b\"', clustering_order = 'c, d desc')")
        text = ddl(db, '"Mixed"')
        check(text.endswith("WITH (storage = row, partition_key = '(\"A b\")', clustering_order = "
                            "'(c ASC, d DESC)')"), text)
        # IF NOT EXISTS: a table it makes has its layout and storage; one that
        # is there keeps its own.
        db.execute("CREATE TABLE IF NOT EXISTS made (a INTEGER, b INTEGER, PRIMARY KEY (a, b)) "
                   "WITH (storage = column, clustering_order = '(b DESC)')")
        check(ddl(db, "made").endswith("WITH (storage = column, partition_key = '(a)', clustering_order = "
                                       "'(b DESC)')"), ("IF NOT EXISTS keeps the layout", ddl(db, "made")))
        db.execute("CREATE TABLE IF NOT EXISTS made (a INTEGER, b INTEGER, PRIMARY KEY (a, b)) "
                   "WITH (clustering_order = '(b ASC)')")
        check(ddl(db, "made").endswith("clustering_order = '(b DESC)')"), ("one that is there", ddl(db, "made")))
        db.execute("CREATE TABLE plain (a INTEGER, b INTEGER, PRIMARY KEY (a, b))")
        check(ddl(db, "plain").endswith(")") and "WITH" not in ddl(db, "plain"), ddl(db, "plain"))
        db.execute("CREATE TABLE asc_only (a INTEGER, b INTEGER, PRIMARY KEY (a, b)) WITH (clustering_order = 'b')")
        check("WITH" not in ddl(db, "asc_only"), ("the default layout writes nothing", ddl(db, "asc_only")))
        # What SHOW CREATE TABLE writes makes the same table again.
        other = dsadb.connect()
        for name in ("r", '"Mixed"'):
            other.execute(ddl(db, name))
            check(ddl(other, name) == ddl(db, name), ("again", name))
        other.close()
        fails(db, dsadb, "CREATE TABLE x (a INTEGER, b INTEGER, PRIMARY KEY (a, b)) WITH (partition_key = '(b)')",
              "in their order")
        fails(db, dsadb, "CREATE TABLE x (a INTEGER, b INTEGER, PRIMARY KEY (a, b)) WITH (partition_key = '(a, b, a)')",
              "more columns")
        fails(db, dsadb, "CREATE TABLE x (a INTEGER, b INTEGER, PRIMARY KEY (a, b)) WITH (clustering_order = 'z')",
              "in their order")
        fails(db, dsadb, "CREATE TABLE x (a INTEGER, b INTEGER) WITH (partition_key = '(a)')", "needs a primary key")
        fails(db, dsadb, "CREATE TABLE x (a INTEGER, b INTEGER, PRIMARY KEY (a, b)) WITH (partition_key = 7)",
              "as a string")
        fails(db, dsadb, "ALTER TABLE r SET (clustering_order = '(at ASC)')", "when it is created")
        check(db.execute("SELECT count(*) FROM information_schema.tables WHERE table_name = 'x'") == [(0,)],
              "a refused layout leaves no table")
        # RENAME and DROP: the layout follows its table.
        db.execute("ALTER TABLE r RENAME TO readings")
        db.execute("ALTER TABLE readings RENAME COLUMN at TO taken")
        check(ddl(db, "readings").endswith("WITH (partition_key = '(sensor, day)', clustering_order = "
                                           "'(taken DESC)')"), ddl(db, "readings"))
        db.execute("CREATE TABLE gone (a INTEGER, b INTEGER, PRIMARY KEY (a, b)) WITH (clustering_order = 'b DESC')")
        db.execute("DROP TABLE gone")
        db.execute("CREATE TABLE gone (a INTEGER, b INTEGER, PRIMARY KEY (a, b))")
        check("WITH" not in ddl(db, "gone"), ("a new table of a dropped name has its own layout", ddl(db, "gone")))
        db.execute("INSERT INTO readings VALUES (1, DATE '2026-12-19', TIMESTAMP '2026-12-19 10:00:00', 1.5), "
                   "(1, DATE '2026-12-19', TIMESTAMP '2026-12-19 11:00:00', 2.5)")
        db.close()
        # Reopened, and read by CQL: its partition key and order are the layout's.
        db = dsadb.connect(live=live)
        check(ddl(db, "readings").endswith("clustering_order = '(taken DESC)')"), ("reopened", ddl(db, "readings")))
        db.execute("SET language = cql")
        got = db.execute("SELECT taken, v FROM readings WHERE sensor = 1 AND day = '2026-12-19'")
        check([v for _, v in got] == [2.5, 1.5], ("CQL reads the layout", got))
        try:
            db.execute("SELECT * FROM readings WHERE sensor = 1")
            check(False, "a partial partition key filters")
        except dsadb.Error as e:
            check("ALLOW FILTERING" in str(e), str(e))
        db.close()
    finally:
        shutil.rmtree(directory, ignore_errors=True)
    print("key layouts: %d checks passed" % CHECKS[0])


if __name__ == "__main__":
    main()
