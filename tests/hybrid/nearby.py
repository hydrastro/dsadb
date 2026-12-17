"""Planar distance search. Compare closed-box candidates to exact SQL and a point oracle."""
from contextlib import closing
import importlib.util
import math
import random
import sys

spec = importlib.util.spec_from_file_location('dsadb', sys.argv[1])
dsadb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dsadb)
checks = 0


def paired(db, condition, args=(), want=None, indexed=True, columns='id', hits=None):
    global checks
    sql = f"SELECT {columns} FROM places WHERE {condition} ORDER BY id"
    db.execute("SET hybrid_search=off")
    ref = db.execute(sql, args)
    assert not db.search_stats['spatial_used']
    db.execute("SET hybrid_search=on")
    got = db.execute(sql, args)
    stats = db.search_stats
    assert got == ref and (want is None or got == want), (sql, args, got[:5], ref[:5], stats)
    assert stats['spatial_used'] == indexed, (sql, args, stats)
    if hits is not None:
        assert stats['spatial_candidates'] == hits, (hits, stats)
    checks += 1
    return stats


def points(db):
    rng = random.Random(2310)
    coords = [(0, 0), (3, 4), (4, 4), (-3, -4), (5, 0), (-5, 0), (0, 5), (0, -5)]
    coords += [(rng.randrange(-50, 51), rng.randrange(-50, 51)) for _ in range(830)]
    db.execute("CREATE TABLE places(id INTEGER PRIMARY KEY, site TEXT)")
    db.executemany("INSERT INTO places VALUES(?,?)",
                   [(i, f'POINT({x} {y})') for i, (x, y) in enumerate(coords)])
    db.execute("INSERT INTO places VALUES(990,NULL)")
    db.execute("CREATE INDEX locations ON places USING rtree(site)")
    for i in range(36):
        x, y = (0, 0) if i < 6 else (rng.randint(-80, 80), rng.randint(-80, 80))
        radius = (5, 0, 2, 1, 200, 3)[i % 6] if i < 6 else rng.randint(0, 26)
        distances = [(j, (a-x)**2 + (b-y)**2) for j, (a, b) in enumerate(coords)]
        square = sum(abs(a-x) <= radius and abs(b-y) <= radius for a, b in coords)
        center = f'POINT({x} {y})'
        for op, args, compare in (
                ('ST_DWithin(site,ST_Point(?,?),?)', (x, y, radius), lambda d, r: d <= r),
                ('ST_DWithin(?,site,?)', (center, radius), lambda d, r: d <= r),
                ('ST_Distance(site,?) < ?', (center, radius), lambda d, r: d < r),
                ('? >= ST_Distance(?,site)', (radius, center), lambda d, r: d <= r),
                ('ST_Distance(site,?) = ?', (center, radius), lambda d, r: d == r)):
            want = [(j,) for j, d in distances if compare(d, radius**2)]
            paired(db, op, args, want, hits=square)
    for r in (-1, None, 1e105):
        paired(db, 'ST_DWithin(site,?,?)', ('POINT(0 0)', r), indexed=False)
    paired(db, 'ST_DWithin(site,?,?)', (None, 5), [], False)
    paired(db, 'ST_DWithin(site,?,?)', ('POINT EMPTY', 5), [], False)
    paired(db, 'ST_DWithin(site,ST_Point(0,0),? + 1)', (4,))
    paired(db, 'ST_DWithin(site,ST_Point(0,0),CAST(? AS DOUBLE PRECISION))', (5,))
    paired(db, 'ST_DWithin(site,?,?)', ('POINT(0 0)', math.nextafter(5, 0)),
           [(j,) for j,(a,b) in enumerate(coords) if a*a+b*b<25])
    # The float subtraction rounds 1e16 - (-1) to 1e16. Expanding the
    # search square by exactly 1e16 would lose this scalar match at x=-1.
    db.execute("INSERT INTO places VALUES(992,'POINT(-1 0)')")
    for center, r in (('POINT(1e16 0)', 1e16), ('POINT(0 0)', 1e-150)):
        paired(db, 'ST_DWithin(site,?,?)', (center, r))
    for geo in ('LINESTRING(-5 1,5 1)', 'POLYGON((0 0,0 6,6 6,6 0,0 0))',
                'MULTIPOINT((0 0),(5 5))', 'GEOMETRYCOLLECTION(POINT(1 1),POINT(2 2))'):
        for r in (0, 2.5):
            paired(db, 'ST_DWithin(site,?,?)', (geo, r))
        for name in ('ST_Touches', 'ST_Equals', 'MBRIntersects', 'MBRWithin', 'MBRContains', 'MBREquals'):
            paired(db, name + '(site,?)', (geo,))
    for expr in ("ST_Distance(site,'POINT(0 0)')>5", "5<=ST_Distance(site,'POINT(0 0)')",
                 "ST_DistanceSphere(site,'POINT(0 0)')<=5", "ST_DWithin(site,'POINT(0 0)',id)",
                 "NOT ST_DWithin(site,'POINT(0 0)',5)", "ST_DWithin(site,'POINT(0 0)',5) OR id=7",
                 "MBRDisjoint(site,'POINT(0 0)')"):
        paired(db, expr, indexed=False)
    for condition in ("ST_DWithin(site,ST_Point(0,0),5)",
                      "ST_Intersects(site,ST_MakeEnvelope(-5,-5,5,5))"):
        paired(db, condition, columns="""id,ST_Point(id,0),ST_Point(0,0),ST_Point(0,0,4326),
                ST_MakeEnvelope(-5,-5,5,5),ST_MakeEnvelope(-5,-5,5,id),
                ST_Distance(site,ST_Point(3,4)),ST_Intersects(site,ST_MakeEnvelope(-1,-1,1,1))""")
    # Same prepared condition across pending changes, an invalid point and undo.
    q = 'ST_DWithin(site,?,?)'
    args = ('POINT(0 0)', 5)
    db.execute('BEGIN')
    db.execute("UPDATE places SET site='POINT(0 0)' WHERE id=2")
    db.execute("UPDATE places SET site=NULL WHERE id=0")
    db.execute("DELETE FROM places WHERE id=1")
    assert paired(db, q, args)['spatial_delta'] >= 3
    db.execute("UPDATE places SET site='LINESTRING(0 0,2 2)' WHERE id=3")
    paired(db, q, args, indexed=False)
    db.execute("ROLLBACK")
    paired(db, q, args)
    for shape in ('broken', 'SRID=4326;POINT(0 0)'):
        for mode in ('off','on'):
            db.execute("SET hybrid_search=" + mode)
            try:
                db.execute("SELECT id FROM places WHERE " + q, (shape, 3))
            except dsadb.Error as e:
                assert e.sqlstate == '22023', e
            else:
                raise AssertionError(shape)
        paired(db, q, args)
    db.integrity_check()


def expressions(db):
    db.execute("CREATE TABLE places(id INTEGER PRIMARY KEY, site TEXT)")
    db.execute("INSERT INTO places VALUES(1,'POINT(1 0)'),(2,'POINT(0 0)'),(3,'POINT(2 1)'),(4,NULL)")
    db.execute("CREATE INDEX locations ON places USING rtree(ST_GeomFromText(site,4326))")
    q = "ST_DWithin(ST_GeomFromText(site,4326),ST_SetSRID(ST_Point(?,?),4326),?)"
    paired(db, q, (0,0,1), [(1,), (2,)])
    paired(db, q, (2,1,0), [(3,)])
    plan = db.execute("EXPLAIN SELECT id FROM places WHERE " + q, (1,0,1))[0][0]
    assert 'RTREE CANDIDATES WITH RECHECK locations (RADIUS)' in plan, plan
    db.integrity_check()


for test in (points, expressions):
    with closing(dsadb.connect()) as conn:
        test(conn)
print(f"Nearby search: {checks} index/scan comparisons, radius boundaries, SRIDs, expressions and undo matched")
