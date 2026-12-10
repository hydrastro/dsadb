#!/usr/bin/env python3
"""Secondary indexes and UNIQUE lookups against sqlite3.

Each round creates a table with plain, composite and UNIQUE indexes and
runs random writes on both engines: single and multi-row INSERT, INSERT
... SELECT, upserts, UPDATEs that move indexed keys, DELETEs, TRUNCATE,
VACUUM, DROP COLUMN of an unindexed column, CREATE/DROP INDEX, all in
random transactions that end in COMMIT or ROLLBACK. After every statement
both engines must agree on success and rows, equality queries that this
engine answers through an index must match SQLite's, and the integrity
check (which verifies every index chain and UNIQUE map) must pass."""
import ctypes as C
import random
import sqlite3
import sys

from windows import Engine

INDEXES = ["CREATE INDEX ia ON t (a)", "CREATE INDEX iab ON t (b, a)", "CREATE INDEX ic ON t (c)",
           "CREATE UNIQUE INDEX ud ON t (d)"]


def index_name(sql):
    words = sql.split()
    return words[words.index("INDEX") + 1]


def value(rng, high=6, null=0.15):
    return "NULL" if rng.random() < null else str(rng.randint(0, high))


def text(rng):
    return "NULL" if rng.random() < 0.1 else "'%s'" % rng.choice(["x", "y", "z", "xx", "y "])


def statement(rng, state):
    k = rng.randint(1, 40)
    cols = state["columns"]
    roll = rng.random()
    if roll < 0.25:
        rows = []
        for _ in range(rng.randint(1, 4)):
            row = {"id": str(rng.randint(1, 40)), "a": value(rng), "b": text(rng), "c": value(rng, 3),
                   "d": value(rng, 60, 0.3), "e": value(rng)}
            rows.append("(%s)" % ", ".join(row[c] for c in cols))
        return "INSERT INTO t VALUES %s" % ", ".join(rows)
    if roll < 0.32:
        return "INSERT INTO t (%s) SELECT id + %d, %s FROM t WHERE a = %d" % (
            ", ".join(cols), rng.choice([40, 80, 120]), ", ".join(c if c != "d" else "NULL" for c in cols[1:]),
            rng.randint(0, 6))
    if roll < 0.40:
        return "INSERT INTO t (id, a, d) VALUES (%d, %s, %s) ON CONFLICT (id) DO UPDATE SET a = excluded.a, d = excluded.d" % (
            k, value(rng), value(rng, 60, 0.3))
    if roll < 0.55:
        target = rng.choice([c for c in cols if c != "id"])
        new = text(rng) if target == "b" else value(rng, 60 if target == "d" else 6)
        where = rng.choice(["id = %d" % k, "a = %s" % value(rng, null=0), "c = %s" % value(rng, 3, 0),
                            "id > %d" % k])
        return "UPDATE t SET %s = %s WHERE %s" % (target, new, where)
    if roll < 0.62:
        return "UPDATE t SET id = id + 100 WHERE id = %d" % k
    if roll < 0.72:
        return "DELETE FROM t WHERE %s" % rng.choice(["id = %d" % k, "a = %d" % rng.randint(0, 6),
                                                    "b = %s" % text(rng), "c = %d" % rng.randint(0, 3)])
    if roll < 0.74:
        return "TRUNCATE t"
    if roll < 0.77:
        return "VACUUM"
    if roll < 0.79 and "e" in cols:
        return "ALTER TABLE t DROP COLUMN e"
    if roll < 0.85:
        sql = rng.choice(INDEXES)
        return sql if index_name(sql) not in state["indexes"] else "DROP INDEX %s" % index_name(sql)
    return None


def queries(rng):
    out = []
    for _ in range(4):
        out.append(rng.choice([
            "SELECT id FROM t WHERE a = %d ORDER BY id" % rng.randint(0, 6),
            "SELECT id, a FROM t WHERE b = %s AND a = %d ORDER BY id" % (text(rng), rng.randint(0, 6)),
            "SELECT COUNT(*) FROM t WHERE c = %d" % rng.randint(0, 3),
            "SELECT id, d FROM t WHERE d = %d ORDER BY id" % rng.randint(0, 60),
            "SELECT id FROM t WHERE a = %d AND c = %d ORDER BY id" % (rng.randint(0, 6), rng.randint(0, 3)),
            "SELECT id FROM t WHERE a = CAST(%d AS BIGINT) ORDER BY id" % rng.randint(0, 6),
        ]))
    return out


def main(path):
    rng = random.Random(20261213)
    engine = Engine(path)
    engine.lib.db_integrity_check.argtypes = [C.c_void_p]
    engine.lib.db_integrity_check.restype = C.c_int
    applied = rejected = probes = indexed = 0
    for round_ in range(80):
        oracle = sqlite3.connect(":memory:", isolation_level=None)
        engine.run("DROP TABLE IF EXISTS t")
        create = "CREATE TABLE t(id INTEGER PRIMARY KEY, a INTEGER, b TEXT, c INTEGER, d INTEGER, e INTEGER)"
        assert engine.run(create) == []
        oracle.execute(create)
        state = {"columns": ["id", "a", "b", "c", "d", "e"], "indexes": set()}
        for sql in rng.sample(INDEXES, rng.randint(1, len(INDEXES))):
            assert engine.run(sql) == [], sql
            oracle.execute(sql)
            state["indexes"].add(index_name(sql))
        transaction = False
        for _ in range(60):
            if not transaction and rng.random() < 0.1:
                engine.run("BEGIN"); oracle.execute("BEGIN")
                transaction = True
                saved = (list(state["columns"]), set(state["indexes"]))
            elif transaction and rng.random() < 0.1:
                end = rng.choice(["COMMIT", "ROLLBACK"])
                engine.run(end); oracle.execute(end)
                transaction = False
                if end == "ROLLBACK":
                    state["columns"], state["indexes"] = saved
            sql = statement(rng, state)
            if sql is None:
                continue
            if transaction and (sql == "VACUUM" or sql.startswith("ALTER")):
                continue
            mirror = "DELETE FROM t" if sql == "TRUNCATE t" else sql
            if sql == "VACUUM":
                mirror = None
            try:
                if mirror:
                    oracle.execute(mirror)
                ok = True
            except sqlite3.IntegrityError:
                ok = False
            result = engine.run(sql)
            failed = isinstance(result, tuple)
            assert failed != ok, (round_, sql, result)
            if failed:
                rejected += 1
            else:
                applied += 1
                if sql.startswith("CREATE"):
                    state["indexes"].add(index_name(sql))
                elif sql.startswith("DROP INDEX"):
                    state["indexes"].discard(sql.split()[-1])
                elif sql.startswith("ALTER TABLE"):
                    state["columns"].remove("e")
            cols = ", ".join(state["columns"])
            mine = engine.run("SELECT %s FROM t ORDER BY id" % cols)
            theirs = oracle.execute("SELECT %s FROM t ORDER BY id" % cols).fetchall()
            assert mine == theirs, (round_, sql, mine, theirs)
            assert engine.lib.db_integrity_check(engine.db) == 0, (round_, sql, engine.error())
            for q in queries(rng):
                plan = engine.run("EXPLAIN " + q)[0][0]
                indexed += "SEARCH USING" in plan
                probes += 1
                assert engine.run(q) == oracle.execute(q).fetchall(), (round_, sql, q, plan)
        if transaction:
            engine.run("ROLLBACK"); oracle.execute("ROLLBACK")
        oracle.close()
    print("index checks passed: %d writes applied, %d rejected, %d queries (%d through an index)"
          % (applied, rejected, probes, indexed))


if __name__ == "__main__":
    main(sys.argv[1])
