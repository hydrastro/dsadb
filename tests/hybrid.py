"""Independent exact ranking oracle for text, range, geometry and vector plans."""
import importlib.util
import math
import os
import random
import sys
import tempfile

spec = importlib.util.spec_from_file_location('dsadb', sys.argv[1])
dsadb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dsadb)
checks = 0

SCHEMA = """CREATE TABLE products (
    id INTEGER PRIMARY KEY, tenant INTEGER, cents INTEGER, body TEXT,
    site TEXT, embedding VECTOR(3))"""
TEXT = "CREATE INDEX terms ON products USING GIN (to_tsvector('simple', body))"
SPACE = "CREATE INDEX sites ON products USING rtree (ST_GeomFromText(site,4326))"
PRICE = "CREATE INDEX price_ix ON products (cents)"
SEARCH = """SELECT id, embedding <-> ? AS dist FROM products
    WHERE tenant = ? AND cents <= ?
    AND to_tsvector('simple', body) @@ to_tsquery('simple', ?)
    AND ST_Within(ST_GeomFromText(site, 4326), ST_MakeEnvelope(10,40,20,50,4326))
    AND embedding IS NOT NULL
    ORDER BY dist, id LIMIT ? OFFSET ?"""


def connect(**kwargs):
    """These cases check the point step's work wherever a list may take
    it (hybrid_point_step always); point_step_costs checks the default."""
    db = dsadb.connect(**kwargs)
    db.execute("SET hybrid_search=on")
    db.execute("SET hybrid_point_step=always")
    return db


def expected(rows, vector, tenant, ceiling, word, k, offset):
    ranked = []
    for i, (t, price, body, xy, emb) in rows.items():
        if t != tenant or price is None or price > ceiling or word not in (body or '').split():
            continue
        if not xy or not (10 < xy[0] < 20 and 40 < xy[1] < 50) or emb is None:
            continue
        ranked.append((math.sqrt(sum((a-b)**2 for a, b in zip(vector, emb))), i))
    return [(i, d) for d, i in sorted(ranked)[offset:offset+k]]


def insert(db, rows):
    db.executemany("INSERT INTO products VALUES (?,?,?,?,?,?)",
                   [(i, t, price, body, 'POINT(%d %d)' % xy if xy else None, emb)
                    for i, (t, price, body, xy, emb) in rows.items()])


def compare(db, rows, args):
    global checks
    want = expected(rows, *args)
    got = db.execute(SEARCH, args)
    assert got == want, (args, got[:5], want[:5])
    vec, t, price, word, k, off = args
    literal = SEARCH.replace('?', "'[%d,%d,%d]'" % tuple(vec), 1)
    for value in (t, price, "'"+word+"'", k, off):
        literal = literal.replace('?', str(value), 1)
    assert db.execute(literal) == want, literal
    checks += 2


def fixed():
    rows = {
        1: (1, 1500, 'blue bike', (11,42), [3,0,0]),
        2: (1, 3400, 'new bike', (12,42), [0,0,1]),
        3: (1, 500, 'bike', (10,43), [0,0,0]),
        4: (1, 1000, 'bike', (15,42), [0,2,0]),
        5: (1, 1700, 'bike', (14,41), [0,0,2]),
        6: (2, 1000, 'bike', (16,45), [0,0,0]),
        7: (1, 1500, 'red car', (16,45), [0,0,0]),
        8: (1, 1000, 'red bike', (17,44), [4,0,0]),
        9: (1, 500, 'bike', None, [0,0,0]),
        10: (1, 500, 'bike', (12,42), None),
    }
    args = ([0.,0.,0.],1,2000,'bike',3,0)
    with tempfile.TemporaryDirectory() as root:
        path = os.path.join(root, 'db')
        db = connect(live=path)
        db.execute(SCHEMA)
        insert(db, rows)
        compare(db, rows, args)
        db.execute(TEXT)
        compare(db, rows, args)
        db.execute(PRICE)
        compare(db, rows, args)
        db.execute(SPACE)
        compare(db, rows, args)
        assert db.search_stats['spatial_used'], db.search_stats
        db.execute("BEGIN")
        db.execute("SAVEPOINT tmp")
        db.execute("UPDATE products SET site='POINT(11 41)' WHERE id=3")
        compare(db, rows | {3: rows[3][:3]+((11,41),rows[3][4])}, args)
        db.execute("ROLLBACK TO tmp")
        compare(db, rows, args)
        db.execute("UPDATE products SET cents=1800 WHERE id=2")
        db.execute("DELETE FROM products WHERE id=4")
        db.execute("UPDATE products SET body='car' WHERE id=5")
        db.execute("COMMIT")
        rows[2] = (1,1800) + rows[2][2:]
        del rows[4]
        rows[5] = rows[5][:2] + ('car',) + rows[5][3:]
        compare(db, rows, args)
        db.execute("BEGIN")
        db.execute("UPDATE products SET body='bike' WHERE id=7")
        local = dict(rows)
        local[7] = rows[7][:2] + ('bike',) + rows[7][3:]
        compare(db, local, args)
        db.execute("ROLLBACK")
        compare(db, rows, args)
        db.close()
        db = connect(live=path)
        compare(db, rows, args)
        db.integrity_check()
        db.close()


def randomized():
    rng = random.Random(2023)
    vector = lambda: [float(rng.randrange(-4, 5)) for _ in range(3)]
    rows = {i: (rng.choice([1,1,1,2]), rng.choice([None, rng.randrange(120), 50, 100]),
                rng.choice(['bike car','bike','bus','blue bike','car',None]),
                (rng.randrange(10,21),rng.randrange(40,51)), vector()) for i in range(1,514)}
    workload = [(vector(),rng.choice([1,2]),rng.choice([-1,15,49,50,90,120]),
                 rng.choice(['bike','bus','car','absent']),rng.choice([1,5,50,150]),
                 rng.choice([0,2])) for _ in range(70)]
    db = connect()
    db.execute(SCHEMA)
    insert(db, rows)
    for ddl in [None,PRICE,TEXT,SPACE,'DROP INDEX price_ix','DROP INDEX terms']:
        if ddl:
            db.execute(ddl)
        for args in workload:
            compare(db, rows, args)
    db.close()


def indexes():
    db = connect()
    db.execute("CREATE TABLE t(id INTEGER PRIMARY KEY, geo TEXT, v VECTOR(2))")
    db.execute("INSERT INTO t VALUES (1,'POINT(0 0)','[1,2]'),(2,'POINT(3 3)','[3,4]'),"
               "(3,'POINT(1 1)','[3,4]'),(4,NULL,NULL)")
    db.execute("CREATE INDEX geom ON t USING rtree (geo)")
    db.execute("CREATE INDEX vx ON t USING hnsw (v vector_l2_ops)")
    catalog = "SELECT declared_method, physical_index, rtree_built FROM dsadb_indexes WHERE indexname=?"
    assert db.execute(catalog, ('vx',)) == [('hnsw','secondary chains',False)]
    assert db.execute(catalog, ('geom',)) == [('rtree','secondary chains',False)]
    sql = "SELECT id FROM t WHERE ST_Intersects(geo,?) ORDER BY id"
    window = "POLYGON((0 0,0 2,2 2,2 0,0 0))"
    assert db.execute(sql,(window,)) == [(1,),(3,)]
    assert db.search_stats['spatial_candidates'] == 2
    assert db.execute(catalog, ('geom',)) == [('rtree','secondary chains',True)]
    plan = db.execute("EXPLAIN SELECT id FROM t WHERE ST_Intersects(geo,?) ORDER BY v <-> '[0,1]', id LIMIT 2",
                      (window,))[0][0]
    assert 'RTREE CANDIDATES WITH RECHECK' in plan and 'EXACT VECTOR RANK' in plan, plan
    for func, ids in [('ST_Contains',[(3,)]), ('ST_Covers',[(1,),(3,)])]:
        assert db.execute("SELECT id FROM t WHERE "+func+"(?,geo) ORDER BY id",(window,)) == ids
        assert db.search_stats['spatial_used']
    for arg, ids in [('POINT(3 3)',[(2,)]), ('POINT(9 9)',[]), (None,[]), (window,[(1,),(3,)])]:
        assert db.execute(sql,(arg,)) == ids
    for arg in ('bad', 'SRID=4326;POINT(1 1)'):
        try:
            db.execute(sql,(arg,))
        except dsadb.Error as e:
            assert e.sqlstate == '22023'
        else:
            raise AssertionError('missing geometry error')
    assert db.execute(sql.replace(' ORDER BY', ' OR id=2 ORDER BY'), (window,)) == [(1,),(2,),(3,)]
    assert not db.search_stats['spatial_used']
    assert db.execute(sql.replace('WHERE ', 'WHERE NOT '), (window,)) == [(2,)]
    assert not db.search_stats['spatial_used']
    db.execute("UPDATE t SET geo='LINESTRING(0 0,4 4)' WHERE id=2")
    assert db.execute(sql,(window,)) == [(1,),(2,),(3,)]
    assert not db.search_stats['spatial_used']
    db.execute("DELETE FROM t WHERE id=2")
    db.execute("VACUUM")
    assert db.execute(sql,(window,)) == [(1,),(3,)]
    assert db.search_stats['spatial_used']
    db.execute("BEGIN")
    db.execute("TRUNCATE TABLE t")
    db.execute("INSERT INTO t VALUES (7,'POINT(1 1)','[0,0]')")
    assert db.execute(sql,(window,)) == [(7,)]
    db.execute("ROLLBACK")
    assert db.execute(sql,(window,)) == [(1,),(3,)]
    copy = connect()
    for part in db.dump().split(';'):
        if part.strip():
            copy.execute(part)
    assert copy.execute(catalog, ('vx',)) == [('hnsw','secondary chains',False)]
    assert copy.execute(sql,(window,)) == [(1,),(3,)]
    assert copy.search_stats['spatial_used']
    copy.close()
    db.execute("CREATE USER alice")
    db.execute("GRANT SELECT ON t TO PUBLIC")
    db.execute("ALTER TABLE t ENABLE ROW LEVEL SECURITY")
    db.execute("CREATE POLICY access_t ON t TO PUBLIC USING (id=3)")
    db.execute("SET SESSION AUTHORIZATION alice")
    ranked = sql.replace('ORDER BY id', "ORDER BY v <-> '[1,2]', id LIMIT 1")
    assert db.execute(ranked,(window,)) == [(3,)]
    stats = db.search_stats
    assert stats['redacted'] and not any(v for k,v in stats.items() if k != 'redacted')
    db.execute("SET SESSION AUTHORIZATION DEFAULT")
    db.execute("DROP POLICY access_t ON t")
    db.execute("CREATE POLICY access_t ON t TO PUBLIC USING (id=1)")
    db.execute("SET SESSION AUTHORIZATION alice")
    assert db.execute(ranked,(window,)) == [(1,)]
    db.close()


def intersection():
    db = connect()
    db.execute(SCHEMA)
    rows = {i: (1,i, 'bike' if i%5==0 else 'van', (12,42) if i%3 else (55,20),
                [float(1001-i),0.,0.]) for i in range(1,1001)}
    insert(db,rows)
    for sql in [PRICE,TEXT,SPACE]:
        db.execute(sql)
    compare(db, rows, ([0.,0.,0.],1,250,'bike',5,0))
    stats = db.search_stats
    assert all(stats[k+'_used'] for k in ('range','text','spatial')), stats
    assert stats['range_candidates'] == 250 and stats['text_candidates'] == 200
    assert stats['spatial_candidates'] == 667 and stats['candidates'] == 34, stats
    assert stats['heap_bytes'] > 0
    assert stats['distance_calls'] == 34 and stats['score_reuses'] > 0, stats
    # The same cached statement changes path at execution, including SET LOCAL.
    db.execute("BEGIN")
    db.execute("SET LOCAL hybrid_search=off")
    compare(db, rows, ([0.,0.,0.],1,250,'bike',5,0))
    assert not db.search_stats['spatial_used'] and not db.search_stats['text_used']
    db.execute("ROLLBACK")
    compare(db, rows, ([0.,0.,0.],1,250,'bike',5,0))
    assert db.search_stats['spatial_used'] and db.search_stats['text_used']
    db.integrity_check()
    db.close()


def forced_lists():
    """Over 1,024 rows the lists are chosen by cost, the posting's length
    read from the index: a rare term with a narrow range reads both, a
    common term the range, a rare term with a wide range its posting.
    Each list forced (hybrid_candidates) gives the same rows."""
    db = connect()
    db.execute(SCHEMA)
    rows = {i: (1, i, 'van' + (' rare' if i % 512 == 1 else '') + (' half' if i % 2 == 0 else ''),
                (12, 42) if i % 3 else (55, 20), [float(i % 97), 0., 0.]) for i in range(1, 4097)}
    insert(db, rows)
    for sql in [PRICE, TEXT, SPACE]:
        db.execute(sql)
    cases = [(100, 'rare', 'intersect'), (100, 'van', 'range'), (4096, 'rare', 'text'), (2048, 'half', None)]
    lists = {'range': (True, False), 'text': (False, True), 'intersect': (True, True), 'scan': (False, False)}
    for ceiling, word, chosen in cases:
        for mode in ['auto', 'range', 'text', 'intersect', 'scan']:
            db.execute("SET hybrid_candidates = " + mode)
            compare(db, rows, ([0., 0., 0.], 1, ceiling, word, 5, 0))
            stats = db.search_stats
            used = (stats['range_used'], stats['text_used'])
            want = lists[chosen] if mode == 'auto' and chosen else lists.get(mode)
            if want:
                assert used == want, (ceiling, word, mode, stats)
            if mode == 'scan':
                assert not stats['spatial_used'] and not stats['candidates'], stats
    db.execute("SET hybrid_candidates = auto")
    db.integrity_check()
    db.close()


def narrow_spatial_probe():
    db = connect()
    db.execute(SCHEMA)
    rows = {i: (1, i, 'bike' if i%7 else 'van',
                (10,42) if i%3 == 0 else (12,42), [float(i%3),0.,0.])
            for i in range(1,513)}
    rows[2] = (1,2,'bike',None,[0.,0.,0.])
    rows[3] = (1,3,'bike',(15,42),None)
    insert(db, rows)
    for sql in [PRICE,TEXT,SPACE]:
        db.execute(sql)
    # A shorter LIMIT is not a bound on how many rows the filter must
    # consider. The early slots contain NULL, a boundary point and ties.
    narrow = ([0.,0.,0.],1,16,'bike',4,1)
    broad = ([0.,0.,0.],1,40,'bike',4,1)
    ready = "SELECT rtree_built FROM dsadb_indexes WHERE indexname='sites'"
    assert db.execute('SHOW hybrid_spatial_recheck_rows') == [('0',)]
    db.execute('SET hybrid_spatial_recheck_rows=16')
    compare(db, rows, narrow)
    stats = db.search_stats
    assert stats['range_used'] and stats['candidates'] == 16, stats
    assert not stats['spatial_used'] and not stats['spatial_builds'], stats
    assert db.execute(ready) == [(False,)]
    # Threshold and bound values are read on each execution of cached SQL.
    db.execute('BEGIN')
    db.execute('SET LOCAL hybrid_spatial_recheck_rows=15')
    got = db.execute(SEARCH, narrow)
    assert got == expected(rows, *narrow)
    stats = db.search_stats
    assert stats['spatial_used'] and stats['spatial_builds'] == 1, stats
    db.execute('ROLLBACK')
    assert db.execute(SEARCH, narrow) == got
    assert not db.search_stats['spatial_used']
    compare(db, rows, broad)
    assert db.search_stats['spatial_used']
    # Preserve the committed index view and uncommitted changes when
    # the planner switches paths, including after a nested rollback.
    db.execute('BEGIN')
    db.execute('SAVEPOINT before_edit')
    db.execute("UPDATE products SET site='POINT(11 41)' WHERE id=2")
    local = rows | {2: (1,2,'bike',(11,41),[0.,0.,0.])}
    compare(db, local, narrow)
    assert not db.search_stats['spatial_used']
    compare(db, local, broad)
    assert db.search_stats['spatial_used']
    db.execute('ROLLBACK TO before_edit')
    compare(db, rows, narrow)
    compare(db, rows, broad)
    db.execute('ROLLBACK')
    # No prior list: a spatial-only path is still eligible. Dropping
    # the price index can leave a text list that stands on its own.
    db.execute("DROP INDEX price_ix")
    assert db.execute("SELECT id FROM products WHERE ST_Within(ST_GeomFromText(site,4326), "
                      "ST_MakeEnvelope(10,40,20,50,4326)) ORDER BY id+0 LIMIT 2") == [(1,),(3,)]
    assert db.search_stats['spatial_used']
    rare = (1,2,3,4,5,6)
    db.execute("UPDATE products SET body='rare' WHERE id<=6")
    rows = rows | {i: rows[i][:2] + ('rare',) + rows[i][3:] for i in rare}
    compare(db, rows, ([0.,0.,0.],1,200,'rare',4,1))
    stats = db.search_stats
    assert stats['text_used'] and not stats['spatial_used'] and stats['candidates'] == 6, stats
    compare(db, rows, ([0.,0.,0.],1,200,'absent',4,1))
    stats = db.search_stats
    assert stats['text_used'] and not stats['spatial_used'] and stats['candidates'] == 0, stats
    try:
        db.execute('SET hybrid_spatial_recheck_rows=65')
    except dsadb.Error:
        pass
    else:
        raise AssertionError('spatial recheck cap exceeded')
    db.integrity_check()
    db.close()


def churn():
    rng = random.Random(77)
    db = connect()
    db.execute("CREATE TABLE places(id INTEGER PRIMARY KEY, geo TEXT)")
    db.execute("CREATE INDEX geo_idx ON places USING rtree (geo)")
    points = {i: (i%21, (i*3)%29) for i in range(250)}
    db.executemany("INSERT INTO places VALUES(?,?)", [(i, 'POINT(%d %d)' % p) for i,p in points.items()])
    query = "SELECT id FROM places WHERE ST_Intersects(geo,ST_MakeEnvelope(?,?,?,?)) ORDER BY id"

    def verify():
        global checks
        x,y = rng.randrange(15),rng.randrange(22)
        box = (x,y,x+6,y+7)
        expected = sorted((i,) for i,(a,b) in points.items() if x<=a<=x+6 and y<=b<=y+7)
        assert db.execute(query,box) == expected
        stats = db.search_stats
        assert stats['spatial_used'] and stats['spatial_candidates'] == len(expected), stats
        checks += 1
        return stats

    assert verify()['spatial_builds'] == 1
    for i in range(130):
        points[i] = (rng.randrange(22),rng.randrange(29))
        db.execute("UPDATE places SET geo=? WHERE id=?",('POINT(%d %d)' % points[i],i))
        stats = verify()
        assert stats['spatial_builds'] == int((i+1)%65 == 0), (i, stats)
        assert stats['spatial_delta'] == (i+1)%65
    for step in range(40):
        db.execute("BEGIN")
        before = points.copy()
        for i in rng.sample(list(points), 5):
            if rng.randrange(3):
                points[i] = (rng.randrange(22),rng.randrange(29))
                db.execute("UPDATE places SET geo=? WHERE id=?",('POINT(%d %d)' % points[i],i))
            else:
                del points[i]
                db.execute("DELETE FROM places WHERE id=?",(i,))
        verify()
        if step%2:
            db.execute("ROLLBACK")
            points = before
        else:
            db.execute("COMMIT")
        verify()
        db.integrity_check()
    db.close()


def point_step_costs():
    """hybrid_point_step cost: a complete candidate list meets the point
    window only when that costs less than rechecking its rows, a cold
    tree's build counted (and the extent a dropped tree had telling the
    window's share), less what the steps it kept from being taken would
    have saved; always steps past the trial's size."""
    db = connect(memory_limit=256 << 20)
    db.execute(SCHEMA)
    rng = random.Random(77)
    rows = {i: (1, i, 'bike' if i % 2 else 'car', (rng.randint(0, 100), rng.randint(0, 100)),
                [float(i % 5), 0., 0.]) for i in range(1, 20001)}
    insert(db, rows)
    for sql in [PRICE, TEXT, SPACE]:
        db.execute(sql)
    db.execute('RESET hybrid_point_step')
    assert db.execute('SHOW hybrid_point_step') == [('cost',)]
    short, long = ([0., 0., 0.], 1, 40, 'bike', 4, 0), ([0., 0., 0.], 1, 12000, 'bike', 4, 0)

    def run(args):
        # The first run's counters: compare() runs the query twice.
        assert db.execute(SEARCH, args) == expected(rows, *args), args
        stats = db.search_stats
        compare(db, rows, args)
        return stats
    # No tree yet: a short list rechecks its 40 rows rather than build
    # one; a long one builds it.
    s = run(short)
    assert s['range_used'] and not s['spatial_used'] and not s['spatial_builds'], s
    s = run(long)
    assert s['spatial_used'] and s['spatial_builds'] == 1, s
    # Built: the short list still rechecks rather than read an eighth of
    # the points; the long one steps without building.
    s = run(short)
    assert not s['spatial_used'], s
    s = run(long)
    assert s['spatial_used'] and not s['spatial_builds'], s
    # Changes past spatial_delta_limit drop the tree: the extent it had
    # still prices the step.
    limit = int(db.execute('SHOW spatial_delta_limit')[0][0])
    for i in range(1, limit + 3):
        xy = (rng.randint(0, 100), rng.randint(0, 100))
        db.execute("UPDATE products SET site = ? WHERE id = ?", ('POINT(%d %d)' % xy, i))
        rows[i] = rows[i][:3] + (xy,) + rows[i][4:]
    s = run(short)
    assert not s['spatial_used'] and not s['spatial_builds'], s
    s = run(long)
    assert s['spatial_used'] and s['spatial_builds'] == 1, s
    # A list whose step pays only on a built tree: rechecked, and what a
    # built tree's step would have saved counts toward building it, so
    # the same query met again builds it once that passes the build's
    # price (here at its second run), and steps on it after.
    for i in range(1, limit + 3):
        xy = (rng.randint(0, 100), rng.randint(0, 100))
        db.execute("UPDATE products SET site = ? WHERE id = ?", ('POINT(%d %d)' % xy, i))
        rows[i] = rows[i][:3] + (xy,) + rows[i][4:]
    medium = ([0., 0., 0.], 1, 600, 'bike', 4, 0)
    for builds in (0, 1):
        assert db.execute(SEARCH, medium) == expected(rows, *medium)
        s = db.search_stats
        assert s['range_used'] and s['spatial_used'] == bool(builds) and s['spatial_builds'] == builds, (builds, s)
    s = run(medium)
    assert s['spatial_used'] and not s['spatial_builds'], s
    db.execute('SET hybrid_point_step = always')
    s = run(short)
    assert s['spatial_used'], s
    db.close()


churn()
indexes()
intersection()
forced_lists()
point_step_costs()
narrow_spatial_probe()
fixed()
randomized()
print('hybrid: %d ordered comparisons passed' % checks)
