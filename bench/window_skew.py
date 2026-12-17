"""Checked DSADB/SQLite hybrid search with skewed terms, moving points and window frames."""
import argparse
from contextlib import closing
import csv
import importlib.util
import random
import sqlite3
import sys
import time

# The same orthogonal box and squared circle in SQLite use integer coordinates.
# ASCII tokens and positive integer distances give both engines the same order.
DSA_QUERY = """SELECT id,region,COUNT(*) OVER (PARTITION BY region) AS n,
 SUM(price) OVER (PARTITION BY region ORDER BY v <-> '[0,0]',id ROWS UNBOUNDED PRECEDING),
 ROW_NUMBER() OVER (PARTITION BY region ORDER BY v <-> '[0,0]',id) AS pos
 FROM offers WHERE price<=? AND to_tsvector('simple',body) @@ to_tsquery('simple',?)
 AND ST_DWithin(site,ST_Point(0,0),?)
 QUALIFY pos BETWEEN 2 AND 4 ORDER BY region,pos,id"""
SQLITE_QUERY = """SELECT * FROM (
 SELECT id,region,COUNT(*) OVER (PARTITION BY region) AS n,
 SUM(price) OVER (PARTITION BY region ORDER BY dx*dx,id ROWS UNBOUNDED PRECEDING),
 ROW_NUMBER() OVER (PARTITION BY region ORDER BY dx*dx,id) AS pos
 FROM offers WHERE price<=?
 AND id IN (SELECT rowid FROM words WHERE words MATCH ?)
 AND id IN (SELECT id FROM points WHERE xmin>=-?3 AND xmax<=?3 AND ymin>=-?3 AND ymax<=?3)
 AND x*x+y*y<=?3*?3
) q WHERE pos BETWEEN 2 AND 4 ORDER BY region,pos,id"""


def record(i, x, y, words):
    return i, i%5, i, words, x, y, i%29


def initial(n):
    rng = random.Random(731)
    ids = list(range(1,n+1))
    rng.shuffle(ids)
    out = {}
    for i in ids:
        words = ['hot' if i%20 else 'cold', 'bike' if i%4==1 else 'car']
        if i%109==1:
            words.append('rare')
        out[i] = record(i, rng.randint(-200,200), rng.randint(-200,200), ' '.join(words))
    return out


def offer(row):
    i,region,price,words,x,y,dx = row
    return i, region, price, words, f'POINT({x} {y})', f'[{dx},0]'


def add(ref, row):
    i,_,_,words,x,y,_ = row
    ref.execute("INSERT INTO offers VALUES(?,?,?,?,?,?,?)",row)
    ref.execute("INSERT INTO words(rowid,body) VALUES(?,?)",(i,words))
    ref.execute("INSERT INTO points VALUES(?,?,?,?,?)",(i,x,x,y,y))


def setup(db, ref, rows):
    ref.execute("CREATE TABLE offers(id INTEGER PRIMARY KEY,region,price,body,x,y,dx)")
    ref.execute("CREATE VIRTUAL TABLE words USING fts5(body)")
    ref.execute("CREATE VIRTUAL TABLE points USING rtree_i32(id,xmin,xmax,ymin,ymax)")
    ref.execute("CREATE INDEX prices ON offers(price)")
    with ref:
        for row in rows.values():
            add(ref,row)
    plan = ref.execute('EXPLAIN QUERY PLAN '+SQLITE_QUERY,(500,'hot',5)).fetchall()
    if sum('VIRTUAL TABLE INDEX' in row[-1] for row in plan)<2:
        raise RuntimeError(f'Both native SQLite indexes required, got {plan}')
    db.execute("""CREATE TABLE offers(id INTEGER PRIMARY KEY,region INTEGER,price INTEGER,
                  body TEXT,site TEXT,v VECTOR(2))""")
    db.executemany("INSERT INTO offers VALUES(?,?,?,?,?,?)",[offer(row) for row in rows.values()])
    db.execute("CREATE INDEX prices ON offers(price)")
    db.execute("CREATE INDEX words ON offers USING gin(to_tsvector('simple',body))")
    db.execute("CREATE INDEX points ON offers USING rtree(site)")


def change(db, ref, rows, count, commit):
    for c in (db,ref):
        c.execute('BEGIN')
    for i in range(1, count+1):
        row = record(i, i%7, -(i%9), 'rare hot bike' if i%2 else 'cold car')
        _,_,_,words,site,_ = offer(row)
        db.execute("UPDATE offers SET site=?,body=? WHERE id=?",(site,words,i))
        ref.execute('DELETE FROM words WHERE rowid=?',(i,))
        ref.execute('DELETE FROM points WHERE id=?',(i,))
        ref.execute('DELETE FROM offers WHERE id=?',(i,))
        add(ref,row)
        if commit:
            rows[i]=row
    for c in (db,ref):
        c.execute('COMMIT' if commit else 'ROLLBACK')


def model(rows, price, terms, radius):
    groups = [[] for _ in range(5)]
    for i,region,p,body,x,y,dx in rows.values():
        if p<=price and x*x+y*y<=radius*radius and terms.issubset(body.split()):
            groups[region].append((dx,i,p))
    out = []
    for region, group in enumerate(groups):
        subtotal = 0
        for pos,(_,i,p) in enumerate(sorted(group)[:4],1):
            subtotal += p
            if pos>=2:
                out.append((i,region,len(group),subtotal,pos))
    return sum(map(len,groups)), out


def measure(db, ref, rows, repeat, writer):
    n = len(rows)
    cases = [(p,t,r) for p in (128,n//2) for t in ('hot','bike','rare','hot & bike','hot & rare')
             for r in (5,40,300)]
    profiles = ['sqlite','off','0','16','64']
    checks = 0
    for stage,updates in (('initial',0),('commit',32),('rollback',65)):
        if updates:
            change(db,ref,rows,updates,stage=='commit')
        for price, query, radius in cases:
            matches, expected = model(rows,price,set(query.split(' & ')),radius)
            for run in range(repeat+1):
                for profile in (profiles if run%2 else reversed(profiles)):
                    sqlite = profile=='sqlite'
                    token = query.replace(' & ',' AND ') if sqlite else query
                    args = (price,token,radius)
                    if not sqlite:
                        db.execute('SET hybrid_search='+('off' if profile=='off' else 'on'))
                        if profile!='off':
                            db.execute('SET hybrid_probe_limit='+profile)
                    start = time.perf_counter_ns()
                    got = (ref.execute(SQLITE_QUERY,args).fetchall() if sqlite
                           else db.execute(DSA_QUERY,args))
                    elapsed = (time.perf_counter_ns()-start)/1000
                    if got!=expected:
                        raise AssertionError((stage,profile,args,got,expected))
                    checks += 1
                    if writer and run:
                        s = {} if sqlite else db.search_stats
                        flags = ''.join(k[0] for k in ('range','text','spatial') if s.get(k+'_used'))
                        writer.writerow((stage,run,n,price,query,radius,profile,matches,len(got),
                                         'fts5+rtree' if sqlite else flags or 'scan',
                                         s.get('candidates',''),s.get('spatial_builds',''),f'{elapsed:.2f}'))
    db.integrity_check()
    if ref.execute('PRAGMA integrity_check').fetchone()!=('ok',):
        raise AssertionError('SQLite integrity check failed')
    return checks


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--module',help='path to the compiled dsadb Python extension')
    parser.add_argument('--rows',type=int,default=8192)
    parser.add_argument('--repeat',type=int,default=3)
    parser.add_argument('--check',action='store_true',help='one pass without timing output')
    args=parser.parse_args()
    if args.rows<1024 or args.repeat<1:
        parser.error('use at least 1024 rows and one repetition')
    if args.module:
        spec = importlib.util.spec_from_file_location('dsadb',args.module)
        dsadb = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(dsadb)
    else:
        import dsadb
    writer = None if args.check else csv.writer(sys.stdout,delimiter='\t',lineterminator='\n')
    with closing(dsadb.connect(memory_limit=256<<20)) as db, closing(sqlite3.connect(':memory:')) as ref:
        rows = initial(args.rows)
        try:
            setup(db,ref,rows)
        except sqlite3.OperationalError as exc:
            if args.check and 'no such module' in str(exc):
                print(f'Skew benchmark skipped ({exc})')
                return
            raise
        if writer:
            writer.writerow(('stage','run','rows','price','term','radius','profile','matches','returned',
                             'sources','candidates','builds','read_us'))
        checks = measure(db,ref,rows,0 if args.check else args.repeat,writer)
        print(f"Skew search: {checks} reads matched the model across DSADB and SQLite FTS5 + R-tree",
              file=sys.stderr if writer else sys.stdout)


if __name__=='__main__':
    main()
