"""Period indexes: an index on a period's start and end answers CONTAINS,
EQUALS, OVERLAPS and start/end range conditions through an interval
tree. Every query is compared with the same query on an unindexed copy
of the table, on random data, with writes between reads (including
FOR PORTION OF and rolled-back transactions), at several delta limits,
for DATE and TIMESTAMP periods, and for a plain two-column index of
DATE, TIMESTAMP or INTEGER whose rows may hold NULLs or an end before
the start."""
import datetime
import importlib.util
import random
import zlib
import sys

spec = importlib.util.spec_from_file_location('dsadb', sys.argv[1])
dsadb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dsadb)
checks = 0


def check(got, want, label):
    global checks
    if isinstance(got, list):
        got, want = sorted(got, key=repr), sorted(want, key=repr)
    if got != want:
        raise AssertionError((label, got, want))
    checks += 1


BASE = datetime.datetime(2020, 1, 1)
KINDS = {
    'DATE': (lambda n: "DATE '%s'" % (BASE + datetime.timedelta(days=n)).strftime('%Y-%m-%d')),
    'TIMESTAMP': (lambda n: "TIMESTAMP '%s'" % (BASE + datetime.timedelta(hours=n)).strftime('%Y-%m-%d %H:%M:%S')),
    'INTEGER': (lambda n: "%d" % n),
}


def queries(rng, lit, period):
    a = rng.randint(-20, 700)
    b = a + rng.choice([1, 3, 20, 200])
    p, q = lit(a), lit(b)
    if period:
        yield "SELECT id FROM %%s WHERE valid CONTAINS %s" % p
        yield "SELECT id FROM %%s WHERE valid CONTAINS PERIOD (%s, %s)" % (p, q)
        yield "SELECT id FROM %%s WHERE valid OVERLAPS PERIOD (%s, %s)" % (p, q)
        yield "SELECT id FROM %%s WHERE PERIOD (%s, %s) OVERLAPS valid" % (p, q)
        yield "SELECT id FROM %%s WHERE valid EQUALS PERIOD (%s, %s)" % (p, q)
        yield "SELECT id, s FROM %%s WHERE grp = %d AND valid CONTAINS %s" % (rng.randint(0, 9), p)
        yield "SELECT count(*) FROM %%s WHERE valid OVERLAPS PERIOD (%s, %s) AND grp < 5" % (p, q)
        yield "SELECT id FROM %%s WHERE valid PRECEDES PERIOD (%s, %s)" % (p, q)
    yield "SELECT id FROM %%s WHERE s <= %s AND %s < e" % (p, p)
    yield "SELECT id FROM %%s WHERE s < %s AND e > %s" % (q, p)
    yield "SELECT id FROM %%s WHERE e >= %s AND s <= %s AND id %%%% 3 = 0" % (p, q)
    yield "SELECT id FROM %%s WHERE s <= %s" % q
    yield "SELECT id FROM %%s WHERE s BETWEEN %s AND %s AND e > %s" % (p, q, p)


def exercise(kind, period, seed, limit):
    rng = random.Random(seed)
    lit = KINDS[kind]
    with dsadb.connect(memory_limit=1 << 27) as db:
        db.execute("SET period_delta_limit = %d" % limit)
        for name in ('t', 'u'):
            if period:
                db.execute("CREATE TABLE %s (id INTEGER, grp INTEGER, s %s NOT NULL, e %s NOT NULL, "
                           "PERIOD FOR valid (s, e), PRIMARY KEY (id, valid WITHOUT OVERLAPS))" % (name, kind, kind))
            else:
                db.execute("CREATE TABLE %s (id INTEGER PRIMARY KEY, grp INTEGER, s %s, e %s)" % (name, kind, kind))
        db.execute("CREATE INDEX t_valid ON t (s, e)")

        def write(sql, *args):
            outcomes = []
            for name in ('t', 'u'):
                try:
                    db.execute(sql % name, *args)
                    outcomes.append(None)
                except dsadb.Error as error:
                    outcomes.append(str(error).replace('t_pkey', 'pk').replace('u_pkey', 'pk'))
            check(outcomes[0], outcomes[1], ('write outcome', sql))

        def row():
            a = rng.randint(0, 600)
            b = a + rng.randint(1, 60)
            if not period:
                if rng.random() < 0.1:
                    return 'NULL', lit(b)
                if rng.random() < 0.1:
                    return lit(b), lit(a)
            return lit(a), lit(b)

        next_id = [1]

        def insert(n):
            for _ in range(n):
                s, e = row()
                write("INSERT INTO %%s VALUES (%d, %d, %s, %s)" % (next_id[0], rng.randint(0, 9), s, e))
                next_id[0] += 1

        def compare(label, rounds):
            for _ in range(rounds):
                for q in queries(rng, lit, period):
                    check(db.execute(q % 't'), db.execute(q % 'u'), (kind, period, limit, label, q))

        insert(400)
        plan = db.execute("EXPLAIN SELECT id FROM t WHERE s <= %s AND %s < e" % (lit(5), lit(5)))[0][0]
        check('PERIOD SEARCH' in plan, True, 'plan')
        compare('loaded', 4)
        used = db.search_stats
        for step in range(12):
            what = rng.random()
            if what < 0.3:
                insert(rng.randint(1, 30))
            elif what < 0.5:
                s, e = row()
                write("UPDATE %%s SET s = %s, e = %s WHERE id %%%% 17 = %d" % (s, e, step % 17))
            elif what < 0.65:
                write("DELETE FROM %%s WHERE id %%%% 23 = %d" % step)
            elif what < 0.8 and period:
                a = rng.randint(0, 500)
                write("UPDATE %%s FOR PORTION OF valid FROM %s TO %s SET grp = grp + 1 WHERE id %%%% 5 = %d"
                      % (lit(a), lit(a + 30), step % 5))
            else:
                db.execute("BEGIN")
                insert(5)
                s, e = row()
                write("UPDATE %%s SET s = %s, e = %s WHERE id %%%% 11 = 1" % (s, e))
                compare('in transaction', 1)
                db.execute("ROLLBACK")
            compare('after write %d' % step, 1)
        # Parameters, NULL and another type keep the answer.
        q = "SELECT id FROM %s WHERE s <= ? AND ? < e"
        for v in (None, 3, 300):
            args = (v, v) if kind == 'INTEGER' else (None, None)
            check(db.execute(q % 't', args), db.execute(q % 'u', args), (kind, 'parameters', v))
        if kind == 'TIMESTAMP':
            q = "SELECT id FROM %s WHERE s <= DATE '2020-01-05' AND DATE '2020-01-05' < e"
            check(db.execute(q % 't'), db.execute(q % 'u'), (kind, 'a date against timestamps'))
        db.execute("SELECT id FROM t WHERE s <= %s AND %s < e" % (lit(100), lit(100)))
        stats = db.search_stats
        return stats


def rollback_tail():
    # The tree built before and during a transaction: the rolled-back tail
    # is neither a candidate nor spends the budget, and its slot comes back.
    for warm in (False, True):
        with dsadb.connect() as db:
            db.execute("SET period_delta_limit = 256")
            db.execute("CREATE TABLE t(id INTEGER PRIMARY KEY, s INTEGER, e INTEGER)")
            db.execute("CREATE INDEX t_win ON t(s,e)")
            db.execute("INSERT INTO t VALUES (1,0,10),(2,20,25),(3,50,55)")
            q = "SELECT id FROM t WHERE s <= 5 AND 5 < e"
            if warm:
                check(db.execute(q), [(1,)], 'initial period probe')
            db.execute("BEGIN")
            db.execute("INSERT INTO t VALUES (4,4,8)")
            check(db.execute(q), [(1,), (4,)], 'own insert')
            db.execute("ROLLBACK")
            check(db.execute(q), [(1,)], 'rolled-back period tail')
            check(db.search_stats['period_candidates'], 1, 'the tail is no candidate')
            db.execute("SET candidate_budget = 1")
            check(db.execute(q), [(1,)], 'a one-candidate budget')
            check(db.search_stats['period_used'], True, 'the period index still answers')
            db.execute("RESET candidate_budget")
            db.execute("INSERT INTO t VALUES (5,3,7)")
            check(db.execute(q), [(1,), (5,)], 'the tail slot used again')


rollback_tail()
for kind in ('DATE', 'TIMESTAMP', 'INTEGER'):
    for period in ((True, False) if kind != 'INTEGER' else (False,)):
        for limit in (0, 3, 256):
            stats = exercise(kind, period, zlib.crc32(repr((kind, period, limit)).encode()), limit)
            check(stats['period_used'], True, (kind, period, limit, 'used'))
print("period indexes: %d comparisons passed" % checks)
