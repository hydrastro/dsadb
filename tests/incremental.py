"""Incremental materialized views against their queries.

tests/incremental.py MODULE CLI [SEEDS] [FIRST]

Each seed fills two tables, a dimension and a fact table whose rows cascade
from it, creates incremental views of every kind over them (groups with
COUNT, SUM, AVG, MIN, MAX and other aggregates, a whole-table aggregate,
DISTINCT, rows of a join, GROUP BY expressions, ordinals and output names,
HAVING over aggregates listed or not, self-joins, left, right and full
outer joins),
then runs random statements: inserts, updates, deletes, cascades through the
foreign key, MERGE, upserts, a trigger that changes the other table, rolled
back transactions and savepoints, TRUNCATE and REFRESH. After every
statement each view must hold its query's rows, DOUBLE sums within rounding.
Every third seed runs with incremental_maintenance = commit: inside a
transaction each view must stay as it was at BEGIN, and hold its query's
rows again after COMMIT (or ROLLBACK), and after a SET back to statement
in the middle of one.
Then: what a view's query may not have, the tables it reads keeping their
shape, a view created WITH NO DATA, privileges, and a database reopened and
dumped and restored keeping its views kept.
"""
import decimal
import importlib.util
import math
import os
import random
import subprocess
import sys
import tempfile


def load_module(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class Checks:
    def __init__(self):
        self.count = 0

    def eq(self, got, want, what):
        self.count += 1
        if got != want:
            raise AssertionError("%s: got %r, want %r" % (what, got, want))


VIEWS = [
    ("counts", "SELECT k, COUNT(*) AS n, SUM(v) AS s, AVG(v) AS a, MIN(v) AS lo, MAX(t) AS hi, "
               "COUNT(x) AS cx FROM fact GROUP BY k"),
    ("regions", "SELECT d.g, COUNT(*) AS n, SUM(f.v) AS s, MAX(f.k) AS mk, MIN(d.w) AS mw "
                "FROM fact f JOIN dim d ON f.d = d.id WHERE f.k > 2 GROUP BY d.g"),
    ("whole", "SELECT COUNT(*) AS n, SUM(x) AS sx, MIN(k) AS mk, AVG(k) AS ak, SUM(v) AS sv FROM fact"),
    ("pairs", "SELECT DISTINCT f.k, d.g FROM fact f, dim d WHERE f.d = d.id"),
    ("rows", "SELECT f.id, f.k, d.g, f.v FROM fact f JOIN dim d ON f.d = d.id WHERE d.w < 50"),
    ("lists", "SELECT MOD(k, 3) AS m, STRING_AGG(t, ',' ORDER BY t) AS ts, COUNT(*) AS n FROM fact "
              "GROUP BY MOD(k, 3)"),
    ("ordinals", "SELECT k, t, COUNT(*) AS n, SUM(v) AS s FROM fact GROUP BY 1, 2"),
    ("tags", "SELECT DISTINCT t FROM fact"),
    ("doubled", "SELECT f.k * 2 AS kk, CAST(SUM(f.v) * 2 AS DECIMAL(12,2)) AS s2, COUNT(*) AS n FROM fact f "
                "GROUP BY f.k * 2"),
    ("plain", "SELECT id, k, v FROM fact WHERE x > 0.5"),
    ("named", "SELECT d.g AS grp, COUNT(f.id) AS c, AVG(f.x) AS ax FROM dim d JOIN fact f ON f.d = d.id "
              "GROUP BY grp"),
    ("hidden", "SELECT SUM(v) AS s, MAX(k) AS mk FROM fact GROUP BY t, d"),
    # HAVING: groups come and go as they meet it.
    ("busy", "SELECT k, COUNT(*) AS n, SUM(v) AS s FROM fact GROUP BY k HAVING COUNT(*) > 2"),
    ("rich", "SELECT d.g, SUM(f.v) AS s, MAX(f.x) AS mx FROM fact f JOIN dim d ON f.d = d.id GROUP BY d.g "
             "HAVING SUM(f.v) > 10 AND MIN(f.k) < 5"),
    ("few", "SELECT t, AVG(x) AS ax FROM fact GROUP BY t HAVING COUNT(*) BETWEEN 2 AND 6"),
    # A table read twice: each of its FROM items changes alone.
    ("peers", "SELECT a.k, COUNT(*) AS n, SUM(b.v) AS s FROM fact a JOIN fact b ON a.k = b.k AND a.id < b.id "
              "GROUP BY a.k"),
    ("twins", "SELECT a.id AS first, b.id AS second, a.t FROM fact a JOIN fact b ON a.t = b.t AND a.id < b.id "
              "WHERE a.k > 3"),
    ("kin", "SELECT DISTINCT d.g, a.k FROM fact a JOIN fact b ON a.d = b.d AND a.id <> b.id JOIN dim d ON d.id = a.d"),
    # Outer joins: the side kept whole adjusts, the other runs the query.
    ("lefty", "SELECT d.g, COUNT(f.id) AS n, SUM(f.v) AS s, MAX(f.k) AS mk FROM dim d LEFT JOIN fact f "
              "ON f.d = d.id AND f.k > 3 GROUP BY d.g"),
    ("orphans", "SELECT f.id, f.k, d.g FROM fact f LEFT JOIN dim d ON f.d = d.id AND d.w > 20"),
    ("everyone", "SELECT COUNT(*) AS n, COUNT(d.id) AS nd, COUNT(f.id) AS nf, SUM(f.v) AS s FROM dim d "
                 "FULL JOIN fact f ON f.d = d.id AND f.k > 4"),
    ("righty", "SELECT DISTINCT d.g, f.k FROM fact f RIGHT JOIN dim d ON f.d = d.id"),
    # Views over views: kept by the writes that keep the ones they read.
    ("totals", "SELECT SUM(n) AS rows, MAX(s) AS top, COUNT(*) AS groups FROM counts"),
    ("labels", "SELECT r.g, COUNT(*) AS n FROM rows r GROUP BY r.g"),
]
NEEDS = {"totals": "counts", "labels": "rows"}

REFUSED = [
    "SELECT COUNT(*) FROM fact HAVING COUNT(*) > 1",
    "SELECT k FROM fact ORDER BY k",
    "SELECT k FROM fact LIMIT 3",
    "SELECT k FROM fact WHERE k IN (SELECT id FROM dim)",
    "SELECT k, ROW_NUMBER() OVER (ORDER BY k) FROM fact",
    "SELECT k, RANDOM() FROM fact",
    "SELECT k, CURRENT_TIMESTAMP FROM fact",
    "SELECT k FROM fact UNION SELECT id FROM dim",
    "WITH q AS (SELECT k FROM fact) SELECT k FROM q",
    "SELECT DISTINCT ON (k) k, v FROM fact",
    "SELECT k, t, COUNT(*) FROM fact GROUP BY GROUPING SETS ((k), (t))",
    "SELECT 1 AS one",
    "SELECT k FROM (SELECT k FROM fact) AS q",
    "SELECT DISTINCT k, COUNT(*) FROM fact GROUP BY k",
]


def rand_decimal(rng):
    if rng.random() < 0.1:
        return None
    return decimal.Decimal(rng.randint(-5000, 5000)) / 100


def rand_row(rng, ident, dims):
    return (ident, rng.choice(dims + [None]) if dims else None,
            rng.choice([None] + list(range(8))), rand_decimal(rng),
            None if rng.random() < 0.15 else round(rng.random() * 3 - 0.5, 6),
            rng.choice([None, "p", "q", "r", "s", "t"]))


def literal(value):
    if value is None:
        return "NULL"
    if isinstance(value, str):
        return "'%s'" % value
    if isinstance(value, float):
        return repr(value)
    return str(value)


def row_sql(row):
    return "(" + ", ".join(literal(v) for v in row) + ")"


def sort_key(row):
    out = []
    for v in row:
        if v is None:
            out.append((0, ""))
        elif isinstance(v, float):
            out.append((1, "%.4f" % v))
        elif isinstance(v, (int, decimal.Decimal)):
            out.append((1, "%.4f" % float(v)))
        else:
            out.append((2, str(v)))
    return tuple(out)


def close(a, b):
    if isinstance(a, float) or isinstance(b, float):
        if a is None or b is None:
            return a is b
        return math.isclose(float(a), float(b), rel_tol=1e-9, abs_tol=1e-9)
    return a == b


def same_rows(got, want):
    if len(got) != len(want):
        return False
    got = sorted(got, key=sort_key)
    want = sorted(want, key=sort_key)
    return all(len(g) == len(w) and all(close(x, y) for x, y in zip(g, w)) for g, w in zip(got, want))


class Run:
    def __init__(self, dsadb, rng, checks, db=None, deferred=False):
        self.rng = rng
        self.checks = checks
        self.deferred = deferred
        self.committing = False    # incremental_maintenance = commit set (after the views are made)
        self.db = db or dsadb.connect(memory_limit=256 << 20)
        self.views = []
        self.next_fact = 1
        self.next_dim = 1
        self.dims = []

    def setup(self):
        rng = self.rng
        db = self.db
        db.execute("CREATE TABLE dim (id INTEGER PRIMARY KEY, g VARCHAR(4), w INTEGER)")
        db.execute("CREATE TABLE fact (id INTEGER PRIMARY KEY, d INTEGER REFERENCES dim (id) ON DELETE CASCADE "
                   "ON UPDATE CASCADE, k INTEGER, v DECIMAL(8,2), x DOUBLE PRECISION, t VARCHAR(6))")
        for _ in range(rng.randint(3, 7)):
            self.add_dim()
        rows = []
        for _ in range(rng.randint(0, 40)):
            rows.append(rand_row(rng, self.next_fact, self.dims))
            self.next_fact += 1
        if rows:
            db.execute("INSERT INTO fact VALUES " + ", ".join(row_sql(r) for r in rows))
        if rng.random() < 0.5:
            db.execute("CREATE TABLE audit (n INTEGER)")
            db.execute("CREATE TRIGGER bump AFTER INSERT ON fact FOR EACH ROW "
                       "UPDATE dim SET w = w + 1 WHERE id = NEW.d")
        chosen = [v for v in VIEWS if rng.random() < 0.6] or [VIEWS[0]]
        names = [n for n, _ in chosen]
        chosen = [v for v in VIEWS if v[0] in names or v[0] in [NEEDS.get(n) for n in names]]
        for name, query in chosen:
            delayed = rng.random() < 0.15
            db.execute("CREATE INCREMENTAL MATERIALIZED VIEW %s AS %s%s" %
                       (name, query, " WITH NO DATA" if delayed else ""))
            if delayed:
                self.checks.eq(db.execute("SELECT * FROM %s" % name), [], "WITH NO DATA leaves it empty")
                self.statement()
                db.execute("REFRESH MATERIALIZED VIEW %s" % name)
            self.views.append((name, query))
        self.compare("created")
        if self.deferred:
            db.execute("SET incremental_maintenance = commit")
            self.committing = True

    def add_dim(self):
        ident = self.next_dim
        self.next_dim += 1
        self.db.execute("INSERT INTO dim VALUES (%d, %s, %d)" %
                        (ident, literal(self.rng.choice(["a", "b", "c", None])), self.rng.randint(0, 99)))
        self.dims.append(ident)

    def compare(self, what):
        for name, query in self.views:
            got = self.db.execute("SELECT * FROM %s" % name)
            want = self.db.execute(query)
            self.checks.count += 1
            if not same_rows(got, want):
                raise AssertionError("%s after %s:\n got  %r\n want %r" %
                                     (name, what, sorted(got, key=sort_key), sorted(want, key=sort_key)))

    def some_facts(self):
        rows = self.db.execute("SELECT id FROM fact")
        if not rows:
            return [0]
        return [r[0] for r in self.rng.sample(rows, min(len(rows), self.rng.randint(1, 4)))]

    def statement(self):
        rng = self.rng
        db = self.db
        choice = rng.random()
        if choice < 0.22:
            rows = []
            for _ in range(rng.randint(1, 4)):
                rows.append(rand_row(rng, self.next_fact, self.dims))
                self.next_fact += 1
            sql = "INSERT INTO fact VALUES " + ", ".join(row_sql(r) for r in rows)
        elif choice < 0.40:
            ids = ", ".join(str(i) for i in self.some_facts())
            column, value = rng.choice([("k", rng.choice([None] + list(range(8)))), ("v", rand_decimal(rng)),
                                        ("x", round(rng.random() * 2, 3)), ("t", rng.choice(["p", "q", None])),
                                        ("d", rng.choice(self.dims + [None]) if self.dims else None)])
            sql = "UPDATE fact SET %s = %s WHERE id IN (%s)" % (column, literal(value), ids)
        elif choice < 0.52:
            ids = ", ".join(str(i) for i in self.some_facts())
            sql = "DELETE FROM fact WHERE id IN (%s)" % ids
        elif choice < 0.57:
            sql = "DELETE FROM fact WHERE k = %d" % rng.randint(0, 7)
        elif choice < 0.62:
            sql = "UPDATE fact SET k = k + 1, v = v * 2 WHERE MOD(id, %d) = 0" % rng.randint(2, 5)
        elif choice < 0.67 and self.dims:
            ident = rng.choice(self.dims)
            sql = "UPDATE dim SET g = %s, w = %d WHERE id = %d" % (
                literal(rng.choice(["a", "b", "c", None])), rng.randint(0, 99), ident)
        elif choice < 0.71 and self.dims:
            ident = rng.choice(self.dims)
            self.dims.remove(ident)
            fresh = self.next_dim
            self.next_dim += 1
            self.dims.append(fresh)
            sql = "UPDATE dim SET id = %d WHERE id = %d" % (fresh, ident)
        elif choice < 0.75 and len(self.dims) > 1:
            ident = rng.choice(self.dims)
            self.dims.remove(ident)
            sql = "DELETE FROM dim WHERE id = %d" % ident
        elif choice < 0.78:
            self.add_dim()
            return
        elif choice < 0.83:
            ident = rng.choice(self.some_facts() + [self.next_fact])
            if ident == self.next_fact:
                self.next_fact += 1
            row = rand_row(rng, ident, self.dims)
            sql = ("MERGE INTO fact USING (VALUES %s) AS s (id, d, k, v, x, t) ON fact.id = s.id "
                   "WHEN MATCHED AND s.k IS NULL THEN DELETE "
                   "WHEN MATCHED THEN UPDATE SET k = s.k, v = s.v, t = s.t "
                   "WHEN NOT MATCHED THEN INSERT VALUES (s.id, s.d, s.k, s.v, s.x, s.t)" % row_sql(row))
        elif choice < 0.88:
            ident = rng.choice(self.some_facts() + [self.next_fact])
            if ident == self.next_fact:
                self.next_fact += 1
            row = rand_row(rng, ident, self.dims)
            sql = ("INSERT INTO fact VALUES %s ON CONFLICT (id) DO UPDATE SET v = EXCLUDED.v, k = EXCLUDED.k"
                   % row_sql(row))
        elif choice < 0.94:
            self.transaction()
            return
        elif choice < 0.96 and self.views:
            name = rng.choice(self.views)[0]
            sql = "REFRESH MATERIALIZED VIEW %s" % name
        elif choice < 0.97:
            sql = "TRUNCATE fact"
        else:
            sql = "UPDATE fact SET x = x + 0.25 WHERE x IS NOT NULL"
        db.execute(sql)
        self.compare(sql)

    def held(self):
        return {name: sorted(self.db.execute("SELECT * FROM %s" % name), key=sort_key) for name, _ in self.views}

    def transaction(self):
        db = self.db
        rng = self.rng
        dims = list(self.dims)
        db.execute("BEGIN")
        self.before = self.held() if self.committing else None
        self.statement_in()
        if rng.random() < 0.5:
            db.execute("SAVEPOINT s")
            self.statement_in()
            db.execute("ROLLBACK TO SAVEPOINT s")
            if not self.before:
                self.compare("ROLLBACK TO SAVEPOINT")
        if self.before and rng.random() < 0.3:
            # Back to statements: what was noted is kept at once.
            db.execute("SET incremental_maintenance = statement")
            self.before = None
            self.compare("SET incremental_maintenance = statement")
        self.statement_in()
        if rng.random() < 0.4:
            db.execute("ROLLBACK")
            self.dims = dims
            self.compare("ROLLBACK")
        else:
            db.execute("COMMIT")
            self.compare("COMMIT")
        if self.committing:
            db.execute("SET incremental_maintenance = commit")
            self.before = None

    def statement_in(self):
        rng = self.rng
        if rng.random() < 0.5:
            rows = [rand_row(rng, self.next_fact + i, self.dims) for i in range(rng.randint(1, 3))]
            self.next_fact += len(rows)
            sql = "INSERT INTO fact VALUES " + ", ".join(row_sql(r) for r in rows)
        else:
            sql = "DELETE FROM fact WHERE id IN (%s)" % ", ".join(str(i) for i in self.some_facts())
        self.db.execute(sql)
        if getattr(self, "before", None):
            got = self.held()
            self.checks.eq(got.keys() == self.before.keys(), True, "views")
            for name in got:
                self.checks.count += 1
                if not same_rows(got[name], self.before[name]):
                    raise AssertionError("%s changed inside a transaction kept at COMMIT, after %s" % (name, sql))
            return
        self.compare(sql + " in a transaction")


def failure(db, sql):
    try:
        db.execute(sql)
    except Exception as e:  # noqa: BLE001
        return getattr(e, "sqlstate", None) or str(e)
    return None


def refused(dsadb, checks):
    db = dsadb.connect()
    db.execute("CREATE TABLE dim (id INTEGER PRIMARY KEY, g VARCHAR(4), w INTEGER)")
    db.execute("CREATE TABLE fact (id INTEGER PRIMARY KEY, d INTEGER, k INTEGER, v DECIMAL(8,2), "
               "x DOUBLE PRECISION, t VARCHAR(6))")
    db.execute("CREATE TEMPORARY TABLE scratch (a INTEGER)")
    db.execute("CREATE VIEW recent AS SELECT * FROM fact WHERE k > 1")
    for i, query in enumerate(REFUSED + ["SELECT a FROM scratch", "SELECT k FROM recent"]):
        got = failure(db, "CREATE INCREMENTAL MATERIALIZED VIEW bad%d AS %s" % (i, query))
        checks.eq(got is not None, True, "refused: " + query)
    checks.eq(db.execute("SELECT COUNT(*) FROM information_schema.tables WHERE table_name LIKE 'bad%'"), [(0,)],
              "nothing left by a refused view")
    db.execute("CREATE INCREMENTAL MATERIALIZED VIEW good AS SELECT k, SUM(v) AS s FROM fact GROUP BY k")
    for sql in ("DROP TABLE fact", "ALTER TABLE fact ADD COLUMN z INTEGER", "ALTER TABLE fact DROP COLUMN t",
                "ALTER TABLE fact RENAME TO other", "ALTER TABLE fact RENAME COLUMN k TO kk",
                "ALTER TABLE fact ALTER COLUMN k SET DATA TYPE BIGINT"):
        checks.eq(failure(db, sql), "2BP01", "the view's table keeps its shape: " + sql)
    checks.eq(failure(db, "ALTER TABLE dim ADD COLUMN z INTEGER"), None, "another table changes")
    db.execute("CREATE INCREMENTAL MATERIALIZED VIEW over AS SELECT COUNT(*) AS groups FROM good")
    checks.eq(failure(db, "DROP MATERIALIZED VIEW good"), "2BP01", "a view another view reads stays")
    db.execute("DROP MATERIALIZED VIEW over")
    checks.eq(failure(db, "INSERT INTO good VALUES (1, 2)"), "42809", "the view is not written")
    checks.eq([r[0] for r in db.execute("SELECT column_name FROM information_schema.columns "
                                        "WHERE table_name = 'good' ORDER BY ordinal_position")],
              ["k", "s"], "hidden columns stay hidden")
    db.execute("INSERT INTO fact VALUES (1, 1, 1, 2.50, 0, 'p'), (2, 1, 1, 1.25, 0, 'q')")
    checks.eq(db.execute("SELECT * FROM good"), [(1, decimal.Decimal("3.75"))], "SELECT * shows its own columns")
    db.execute("REFRESH MATERIALIZED VIEW good WITH NO DATA")
    db.execute("INSERT INTO fact VALUES (3, 1, 1, 1.00, 0, 'q')")
    checks.eq(db.execute("SELECT * FROM good"), [], "unpopulated: not kept")
    db.execute("REFRESH MATERIALIZED VIEW good")
    db.execute("INSERT INTO fact VALUES (4, 1, 2, 1.00, 0, 'q')")
    checks.eq(sorted(db.execute("SELECT * FROM good")), [(1, decimal.Decimal("4.75")), (2, decimal.Decimal("1.00"))],
              "kept again after REFRESH")
    db.execute("DROP MATERIALIZED VIEW good")
    checks.eq(failure(db, "ALTER TABLE fact ADD COLUMN z INTEGER"), None, "free once the view goes")
    db.execute("CREATE INCREMENTAL MATERIALIZED VIEW good (key, total) AS SELECT k, SUM(v) FROM fact GROUP BY k")
    db.execute("INSERT INTO fact (id, k, v) VALUES (5, 2, 3.00)")
    checks.eq(sorted(db.execute("SELECT key, total FROM good")),
              [(1, decimal.Decimal("4.75")), (2, decimal.Decimal("4.00"))], "a column list names the columns")
    # A user who may insert into the table keeps the view without reading it.
    db.execute("CREATE USER clerk")
    db.execute("GRANT INSERT ON fact TO clerk")
    db.execute("SET SESSION AUTHORIZATION clerk")
    db.execute("INSERT INTO fact (id, k, v) VALUES (6, 2, 1.00)")
    checks.eq(failure(db, "SELECT * FROM good") is not None, True, "the clerk cannot read the view")
    checks.eq(failure(db, "CREATE INCREMENTAL MATERIALIZED VIEW mine AS SELECT k FROM fact") is not None, True,
              "nor create one over what it cannot read")
    db.execute("RESET SESSION AUTHORIZATION")
    checks.eq(sorted(db.execute("SELECT key, total FROM good")),
              [(1, decimal.Decimal("4.75")), (2, decimal.Decimal("5.00"))], "the clerk's insert was kept")
    db.close()


def persistence(dsadb, cli, checks, rng):
    with tempfile.TemporaryDirectory(prefix="dsadb-ivm-") as work:
        first, second = os.path.join(work, "first"), os.path.join(work, "second")
        with dsadb.connect(live=first) as db:
            run = Run(dsadb, rng, checks, db)
            run.setup()
            for _ in range(20):
                run.statement()
            views = list(run.views)
        with dsadb.connect(live=first) as db:
            run = Run(dsadb, rng, checks, db)
            run.views = views
            run.next_fact = db.execute("SELECT COALESCE(MAX(id), 0) + 1 FROM fact")[0][0]
            run.next_dim = db.execute("SELECT COALESCE(MAX(id), 0) + 1 FROM dim")[0][0]
            run.dims = [r[0] for r in db.execute("SELECT id FROM dim")]
            run.compare("reopen")
            for _ in range(15):
                run.statement()
        dump = subprocess.run([cli, "--database", first, "--dump"], capture_output=True, timeout=60, check=True)
        text = dump.stdout.decode()
        checks.eq(text.count("CREATE INCREMENTAL MATERIALIZED VIEW"), len(views), "the dump keeps them incremental")
        checks.eq(".ivm " in text, False, "the dump leaves the views' own indexes to them")
        script = os.path.join(work, "dump.sql")
        with open(script, "w") as f:
            f.write(text)
        subprocess.run([cli, "--database", second, "-X", "-1", "-v", "ON_ERROR_STOP=1", "-f", script],
                       capture_output=True, timeout=60, check=True)
        with dsadb.connect(live=second) as db:
            run = Run(dsadb, rng, checks, db)
            run.views = views
            run.next_fact = db.execute("SELECT COALESCE(MAX(id), 0) + 1 FROM fact")[0][0]
            run.next_dim = db.execute("SELECT COALESCE(MAX(id), 0) + 1 FROM dim")[0][0]
            run.dims = [r[0] for r in db.execute("SELECT id FROM dim")]
            run.compare("restore")
            for _ in range(15):
                run.statement()


def main():
    module, cli = sys.argv[1:3]
    seeds = int(sys.argv[3]) if len(sys.argv) > 3 else 12
    first = int(sys.argv[4]) if len(sys.argv) > 4 else 1
    dsadb = load_module(module)
    checks = Checks()
    for seed in range(first, first + seeds):
        rng = random.Random(seed)
        run = Run(dsadb, rng, checks, deferred=seed % 3 == 0)
        try:
            run.setup()
            for _ in range(rng.randint(60, 140)):
                run.statement()
        except Exception:
            print("seed %d failed" % seed)
            raise
        finally:
            run.db.close()
    refused(dsadb, checks)
    persistence(dsadb, cli, checks, random.Random(first))
    print("incremental views: %d checks passed" % checks.count)


if __name__ == "__main__":
    main()
