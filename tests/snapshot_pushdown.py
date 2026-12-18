"""WHERE pushed into derived rows under snapshots: a reader's view of a
key or an indexed column keeps the rows of its snapshot while another
session changes keys, moves indexed values, deletes and inserts. Each
pushed query is compared with its unpushed form, (cond) IS TRUE."""
import os
import sys
import tempfile

from concurrency import Database, Engine
from snapshots import Runner, check, CHECKS

QUERIES = [
    "SELECT * FROM cheap d WHERE %s ORDER BY 1",
    "SELECT * FROM (SELECT id, grp FROM item UNION ALL SELECT id, grp FROM note) d WHERE %s ORDER BY 1, 2",
    "SELECT id, grp FROM item FOR SYSTEM_TIME ALL AS d WHERE %s ORDER BY 1, 2",
]
# The first input read by keys: the joined table is filled per key.
KEYED = [
    "SELECT o.id, d.id, d.price FROM item o LEFT JOIN cheap d ON d.id = o.grp WHERE %s ORDER BY 1, 2",
    "SELECT o.id, d.id FROM item o JOIN (SELECT id, grp FROM item UNION ALL SELECT id, grp FROM note) d "
    "ON d.id = o.grp WHERE %s ORDER BY 1, 2",
    "SELECT o.id, d.grp FROM item o LEFT JOIN item FOR SYSTEM_TIME ALL AS d ON d.id = o.grp WHERE %s ORDER BY 1, 2",
]
# A period index under snapshots.
PERIODS = [
    "SELECT id FROM stay WHERE s <= DATE '2024-03-10' AND DATE '2024-03-10' < e ORDER BY 1",
    "SELECT id FROM stay WHERE s < DATE '2024-05-01' AND e > DATE '2024-04-20' ORDER BY 1",
]
CONDITIONS = ["d.id = 7", "d.id IN (7, 1007, 9, 300)", "d.grp = 2", "d.grp IN (2, 5)"]


def exercise(engine, live, isolation):
    db = Database(engine, live)
    r = Runner(db)
    a, b = r.session('reader'), r.session('writer')

    def verify(who, label):
        for q in QUERIES:
            for cond in CONDITIONS:
                check(r.q(who, q % cond), r.q(who, q % ('(%s) IS TRUE' % cond)), (isolation, label, q, cond))
        for q in PERIODS:
            check(r.q(who, q), r.q(who, q.replace('WHERE ', 'WHERE (').replace(' ORDER', ') IS TRUE ORDER')),
                  (isolation, label, q))
        for q in KEYED:
            for cond in ("o.id IN (2, 5, 7, 300, 1007)", "o.id = 5", "o.id IN (300, 300, 4)"):
                check(r.q(who, q % cond), r.q(who, q % ('(%s) IS TRUE' % cond)), (isolation, label, q, cond))

    r.q(b, """CREATE TABLE item (id INTEGER PRIMARY KEY, grp INTEGER, price INTEGER,
              s TIMESTAMP(6) GENERATED ALWAYS AS ROW START, e TIMESTAMP(6) GENERATED ALWAYS AS ROW END,
              PERIOD FOR SYSTEM_TIME (s, e)) WITH SYSTEM VERSIONING""")
    r.q(b, "CREATE TABLE note (id INTEGER, grp INTEGER)")
    r.q(b, "CREATE INDEX item_grp ON item (grp)")
    r.q(b, "CREATE INDEX note_id ON note (id)")
    r.q(b, 'CREATE INDEX item_versions ON "item$history" (id)')
    r.q(b, "CREATE VIEW cheap AS SELECT id, grp, price FROM item WHERE price < 500")
    r.q(b, "INSERT INTO item (id, grp, price) SELECT n, n % 6, n * 7 FROM generate_series(1, 120) AS x(n)")
    r.q(b, "INSERT INTO note SELECT n % 40, n % 6 FROM generate_series(1, 200) AS x(n)")
    r.q(b, "UPDATE item SET price = price + 1 WHERE id % 4 = 0")
    r.q(b, "CREATE TABLE stay (id INTEGER PRIMARY KEY, s DATE, e DATE)")
    r.q(b, "CREATE INDEX stay_period ON stay (s, e)")
    r.q(b, "INSERT INTO stay SELECT n, DATE '2024-01-01' + n, DATE '2024-01-01' + n + n % 20 FROM generate_series(1, 200) AS x(n)")
    r.q(a, "BEGIN ISOLATION LEVEL " + isolation)
    verify(a, 'begun')
    before = [r.q(a, q % c) for q in QUERIES for c in CONDITIONS]
    r.q(b, "UPDATE item SET id = 1007 WHERE id = 7")
    r.q(b, "UPDATE item SET grp = 5 WHERE grp = 2")
    r.q(b, "DELETE FROM item WHERE id = 9")
    r.q(b, "INSERT INTO item (id, grp, price) VALUES (300, 2, 1)")
    r.q(b, "DELETE FROM note WHERE id = 7")
    r.q(b, "UPDATE stay SET s = DATE '2024-03-01', e = DATE '2024-03-20' WHERE id % 7 = 0")
    r.q(b, "DELETE FROM stay WHERE id % 9 = 0")
    r.q(b, "INSERT INTO stay VALUES (500, DATE '2024-03-09', DATE '2024-03-11')")
    r.q(b, "INSERT INTO note VALUES (1007, 2), (7, 9)")
    verify(b, 'writer')
    verify(a, 'reader after writes')
    check([r.q(a, q % c) for q in QUERIES for c in CONDITIONS], before, (isolation, 'reader keeps its snapshot'))
    r.q(a, "COMMIT")
    verify(a, 'committed')
    r.q(a, "BEGIN")
    r.q(a, "UPDATE item SET grp = 2 WHERE id = 300")
    r.q(a, "DELETE FROM note WHERE id = 1007")
    verify(a, 'own changes')
    r.q(a, "ROLLBACK")
    verify(a, 'rolled back')
    db.use(None)
    db.free(a)
    db.free(b)
    db.check()
    db.close()


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as work:
        for i, level in enumerate(('REPEATABLE READ', 'SERIALIZABLE')):
            for path in (None, os.path.join(work, str(i))):
                exercise(Engine(sys.argv[1]), path, level)
    print('snapshot pushdown: %d comparisons passed' % CHECKS[0])
