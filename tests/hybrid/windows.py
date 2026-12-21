"""Whole-partition analytics on the exact candidate stream, checked against SQLite."""
from contextlib import closing
from decimal import Decimal
import importlib.util
import random
import sqlite3
import sys

spec = importlib.util.spec_from_file_location('dsadb', sys.argv[1])
dsadb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dsadb)

TABLE = """CREATE TABLE offer(
    id INTEGER PRIMARY KEY, tenant INTEGER, region INTEGER, price INTEGER, cost INTEGER,
    active BOOLEAN, body TEXT, site TEXT, v VECTOR(2))"""
INDEXES = ("CREATE INDEX prices ON offer(price)",
           "CREATE INDEX terms ON offer USING gin(to_tsvector('simple',body))",
           "CREATE INDEX locations ON offer USING rtree(site)")
WHERE = """ FROM offer WHERE tenant=? AND price<=?
    AND to_tsvector('simple',body) @@ to_tsquery('simple',?)
    AND ST_Within(site,ST_MakeEnvelope(0,0,10,10))"""
ORDER = " ORDER BY v <-> '[0,0]', id LIMIT ? OFFSET ?"
# SQLite sees the source token, coordinates and squared length as ordinary
# columns. It runs its own filters, windowing, ordering and pagination.
SQLITE_WHERE = """ FROM offer WHERE tenant=? AND price<=? AND body=?
    AND x>0 AND x<10 AND y>0 AND y<10"""
SQLITE_ORDER = " ORDER BY d2, id LIMIT ? OFFSET ?"
PART = " OVER (PARTITION BY region)"
MEASURES = ("COUNT(*)", "COUNT(cost)", "SUM(cost)", "MIN(cost)", "MAX(cost)", "AVG(cost)",
            "COUNT(*) FILTER (WHERE active)", "SUM(cost) FILTER (WHERE active)",
            "MIN(cost) FILTER (WHERE active)", "MAX(cost) FILTER (WHERE active)",
            "AVG(cost) FILTER (WHERE active)", "COUNT_IF(active)")
COLUMNS = ", ".join(m + PART for m in MEASURES) + ", COUNT(*) OVER (), MAX(id) OVER ()"
QUERY = "SELECT id, " + COLUMNS + WHERE + ORDER
REFERENCE = ("SELECT id, " + COLUMNS.replace("COUNT_IF(active)", "COUNT(*) FILTER (WHERE active)")
             + SQLITE_WHERE + SQLITE_ORDER)


def rows(seed, n):
    rng = random.Random(seed)
    ids = list(range(1, n+1))
    rng.shuffle(ids)
    for i in ids:
        region = rng.choice((None, -1, 0, 1, 2, 3))
        cost = rng.choice((None, -13, -2, 0, 4, 17, 10000000)) if region != -1 else None
        active = rng.choice((True, False, None)) if region != 3 else None
        token = rng.choice(("bike", "bike", "car", "van", None))
        x, y = rng.randrange(-1, 12), rng.randrange(-1, 12)
        if i % 23 == 0:
            x = y = None
        dx, dy = rng.randrange(-3, 4), rng.randrange(-3, 4)
        yield (i, i%3, region, i%121, cost, active, token, x, y, dx, dy)


def insert(db, ref, records):
    records = list(records)
    db.executemany("INSERT INTO offer VALUES(?,?,?,?,?,?,?,?,?)", [
        (*r[:7], None if r[7] is None else f'POINT({r[7]} {r[8]})', f'[{r[9]},{r[10]}]')
        for r in records])
    ref.executemany("INSERT INTO offer VALUES(?,?,?,?,?,?,?,?,?,?)",
                    [(*r[:9], r[9]**2 + r[10]**2) for r in records])


def compare(db, ref, params, query=QUERY, reference=REFERENCE):
    expected = ref.execute(reference, params).fetchall()
    result = db.execute(query, params)
    stats = db.search_stats
    assert len(result) == len(expected), (params, len(result), len(expected))
    for got, want in zip(result, expected):
        assert len(got) == len(want)
        for actual, value in zip(got, want):
            if isinstance(actual, Decimal) and isinstance(value, float):
                assert abs(float(actual) - value) <= 1.01e-6, (params, got, want)
            else:
                assert actual == value, (params, got, want)
    return stats


def verify(db, ref):
    params = (1, 34, 'bike', 4, 1)
    # Check every new kind alone. The cached statement must honor SET at execution.
    for measure in MEASURES:
        sql = "SELECT id, " + measure + PART + WHERE + ORDER
        check = ("SELECT id, " + measure.replace("COUNT_IF(active)", "COUNT(*) FILTER (WHERE active)")
                 + PART + SQLITE_WHERE + SQLITE_ORDER)
        for enabled in (False, True):
            db.execute("SET hybrid_search=" + ("on" if enabled else "off"))
            stats = compare(db, ref, params, sql, check)
            assert stats["range_used"] and stats["text_used"] == stats["spatial_used"] == enabled, (sql, stats)
    for arg in ("MAX(id) OVER (ORDER BY id)", "COUNT_IF(active) OVER (PARTITION BY region ORDER BY id)",
                "MIN(cost) OVER (), ROW_NUMBER() OVER (ORDER BY id)"):
        sql = "SELECT id, " + arg + WHERE + ORDER
        check = ("SELECT id, " + arg.replace("COUNT_IF(active)", "COUNT(*) FILTER (WHERE active)")
                 + SQLITE_WHERE + SQLITE_ORDER)
        stats = compare(db, ref, params, sql, check)
        assert stats["spatial_used"] and stats["text_used"], stats
    for arg in ("MIN(cost+1) OVER ()", "MAX(id) OVER (ORDER BY id+1)",
                "AVG(cost) FILTER (WHERE active AND tenant=1) OVER ()",
                "COUNT_IF(active) OVER (PARTITION BY region+1 ORDER BY id)",
                "MIN(cost) OVER (), ROW_NUMBER() OVER ()"):
        result = db.execute("SELECT id, " + arg + WHERE + ORDER, params)
        assert result and not db.search_stats["spatial_used"] and not db.search_stats["text_used"], arg


def exercise(db, ref):
    db.execute(TABLE)
    ref.execute("CREATE TABLE offer(id INTEGER PRIMARY KEY,tenant,region,price,cost,active,body,x,y,d2)")
    insert(db, ref, rows(9441, 580))
    for sql in INDEXES:
        db.execute(sql)
    verify(db, ref)
    rng = random.Random(9913)
    comparisons = 0

    def paired(params):
        nonlocal comparisons
        for switch in ("off", "on"):
            db.execute("SET hybrid_search=" + switch)
            stats = compare(db, ref, params)
            if switch == "off":
                assert not stats["spatial_used"] and not stats["text_used"]
            comparisons += 1

    paired((1, 120, 'bike', 1000, 0))
    paired((1, 100, 'unknown', 10, 4))
    paired((1, 50, 'car', 0, 0))
    paired((1, -1, 'bike', 10, 0))
    for cycle in range(10):
        for conn in (db, ref):
            conn.execute("BEGIN")
            conn.execute("SAVEPOINT edit")
        # Update postings, points and aggregate inputs, including the 64/65 delta boundary.
        for ident in rng.sample(range(1, 581), (3, 16, 64, 65, 80)[cycle % 5]):
            x, y = rng.randrange(11), rng.randrange(11)
            values = (rng.choice(("bike", "van", None)), rng.randrange(121),
                      rng.choice((None, 42, -4)), rng.choice((True, False, None)))
            prefix = "UPDATE offer SET body=?,price=?,cost=?,active=?,"
            db.execute(prefix + "site=? WHERE id=?", (*values, f'POINT({x} {y})', ident))
            ref.execute(prefix + "x=?,y=? WHERE id=?", (*values, x, y, ident))
        for _ in range(9):
            paired((rng.randrange(3), rng.choice((0, 7, 17, 39, 90, 120)),
                    rng.choice(("bike", "car", "van")), rng.randrange(1, 21), rng.randrange(10)))
        for conn in (db, ref):
            if cycle % 2:
                conn.execute("ROLLBACK TO SAVEPOINT edit")
            conn.execute("COMMIT")
        paired((1, 34, 'bike', 4, 1))
    for conn in (db, ref):
        conn.execute("DELETE FROM offer WHERE id%11=0")
    insert(db, ref, [row for row in rows(3, 580) if row[0] % 11 == 0])
    paired((0, 65, 'bike', 500, 0))
    db.integrity_check()
    # Row policies must affect every aggregate. Search counters remain redacted.
    for stmt in ("CREATE USER reader", "GRANT SELECT ON offer TO PUBLIC",
                 "ALTER TABLE offer ENABLE ROW LEVEL SECURITY",
                 "CREATE POLICY visible ON offer TO PUBLIC USING (id<300)",
                 "SET SESSION AUTHORIZATION reader"):
        db.execute(stmt)
    stats = compare(db, ref, (1, 40, 'bike', 20, 0), reference=REFERENCE.replace("WHERE tenant", "WHERE id<300 AND tenant"))
    assert stats['redacted'] and not any(v for k, v in stats.items() if k != 'redacted')
    print(f"Window inputs: {comparisons} paired-mode queries, {2*len(MEASURES)} aggregate checks, "
          "3 ordered checks, 5 fallbacks and row security matched")


def delta_limit(db):
    """Retune a shared tree before and after consuming its pending changes."""
    db.execute("SET hybrid_search=on")
    db.execute("SET spatial_delta_limit=0")
    db.execute("CREATE TABLE places(id INTEGER PRIMARY KEY, site TEXT)")
    db.execute("INSERT INTO places SELECT n,'POINT(4 4)' FROM generate_series(1,4200) AS t(n)")
    db.execute("CREATE INDEX locations ON places USING rtree(site)")
    query = """SELECT id, COUNT(*) OVER (), MIN(id) OVER (), MAX(id) OVER ()
               FROM places WHERE ST_Intersects(site,ST_MakeEnvelope(0,0,10,10))
               ORDER BY id LIMIT 2 OFFSET 1"""

    def check(excluded, delta, builds=0):
        result = db.execute(query)
        assert result == [(excluded+i, 4200-excluded, excluded+1, 4200) for i in (2, 3)], result
        stats = db.search_stats
        assert stats['spatial_used'] and stats['spatial_candidates'] == 4200-excluded, stats
        assert (stats['spatial_delta'], stats['spatial_builds']) == (delta, builds), stats
        db.integrity_check()

    outside = "UPDATE places SET site='POINT(20 20)' WHERE "
    check(0, 0, 1)
    db.execute(outside + "id=1")
    check(1, 0, 1)
    db.execute("SET spatial_delta_limit=2")
    check(1, 0)
    db.execute(outside + "id=2")
    db.execute("UPDATE places SET site=NULL WHERE id=2")
    db.execute("SET spatial_delta_limit=512")
    check(2, 1)
    db.execute(outside + "id=3")
    db.execute("SET spatial_delta_limit=2")
    check(3, 2)
    db.execute("BEGIN")
    db.execute("SET LOCAL spatial_delta_limit=4096")
    check(3, 2)
    db.execute(outside + "id BETWEEN 4 AND 4097")
    check(4097, 4096)
    db.execute(outside + "id=4098")
    check(4098, 0, 1)
    db.execute("ROLLBACK")
    assert db.execute("SHOW spatial_delta_limit") == [('2',)]
    check(3, 0, 1)
    db.execute("RESET spatial_delta_limit")
    check(3, 0)
    db.execute(outside + "id BETWEEN 4 AND 67")
    check(67, 64)
    db.execute("SET spatial_delta_limit=1")
    check(67, 0, 1)
    db.execute(outside + "id=68")
    check(68, 1)
    db.execute("UPDATE places SET site=NULL WHERE id=69")
    check(69, 0, 1)
    print("Spatial limits: resize, rebind, 0/1/2/64/512/4096, overflow and rollback matched")


def sparse(db):
    # The first and last hits span 32769 slots, one more bit than fits
    # the small point mask. Both intersections must work as sorted lists.
    db.execute("SET hybrid_search=on")
    db.execute("CREATE TABLE sparse(id INTEGER PRIMARY KEY, price INTEGER, body TEXT, site TEXT)")
    db.execute("""INSERT INTO sparse SELECT n, n%1024,
                  CASE WHEN n%2048=1 THEN 'bike' ELSE 'car' END,
                  CASE WHEN n%4096=1 OR n%5000=0 THEN 'POINT(4 4)' ELSE NULL END
                  FROM generate_series(1,32769) AS t(n)""")
    db.execute("CREATE INDEX costs ON sparse(price)")
    db.execute("CREATE INDEX words ON sparse USING gin(to_tsvector('simple',body))")
    db.execute("CREATE INDEX points ON sparse USING rtree(site)")
    result = db.execute("""SELECT id, MIN(id) OVER (), MAX(id) OVER (), COUNT(*) OVER ()
        FROM sparse WHERE price<=1 AND to_tsvector('simple',body) @@ to_tsquery('simple','bike')
        AND ST_Intersects(site,ST_MakeEnvelope(0,0,10,10)) ORDER BY id""")
    stats = db.search_stats
    assert result == [(i, 1, 32769, 9) for i in range(1, 32770, 4096)]
    assert stats['text_used'] and stats['range_used'] and stats['spatial_used'], stats
    assert stats['candidates'] == 9 and stats['spatial_candidates'] == 15, stats
    print("Sparse intersections: ordered slots and full point counter matched")


# These cases check the point step's work wherever a list may take it
# (hybrid_point_step always); tests/hybrid.py checks the default's choice.
with closing(dsadb.connect(memory_limit=64 << 20)) as connection:
    connection.execute("SET hybrid_point_step = always")
    with closing(sqlite3.connect(":memory:", isolation_level=None)) as sqlite:
        exercise(connection, sqlite)
for case in (delta_limit, sparse):
    with closing(dsadb.connect(memory_limit=96 << 20)) as connection:
        connection.execute("SET hybrid_point_step = always")
        case(connection)
