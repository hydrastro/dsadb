#!/usr/bin/env python3
"""A system-versioned table's indexes, copied onto its history.

CREATE INDEX i ON t makes "i$history" on t$history (never unique) and
DROP INDEX i drops it. Two versioned tables take the same random
writes; one has indexes (btree, hash, unique, several columns), the
other none. Reads by key FOR SYSTEM_TIME AS OF, ALL and FROM ... TO, and
keyed joins into the history, must agree between them. The copies
outlive a reopened live directory and come back from a dump; dropping
the index drops its copy (making one by hand by that name then works).

Usage: history_index.py DSADB_MODULE.so [ROUNDS]
"""
import importlib.util
import os
import random
import sys
import tempfile
import time

CHECKS = [0]


def load(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def check(got, want, what):
    CHECKS[0] += 1
    assert got == want, (what, got if not isinstance(got, list) else got[:4], want if not isinstance(want, list) else want[:4])


TABLE = """CREATE TABLE %s (id INTEGER PRIMARY KEY, k INTEGER, name TEXT,
    s TIMESTAMP(6) GENERATED ALWAYS AS ROW START, e TIMESTAMP(6) GENERATED ALWAYS AS ROW END,
    PERIOD FOR SYSTEM_TIME (s, e)) WITH SYSTEM VERSIONING"""

INDEXES = ("CREATE INDEX vk ON v (k)", "CREATE INDEX vkn ON v USING hash (k, name)",
           "CREATE UNIQUE INDEX vn ON v (name)")


def has_copy(db, name):
    try:
        db.execute('CREATE INDEX "%s$history" ON "v$history" (k)' % name)
    except Exception as e:  # noqa: BLE001
        return "exists" in str(e)
    db.execute('DROP INDEX "%s$history"' % name)
    return False


def rows(db, sql, params=()):
    return sorted(tuple(r) for r in db.execute(sql, params))


def main():
    dsadb = load(sys.argv[1])
    rounds = int(sys.argv[2]) if len(sys.argv) > 2 else 3
    with tempfile.TemporaryDirectory() as work:
        for seed in range(rounds):
            rng = random.Random(seed)
            live = os.path.join(work, "l%d" % seed)
            db = dsadb.connect(live=live)
            db.execute(TABLE % "v")
            db.execute(TABLE % "w")
            db.execute("CREATE TABLE probe (id INTEGER PRIMARY KEY, k INTEGER)")
            for stmt in INDEXES:
                db.execute(stmt)
            for name in ("vk", "vkn", "vn"):
                check(has_copy(db, name), True, ("copy made", name))
            moments = []
            nxt = 0
            for step in range(400):
                k = rng.random()
                if k < 0.4:
                    nxt += 1
                    args = (nxt, rng.randint(0, 30), "n%d" % nxt)
                    for t in ("v", "w"):
                        db.execute("INSERT INTO %s (id, k, name) VALUES (?, ?, ?)" % t, args)
                elif k < 0.8 and nxt:
                    args = (rng.randint(0, 30), rng.randint(1, nxt))
                    for t in ("v", "w"):
                        db.execute("UPDATE %s SET k = ? WHERE id = ?" % t, args)
                elif nxt:
                    args = (rng.randint(1, nxt),)
                    for t in ("v", "w"):
                        db.execute("DELETE FROM %s WHERE id = ?" % t, args)
                if step % 40 == 0:
                    time.sleep(0.002)
                    moments.append(db.execute("SELECT CURRENT_TIMESTAMP(6)")[0][0])
                    time.sleep(0.002)
            for i in range(10):
                db.execute("INSERT INTO probe VALUES (?, ?)", (i, rng.randint(0, 30)))
            for _ in range(60):
                key = rng.randint(0, 30)
                at = rng.choice(moments)
                lo, hi = sorted(rng.sample(moments, 2))
                for sql, params in (
                        ("SELECT id, k, name FROM %s FOR SYSTEM_TIME AS OF CAST(? AS TIMESTAMP(6)) WHERE k = ?",
                         (at, key)),
                        ("SELECT id, k, name FROM %s FOR SYSTEM_TIME ALL WHERE k = ?", (key,)),
                        ("SELECT id, k FROM %s FOR SYSTEM_TIME FROM CAST(? AS TIMESTAMP(6)) TO CAST(? AS TIMESTAMP(6)) "
                         "WHERE k = ?", (lo, hi, key)),
                        ("SELECT p.id, x.id FROM probe p JOIN %s FOR SYSTEM_TIME AS OF CAST(? AS TIMESTAMP(6)) x "
                         "ON x.k = p.k", (at,))):
                    want = rows(db, sql % "w", params)
                    for probe in (1, 6400, 1 << 30):
                        # Keyed joins always, by cost, never: the same rows.
                        db.execute("SET cost_probe = %d" % probe)
                        check(rows(db, sql % "v", params), want, (sql, probe))
                    db.execute("RESET cost_probe")
            db.close()
            db = dsadb.connect(live=live)
            for name in ("vk", "vkn", "vn"):
                check(has_copy(db, name), True, ("copy kept", name))
            text = db.dump()
            restored = dsadb.connect()
            for stmt in [s for s in text.split(";\n") if s.strip()]:
                restored.execute(stmt)
            for name in ("vk", "vkn", "vn"):
                check(has_copy(restored, name), True, ("copy restored", name))
            restored.close()
            db.execute("DROP INDEX vk")
            check(has_copy(db, "vk"), False, "copy dropped")
            db.close()
    print("history indexes: %d checks passed" % CHECKS[0])


if __name__ == "__main__":
    main()
