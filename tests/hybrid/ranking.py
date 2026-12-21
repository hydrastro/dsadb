"""Checked QUALIFY rankings and adaptive access on the same bound query."""
from contextlib import closing
import importlib.util
import math
import random
import sqlite3
import sys

spec = importlib.util.spec_from_file_location('dsadb', sys.argv[1])
dsadb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dsadb)

PREDICATE = """ FROM offers WHERE price<=?
 AND to_tsvector('simple',body) @@ to_tsquery('simple',?)
 AND ST_Within(site,ST_MakeEnvelope(0,0,?,2))"""
REFERENCE = " FROM offers WHERE price<=? AND body=? AND x>0 AND x<?"
TOTALS = """id, region, COUNT(*) OVER (PARTITION BY region) AS n,
 SUM(price) FILTER (WHERE active) OVER (PARTITION BY region) AS total,
 COUNT(*) OVER () AS all_matches"""
PAGE = " ORDER BY region NULLS LAST, pos, id LIMIT ? OFFSET ?"
CHECKS = 0


def load(db, ref):
    db.execute("""CREATE TABLE offers(id INTEGER PRIMARY KEY, region INTEGER, price INTEGER,
                active BOOLEAN, body TEXT, site TEXT, v VECTOR(2))""")
    ref.execute("CREATE TABLE offers(id INTEGER PRIMARY KEY,region,price,active,body,x,dx,dy)")
    ids = list(range(1, 4097))
    random.Random(773).shuffle(ids)
    records, plain = [], []
    for i in ids:
        base = (i, None if i%7 == 0 else i%4, i, None if i%19 == 0 else i%2 == 0,
                'rare' if i%1000 == 0 else 'bike' if i%3 else 'car')
        dx, dy = i%5-2, i%3-1
        if i%13 == 0:
            dx = dy = None
        records.append((*base, f'POINT({i} 1)', None if dx is None else f'[{dx},{dy}]'))
        plain.append((*base, i, dx, dy))
    db.executemany("INSERT INTO offers VALUES(?,?,?,?,?,?,?)", records)
    ref.executemany("INSERT INTO offers VALUES(?,?,?,?,?,?,?,?)", plain)
    db.execute("CREATE INDEX prices ON offers(price)")
    db.execute("CREATE INDEX words ON offers USING gin(to_tsvector('simple',body))")
    db.execute("CREATE INDEX places ON offers USING rtree(site)")
    db.execute("SET hybrid_search=on")


def ranked(db, ref, price=1024, edge=16, token='bike', k=2, limit=20, offset=0,
           fn='ROW_NUMBER', op='<=', center=(0, 0), restricted=False):
    global CHECKS
    tie = ', id' if fn == 'ROW_NUMBER' else ''
    order = f'PARTITION BY region ORDER BY v <-> ? NULLS LAST{tie}'
    ds = f"SELECT {TOTALS}, {fn}() OVER ({order}) AS pos" + PREDICATE + f" QUALIFY pos{op}?" + PAGE
    x, y = center
    squared = f"((dx-({x}))*(dx-({x}))+(dy-({y}))*(dy-({y})))"
    by = order.replace("v <-> ?", squared)
    visible = " AND id>7" if restricted else ""
    oracle = (f"SELECT * FROM (SELECT {TOTALS}, {fn}() OVER ({by}) AS pos" +
              REFERENCE + visible + f") q WHERE pos{op}?" + PAGE)
    args = (price, token, edge, k, limit, offset)
    want = ref.execute(oracle, args).fetchall()
    got = db.execute(ds, (f'[{x},{y}]', *args))
    stats = db.search_stats
    assert got == want, (fn, op, args, got[:5], want[:5], stats)
    CHECKS += 1
    return stats


def access(db, ref):
    # A complete tiny range or posting avoids even building a cold tree.
    catalog = "SELECT rtree_built FROM dsadb_indexes WHERE indexname='places'"
    for price, token, count in ((16,'bike',16), (4096,'rare',4)):
        s = ranked(db, ref, price, 4097, token)
        assert s['candidates'] == count and not s['spatial_used'] and not s['spatial_builds'], s
        assert db.execute(catalog) == [(False,)]
    s = ranked(db, ref, edge=900)
    assert s['spatial_builds'] == 1 and s['text_used'] and s['range_used'], s
    # The envelope includes its boundary. ST_Within excludes it on recheck.
    for edge in (1, 16, 17, -1, 8, 513, 15, 16):
        s = ranked(db, ref, edge=edge, k=1, limit=4, offset=1)
        assert s['spatial_used'] and s['spatial_candidates'] == max(0, edge), s
        assert s['text_used'] == s['range_used'] == (edge > 16), s
        if edge <= 16:
            assert s['candidates'] == max(0, edge) and s['text_candidates'] == 0, s
    # A narrower price slice also bounds the speculative point probe.
    for edge in (4, 5):
        s = ranked(db, ref, price=128, edge=edge)
        assert s['range_used'] == (edge == 5) and s['spatial_used'], s
    # With an incomplete point prefix, even an empty posting must win.
    s = ranked(db, ref, edge=17, token='absent')
    assert s['text_used'] and not s['spatial_used'] and not s['candidates'], s
    db.execute("BEGIN")
    db.execute("SET LOCAL hybrid_search=off")
    s = ranked(db, ref)
    assert s['range_used'] and not s['text_used'] and not s['spatial_used'], s
    db.execute("ROLLBACK")
    assert ranked(db, ref)['spatial_used']


def coverage(db, ref):
    # The largest point lies exactly on the boundary. Coverage of the
    # closed box cannot replace ST_Within, even for the last matching ID.
    s = ranked(db, ref, 4096, 4096)
    assert s['spatial_used'] and s['spatial_candidates'] == 4096, s
    s = ranked(db, ref, 24, 4096)
    assert s['range_used'] and s['candidates'] == 24 and not s['text_candidates'], s
    assert s['spatial_used'] and s['spatial_candidates'] == 4096, s
    for conn in (db, ref):
        conn.execute("BEGIN")
    db.execute("UPDATE offers SET site='POINT(5000 1)' WHERE id=2")
    ref.execute("UPDATE offers SET x=5000 WHERE id=2")
    for _ in range(2):
        s = ranked(db, ref, 4096, 4096)
        assert s['spatial_candidates'] == 4095 and s['spatial_delta'] == 1, s
    # Force a fresh tree with a NULL point and a smaller extent.
    db.execute("SET LOCAL spatial_delta_limit=0")
    db.execute("UPDATE offers SET site=NULL WHERE id=2")
    ref.execute("UPDATE offers SET x=NULL WHERE id=2")
    for _ in range(2):
        s = ranked(db, ref, 4096, 4096)
        assert s['spatial_candidates'] == 4095 and s['spatial_delta'] == 0, s
    for conn in (db, ref):
        conn.execute("ROLLBACK")
    assert ranked(db, ref, 4096, 4096)['spatial_candidates'] == 4096
    # A bad envelope or a different SRID must still raise the scalar error.
    sql = ("SELECT id, COUNT(*) OVER ()" +
           PREDICATE.replace("ST_MakeEnvelope(0,0,?,2)", "?") + " ORDER BY id")
    for box in ("broken", "SRID=4326;POINT(1 1)"):
        try:
            db.execute(sql, (1024, 'bike', box))
        except dsadb.Error as e:
            assert e.sqlstate == '22023', e
        else:
            raise AssertionError(box)
        assert db.execute(sql, (1024, 'bike', 'POINT(1 1)')) == [(1, 1)]


def changes(db, ref):
    for conn in (db, ref):
        conn.execute("BEGIN")
        conn.execute("SAVEPOINT edit")
    for ident, x in ((2, 2000), (200, 2)):
        db.execute("UPDATE offers SET site=? WHERE id=?", (f'POINT({x} 1)', ident))
        ref.execute("UPDATE offers SET x=? WHERE id=?", (x, ident))
    # Refresh the modified slots before trusting a bounded read.
    s = ranked(db, ref)
    assert s['spatial_delta'] == 2 and s['text_used'], s
    s = ranked(db, ref)
    assert s['spatial_delta'] == 2 and s['spatial_candidates'] == 16 and not s['text_used'], s
    for conn in (db, ref):
        conn.execute("ROLLBACK TO SAVEPOINT edit")
        conn.execute("COMMIT")
    ranked(db, ref)
    assert ranked(db, ref)['candidates'] == 16
    db.execute("SET spatial_delta_limit=128")
    s = ranked(db, ref)
    assert s['text_used'] and s['spatial_used'], s
    db.execute("UPDATE offers SET site='POINT(4 1)' WHERE id BETWEEN 100 AND 180")
    ref.execute("UPDATE offers SET x=4 WHERE id BETWEEN 100 AND 180")
    for _ in range(2):
        s = ranked(db, ref)
        assert s['text_used'] and s['spatial_delta'] > 64, s
    db.execute("RESET spatial_delta_limit")
    assert ranked(db, ref)['spatial_builds'] == 1
    db.integrity_check()


def metrics(db, ref):
    """Compare vector operators with scalar arithmetic on the two SQLite columns."""
    global CHECKS

    def cosine(dx, dy):
        if dx is None or dy is None or dx == dy == 0:
            return None
        return 1 - dx / math.sqrt(dx*dx + dy*dy)

    ref.create_function('cosine', 2, cosine)
    for expr, score in (("'[1,0]' <+> v", "abs(dx-1)+abs(dy)"),
                        ("v <#> '[1,0]'", "-dx"),
                        ("INNER_PRODUCT(v,'[1,0]')", "dx"),
                        ("v <=> '[1,0]'", "cosine(dx,dy)"),
                        ("COSINE_DISTANCE('[1,0]',v)", "cosine(dx,dy)")):
        for order in ("ASC NULLS FIRST", "DESC NULLS LAST"):
            rank = "DENSE_RANK() OVER (PARTITION BY region ORDER BY {} " + order + ") AS pos"
            sql = ("SELECT " + TOTALS + ", " + rank.format(expr) + PREDICATE +
                   " QUALIFY pos<=?" + PAGE)
            oracle = ("SELECT * FROM (SELECT " + TOTALS + ", " + rank.format(score) +
                      REFERENCE + ") t WHERE pos<=?" + PAGE)
            for edge in (16, 512):
                args = (1024, 'bike', edge, 3, 500, 0)
                expected = ref.execute(oracle, args).fetchall()
                got = db.execute(sql, args)
                assert got == expected, (expr, order, edge, got[:5], expected[:5])
                assert db.search_stats['spatial_used'], (expr, db.search_stats)
                CHECKS += 1


def syntax(db, ref):
    args = (1024, 'bike', 500)
    # Inline and named ranking windows also qualify, including two sorts.
    for rank in ("ROW_NUMBER() OVER (PARTITION BY region ORDER BY price DESC, id)",
                 "DENSE_RANK() OVER w"):
        named = " WINDOW w AS (PARTITION BY region ORDER BY price DESC)" if rank.endswith(" w") else ""
        columns = TOTALS + ", RANK() OVER (ORDER BY id) AS globally"
        query = "SELECT " + columns + PREDICATE + named + " QUALIFY " + rank + "=1 ORDER BY id"
        oracle = ("SELECT id,region,n,total,all_matches,globally FROM (SELECT " + columns +
                  ", " + rank + " AS pos" + REFERENCE + named + ") t WHERE pos=1 ORDER BY id")
        expected = ref.execute(oracle, args).fetchall()
        assert db.execute(query, args) == expected
        assert db.search_stats['spatial_used'] and db.search_stats['text_used'], db.search_stats
    rank = "RANK() OVER (ORDER BY v <-> '[0,0]')"
    for extra, cutoff in (
            ("ROW_NUMBER() OVER () AS pos", "pos<=1"),
            ("ROW_NUMBER() OVER (ORDER BY price+1) AS pos", "pos<=1"),
            ("ROW_NUMBER() OVER (ORDER BY price <=> 12) AS pos", "pos<=1"),
            ("ROW_NUMBER() OVER (PARTITION BY v <-> '[0,0]' ORDER BY id) AS pos", "pos<=1"),
            (rank+" AS pos, SUM(v <-> '[0,0]') OVER ()", "pos<=1"),
            (rank+" AS pos, SUM(price) OVER (ORDER BY id+1)", "pos<=1"),
            (rank+" AS pos, LAG(price,price) OVER (ORDER BY id)", "pos<=1"),
            (rank+" AS pos", "pos<=1 OR id=2"),
            (rank+" AS pos", "pos<=price"),
            (rank+"+1 AS pos", "pos<=2"),
            ("COUNT(*) OVER () AS pos", "pos<=10")):
        sql = "SELECT id, " + extra + PREDICATE + " QUALIFY " + cutoff + " ORDER BY id"
        plan = db.execute("EXPLAIN " + sql, args)[0][0]
        assert "IF hybrid_search" not in plan, (sql, plan)
    for word in ('bike', 'rare'):
        # No scalar range. Try the warm tree before a large posting.
        query = ("SELECT id, COUNT(*) OVER () FROM offers WHERE to_tsvector('simple',body) "
                 "@@ to_tsquery('simple',?) AND ST_Within(site,ST_MakeEnvelope(0,0,8,2)) ORDER BY id")
        expected = ref.execute("SELECT id, COUNT(*) OVER () FROM offers WHERE body=? AND x<8 ORDER BY id",
                               (word,)).fetchall()
        assert db.execute(query, (word,)) == expected
        assert db.search_stats['spatial_used'] and not db.search_stats['text_used']


def run(db, ref):
    load(db, ref)
    access(db, ref)
    metrics(db, ref)
    syntax(db, ref)
    coverage(db, ref)
    rng = random.Random(1083)
    for i in range(96):
        opts = dict(price=rng.choice((4, 128, 512, 1024, 4096)), edge=rng.choice((4, 16, 17, 72, 400, 4097)),
                    token=rng.choice(('bike','car')), k=rng.choice((None,0,1,2,6)), offset=rng.randrange(5),
                    limit=rng.choice((0,5,21,500)), fn=('RANK','DENSE_RANK','ROW_NUMBER')[i%3],
                    op=rng.choice(('<=','=','<')), center=rng.choice(((0,0),(2,-1))))
        for mode in ('off','on'):
            db.execute("SET hybrid_search=" + mode)
            ranked(db, ref, **opts)
    changes(db, ref)
    for sql in ("CREATE USER reader", "GRANT SELECT ON offers TO PUBLIC",
                "ALTER TABLE offers ENABLE ROW LEVEL SECURITY",
                "CREATE POLICY visible ON offers TO PUBLIC USING (id>7)",
                "SET SESSION AUTHORIZATION reader"):
        db.execute(sql)
    for edge in (3, 6, 4096):
        s = ranked(db, ref, edge=edge, restricted=True)
        assert s['redacted'] and not any(v for k,v in s.items() if k != 'redacted'), s
    print(f"Ranked hybrid search: {CHECKS} SQLite comparisons, inline and named windows, "
          "11 plan fallbacks and two text-only combinations matched")


# These cases check the point step's work wherever a list may take it
# (hybrid_point_step always); tests/hybrid.py checks the default's choice.
with closing(dsadb.connect(memory_limit=64 << 20)) as connection:
    connection.execute("SET hybrid_point_step = always")
    with closing(sqlite3.connect(":memory:", isolation_level=None)) as sqlite:
        run(connection, sqlite)
