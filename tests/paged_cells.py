#!/usr/bin/env python3
"""Every kind of cell decoded from a snapshot's pages, as stored.

A row's simple cells (absent ones, INTEGER, SMALLINT, BOOLEAN and DOUBLE
values, and any cell a query does not read) are taken where they lie in
their page; the others, and a cell past the page's end, from the stream.
Random tables of INTEGER, SMALLINT, BIGINT, DOUBLE PRECISION, BOOLEAN,
TEXT, VARCHAR, BYTEA, DECIMAL, DATE, TIMESTAMP and INTERVAL columns,
NULLs among them and texts long enough to cross pages, are saved as an
indexed snapshot and an ordinary one; random column lists and
aggregates read through the paged reader and the reloaded database must
be the original's.

Usage: paged_cells.py DSADB_MODULE.so [ROUNDS]
"""
import importlib.util
import os
import random
import shutil
import sys
import tempfile


def load(path, name="dsadb"):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


KINDS = ["INTEGER", "SMALLINT", "BIGINT", "DOUBLE PRECISION", "BOOLEAN", "TEXT", "VARCHAR(40)", "BYTEA",
         "DECIMAL(9,2)", "DATE", "TIMESTAMP", "INTERVAL"]


def value(rng, kind, not_null):
    if not not_null and rng.random() < 0.2:
        return "NULL"
    if kind == "INTEGER":
        return str(rng.choice([0, 1, -1, 2147483647, -2147483648, rng.randint(-10 ** 9, 10 ** 9)]))
    if kind == "SMALLINT":
        return str(rng.choice([0, -1, 32767, -32768, rng.randint(-30000, 30000)]))
    if kind == "BIGINT":
        return str(rng.choice([0, -1, 9223372036854775807, -9223372036854775807, rng.randint(-10 ** 15, 10 ** 15)]))
    if kind == "DOUBLE PRECISION":
        return repr(rng.choice([0.0, -0.5, 1e300, -2.25, rng.uniform(-1e6, 1e6)]))
    if kind == "BOOLEAN":
        return rng.choice(["TRUE", "FALSE"])
    if kind in ("TEXT", "VARCHAR(40)"):
        n = rng.choice([0, 1, 5, 30]) if kind != "TEXT" or rng.random() < 0.8 else rng.choice([900, 5000, 12000])
        n = min(n, 40) if kind == "VARCHAR(40)" else n
        return "'%s'" % "".join(rng.choice("abcxyz é") for _ in range(n)).replace("'", "''")
    if kind == "BYTEA":
        return "X'%s'" % "".join(rng.choice("0123456789abcdef") for _ in range(2 * rng.choice([0, 3, 40, 3000])))
    if kind == "DECIMAL(9,2)":
        return "%d.%02d" % (rng.randint(-9999999, 9999999), rng.randint(0, 99))
    if kind == "DATE":
        return "DATE '%04d-%02d-%02d'" % (rng.randint(1, 9999), rng.randint(1, 12), rng.randint(1, 28))
    if kind == "TIMESTAMP":
        return "TIMESTAMP '%04d-%02d-%02d %02d:%02d:%02d'" % (rng.randint(1900, 2100), rng.randint(1, 12),
                                                            rng.randint(1, 28), rng.randint(0, 23),
                                                            rng.randint(0, 59), rng.randint(0, 59))
    return "INTERVAL '%d days %d hours'" % (rng.randint(-400, 400), rng.randint(0, 23))


def main():
    dsadb = load(sys.argv[1])
    rounds = int(sys.argv[2]) if len(sys.argv) > 2 else 12
    work = tempfile.mkdtemp(prefix="dsadb-paged-cells-")
    checks = 0
    try:
        for r in range(rounds):
            rng = random.Random(7300 + r)
            kinds = [rng.choice(KINDS) for _ in range(rng.randint(1, 9))]
            not_null = [rng.random() < 0.25 for _ in kinds]
            columns = ["c%d %s%s" % (i, k, " NOT NULL" if nn else "") for i, (k, nn) in enumerate(zip(kinds, not_null))]
            db = dsadb.connect(memory_limit=1 << 28)
            db.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, %s)" % ", ".join(columns))
            n = rng.choice([50, 400, 1500])
            step, start = rng.choice([1, 3]), rng.randint(-50, 50)
            for i in range(n):
                db.execute("INSERT INTO t VALUES (%d, %s)" % (start + i * step,
                                                             ", ".join(value(rng, k, nn)
                                                                       for k, nn in zip(kinds, not_null))))
            if rng.random() < 0.3:
                db.execute("DELETE FROM t WHERE id % 7 = 3")
            indexed = os.path.join(work, "t%d.dsix" % r)
            plain = os.path.join(work, "t%d.dsdb" % r)
            db.save_indexed(indexed)
            db.save(plain)
            readers = [("indexed", dsadb.connect(snapshot=indexed)), ("reloaded", dsadb.connect(load=plain)),
                       ("indexed reloaded", dsadb.connect(load=indexed))]
            names = ["c%d" % i for i in range(len(kinds))]
            queries = ["SELECT * FROM t ORDER BY id", "SELECT count(*) FROM t"]
            for _ in range(12):
                pick = rng.sample(names, rng.randint(1, len(names)))
                queries.append("SELECT id, %s FROM t ORDER BY id" % ", ".join(pick))
                numeric = [c for c, k in zip(names, kinds)
                           if k in ("INTEGER", "SMALLINT", "BIGINT", "DOUBLE PRECISION")]
                if numeric:
                    c = rng.choice(numeric)
                    queries.append("SELECT count(%s), min(%s), max(%s) FROM t" % (c, c, c))
                    queries.append("SELECT id FROM t WHERE %s > 0 ORDER BY id" % c)
            for sql in queries:
                want = db.execute(sql)
                for name, reader in readers:
                    got = reader.execute(sql)
                    assert got == want, (r, name, sql, kinds, got[:3], want[:3])
                    checks += 1
            for _, reader in readers:
                reader.close()
            db.close()
    finally:
        shutil.rmtree(work, ignore_errors=True)
    print("paged cells: %d results compared over %d rounds" % (checks, rounds))


if __name__ == "__main__":
    main()
