#!/usr/bin/env python3
"""Column mirrors: aggregates over a table's INTEGER columns read arrays
built from its rows and kept while the table is unchanged.

Every check runs the same aggregate query with SET columnar_scans = on
and off on one connection and compares: random COUNT(*), COUNT, SUM, MIN
and MAX of INTEGER columns with NULLs, under WHERE conjunctions of
comparisons, BETWEEN and column % k with literals and parameters, after
every kind of write the mirror must notice: inserts (one, many, INSERT
... SELECT, the fast path), updates by key, by range and in place,
deletes, upserts, MERGE, TRUNCATE, VACUUM, rollbacks, savepoints,
foreign key cascades from a parent, a column added, an index created and
a reopened live directory. Also the queries the mirror leaves to the rows
(OR, expressions, AVG, joins) and SUMs past INTEGER's range; and DECIMAL
columns, whose keys are their digits at the column's scale: their SUM,
MIN, MAX, AVG and COUNT, grouped or not, under comparisons with literals
of any scale (one the column cannot hold exactly leaves the query to the
rows), through writes, NULLs and sums past a long.

Usage: columnar.py DSADB_MODULE.so [ROUNDS]
"""
import importlib.util
import os
import random
import sys
import tempfile

CHECKS = [0]


def load(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def both(db, sql, params=()):
    db.execute("SET columnar_scans = on")
    try:
        on = db.execute(sql, params)
    except Exception as e:
        on = ("error", str(e))
    db.execute("SET columnar_scans = off")
    try:
        off = db.execute(sql, params)
    except Exception as e:
        off = ("error", str(e))
    db.execute("SET columnar_scans = on")
    CHECKS[0] += 1
    assert on == off, (CONTEXT, sql, params, on, off)
    return on


COLUMNS = ("a", "b", "c")
CONTEXT = {}


def random_query(rng):
    aggs = []
    for _ in range(rng.randint(1, 4)):
        kind = rng.choice(("COUNT(*)", "COUNT", "SUM", "MIN", "MAX", "AVG"))
        aggs.append(kind if kind == "COUNT(*)" else "%s(%s)" % (kind, rng.choice(COLUMNS)))
    terms, params = [], []
    for _ in range(rng.choice((0, 0, 1, 1, 2, 3))):
        column = rng.choice(COLUMNS)
        shape = rng.random()
        value = rng.randint(-20, 120)
        use_param = rng.random() < 0.5
        literal = "?" if use_param else str(value)
        if shape < 0.55:
            op = rng.choice(("=", "<>", "<", "<=", ">", ">="))
            if rng.random() < 0.2:
                terms.append("%s %s %s" % (literal, op, column))
            else:
                terms.append("%s %s %s" % (column, op, literal))
            if use_param:
                params.append(value)
        elif shape < 0.75:
            low = rng.randint(-20, 100)
            terms.append("%s BETWEEN %d AND %d" % (column, low, low + rng.randint(0, 40)))
        else:
            k = rng.choice((2, 3, 7, -5))
            terms.append("%s %% %d %s %d" % (column, k, rng.choice(("=", "<>", "<", ">=")), rng.randint(-3, 4)))
    group = None
    if rng.random() < 0.35:
        column = rng.choice(COLUMNS)
        group = column if rng.random() < 0.6 else "%s %% %d" % (column, rng.choice((2, 7, -3)))
        aggs.insert(0, group)
    sql = "SELECT %s FROM t" % ", ".join(aggs)
    if terms:
        sql += " WHERE " + " AND ".join(terms)
    if group:
        sql += " GROUP BY " + group
        if rng.random() < 0.3:
            sql += " HAVING COUNT(*) > 1"
    return sql, tuple(params)


def random_write(db, rng, state):
    roll = rng.random()
    v = lambda: None if rng.random() < 0.1 else rng.randint(-10, 110)
    vc = lambda: None if rng.random() < 0.1 else rng.randint(0, 9)
    if roll < 0.25:
        state["next"] += 1
        db.execute("INSERT INTO t VALUES (?, ?, ?, ?, 'x')", (state["next"], v(), v(), vc()))
    elif roll < 0.32:
        rows = []
        for _ in range(rng.randint(2, 30)):
            state["next"] += 1
            rows.append((state["next"], v(), v(), vc()))
        db.executemany("INSERT INTO t VALUES (?, ?, ?, ?, 'y')", rows)
    elif roll < 0.36:
        base = state["next"] + 1
        state["next"] += 20
        db.execute("INSERT INTO t SELECT id + ?, b, a, c, 'z' FROM t WHERE id BETWEEN 1 AND 20", (base - 1,))
    elif roll < 0.48:
        db.execute("UPDATE t SET a = ?, c = (c + 1) % 10 WHERE id = ?", (v(), rng.randint(1, state["next"])))
    elif roll < 0.54:
        low = rng.randint(1, state["next"])
        db.execute("UPDATE t SET b = b - 1 WHERE id BETWEEN ? AND ?", (low, low + rng.randint(0, 50)))
    elif roll < 0.62:
        db.execute("DELETE FROM t WHERE id = ?", (rng.randint(1, state["next"]),))
    elif roll < 0.65:
        db.execute("DELETE FROM t WHERE a < ?", (rng.randint(-10, 5),))
    elif roll < 0.70:
        key = rng.randint(1, state["next"] + 5)
        state["next"] = max(state["next"], key)
        db.execute("INSERT INTO t VALUES (?, ?, ?, ?, 'u') ON CONFLICT (id) DO UPDATE SET b = excluded.b",
                   (key, v(), v(), vc()))
    elif roll < 0.73:
        key = rng.randint(1, state["next"] + 5)
        state["next"] = max(state["next"], key)
        db.execute("MERGE INTO t USING (SELECT CAST(? AS INTEGER) AS id, CAST(? AS INTEGER) AS a) AS s "
                   "ON t.id = s.id WHEN MATCHED THEN UPDATE SET a = s.a "
                   "WHEN NOT MATCHED THEN INSERT VALUES (s.id, s.a, 1, 2, 'm')", (key, rng.randint(0, 50)))
    elif roll < 0.80:
        db.execute("BEGIN")
        for _ in range(rng.randint(1, 4)):
            random_write_simple(db, rng, state, v)
        if rng.random() < 0.5:
            sql, params = random_query(rng)
            both(db, sql, params)
        db.execute("ROLLBACK" if rng.random() < 0.5 else "COMMIT")
    elif roll < 0.84:
        db.execute("BEGIN")
        random_write_simple(db, rng, state, v)
        db.execute("SAVEPOINT s")
        random_write_simple(db, rng, state, v)
        sql, params = random_query(rng)
        both(db, sql, params)
        db.execute("ROLLBACK TO SAVEPOINT s")
        both(db, sql, params)
        db.execute("COMMIT")
    elif roll < 0.88:
        db.execute("DELETE FROM p WHERE k = ?", (rng.randint(0, 9),))
        db.execute("INSERT INTO p VALUES (?) ON CONFLICT (k) DO NOTHING", (rng.randint(0, 9),))
    elif roll < 0.90:
        db.execute("UPDATE p SET k = k + 100 WHERE k = ?", (rng.randint(0, 9),))
        db.execute("UPDATE p SET k = k - 100 WHERE k >= 100")
    elif roll < 0.92:
        db.execute("VACUUM")
    elif roll < 0.93 and not state.get("indexed"):
        db.execute("CREATE INDEX t_b ON t (b)")
        state["indexed"] = True
    elif roll < 0.94 and not state.get("extra"):
        db.execute("ALTER TABLE t ADD COLUMN d INTEGER DEFAULT 5")
        state["extra"] = True
    elif roll < 0.95:
        db.execute("TRUNCATE TABLE t")
    else:
        db.execute("UPDATE t SET c = ? WHERE b > ?", (rng.randint(0, 9), rng.randint(0, 100)))


def random_write_simple(db, rng, state, v):
    if rng.random() < 0.5:
        state["next"] += 1
        db.execute("INSERT INTO t VALUES (?, ?, ?, ?, 's')", (state["next"], v(), v(), rng.randint(0, 9)))
    elif rng.random() < 0.5:
        db.execute("UPDATE t SET a = ? WHERE id = ?", (v(), rng.randint(1, state["next"])))
    else:
        db.execute("DELETE FROM t WHERE id = ?", (rng.randint(1, state["next"]),))


def setup(db, rng):
    db.execute("CREATE TABLE p (k INTEGER PRIMARY KEY)")
    db.execute("INSERT INTO p SELECT x FROM generate_series(0, 9) AS g(x)")
    db.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER, b INTEGER, "
               "c INTEGER REFERENCES p (k) ON DELETE SET NULL ON UPDATE CASCADE, s TEXT)")
    rows = [(i, None if rng.random() < 0.1 else rng.randint(-10, 110), rng.randint(-10, 110), rng.randint(0, 9), "r")
            for i in range(1, 501)]
    db.executemany("INSERT INTO t VALUES (?, ?, ?, ?, ?)", rows)
    return {"next": 500}


def rounds(dsadb, count, root):
    for seed in range(count):
        rng = random.Random(seed)
        live = seed % 2 == 1
        path = os.path.join(root, "c%d" % seed)
        # Grouping by hash (no sort budget), within the default budget, and
        # within one too small for every group (the scan spills them).
        options = ({}, {"sort_memory": 0}, {"sort_memory": 3000})[seed % 3]
        CONTEXT.update(seed=seed, options=options)
        db = dsadb.connect(live=path, **options) if live else dsadb.connect(**options)
        state = setup(db, rng)
        for step in range(250):
            try:
                random_write(db, rng, state)
            except dsadb.Error:
                # A write the constraints refuse (a parent key gone): its
                # transaction, if any, ends.
                try:
                    db.execute("ROLLBACK")
                except dsadb.Error:
                    pass
            for _ in range(2):
                sql, params = random_query(rng)
                both(db, sql, params)
            if live and rng.random() < 0.02:
                db.close()
                db = dsadb.connect(live=path, **options)
        db.close()


def decimal_value(rng, scale, wide=False):
    if rng.random() < 0.1:
        return None
    units = rng.randint(-10 ** 9, 10 ** 9) if wide else rng.randint(-5000, 5000)
    return "%s" % (units / (10 ** scale)) if scale else str(units)


def decimal_literal(rng):
    whole = rng.randint(-60, 60)
    return rng.choice(("%d" % whole, "%d.5" % whole, "%d.25" % whole, "%d.125" % whole, "%d.10" % whole,
                       "%d.005" % whole, "%d.0000" % whole))


def decimal_rounds(dsadb, count):
    for seed in range(count):
        rng = random.Random(1000 + seed)
        CONTEXT.update(seed=1000 + seed, options="decimal")
        db = dsadb.connect()
        db.execute("CREATE TABLE dm (id INTEGER PRIMARY KEY, g INTEGER, m DECIMAL(9,2), n DECIMAL(18,4), "
                   "w DECIMAL(38,0))")
        nxt = [0]

        def insert():
            nxt[0] += 1
            db.execute("INSERT INTO dm VALUES (?, ?, CAST(? AS DECIMAL(9,2)), CAST(? AS DECIMAL(18,4)), "
                       "CAST(? AS DECIMAL(38,0)))",
                       (nxt[0], rng.randint(0, 6), decimal_value(rng, 2), decimal_value(rng, 4),
                        None if rng.random() < 0.1 else str(rng.choice((1, -1)) * rng.randint(0, 10 ** 18))))
        for _ in range(300):
            insert()
        for step in range(150):
            roll = rng.random()
            if roll < 0.4:
                insert()
            elif roll < 0.6:
                db.execute("UPDATE dm SET m = CAST(? AS DECIMAL(9,2)) WHERE id = ?",
                           (decimal_value(rng, 2), rng.randint(1, nxt[0])))
            elif roll < 0.7:
                db.execute("DELETE FROM dm WHERE id = ?", (rng.randint(1, nxt[0]),))
            elif roll < 0.75:
                db.execute("UPDATE dm SET n = n * 2 WHERE g = ?", (rng.randint(0, 6),))
            for _ in range(3):
                column = rng.choice(("m", "n", "w"))
                aggs = ["%s(%s)" % (rng.choice(("SUM", "MIN", "MAX", "AVG", "COUNT")), rng.choice(("m", "n", "w")))
                        for _ in range(rng.randint(1, 3))]
                terms = []
                for _ in range(rng.choice((0, 1, 1, 2))):
                    shape = rng.random()
                    if shape < 0.7:
                        terms.append("%s %s %s" % (column, rng.choice(("=", "<>", "<", "<=", ">", ">=")),
                                                   decimal_literal(rng)))
                    else:
                        low = decimal_literal(rng)
                        terms.append("%s BETWEEN %s AND %s + 20" % (column, low, low))
                sql = "SELECT %s FROM dm" % ", ".join(aggs)
                if terms:
                    sql += " WHERE " + " AND ".join(terms)
                if rng.random() < 0.4:
                    key = rng.choice(("g", "g % 3"))
                    sql = "SELECT %s, %s FROM dm%s GROUP BY %s" % (
                        key, ", ".join(aggs), (" WHERE " + " AND ".join(terms)) if terms else "", key)
                both(db, sql)
        db.close()


def fixed(dsadb):
    db = dsadb.connect()
    db.execute("CREATE TABLE added (id INT NOT NULL, v INT)")
    db.execute("INSERT INTO added SELECT value, value % 10 FROM generate_series(1,2000)")
    # A UNIQUE key added later: a PRIMARY KEY on one INTEGER column becomes
    # the table's own, whose ranges read the key (tests/added_keys.py).
    db.execute("ALTER TABLE added ADD UNIQUE (id)")
    query = "SELECT count(*),sum(v) FROM added WHERE id BETWEEN ?-1 AND ?+10"
    db.execute("SET columnar_scans = on")
    profile = db.execute("EXPLAIN ANALYZE " + query, (2, 10))[0]
    assert "USED COLUMN MIRROR" in profile[0], profile
    db.execute("SET columnar_scans = off")
    assert "USED COLUMN MIRROR" not in db.execute("EXPLAIN ANALYZE " + query, (2, 10))[0][0]
    for lo, hi in ((2, 10), (100, 210), (20, 1), (12, None), (25, 55.5), (1, 2147483647), (-2147483648, 1)):
        both(db, query, (lo, hi))
    both(db, "SELECT count(*),sum(v) FROM added WHERE id BETWEEN 1+5 AND 40+20-3")
    both(db, "SELECT v, count(*) FROM added WHERE 20-5 <= id AND id < ?+10 GROUP BY v ORDER BY v", (140,))
    db.execute("CREATE TABLE f (id INTEGER PRIMARY KEY, v INTEGER, w INTEGER, d DOUBLE PRECISION)")
    db.execute("INSERT INTO f SELECT x, x % 50, CASE WHEN x % 7 = 0 THEN NULL ELSE x END, x / 3.0 "
               "FROM generate_series(1, 2000) AS g(x)")
    for sql in ("SELECT COUNT(*), SUM(v), MIN(w), MAX(w), COUNT(w) FROM f",
                "SELECT SUM(v) FROM f WHERE v = 3 OR w = 5",
                "SELECT SUM(v + 1) FROM f WHERE w > 10",
                "SELECT AVG(v), SUM(d) FROM f WHERE v < 10",
                "SELECT COUNT(*) FROM f a JOIN f b ON b.id = a.v WHERE a.w > 100",
                "SELECT SUM(v) FROM f WHERE v - 1 > 3",
                "SELECT COUNT(*) FROM f WHERE id < 100",
                "SELECT MAX(v) FROM f WHERE 10 > v AND w BETWEEN 5 AND 500",
                "SELECT COUNT(*) FROM f WHERE v % 0 = 1"):
        both(db, sql)
    for sql in ("SELECT v, COUNT(*), SUM(w), MIN(w), MAX(w), AVG(w), COUNT(w) FROM f GROUP BY v",
                "SELECT w % 7, COUNT(*) FROM f GROUP BY w % 7",
                "SELECT w, COUNT(*) FROM f WHERE v < 3 GROUP BY w",
                "SELECT v % -4, SUM(id) FROM f GROUP BY v % -4 HAVING SUM(id) > 1000",
                "SELECT v, COUNT(*) FROM f GROUP BY v ORDER BY 2 DESC, 1 LIMIT 5 OFFSET 2",
                "SELECT v + 1, COUNT(*) * 2 FROM f WHERE v BETWEEN 3 AND 9 GROUP BY v",
                "SELECT id * 1000, COUNT(*) FROM f GROUP BY id * 1000",
                "SELECT id, COUNT(*) FROM f GROUP BY id",
                "SELECT v, SUM(d) FROM f GROUP BY v",
                "SELECT v, COUNT(DISTINCT w) FROM f GROUP BY v",
                "SELECT v, COUNT(*) FILTER (WHERE w > 5) FROM f GROUP BY v"):
        both(db, sql)
    db.execute("CREATE TABLE sparse (k INTEGER, v INTEGER)")
    db.execute("INSERT INTO sparse SELECT CASE WHEN x % 2 = 0 THEN x * 100000 ELSE NULL END, x "
               "FROM generate_series(1, 300) AS g(x)")
    both(db, "SELECT k, COUNT(*), SUM(v) FROM sparse GROUP BY k")
    both(db, "SELECT k % 3, COUNT(*), SUM(v) FROM sparse GROUP BY k % 3")
    db.execute("CREATE TABLE gbig (g INTEGER, v INTEGER)")
    db.execute("INSERT INTO gbig SELECT x % 2, CASE WHEN x % 2 = 0 THEN 2000000000 ELSE 1 END "
               "FROM generate_series(1, 100) AS g(x)")
    # A sum of INTEGERs is a BIGINT, past 2^31 too, in both scans.
    got = both(db, "SELECT g, SUM(v) FROM gbig GROUP BY g")
    CHECKS[0] += 1
    assert sorted(got) == [(0, 100000000000), (1, 50)], got
    both(db, "SELECT g, SUM(v) FROM gbig WHERE g = 1 GROUP BY g")
    for mode in ("on", "off"):
        db.execute("SET columnar_scans = " + mode)
        db.execute("BEGIN")
        # A declared cursor lasts; OPEN and CLOSE run it.
        db.execute("DECLARE cur_%s CURSOR FOR SELECT v, COUNT(*), MAX(w) FROM f GROUP BY v" % mode)
        db.execute("OPEN cur_" + mode)
        pages = [db.execute("FETCH 7 FROM cur_" + mode) for _ in range(9)]
        db.execute("CLOSE cur_" + mode)
        db.execute("COMMIT")
        if mode == "on":
            first = pages
    CHECKS[0] += 1
    assert first == pages and sum(len(p) for p in pages) == 50, (first, pages)
    db.execute("SET columnar_scans = on")
    # Tables a query fills again as it runs (derived tables, CTEs,
    # recursive queries, transition tables) are never mirrored.
    db.execute("CREATE TABLE cb (id INTEGER PRIMARY KEY, grp INTEGER, val INTEGER)")
    db.execute("INSERT INTO cb SELECT x, x % 20, (x * 7919) % 1000 FROM generate_series(1, 4000) AS g(x)")
    for g in (5, 6, 5, 11):
        both(db, "SELECT MAX(s), COUNT(*), SUM(s) FROM (SELECT SUM(val) OVER (ORDER BY id ROWS BETWEEN 9 "
                 "PRECEDING AND CURRENT ROW) AS s FROM cb WHERE grp = ?) AS q", (g,))
        both(db, "WITH w AS (SELECT val, grp FROM cb WHERE grp = ? ORDER BY val) "
                 "SELECT grp, COUNT(*), MIN(val), MAX(val) FROM w GROUP BY grp", (g,))
        both(db, "SELECT COUNT(*), SUM(n) FROM (SELECT id % ? AS n FROM cb ORDER BY 1) AS q WHERE n > 1", (g,))
    both(db, "WITH RECURSIVE r(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM r WHERE n < 300) "
             "SELECT SUM(n), COUNT(*), MAX(n) FROM r WHERE n % 3 = 1")
    db.execute("CREATE TABLE seen (k INTEGER, total INTEGER)")
    db.execute("CREATE TRIGGER tot AFTER INSERT ON cb REFERENCING NEW TABLE AS nt FOR EACH STATEMENT "
               "INSERT INTO seen SELECT COUNT(*), SUM(val) FROM nt")
    for k in range(3):
        db.execute("INSERT INTO cb SELECT x, x % 20, x * (?) FROM generate_series(?, ?) AS g(x)",
                   (k + 1, 5000 + 100 * k, 5000 + 100 * k + 79))
    got = db.execute("SELECT k, total FROM seen")
    CHECKS[0] += 1
    assert got == [(80, 80 * (5000 + 5079) // 2 * 1), (80, 2 * 80 * (5100 + 5179) // 2), (80, 3 * 80 * (5200 + 5279) // 2)], got
    # Rows a scan filters by other means than the WHERE: policies, samples,
    # versions, partitions, views, ordered derived tables.
    db.execute("CREATE TABLE docs (id INTEGER PRIMARY KEY, x INTEGER, owner TEXT)")
    db.execute("INSERT INTO docs SELECT g, g % 100, CASE WHEN g % 3 = 0 THEN 'bob' ELSE 'ann' END "
               "FROM generate_series(0, 999) AS t(g)")
    db.execute("CREATE ROLE ann")
    db.execute("GRANT SELECT ON docs TO ann")
    db.execute("ALTER TABLE docs ENABLE ROW LEVEL SECURITY")
    db.execute("CREATE POLICY mine ON docs USING (owner = CURRENT_USER)")
    db.execute("CREATE POLICY low ON docs AS RESTRICTIVE USING (x < 50)")
    db.execute("SET SESSION AUTHORIZATION ann")
    both(db, "SELECT COUNT(*), SUM(x) FROM docs")
    both(db, "SELECT x % 5, COUNT(*) FROM docs WHERE x > 10 GROUP BY x % 5")
    db.execute("SET SESSION AUTHORIZATION DEFAULT")
    both(db, "SELECT COUNT(*), SUM(x) FROM docs TABLESAMPLE BERNOULLI (50) REPEATABLE (7)")
    db.execute("CREATE TABLE sv (id INTEGER PRIMARY KEY, x INTEGER, vs TIMESTAMP(6) GENERATED ALWAYS AS ROW START, "
               "ve TIMESTAMP(6) GENERATED ALWAYS AS ROW END, PERIOD FOR SYSTEM_TIME (vs, ve)) WITH SYSTEM VERSIONING")
    db.execute("INSERT INTO sv (id, x) SELECT g, g FROM generate_series(0, 199) AS t(g)")
    db.execute("UPDATE sv SET x = x + 1000 WHERE id < 100")
    db.execute("DELETE FROM sv WHERE id > 180")
    both(db, "SELECT COUNT(*), SUM(x) FROM sv")
    both(db, "SELECT x % 3, COUNT(*), SUM(id) FROM sv FOR SYSTEM_TIME ALL GROUP BY x % 3")
    db.execute("CREATE TABLE ev (id INTEGER, k INTEGER NOT NULL, v INTEGER) PARTITION BY RANGE (k)")
    db.execute("CREATE TABLE ev1 PARTITION OF ev FOR VALUES FROM (0) TO (500)")
    db.execute("CREATE TABLE ev2 PARTITION OF ev FOR VALUES FROM (500) TO (1000)")
    db.execute("INSERT INTO ev SELECT g, g % 1000, g % 7 FROM generate_series(0, 2999) AS t(g)")
    for sql in ("SELECT COUNT(*), SUM(v), MAX(k) FROM ev WHERE k < 700", "SELECT v, COUNT(*), SUM(k) FROM ev GROUP BY v",
                "SELECT COUNT(*), SUM(v) FROM ev1", "SELECT k % 4, SUM(v) FROM ev2 GROUP BY k % 4"):
        both(db, sql)
    db.execute("CREATE VIEW vv AS SELECT id, v FROM f WHERE v > 3")
    for sql in ("SELECT v, COUNT(*) FROM vv GROUP BY v",
                "SELECT v, COUNT(*) FROM (SELECT * FROM f ORDER BY id DESC LIMIT 400) d GROUP BY v",
                "SELECT v, SUM(id) FROM f GROUP BY v ORDER BY v DESC LIMIT 3"):
        both(db, sql)
    db.execute("CREATE TABLE big (v INTEGER)")
    db.execute("INSERT INTO big SELECT 2000000000 FROM generate_series(1, 100)")
    got = both(db, "SELECT SUM(v) FROM big")
    CHECKS[0] += 1
    assert got == [(200000000000,)], got
    db.execute("SET columnar_scans = on")
    CHECKS[0] += 1
    assert db.execute("SHOW columnar_scans") == [("on",)]
    db.close()


def memory(dsadb):
    # Mirrors are a cache: under the memory limit, as many rows fit with
    # them as without.
    reached = {}
    for mode in ("on", "off"):
        db = dsadb.connect(memory_limit=3 << 20)
        db.execute("SET columnar_scans = " + mode)
        db.execute("CREATE TABLE m (id INTEGER PRIMARY KEY, v INTEGER, w INTEGER)")
        n = 0
        inside = False
        try:
            while True:
                db.execute("BEGIN")
                inside = True
                db.executemany("INSERT INTO m VALUES (?, ?, ?)", [(n + i, i, i * 2) for i in range(250)])
                db.execute("COMMIT")
                inside = False
                n += 250
                db.execute("SELECT SUM(v), COUNT(*), MAX(w) FROM m")
                db.execute("SELECT v % 10, SUM(w) FROM m WHERE v < 100 GROUP BY v % 10")
        except dsadb.Error as e:
            assert "memory" in str(e), e
        # At the limit, a transaction can still end.
        if inside:
            db.execute("ROLLBACK")
        reached[mode] = n
        db.close()
    CHECKS[0] += 1
    assert reached["on"] == reached["off"] and reached["on"] > 1000, reached


def main():
    dsadb = load(sys.argv[1])
    count = int(sys.argv[2]) if len(sys.argv) > 2 else 6
    fixed(dsadb)
    memory(dsadb)
    decimal_rounds(dsadb, max(2, count // 2))
    with tempfile.TemporaryDirectory() as root:
        rounds(dsadb, count, root)
    print("columnar checks passed: %d over %d rounds" % (CHECKS[0], count))


if __name__ == "__main__":
    main()
