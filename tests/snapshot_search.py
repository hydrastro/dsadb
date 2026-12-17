"""Cross-session exact search against a table with no secondary indexes."""
import os
import sys
import tempfile

from concurrency import Database, Engine
from snapshots import Runner, check, CHECKS

QUERY = """SELECT id FROM %s WHERE cents<=500 AND
    to_tsvector('simple',body) @@ to_tsquery('simple','bike')
    AND ST_Within(site, ST_MakeEnvelope(0,0,10,10))
    ORDER BY v <-> '[0,0]', id LIMIT 2"""


RANKED = """SELECT id, CAST(COUNT(*) OVER () AS INTEGER) FROM %s WHERE cents<=500 AND
    to_tsvector('simple',body) @@ to_tsquery('simple','bike')
    AND ST_Within(site, ST_MakeEnvelope(0,0,10,10))
    QUALIFY ROW_NUMBER() OVER (ORDER BY v <-> '[0,0]', id)<=2
    ORDER BY v <-> '[0,0]', id"""


def exercise(engine, live, isolation, limits=None):
    db = Database(engine, live)
    r = Runner(db)
    a, b = r.session('reader'), r.session('writer')

    for session in (a,b):
        r.q(session, 'SET hybrid_search=on')

    if limits:
        for session, value in zip((a, b), limits):
            r.q(session, 'SET spatial_delta_limit=' + str(value))

    def both(who, sql):
        for table in ('indexed_items', 'plain_items'):
            r.q(who, sql % table)

    def verify(who, count, *ids):
        expected = [(i,) for i in ids]
        for table in ('plain_items', 'indexed_items'):
            check(r.q(who, QUERY % table), expected, (isolation,table,ids))
            check(r.q(who, RANKED % table), [(i, count) for i in ids], (isolation,table,count,ids))

    both(b, 'CREATE TABLE %s(id INTEGER PRIMARY KEY, cents INTEGER, body TEXT, site TEXT, v VECTOR(2))')
    both(b, """INSERT INTO %s VALUES (1,100,'bike','POINT(1 1)','[1,0]'),
          (2,200,'bike','POINT(2 2)','[2,0]'),(3,300,'bike','POINT(3 3)','[3,0]'),
          (4,400,'bike','POINT(50 50)','[0,0]')""")
    # Also exercise a split R-tree and a nontrivial ordered range.
    both(b, "INSERT INTO %s SELECT n, n*10, 'car', 'POINT(7 7)', '[4,0]' FROM generate_series(5,104) AS x(n)")
    r.q(b, "CREATE INDEX price ON indexed_items(cents)")
    r.q(b, "CREATE INDEX geo ON indexed_items USING rtree(site)")
    r.q(b, "CREATE INDEX terms ON indexed_items USING gin(to_tsvector('simple',body))")
    r.q(a, "BEGIN ISOLATION LEVEL "+isolation)
    verify(a, 3, 1, 2)
    both(b, "UPDATE %s SET site='POINT(4 4)' WHERE id=4")
    both(b, "UPDATE %s SET body='car' WHERE id=1")
    both(b, "INSERT INTO %s VALUES(105,100,'bike','POINT(2 2)','[0,1]')")
    verify(b, 4, 4, 105)
    verify(a, 3, 1, 2)
    verify(b, 4, 4, 105)
    verify(a, 3, 1, 2)
    r.q(a, "COMMIT")
    verify(a, 4, 4, 105)
    r.q(a, "BEGIN")
    both(a, "DELETE FROM %s WHERE id=4")
    verify(a, 3, 105, 2)
    r.q(a, "ROLLBACK")
    verify(a, 4, 4, 105)
    db.use(None)
    db.free(a)
    db.free(b)
    db.check()
    db.close()
    if live:
        db = Database(engine, live)
        db.run('SET hybrid_search=on')
        check(db.run(QUERY % 'indexed_items'), [(4,), (105,)], 'reopen')
        check(db.run(RANKED % 'indexed_items'), [(4,4), (105,4)], 'ranked reopen')
        db.check()
        db.close()


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as work:
        for i, level in enumerate(('REPEATABLE READ', 'SERIALIZABLE')):
            for path in (None, os.path.join(work,str(i))):
                exercise(Engine(sys.argv[1]),path,level)
            # Different reservations on a shared table during view switches.
            for limits in ((0, 512), (128, 1)):
                exercise(Engine(sys.argv[1]),None,level,limits)
    print('snapshot search: %d comparisons passed' % CHECKS[0])
