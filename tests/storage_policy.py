#!/usr/bin/env python3
"""Storage policies and the column mirror's catch-up.

Policies: WITH (storage = ...), USING heap | columnar, ALTER TABLE SET /
RESET (storage), SET ACCESS METHOD; the policy shows in dsadb_storage and
SHOW CREATE TABLE, survives a reopened live directory, a snapshot and a
dump, follows RENAME, goes with DROP, and IF NOT EXISTS leaves it alone.
row builds no mirror; column keeps one whatever the writes; under auto
the build is a cost choice (cost_column_build).

Catch-up: a mirror reads only the appended rows when every write since
its build was a pure append. Random rounds mix appends (one row, many,
INSERT ... SELECT, the fast path) with what must not pass for one:
upserts and REPLACE INTO in the same INSERT, triggers on the same table
that update or delete during an INSERT, updates, deletes, rollbacks of
inserts, savepoints. Every aggregate runs with columnar_scans on and
off; the counters show that catch-ups happened.

Usage: storage_policy.py DSADB_MODULE.so DSADB_SHELL [ROUNDS]
"""
import importlib.util
import os
import random
import subprocess
import sys
import tempfile

CHECKS = [0]
CONTEXT = {}


def load(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def check(got, want, what):
    CHECKS[0] += 1
    assert got == want, (CONTEXT, what, got, want)


def both(db, sql, params=()):
    db.execute("SET columnar_scans = on")
    on = db.execute(sql, params)
    db.execute("SET columnar_scans = off")
    off = db.execute(sql, params)
    db.execute("SET columnar_scans = on")
    check(on, off, sql)
    return on


def storage(db, name):
    rows = db.execute("SELECT storage FROM dsadb_storage WHERE relname = ?", (name,))
    return rows[0][0] if rows else None


def counters(db, name):
    return db.execute("SELECT mirror_builds, mirror_catch_ups FROM dsadb_storage WHERE relname = ?", (name,))[0]


def failing(db, sql, fragment):
    try:
        db.execute(sql)
    except Exception as e:  # noqa: BLE001
        check(fragment in str(e), True, (sql, str(e)))
        return
    raise AssertionError(("no error", sql))


def policies(dsadb, shell, work):
    path = os.path.join(work, "live")
    db = dsadb.connect(live=path)
    db.execute("CREATE TABLE c (id INTEGER PRIMARY KEY, v INTEGER) WITH (fillfactor = 70, storage = column)")
    db.execute("CREATE TABLE h (id INTEGER PRIMARY KEY, v INTEGER) USING heap")
    db.execute("CREATE TABLE u (id INTEGER PRIMARY KEY, v INTEGER) USING columnar")
    db.execute("CREATE TABLE d (id INTEGER PRIMARY KEY, v INTEGER) WITH (storage = 'Auto')")
    db.execute("CREATE TABLE p (id INTEGER PRIMARY KEY, v INTEGER)")
    for name, want in (("c", "column"), ("h", "row"), ("u", "column"), ("d", "auto"), ("p", "auto")):
        check(storage(db, name), want, name)
    failing(db, "CREATE TABLE bad (x INTEGER) WITH (storage = sideways)", "storage policy")
    failing(db, "ALTER TABLE p SET (storage = 1)", "storage policy")
    failing(db, "ALTER TABLE nothing SET (storage = row)", "unknown table")
    db.execute("ALTER TABLE p SET (storage = row, autovacuum_enabled = false)")
    check(storage(db, "p"), "row", "set")
    db.execute("ALTER TABLE p RESET (fillfactor, storage)")
    check(storage(db, "p"), "auto", "reset")
    db.execute("ALTER TABLE p SET ACCESS METHOD columnar")
    check(storage(db, "p"), "column", "access method")
    # IF NOT EXISTS of a table that is there changes nothing.
    db.execute("CREATE TABLE IF NOT EXISTS p (id INTEGER) USING heap")
    check(storage(db, "p"), "column", "if not exists")
    # A policy follows its table; a new table of the old name has none.
    db.execute("ALTER TABLE c RENAME TO c2")
    check((storage(db, "c"), storage(db, "c2")), (None, "column"), "rename")
    db.execute("CREATE TABLE c (id INTEGER PRIMARY KEY)")
    check(storage(db, "c"), "auto", "new name")
    db.execute("DROP TABLE u")
    db.execute("CREATE TABLE u (id INTEGER PRIMARY KEY)")
    check(storage(db, "u"), "auto", "dropped")
    # Rolled back with its transaction.
    db.execute("BEGIN")
    db.execute("ALTER TABLE d SET (storage = row)")
    check(storage(db, "d"), "row", "in transaction")
    db.execute("ROLLBACK")
    check(storage(db, "d"), "auto", "rolled back")
    want = {"c2": "column", "h": "row", "p": "column", "d": "auto", "c": "auto", "u": "auto"}
    ddl = db.execute("SHOW CREATE TABLE c2")[0][1]
    check(ddl.endswith("WITH (storage = column)"), True, ddl)
    # A reopened live directory, a snapshot and a dump.
    db.close()
    db = dsadb.connect(live=path)
    for name, policy in want.items():
        check(storage(db, name), policy, ("reopened", name))
    snap = os.path.join(work, "s.db")
    db.save(snap)
    again = dsadb.connect(load=snap)
    for name, policy in want.items():
        check(storage(again, name), policy, ("snapshot", name))
    again.close()
    text = db.dump()
    check("WITH (storage = row)" in text and "table_storage" not in text, True, "dump text")
    script = os.path.join(work, "dump.sql")
    with open(script, "w", encoding="utf-8") as f:
        f.write(text)
    restored = os.path.join(work, "restored.db")
    with open(script, "rb") as f:
        done = subprocess.run([shell, "--save", restored], stdin=f, capture_output=True)
    check(done.returncode, 0, done.stderr.decode(errors="replace"))
    again = dsadb.connect(load=restored)
    for name, policy in want.items():
        check(storage(again, name), policy, ("dump", name))
    check(again.dump(), text, "dump of the dump")
    again.close()
    db.close()


def behavior(dsadb):
    db = dsadb.connect()
    for name, clause in (("r", "USING heap"), ("c", "WITH (storage = column)"), ("a", "")):
        db.execute("CREATE TABLE %s (id INTEGER PRIMARY KEY, g INTEGER, v INTEGER) %s" % (name, clause))
        db.execute("INSERT INTO %s SELECT x, x %% 7, x FROM generate_series(1, 500) AS s(x)" % name)
    # Writes between every two queries: auto backs off, column keeps going.
    for i in range(12):
        for name in ("r", "c", "a"):
            db.execute("UPDATE %s SET v = v + 1 WHERE id = ?" % name, (i + 1,))
            both(db, "SELECT g, sum(v) FROM %s GROUP BY g ORDER BY g" % name)
    check(counters(db, "r"), (0, 0), "row builds nothing")
    builds_c = counters(db, "c")[0]
    builds_a = counters(db, "a")[0]
    check(builds_c >= 12, True, ("column rebuilds after every write", builds_c))
    check(builds_a < builds_c, True, ("auto backs off", builds_a, builds_c))
    # The build is a cost choice: free builds are made after every write,
    # priced-out ones never (with a write before every query).
    for build, want in ((0, "always"), (1 << 30, "never")):
        db.execute("CREATE TABLE k%d (id INTEGER PRIMARY KEY, g INTEGER, v INTEGER)" % build)
        db.execute("INSERT INTO k%d SELECT x, x %% 7, x FROM generate_series(1, 500) AS s(x)" % build)
        db.execute("SET cost_column_build = %d" % build)
        for i in range(10):
            db.execute("UPDATE k%d SET v = v + 1 WHERE id = ?" % build, (i + 1,))
            both(db, "SELECT g, sum(v) FROM k%d GROUP BY g ORDER BY g" % build)
        builds = counters(db, "k%d" % build)[0]
        check(builds >= 10 if want == "always" else builds == 0, True, ("cost_column_build", build, builds))
        db.execute("RESET cost_column_build")
    # Appends between queries: catch-ups, no builds.
    before = counters(db, "a")
    both(db, "SELECT sum(v) FROM a")
    for i in range(20):
        db.execute("INSERT INTO a VALUES (?, ?, ?)", (1000 + i, i % 7, i))
        both(db, "SELECT count(*), sum(v), min(v), max(v) FROM a WHERE g < 4")
    after = counters(db, "a")
    check(after[1] - before[1] >= 19, True, ("catch-ups", before, after))
    check(after[0] - before[0] <= 1, True, ("no rebuilds", before, after))
    db.close()


def setup(db, rng):
    db.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, g INTEGER, v INTEGER, w INTEGER) WITH (storage = column)")
    db.execute("CREATE TABLE log (n INTEGER)")
    db.execute("INSERT INTO t SELECT x, x % 5, x * 3 % 101, NULL FROM generate_series(1, 120) AS s(x)")
    # Triggers that edit the table while an INSERT appends to it.
    db.execute("CREATE TRIGGER bump AFTER INSERT ON t FOR EACH ROW WHEN (new.g = 4) "
               "UPDATE t SET v = v + 1000 WHERE id = new.id - 50")
    db.execute("CREATE TRIGGER prune AFTER INSERT ON t FOR EACH ROW WHEN (new.g = 3 AND new.v > 90) "
               "DELETE FROM t WHERE id = new.id - 70")
    db.execute("CREATE TRIGGER count_rows AFTER INSERT ON t FOR EACH STATEMENT INSERT INTO log VALUES (1)")
    return {"next": 121}


def value(rng):
    return None if rng.random() < 0.1 else rng.randint(-20, 120)


def random_write(db, rng, state):
    k = rng.random()
    nid = state["next"]
    if k < 0.30:
        state["next"] += 1
        db.execute("INSERT INTO t VALUES (?, ?, ?, ?)", (nid, rng.randint(0, 2), value(rng), value(rng)))
    elif k < 0.40:
        n = rng.randint(2, 30)
        state["next"] += n
        db.execute("INSERT INTO t SELECT x, x % 3, x % 97, NULL FROM generate_series(?, ?) AS s(x)",
                   (nid, nid + n - 1))
    elif k < 0.50:
        state["next"] += 1
        db.execute("INSERT INTO t VALUES (?, ?, ?, ?)", (nid, rng.randint(3, 4), value(rng), value(rng)))
    elif k < 0.58:
        old = rng.randint(1, nid)
        state["next"] += 1
        db.execute("INSERT INTO t VALUES (?, 1, 1, 1), (?, 2, ?, 2) ON CONFLICT (id) DO UPDATE SET v = excluded.v",
                   (nid, old, value(rng)))
    elif k < 0.64:
        db.execute("REPLACE INTO t VALUES (?, 0, ?, 0)", (rng.randint(1, nid), value(rng)))
    elif k < 0.70:
        db.execute("UPDATE t SET w = ? WHERE id = ?", (value(rng), rng.randint(1, nid)))
    elif k < 0.75:
        db.execute("DELETE FROM t WHERE id = ?", (rng.randint(1, nid),))
    elif k < 0.85:
        db.execute("BEGIN")
        for _ in range(rng.randint(1, 3)):
            state["next"] += 1
            db.execute("INSERT INTO t VALUES (?, ?, ?, ?)", (state["next"] - 1, rng.randint(0, 4), value(rng), 0))
        if rng.random() < 0.5:
            db.execute("SAVEPOINT s")
            state["next"] += 1
            db.execute("INSERT INTO t VALUES (?, 1, 5, 5)", (state["next"] - 1,))
            both(db, "SELECT count(*), sum(v) FROM t")
            db.execute("ROLLBACK TO SAVEPOINT s")
        both(db, "SELECT g, count(*), sum(v), max(w) FROM t GROUP BY g ORDER BY g")
        db.execute("ROLLBACK" if rng.random() < 0.5 else "COMMIT")
    else:
        # A refused insert: its rows go again.
        state["next"] += 1
        try:
            db.execute("INSERT INTO t VALUES (?, 0, 0, 0), (?, 0, 0, 0)", (nid, rng.randint(1, nid)))
        except dsadb_error():
            pass


ERROR = []


def dsadb_error():
    return ERROR[0]


QUERIES = (
    "SELECT count(*), sum(v), min(v), max(v), count(w) FROM t",
    "SELECT g, count(*), sum(v) FROM t GROUP BY g ORDER BY g",
    "SELECT sum(v), max(w) FROM t WHERE g >= 2 AND v < 60",
    "SELECT count(*) FROM t WHERE v % 3 = 1",
)


def rounds(dsadb, count, work):
    total = [0, 0]
    for seed in range(count):
        rng = random.Random(seed)
        CONTEXT.update(seed=seed)
        live = seed % 3 == 2
        path = os.path.join(work, "r%d" % seed)
        db = dsadb.connect(live=path) if live else dsadb.connect()
        state = setup(db, rng)
        for step in range(300):
            CONTEXT.update(step=step)
            try:
                random_write(db, rng, state)
            except dsadb.Error:
                try:
                    db.execute("ROLLBACK")
                except dsadb.Error:
                    pass
            for _ in range(rng.randint(0, 2)):
                both(db, rng.choice(QUERIES))
            if live and rng.random() < 0.01:
                db.close()
                db = dsadb.connect(live=path)
        builds, catch_ups = counters(db, "t")
        total[0] += builds
        total[1] += catch_ups
        db.close()
    check(total[1] > count * 20, True, ("catch-ups happened", total))


def main():
    dsadb = load(sys.argv[1])
    ERROR.append(dsadb.Error)
    shell = sys.argv[2]
    count = int(sys.argv[3]) if len(sys.argv) > 3 else 9
    with tempfile.TemporaryDirectory() as work:
        policies(dsadb, shell, work)
        behavior(dsadb)
        rounds(dsadb, count, work)
    print("storage policies: %d checks passed" % CHECKS[0])


if __name__ == "__main__":
    main()
