#!/usr/bin/env python3
"""Rows that pass between a statement's own queries keep their values.

INSERT ... SELECT, CREATE TABLE ... AS, MERGE's source, set operations,
derived tables, recursive queries, routines' queries and triggers' read
their inner queries' rows as values (DB_RAW_VALUES), not as text that
is read again. Random tables of every type, NULLs and unconstrained
NUMERIC's own scales included, go through each of them and must come
out as the table holds them.

    python3 tests/internal_values.py MODULE [SEEDS]
"""
import importlib.util
import os
import random
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from arrow import TYPES  # noqa: E402

EXTRA = {
    "NUMERIC": (lambda rng: rng.choice(["1.5", "-0.000123", "12345678901234567890.12", "7", "0.10"]),
                lambda v: v, None),
    "pg_catalog.interval": (lambda rng: rng.choice(["1 year 2 mons 3 days 04:05:06.5", "-1 mons", "00:00:00.000001",
                                                    "2 days -01:00:00"]),
                            lambda v: "CAST('%s' AS pg_catalog.interval)" % v, None),
    "TIME WITH TIME ZONE": (lambda rng: rng.choice(["12:30:00+02:00", "00:00:00.5-05:30", "23:59:59.999999+00:00"]),
                            lambda v: "TIME WITH TIME ZONE '%s'" % v, None),
}


def load_module(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def same(got, want, what):
    if sorted(map(repr, got)) != sorted(map(repr, want)):
        raise AssertionError("%s: got %r, want %r" % (what, got[:5], want[:5]))


def main():
    dsadb = load_module(sys.argv[1])
    seeds = int(sys.argv[2]) if len(sys.argv) > 2 else 8
    kinds_all = dict(TYPES)
    kinds_all.update(EXTRA)
    checks = 0
    for seed in range(1, seeds + 1):
        rng = random.Random(seed)
        kinds = rng.sample(sorted(kinds_all), rng.randint(3, len(kinds_all)))
        columns = ", ".join('"c%d" %s' % (i, kind) for i, kind in enumerate(kinds))
        names = ", ".join('"c%d"' % i for i in range(len(kinds)))
        db = dsadb.connect()
        try:
            db.execute("CREATE TABLE t (k INTEGER PRIMARY KEY, %s)" % columns)
            for k in range(rng.randint(1, 120)):
                values = [("NULL" if rng.random() < 0.2 else kinds_all[kind][1](kinds_all[kind][0](rng)))
                          for kind in kinds]
                db.execute("INSERT INTO t VALUES (%d, %s)" % (k, ", ".join(values)))
            want = db.execute("SELECT * FROM t")
            db.execute("CREATE TABLE c (k INTEGER PRIMARY KEY, %s)" % columns)
            db.execute("INSERT INTO c SELECT * FROM t")
            same(db.execute("SELECT * FROM c"), want, "INSERT ... SELECT")
            db.execute("CREATE TABLE a AS SELECT * FROM t")
            same(db.execute("SELECT * FROM a"), want, "CREATE TABLE AS")
            same(db.execute("SELECT * FROM t UNION SELECT * FROM c"), want, "UNION")
            same(db.execute("SELECT * FROM t INTERSECT SELECT * FROM c"), want, "INTERSECT")
            same(db.execute("SELECT * FROM t UNION ALL SELECT * FROM c"), want + want, "UNION ALL")
            same(db.execute("WITH m AS MATERIALIZED (SELECT * FROM t) SELECT * FROM m"), want, "a CTE")
            same(db.execute("SELECT * FROM (SELECT * FROM t ORDER BY k LIMIT 1000) d"), want, "a derived table")
            same(db.execute("WITH RECURSIVE r AS (SELECT * FROM t UNION SELECT * FROM r) SELECT * FROM r"), want,
                 "a recursive query")
            db.execute("DELETE FROM c")
            db.execute("MERGE INTO c USING (SELECT * FROM t) AS s ON c.k = s.k "
                       "WHEN NOT MATCHED THEN INSERT VALUES (s.k, %s)" % ", ".join("s." + n for n in names.split(", ")))
            same(db.execute("SELECT * FROM c"), want, "MERGE")
            # A routine's cursor and a trigger's query read each value back.
            first = '"c0"'
            db.execute("CREATE TABLE r (k INTEGER, v %s)" % kinds[0])
            db.execute("CREATE PROCEDURE p() BEGIN DECLARE x %s; FOR row AS SELECT k AS kk, %s AS vv FROM t DO "
                       "SET x = row.vv; INSERT INTO r VALUES (row.kk, x); END FOR; END" % (kinds[0], first))
            db.execute("CALL p()")
            same(db.execute("SELECT * FROM r"), db.execute("SELECT k, %s FROM t" % first), "a routine's loop")
            db.execute("CREATE TABLE g (k INTEGER, v %s)" % kinds[0])
            db.execute("CREATE TRIGGER tg AFTER INSERT ON g FOR EACH ROW UPDATE g SET v = "
                       "(SELECT %s FROM t WHERE t.k = new.k) WHERE g.k = new.k" % first)
            db.execute("INSERT INTO g (k) SELECT k FROM t")
            same(db.execute("SELECT * FROM g"), db.execute("SELECT k, %s FROM t" % first), "a trigger's query")
            checks += 12
        except Exception:
            print("seed %d (%s) failed" % (seed, ", ".join(kinds)))
            raise
        finally:
            db.close()
    print("internal values: %d checks passed" % checks)


if __name__ == "__main__":
    main()
