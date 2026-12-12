"""Materialized views: random changes to the base tables, refreshes inside
and outside transactions, rollbacks, saves and reopenings; after each
step the view holds what its query returned at its last refresh. Then
the rules: what may change a materialized view and what may not."""
import glob
import importlib.util
import os
import random
import sys
import tempfile


def load_module(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


HERE = os.path.dirname(os.path.abspath(__file__))
dsadb = load_module(sys.argv[1] if len(sys.argv) > 1 else
                    glob.glob(os.path.join(HERE, "..", "build", "python", "dsadb*.so"))[0])

QUERY = "SELECT k, SUM(v) AS total, COUNT(*) AS n FROM base GROUP BY k"
checks = 0


def fails(db, sql, state):
    global checks
    try:
        db.execute(sql)
    except dsadb.Error as error:
        assert error.sqlstate == state, (sql, error.sqlstate, str(error))
        checks += 1
        return
    raise AssertionError("no error: " + sql)


def run(seed, directory):
    global checks
    rng = random.Random(seed)
    path = os.path.join(directory, "mv%d.snap" % seed)
    db = dsadb.connect()
    db.execute("CREATE TABLE base (id INTEGER PRIMARY KEY, k VARCHAR(2), v INTEGER)")
    db.execute("CREATE MATERIALIZED VIEW totals AS " + QUERY)
    expected = []
    pending = None          # (expected after the refresh) inside an open transaction
    in_tx = False
    next_id = 1
    for step in range(150):
        r = rng.random()
        if r < 0.35:
            db.execute("INSERT INTO base VALUES (?, ?, ?)", (next_id, rng.choice("abc"), rng.randint(-5, 9)))
            next_id += 1
        elif r < 0.45:
            db.execute("DELETE FROM base WHERE id = ?", (rng.randint(1, next_id),))
        elif r < 0.55:
            db.execute("UPDATE base SET v = v + 1 WHERE k = ?", (rng.choice("abc"),))
        elif r < 0.7:
            db.execute("REFRESH MATERIALIZED VIEW totals")
            now = sorted(db.execute(QUERY))
            if in_tx:
                pending = now
            else:
                expected = now
        elif r < 0.78 and not in_tx:
            db.execute("BEGIN")
            in_tx = True
            pending = None
        elif r < 0.86 and in_tx:
            if rng.random() < 0.5:
                db.execute("COMMIT")
                if pending is not None:
                    expected = pending
            else:
                db.execute("ROLLBACK")
            in_tx = False
            pending = None
        elif r < 0.9 and not in_tx:
            # Saved and reopened, the view is still one.
            db.save(path)
            db.close()
            db = dsadb.connect(load=path)
        got = sorted(db.execute("SELECT * FROM totals"))
        want = pending if (in_tx and pending is not None) else expected
        assert got == want, (seed, step, got, want)
        checks += 1
    if in_tx:
        db.execute("ROLLBACK")
    fails(db, "INSERT INTO totals VALUES ('z', 1, 1)", "42809")
    db.close()


def rules():
    db = dsadb.connect()
    db.execute("CREATE TABLE sales (region VARCHAR(10), amount INTEGER)")
    db.execute("INSERT INTO sales VALUES ('north', 10), ('south', 20)")
    db.execute("CREATE MATERIALIZED VIEW totals AS SELECT region, SUM(amount) AS total FROM sales GROUP BY region")
    for sql in ["INSERT INTO totals VALUES ('x', 1)", "UPDATE totals SET total = 0",
                "DELETE FROM totals", "TRUNCATE totals", "ALTER TABLE totals ADD COLUMN c INTEGER",
                "ALTER TABLE totals RENAME TO t2", "DROP TABLE totals",
                "MERGE INTO totals t USING sales s ON t.region = s.region WHEN MATCHED THEN DELETE",
                "REFRESH MATERIALIZED VIEW sales", "DROP MATERIALIZED VIEW sales"]:
        fails(db, sql, "42809")
    fails(db, "REFRESH MATERIALIZED VIEW nope", "42P01")
    fails(db, "DROP MATERIALIZED VIEW nope", "42P01")
    db.execute("DROP MATERIALIZED VIEW IF EXISTS nope")
    fails(db, "CREATE MATERIALIZED VIEW totals AS SELECT 1 AS x", "42P07")
    db.execute("CREATE MATERIALIZED VIEW IF NOT EXISTS totals AS SELECT 1 AS x")
    # Indexes and reads are allowed.
    db.execute("CREATE INDEX totals_region ON totals (region)")
    assert db.execute("SELECT total FROM totals WHERE region = 'south'") == [(20,)]
    # Column names, WITH NO DATA, CTEs.
    db.execute("CREATE MATERIALIZED VIEW m2 (r, t) AS WITH x AS (SELECT * FROM sales) "
               "SELECT region, amount FROM x WITH NO DATA")
    assert db.execute("SELECT COUNT(*) FROM m2") == [(0,)]
    db.execute("REFRESH MATERIALIZED VIEW CONCURRENTLY m2")
    assert db.execute("SELECT r, t FROM m2 ORDER BY r") == [("north", 10), ("south", 20)]
    # A failed refresh changes nothing.
    db.execute("CREATE MATERIALIZED VIEW m3 AS SELECT 10 / amount AS q FROM sales")
    db.execute("INSERT INTO sales VALUES ('zero', 0)")
    fails(db, "REFRESH MATERIALIZED VIEW m3", "22012")
    assert sorted(db.execute("SELECT q FROM m3")) == [(0,), (1,)]
    # A view in a schema reads its schema's tables, whatever the session's.
    db.execute("CREATE SCHEMA s")
    db.execute("CREATE TABLE s.sales (region VARCHAR(10), amount INTEGER)")
    db.execute("INSERT INTO s.sales VALUES ('inner', 1)")
    db.execute("CREATE MATERIALIZED VIEW s.mv AS SELECT region FROM sales")
    assert db.execute("SELECT * FROM s.mv") == [("inner",)]
    db.execute("INSERT INTO s.sales VALUES ('inner2', 2)")
    db.execute("REFRESH MATERIALIZED VIEW s.mv")
    assert sorted(db.execute("SELECT * FROM s.mv")) == [("inner",), ("inner2",)]
    assert db.execute("SELECT table_type FROM information_schema.tables WHERE table_name = 'mv'") == \
        [("MATERIALIZED VIEW",)]
    # DROP SCHEMA ... CASCADE drops it, and a new table of the name is a table.
    db.execute("DROP SCHEMA s CASCADE")
    db.execute("CREATE SCHEMA s")
    db.execute("CREATE TABLE s.mv (a INTEGER)")
    db.execute("INSERT INTO s.mv VALUES (1)")
    # Privileges: creating one reads its tables as the session.
    db.execute("CREATE SCHEMA ann_s AUTHORIZATION ann")
    db.execute("SET SESSION AUTHORIZATION 'ann'")
    fails(db, "CREATE MATERIALIZED VIEW ann_s.peek AS SELECT * FROM sales", "42501")
    db.execute("SET SESSION AUTHORIZATION 'dsadb'")
    db.execute("GRANT SELECT ON sales TO ann")
    db.execute("SET SESSION AUTHORIZATION 'ann'")
    db.execute("CREATE MATERIALIZED VIEW ann_s.peek AS SELECT region FROM sales")
    db.execute("SET SESSION AUTHORIZATION 'dsadb'")
    assert len(db.execute("SELECT * FROM ann_s.peek")) == 3
    # Dropped, its name is free.
    db.execute("DROP MATERIALIZED VIEW totals")
    db.execute("CREATE TABLE totals (a INTEGER)")
    db.execute("INSERT INTO totals VALUES (1)")
    fails(db, "REFRESH MATERIALIZED VIEW totals", "42809")


with tempfile.TemporaryDirectory() as directory:
    for seed in range(12):
        run(seed, directory)
rules()
print("materialized views: %d checks" % checks)
