"""Hybrid ranks, frames and text frequencies with an independent scalar SQLite model."""
from contextlib import closing
from decimal import Decimal
import importlib.util
import math
import random
import sqlite3
import sys

spec = importlib.util.spec_from_file_location('dsadb', sys.argv[1])
dsadb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dsadb)
N = 8192
PRED = """ FROM item WHERE price<=?
 AND to_tsvector('simple',body) @@ to_tsquery('simple',?)
 AND ST_DWithin(site,ST_Point(0,1),?)"""
PLAIN = " FROM item WHERE price<=? AND bike=1 AND id<=?"
DIST = "v <-> '[0,0]'"
CHECKS = 0


def load(db, ref):
    db.execute("""CREATE TABLE item(id INTEGER PRIMARY KEY, region INTEGER, price INTEGER,
                active BOOLEAN, body TEXT, site TEXT, v VECTOR(2))""")
    ref.execute("CREATE TABLE item(id INTEGER PRIMARY KEY,region,price,active,bike,dx)")
    ids = list(range(1, N+1))
    random.Random(551).shuffle(ids)
    data, plain, terms = [], [], {}
    for i in ids:
        base = (i, None if i%13==0 else i%3, i, None if i%11==0 else i%2==0)
        words = ['hot', 'bike' if i%5 else 'car', 'city' if i%3 else 'rural']
        if i%97==1:
            words.append('rare')
        words.extend('t'+str(j) for j in range(i%10))
        terms[i] = set(words)
        dx = None if i%31==0 else i%17
        data.append((*base,' '.join(words),f'POINT({i} 1)',None if dx is None else f'[{dx},0]'))
        plain.append((*base,int('bike' in words),dx))
    db.executemany('INSERT INTO item VALUES(?,?,?,?,?,?,?)', data)
    ref.executemany('INSERT INTO item VALUES(?,?,?,?,?,?)', plain)
    for ddl in ('price_idx ON item(price)', "words ON item USING gin(to_tsvector('simple',body))",
                'points ON item USING rtree(site)'):
        db.execute('CREATE INDEX '+ddl)
    db.execute("SET hybrid_search=on")
    return terms


def match(got, expected, detail):
    global CHECKS
    assert len(got)==len(expected), (detail, len(got), len(expected))
    for a,b in zip(got,expected):
        assert len(a)==len(b)
        for x,y in zip(a,b):
            if isinstance(x,(float,Decimal)) and isinstance(y,float):
                assert math.isclose(x,y,abs_tol=1.1e-6), (x,y,detail)
            else:
                assert x==y, (a,b,detail)
    CHECKS += 1


def analytics(db, ref):
    ordered = "PARTITION BY region ORDER BY "+DIST+" NULLS LAST, id"
    peers = "PARTITION BY region ORDER BY "+DIST+" NULLS LAST"
    windows = [
        ("SUM(price) OVER (ORDER BY id), LAG(price) OVER (ORDER BY id)", ()),
        ("ROW_NUMBER() OVER (ORDER BY id), COUNT(*) OVER ()", ()),
        ("SUM(price) OVER (ORDER BY id ROWS UNBOUNDED PRECEDING)", ()),
        (f"COUNT(*) OVER ({ordered} ROWS BETWEEN ? PRECEDING AND ? FOLLOWING)", (3,2)),
        (f"SUM(price) FILTER (WHERE active) OVER ({ordered} ROWS BETWEEN 4 PRECEDING AND CURRENT ROW)", ()),
        (f"AVG(price) OVER ({ordered} ROWS BETWEEN 2 PRECEDING AND 2 FOLLOWING EXCLUDE CURRENT ROW)", ()),
        (f"MIN(price) OVER ({peers} GROUPS BETWEEN 1 PRECEDING AND 1 FOLLOWING EXCLUDE TIES)", ()),
        (f"MAX(price) OVER ({peers} GROUPS BETWEEN CURRENT ROW AND UNBOUNDED FOLLOWING EXCLUDE GROUP)", ()),
        ("COUNT(*) OVER (PARTITION BY region ORDER BY price RANGE BETWEEN 2 PRECEDING AND 5 FOLLOWING)", ()),
        (f"LAG(price,?,0) OVER ({ordered}), LEAD(price,1,-1) OVER ({ordered})", (2,)),
        (f"FIRST_VALUE(id) OVER ({ordered}), LAST_VALUE(id) OVER ({ordered})", ()),
        (f"NTH_VALUE(id,2) OVER ({ordered} ROWS BETWEEN 1 PRECEDING AND 2 FOLLOWING)", ()),
        (f"NTILE(4) OVER ({ordered}), PERCENT_RANK() OVER ({peers}), CUME_DIST() OVER ({peers})", ()),
        (f"RANK() OVER ({peers}), DENSE_RANK() OVER ({peers})", ())]
    cutoffs = [("",()), ("pos BETWEEN ? AND ?", (3,7)), ("? <= pos AND pos < ?", (2,6)),
               ("pos > ? AND pos <= ?", (0,5)), ("? = pos", (4,))]
    for j,(fn,args) in enumerate(windows):
        select = (f"SELECT id,region,COUNT(*) OVER (PARTITION BY region) AS n,"
                  f"ROW_NUMBER() OVER ({ordered}) AS pos, "+fn)
        for i,(cut,values) in enumerate(cutoffs):
            edge = (512,16,17,2200,96)[(i+j)%5]
            page = " ORDER BY id LIMIT 37 OFFSET 1"
            sql = select + PRED + (" QUALIFY "+cut if cut else "") + page
            oracle = "SELECT * FROM (" + select.replace(DIST,'dx') + PLAIN + ") r"
            oracle += (" WHERE "+cut if cut else "") + page
            expected = ref.execute(oracle, (*args,2200,edge,*values)).fetchall()
            for mode in ('off','on'):
                db.execute('SET hybrid_search='+mode)
                actual = db.execute(sql, (*args,2200,'bike',edge,*values))
                stats = db.search_stats
                match(actual,expected,(fn,cut,mode,edge))
                assert stats['spatial_used'] == (mode=='on'), (sql, stats)
    for fn,cut in [('CUME_DIST()','p<=0.5'), ('PERCENT_RANK()','0.25<p'), ('NTILE(5)','p BETWEEN 2 AND 3')]:
        select = f"SELECT id,{fn} OVER ({ordered}) AS p"
        sql = select + PRED + ' QUALIFY ' + cut + ' ORDER BY id'
        oracle = 'SELECT * FROM ('+select.replace(DIST,'dx')+PLAIN+') r WHERE '+cut+' ORDER BY id'
        match(db.execute(sql, (2200,'bike',250)), ref.execute(oracle,(2200,250)).fetchall(), fn)
        assert db.search_stats['spatial_used'], db.search_stats


def reuse(db):
    # Hidden ORDER BY keys and projected distances can both supply the window.
    for expr, projection in ((DIST,', '+DIST+' AS d'),(DIST,''),("v <=> '[1,0]'",'')):
        sql = (f"SELECT id, ROW_NUMBER() OVER (ORDER BY {expr} NULLS LAST,id) AS pos"+projection+
               PRED+f" QUALIFY pos<=5 ORDER BY {expr} NULLS LAST,id")
        db.execute('SET hybrid_search=off')
        before = db.execute(sql,(2200,'bike',200))
        stats = db.search_stats
        db.execute('SET hybrid_search=on')
        after = db.execute(sql,(2200,'bike',200))
        now = db.search_stats
        match(after,before,sql)
        assert stats['distance_calls']==2*now['distance_calls']>0 and stats['score_reuses']==0, stats
        assert now['score_reuses']==160, now
    sql = ("SELECT id, v <-> ? AS dist, RANK() OVER (ORDER BY v <-> ? NULLS LAST) AS pos"+
           PRED+" QUALIFY pos<=20 ORDER BY dist NULLS LAST, id")
    for x,y in (('[0,0]','[10,0]'), ('[5,0]','[5,0]')):
        args = (x,y,2200,'bike',200)
        db.execute('SET hybrid_search=off')
        before = db.execute(sql,args)
        db.execute('SET hybrid_search=on')
        after = db.execute(sql,args)
        assert db.search_stats['score_reuses']==0, db.search_stats
        match(after,before,(x,y))


def probes(db, ref):
    sql = 'SELECT id, COUNT(*) OVER ()' + PRED + ' ORDER BY id'
    oracle = 'SELECT id, COUNT(*) OVER ()' + PLAIN + ' ORDER BY id'
    for cap in (0,1,16,32,128):
        db.execute("BEGIN")
        db.execute(f'SET LOCAL hybrid_probe_limit={cap}')
        for edge in (1,2,16,17,32,33,90):
            match(db.execute(sql,(2200,'bike',edge)), ref.execute(oracle,(2200,edge)).fetchall(),
                  (cap,edge))
            stats = db.search_stats
            assert stats['spatial_used'] and stats['spatial_candidates']==edge, stats
            # 8192 live rows allow at most 32 trial hits here. Past them the
            # range (2,200 entries, then the point step) costs less than
            # intersecting it with the hot posting.
            trial = edge <= min(cap,32)
            assert (stats['text_used'],stats['range_used'])==(False,not trial), (edge,cap,stats)
        db.execute('ROLLBACK')
        assert db.execute('SHOW hybrid_probe_limit')==[('16',)]
    # A small price range makes materializing thousands of hot postings pointless.
    match(db.execute(sql,(96,'bike',180)),ref.execute(oracle,(96,180)).fetchall(),'hot')
    assert db.search_stats['range_used'] and not db.search_stats['text_candidates'], db.search_stats
    # Row policies must run before frames. Hide every source counter.
    for stmt in ('CREATE USER reader','GRANT SELECT ON item TO PUBLIC','ALTER TABLE item ENABLE ROW LEVEL SECURITY',
                 'CREATE POLICY visible ON item TO PUBLIC USING (id>8)', 'SET SESSION AUTHORIZATION reader'):
        db.execute(stmt)
    select = ("SELECT id, SUM(price) OVER (ORDER BY id ROWS BETWEEN 2 PRECEDING AND CURRENT ROW),"
              "ROW_NUMBER() OVER (ORDER BY id) AS pos")
    got = db.execute(select+PRED+" QUALIFY pos BETWEEN 2 AND 4 ORDER BY id", (2200,'bike',60))
    expected = ref.execute("SELECT * FROM ("+select+PLAIN+" AND id>8) q WHERE pos BETWEEN 2 AND 4 ORDER BY id",
                           (2200,60)).fetchall()
    match(got, expected, 'policy')
    stats = db.search_stats
    assert stats['redacted'] and not any(v for k,v in stats.items() if k!='redacted'), stats


def postings(db, terms):
    global CHECKS
    sql = "SELECT id FROM item WHERE to_tsvector('simple',body) @@ to_tsquery('simple',?)"
    queries = [('rare','hot','bike'), ('city','bike'), ('bike','rare'), ('rare','rare'), ('car','bike'),
               ('rare','absent'), ('hot',), ('hot','bike','city','t0','t1','t2','t3','rare'),
               tuple('t'+str(i) for i in range(9))]
    for r in range(3):
        if r==1:
            db.execute("BEGIN")
            db.execute("UPDATE item SET body='rare bike hot' WHERE id<=99")
            db.execute("DELETE FROM item WHERE id IN (101,102,105,107,195)")
        if r==2:
            db.execute('ROLLBACK')
        for q in queries:
            word = ' & '.join(q)
            expected = sorted((i,) for i,words in terms.items()
                              if not (r==1 and i in (101,102,105,107,195))
                              and set(q).issubset({'rare','bike','hot'} if r==1 and i<=99 else words))
            match(db.execute(sql+' ORDER BY id',(word,)),expected,(word,r))
            assert db.search_stats['text_used'], db.search_stats
            match(db.execute(sql+' ORDER BY id LIMIT 3 OFFSET 2',(word,)),expected[2:5],(word,r))
        for word in ('rare | bike', 'rare <-> bike', '!bike & hot', 'hot & ci:*', 'hot:A'):
            got = db.execute(sql+' ORDER BY id',(word,))
            want = db.execute(sql.replace('body)',"body || '')")+' ORDER BY id',(word,))
            match(got,want,word)
    db.integrity_check()


with closing(dsadb.connect(memory_limit=128<<20)) as db, closing(sqlite3.connect(':memory:')) as ref:
    words = load(db,ref)
    analytics(db,ref)
    reuse(db)
    postings(db,words)
    probes(db,ref)
print(f"Hybrid analytics: {CHECKS} checked queries with frames, rank bands, reuse, postings and policies")
