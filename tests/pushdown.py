"""WHERE col = value, col IN (values) and bounds on col pushed into the
rows of a FROM derived table: views, subqueries, UNION ALL arms and FOR
SYSTEM_TIME versions read only the rows holding a value, or between the
bounds, through a key or an index.
Each query is compared with the same query whose conjunct the planner
cannot push, (cond) IS TRUE, on random data with NULLs and duplicates,
inside transactions, under a row policy, with prepared statements
across writes, and on histories with and without an index."""
import importlib.util
import random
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


def plain(cond):
    return '(%s) IS TRUE' % cond


SCHEMA = [
    "CREATE TABLE item (id INTEGER PRIMARY KEY, code TEXT, grp INTEGER, price DECIMAL(10,2), seen TIMESTAMP)",
    "CREATE TABLE tag (name TEXT PRIMARY KEY, grp INTEGER, weight BIGINT)",
    "CREATE TABLE note (id INTEGER, grp INTEGER, body TEXT)",
    "CREATE INDEX item_grp ON item (grp)",
    "CREATE INDEX item_seen ON item (seen)",
    "CREATE INDEX note_id ON note (id)",
    "CREATE VIEW cheap AS SELECT id, code, grp, price FROM item WHERE price < 50",
    "CREATE VIEW every_id AS SELECT id, grp FROM item UNION ALL SELECT id, grp FROM note",
    "CREATE VIEW grouped AS SELECT grp, count(*) AS n FROM item GROUP BY grp",
    # Views with their own access: an index range, an index probe, key
    # ranges (one the WHERE is exactly), an index on a timestamp.
    "CREATE VIEW low_grp AS SELECT id, code, grp, seen FROM item WHERE grp < 4",
    "CREATE VIEW grp_three AS SELECT id, code, grp FROM item WHERE grp = 3",
    "CREATE VIEW high_ids AS SELECT id, grp, seen FROM item WHERE id > 40",
    "CREATE VIEW mid_ids AS SELECT id, grp FROM item WHERE id BETWEEN 20 AND 90",
    "CREATE VIEW some_ids AS SELECT id, grp, price FROM item WHERE id >= 10 AND id < 70 AND price IS NOT NULL",
    "CREATE VIEW recent AS SELECT id, grp, seen FROM item WHERE seen >= TIMESTAMP '2024-01-05 00:00:00'",
]

# (FROM text, column, value kind)
SOURCES = [
    ("(SELECT * FROM item) d", "id", "int"),
    ("(SELECT * FROM item) d", "grp", "int"),
    ("(SELECT * FROM item) d", "seen", "ts"),
    ("(SELECT id, code FROM item WHERE grp > 2) d", "id", "int"),
    ("cheap d", "id", "int"),
    ("cheap d", "grp", "int"),
    ("every_id d", "id", "int"),
    ("every_id d", "grp", "int"),
    ("grouped d", "grp", "int"),
    ("(SELECT * FROM tag) d", "name", "text"),
    ("(SELECT name, grp FROM tag UNION ALL SELECT code, grp FROM item) d", "name", "text"),
    ("(SELECT id, grp FROM item UNION SELECT id, grp FROM note) d", "id", "int"),
    ("(SELECT id, grp FROM item ORDER BY id LIMIT 30) d", "id", "int"),
    ("(SELECT id + 0 AS id, grp FROM item) d", "id", "int"),
    ("(SELECT DISTINCT grp FROM note) d", "grp", "int"),
    ("(SELECT * FROM note) d", "id", "int"),
    ("(SELECT id, grp FROM note UNION ALL SELECT id, grp FROM item UNION ALL SELECT grp, id FROM note) d", "id", "int"),
    ("low_grp d", "id", "int"),
    ("low_grp d", "seen", "ts"),
    ("grp_three d", "id", "int"),
    ("high_ids d", "id", "int"),
    ("high_ids d", "grp", "int"),
    ("mid_ids d", "id", "int"),
    ("some_ids d", "id", "int"),
    ("recent d", "id", "int"),
    ("recent d", "grp", "int"),
    ("(SELECT id, grp FROM item WHERE id < 30 UNION ALL SELECT id, grp FROM item WHERE grp > 5) d", "id", "int"),
]


def value(rng, kind):
    if kind == 'int':
        return rng.choice([rng.randint(-2, 60), rng.randint(0, 8), None, 7.0, 12])
    if kind == 'text':
        return rng.choice(['t%d' % rng.randint(0, 30), 'c%d' % rng.randint(0, 30), None, ''])
    return rng.choice(['2024-01-%02d 00:00:00' % rng.randint(1, 9), None, '2024-01-03 00:00:00'])


def literal(v, kind):
    if v is None:
        return 'NULL'
    if kind == 'text':
        return "'%s'" % v
    if kind == 'ts':
        return "TIMESTAMP '%s'" % v
    return repr(v)


def load(db, rng):
    for sql in SCHEMA:
        db.execute(sql)
    for i in range(1, 121):
        price = rng.choice(['NULL', '%d.%02d' % (rng.randint(0, 90), rng.randint(0, 99))])
        seen = rng.choice(['NULL', "TIMESTAMP '2024-01-%02d 00:00:00'" % rng.randint(1, 9)])
        db.execute("INSERT INTO item VALUES (?, ?, ?, %s, %s)" % (price, seen),
                   (i, 'c%d' % rng.randint(0, 30), rng.choice([None, rng.randint(0, 8)])))
    for i in range(40):
        db.execute("INSERT INTO tag VALUES (?, ?, ?)", ('t%d' % i, rng.randint(0, 8), rng.randint(0, 10 ** 12)))
    for i in range(150):
        db.execute("INSERT INTO note VALUES (?, ?, ?)",
                   (rng.choice([None, rng.randint(0, 60)]), rng.randint(0, 8), 'b%d' % i))


def compare(db, rng, label, rounds):
    for source, column, kind in SOURCES:
        for _ in range(rounds):
            if rng.random() < 0.6:
                cond = "d.%s = %s" % (column, literal(value(rng, kind), kind))
            else:
                cond = "d.%s IN (%s)" % (column, ", ".join(literal(value(rng, kind), kind)
                                                          for _ in range(rng.randint(1, 4))))
            extra = rng.choice(['', ' AND d.%s IS NOT NULL' % column, " AND 1 = 1"])
            q = "SELECT * FROM %s WHERE %s%s" % (source, cond, extra)
            want = db.execute("SELECT * FROM %s WHERE %s%s" % (source, plain(cond), extra))
            check(db.execute(q), want, (label, q))
        # Bounds: rows between them read from the key or an ordered index.
        for _ in range(rounds):
            a, b = literal(value(rng, kind), kind), literal(value(rng, kind), kind)
            op = rng.choice(['>', '>=', '<', '<=', 'between', 'both', 'reversed'])
            if op == 'between':
                cond = "d.%s BETWEEN %s AND %s" % (column, a, b)
            elif op == 'both':
                cond = "d.%s > %s AND d.%s <= %s" % (column, a, column, b)
            elif op == 'reversed':
                cond = "%s < d.%s" % (a, column)
            else:
                cond = "d.%s %s %s" % (column, op, a)
            q = "SELECT * FROM %s WHERE %s" % (source, cond)
            check(db.execute(q), db.execute("SELECT * FROM %s WHERE %s" % (source, plain(cond))), (label, q))
        if kind == 'int':
            q = "SELECT * FROM %s WHERE d.%s BETWEEN ? AND ?" % (source, column)
            for lo, hi in ((3, 40), (None, 5), (7, 7), (50, 2), (-5, 1000)):
                want = db.execute("SELECT * FROM %s WHERE %s" % (source, plain('d.%s BETWEEN ? AND ?' % column)),
                                  (lo, hi))
                check(db.execute(q, (lo, hi)), want, (label, q, lo, hi))
        # A parameter, the same statement run again with others.
        if kind == 'int':
            q = "SELECT * FROM %s WHERE d.%s = ?" % (source, column)
            for v in (3, None, 7, 1000, 3):
                want = db.execute("SELECT * FROM %s WHERE %s" % (source, plain('d.%s = ?' % column)), (v,))
                check(db.execute(q, (v,)), want, (label, q, v))
    # Joined: the derived table on the left of inner and outer joins.
    for join in ('JOIN', 'LEFT JOIN', 'RIGHT JOIN', 'FULL JOIN'):
        for v in (3, 5, None):
            cond = "d.grp = %s" % literal(v, 'int')
            base = "SELECT d.id, d.grp, t.name FROM cheap d %s tag t ON t.grp = d.grp WHERE %%s ORDER BY 1, 2, 3" % join
            check(db.execute(base % cond), db.execute(base % plain(cond)), (label, join, v))


JOINS = [
    "SELECT o.id, d.id, d.price FROM item o {join} cheap d ON d.id = o.grp WHERE {fix:o.grp}",
    "SELECT o.id, d.id FROM item o {join} cheap d ON d.grp = o.grp AND {fix:d.id} WHERE o.id < 60",
    "SELECT o.id, d.id, d.grp FROM item o {join} every_id d ON d.grp = o.grp WHERE {fix:d.id}",
    "SELECT o.id, d.id FROM item o {join} (SELECT id, grp FROM note) d ON d.id = o.grp WHERE {fix:o.grp}",
    "SELECT t.name, d.id FROM tag t {join} item o ON o.grp = t.grp {join} cheap d ON d.id = o.id WHERE {fix:t.grp}",
    "SELECT o.id, t.name, d.id FROM item o JOIN tag t ON t.grp = o.grp {join} cheap d ON d.grp = t.grp "
    "WHERE {fix:t.grp}",
    "SELECT o.id FROM item o WHERE {fix:o.grp} AND o.grp IN (SELECT id FROM every_id)",
    "SELECT o.id FROM item o WHERE {fix:o.grp} AND o.grp NOT IN (SELECT id FROM note)",
    "SELECT o.id FROM item o WHERE {fix:o.grp} AND o.grp NOT IN (SELECT id FROM every_id)",
    "SELECT o.id FROM item o WHERE {fix:o.grp} AND EXISTS (SELECT 1 FROM cheap d WHERE d.id = o.grp)",
    "SELECT o.id, d.n FROM item o JOIN grouped d ON d.grp = o.grp WHERE {fix:o.grp}",
]


# The first input read by a key or a list of keys: the joined derived
# table is filled for each key it meets.
KEYED = [
    "SELECT o.id, d.id, d.price FROM item o {join} cheap d ON d.id = o.grp WHERE {key}",
    "SELECT o.id, d.id, d.grp FROM item o {join} every_id d ON d.id = o.grp WHERE {key}",
    "SELECT o.id, d.grp FROM item o {join} (SELECT id, grp FROM note) d ON d.id = o.grp WHERE {key}",
    "SELECT o.id, d.id FROM item o {join} cheap d ON d.id = o.grp AND d.price > 10 WHERE {key} AND o.id > 0",
    "SELECT o.id, i.id, d.id FROM item o JOIN item i ON i.id = o.grp {join} cheap d ON d.id = i.grp WHERE {key}",
    "SELECT o.id, d.id, e.id FROM item o {join} cheap d ON d.id = o.grp {join} every_id e ON e.id = o.grp WHERE {key}",
    "SELECT o.id, d.n FROM item o {join} grouped d ON d.grp = o.grp WHERE {key}",
    "SELECT o.grp, count(d.id) FROM item o {join} every_id d ON d.id = o.grp WHERE {key} GROUP BY o.grp",
]


def keyed(db, rng, label):
    for shape in KEYED:
        for join in ('JOIN', 'LEFT JOIN'):
            for _ in range(5):
                keys = [rng.randint(1, 130) for _ in range(rng.randint(1, 6))]
                keys += rng.sample(keys, min(2, len(keys)))
                key = rng.choice(['o.id = %d' % keys[0], 'o.id IN (%s)' % ', '.join(map(str, keys))])
                q = shape.replace('{join}', join).replace('{key}', key)
                want = shape.replace('{join}', join).replace('{key}', plain(key))
                check(db.execute(q), db.execute(want), (label, q))
        q = shape.replace('{join}', 'JOIN').replace('{key}', 'o.id = ?')
        want = shape.replace('{join}', 'JOIN').replace('{key}', plain('o.id = ?'))
        for v in (3, 3, None, 50, 9, 1000):
            check(db.execute(q, (v,)), db.execute(want, (v,)), (label, q, v))


def joins(db, rng, label):
    for shape in JOINS:
        for join in ('JOIN', 'LEFT JOIN', 'RIGHT JOIN', 'FULL JOIN'):
            if '{join}' not in shape and join != 'JOIN':
                continue
            for _ in range(4):
                column = shape.split('{fix:')[1].split('}')[0]
                if rng.random() < 0.6:
                    fix = '%s = %s' % (column, literal(value(rng, 'int'), 'int'))
                else:
                    fix = '%s IN (%s)' % (column, ', '.join(literal(value(rng, 'int'), 'int') for _ in range(3)))
                q = shape.replace('{join}', join).replace('{fix:%s}' % column, fix)
                want = shape.replace('{join}', join).replace('{fix:%s}' % column, plain(fix))
                check(db.execute(q), db.execute(want), (label, q))


def history():
    rng = random.Random(41)
    for indexes in ((), ('id',), ('e',), ('id', 'e')):
        indexed = 'id' in indexes
        with dsadb.connect() as db:
            db.set_clock("2024-01-01 00:00:00")
            db.execute("""CREATE TABLE acct (id INTEGER PRIMARY KEY, bal INTEGER,
                s TIMESTAMP(6) GENERATED ALWAYS AS ROW START, e TIMESTAMP(6) GENERATED ALWAYS AS ROW END,
                PERIOD FOR SYSTEM_TIME (s, e)) WITH SYSTEM VERSIONING""")
            if indexed:
                db.execute('CREATE INDEX acct_versions ON "acct$history" (id)')
            if 'e' in indexes:
                db.execute('CREATE INDEX acct_ends ON "acct$history" (e)')
            for i in range(1, 41):
                db.execute("INSERT INTO acct (id, bal) VALUES (?, 0)", (i,))
            for day in range(2, 26):
                db.set_clock("2024-01-%02d 00:00:00" % day)
                db.execute("BEGIN")
                db.execute("UPDATE acct SET bal = bal + ? WHERE id % 5 <> ?", (day, day % 5))
                if day % 3 == 0:
                    db.execute("DELETE FROM acct WHERE id = ?", (day,))
                if day % 4 == 0:
                    db.execute("INSERT INTO acct (id, bal) VALUES (?, 1)", (100 + day,))
                    db.execute("UPDATE acct SET bal = 2 WHERE id = ?", (100 + day,))
                db.execute("COMMIT")
            plan = db.execute("EXPLAIN SELECT * FROM acct FOR SYSTEM_TIME ALL WHERE id = 3")[0][0]
            check('KEY PUSHED' in plan, True, ('history plan', indexes))
            plan = db.execute("EXPLAIN SELECT * FROM acct FOR SYSTEM_TIME AS OF TIMESTAMP '2024-01-20 00:00:00'")[0][0]
            check('ROW END INDEX' in plan, 'e' in indexes, ('history end plan', indexes))
            # Every period, no key: the row end bound alone, against ALL
            # filtered by hand.
            for _ in range(40):
                t1 = "TIMESTAMP '2024-01-%02d %02d:00:00'" % (rng.randint(1, 27), rng.choice([0, 12]))
                t2 = "TIMESTAMP '2024-01-%02d %02d:00:00'" % (rng.randint(1, 27), rng.choice([0, 12]))
                for period, cond, empty in (
                        ('AS OF %s' % t1, 's <= %s AND %s < e' % (t1, t1), False),
                        ('FROM %s TO %s' % (t1, t2), 's < %s AND %s < e' % (t2, t1), t1 >= t2),
                        ('BETWEEN %s AND %s' % (t1, t2), 's <= %s AND %s < e' % (t2, t1), t1 > t2),
                        ('BETWEEN SYMMETRIC %s AND %s' % (t1, t2),
                         's <= GREATEST(%s, %s) AND LEAST(%s, %s) < e' % (t1, t2, t1, t2), False)):
                    q = "SELECT id, bal, s, e FROM acct FOR SYSTEM_TIME %s" % period
                    want = [] if empty else db.execute("SELECT id, bal, s, e FROM acct FOR SYSTEM_TIME ALL WHERE %s" % cond)
                    check(db.execute(q), want, ('history period', indexes, period))
                    check(db.execute(q + " AS v WHERE v.bal > 30"),
                          [r for r in want if r[1] is not None and r[1] > 30], ('history period filtered', indexes, period))
            for _ in range(60):
                at = "TIMESTAMP '2024-01-%02d 12:00:00'" % rng.randint(1, 26)
                period = rng.choice(['AS OF %s' % at, 'ALL', "FROM TIMESTAMP '2024-01-05 00:00:00' TO %s" % at,
                                     "BETWEEN TIMESTAMP '2024-01-03 00:00:00' AND %s" % at])
                ids = [rng.choice([rng.randint(1, 45), 100 + 4 * rng.randint(1, 6), None]) for _ in range(3)]
                cond = rng.choice(["v.id = %s" % literal(ids[0], 'int'),
                                   "v.id IN (%s)" % ", ".join(literal(i, 'int') for i in ids)])
                q = "SELECT id, bal, s, e FROM acct FOR SYSTEM_TIME %s AS v WHERE %%s ORDER BY 1, 3" % period
                check(db.execute(q % cond), db.execute(q % plain(cond)), ('history', indexed, period, cond))
            # Joined by key from a first input read by key.
            db.execute("CREATE TABLE ref (id INTEGER PRIMARY KEY, acct INTEGER)")
            for i in range(1, 60):
                db.execute("INSERT INTO ref VALUES (?, ?)", (i, rng.choice([None, rng.randint(1, 45), 100 + 4 * rng.randint(1, 6)])))
            for _ in range(30):
                at = "TIMESTAMP '2024-01-%02d 12:00:00'" % rng.randint(1, 26)
                keys = ', '.join(str(rng.randint(1, 62)) for _ in range(rng.randint(1, 5)))
                for join in ('JOIN', 'LEFT JOIN'):
                    q = ("SELECT r.id, v.id, v.bal FROM ref r %s acct FOR SYSTEM_TIME AS OF %s AS v ON v.id = r.acct "
                         "WHERE %%s" % (join, at))
                    cond = 'r.id IN (%s)' % keys
                    check(db.execute(q % cond), db.execute(q % plain(cond)), ('history keyed', indexes, join, at, keys))
            db.execute("DROP TABLE ref")
            # Within a transaction: its own versions, then rolled back.
            db.set_clock("2024-02-01 00:00:00")
            db.execute("BEGIN")
            db.execute("UPDATE acct SET bal = -1 WHERE id IN (1, 2, 3)")
            db.execute("DELETE FROM acct WHERE id = 4")
            for cond in ("v.id = 1", "v.id IN (2, 4)", "v.id = 4"):
                q = "SELECT id, bal, s, e FROM acct FOR SYSTEM_TIME ALL AS v WHERE %s ORDER BY 1, 3"
                check(db.execute(q % cond), db.execute(q % plain(cond)), ('history in transaction', indexed, cond))
            db.execute("ROLLBACK")
            q = "SELECT id, bal FROM acct FOR SYSTEM_TIME AS OF CAST(? AS TIMESTAMP) AS v WHERE v.id = ? ORDER BY 1"
            for at, key in (('2024-01-10 00:00:00', 7), ('2024-01-02 00:00:00', 7), ('2024-01-20 00:00:00', 9)):
                want = db.execute("SELECT id, bal FROM acct FOR SYSTEM_TIME AS OF CAST(? AS TIMESTAMP) AS v WHERE (v.id = ?) IS TRUE ORDER BY 1",
                                  (at, key))
                check(db.execute(q, (at, key)), want, ('history parameters', indexed, at, key))
            if indexed:
                db.execute("DROP INDEX acct_versions")
                check(db.execute(q, ('2024-01-10 00:00:00', 7)),
                      db.execute("SELECT id, bal FROM acct FOR SYSTEM_TIME AS OF CAST(? AS TIMESTAMP) AS v WHERE (v.id = ?) IS TRUE",
                                 ('2024-01-10 00:00:00', 7)), 'history index dropped')
                try:
                    db.execute('CREATE UNIQUE INDEX bad ON "acct$history" (id)')
                except dsadb.Error:
                    pass
                else:
                    raise AssertionError('unique history index accepted')
                try:
                    db.execute('INSERT INTO "acct$history" (id, bal) VALUES (1, 1)')
                except dsadb.Error:
                    pass
                else:
                    raise AssertionError('history written')


def policies():
    with dsadb.connect() as db:
        for sql in ("CREATE TABLE doc (id INTEGER PRIMARY KEY, owner TEXT, body TEXT)",
                    "CREATE INDEX doc_owner ON doc (owner)",
                    "INSERT INTO doc VALUES (1, 'ann', 'a'), (2, 'bob', 'b'), (3, 'ann', 'c'), (4, 'cy', 'd')",
                    "CREATE VIEW docs AS SELECT id, owner, body FROM doc",
                    "CREATE ROLE reader", "GRANT SELECT ON doc TO reader", "GRANT SELECT ON docs TO reader",
                    "ALTER TABLE doc ENABLE ROW LEVEL SECURITY",
                    "CREATE POLICY own ON doc USING (owner <> 'bob')"):
            db.execute(sql)
        db.execute("SET SESSION AUTHORIZATION reader")
        for cond in ("d.id = 2", "d.id IN (1, 2, 3)", "d.owner = 'bob'", "d.owner IN ('ann', 'bob')"):
            for source in ("docs d", "(SELECT * FROM doc) d"):
                q = "SELECT id FROM %s WHERE %%s ORDER BY 1" % source
                check(db.execute(q % cond), db.execute(q % plain(cond)), ('policy', source, cond))
        check(db.execute("SELECT id FROM docs d WHERE d.id = 2"), [], 'hidden row stays hidden')


def randomized(seed):
    rng = random.Random(seed)
    # Hundreds of distinct statements stay cached inside one transaction.
    with dsadb.connect(memory_limit=1 << 27) as db:
        load(db, rng)
        compare(db, rng, 'loaded', 6)
        joins(db, rng, 'loaded joins')
        keyed(db, rng, 'loaded keyed')
        # A joined view of one table is read through it: the join probes its key.
        plan = db.execute("EXPLAIN SELECT o.id FROM item o JOIN cheap d ON d.id = o.grp WHERE o.grp = 3")[0][0]
        check('JOIN USING INTEGER PRIMARY KEY' in plan and 'MATERIALIZE' not in plan, True, 'joined view plan')
        db.execute("BEGIN")
        db.execute("UPDATE item SET grp = 7, id = id + 1000 WHERE id % 9 = 0")
        db.execute("DELETE FROM note WHERE grp = 3")
        db.execute("INSERT INTO note VALUES (7, 7, 'new'), (NULL, 7, 'null')")
        db.execute("DELETE FROM tag WHERE weight % 2 = 0")
        compare(db, rng, 'in transaction', 4)
        joins(db, rng, 'joins in transaction')
        keyed(db, rng, 'keyed in transaction')
        db.execute("ROLLBACK")
        compare(db, rng, 'rolled back', 3)
        # A view of one table is read through it: its key is the table's.
        plan = db.execute("EXPLAIN SELECT * FROM cheap d WHERE d.id = 3")[0][0]
        check(plan, 'SEARCH USING INTEGER PRIMARY KEY', 'view plan')
        plan = db.execute("EXPLAIN SELECT * FROM grouped d WHERE d.grp = 3")[0][0]
        check('KEY PUSHED' in plan, False, 'grouped view not pushed')


randomized(2026)
randomized(7)
history()
policies()
print("WHERE pushed into derived rows: %d checks passed" % checks)
