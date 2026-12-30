"""A join whose ON equates every column of the right table's index with
earlier columns probes the index's chains for each row before it, where
it hashed the whole right table. Random joins (inner, left, comma, EXISTS,
IN, NOT EXISTS, NOT IN, three tables, computed keys, extra conditions,
keys of other types than the column's) over a table with indexes are
compared with the same joins over a copy of it without them, as rows
change between them, in transactions kept and rolled back.

Usage: index_joins.py MODULE"""
import importlib.util
import random
import sys

spec = importlib.util.spec_from_file_location("dsadb", sys.argv[1])
dsadb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dsadb)
CHECKS = [0]


def check(got, want, context):
    CHECKS[0] += 1
    assert got == want, (context, got, want)


def run(db, sql):
    try:
        return ("ok", sorted(tuple("\x00" if v is None else str(v) for v in row) for row in db.execute(sql)))
    except dsadb.Error as e:
        return ("error", e.sqlstate)


def value(rng, kind):
    if rng.random() < 0.1:
        return "NULL"
    if kind in ("int", "big"):
        return str(rng.randint(-3, 12))
    if kind == "dec":
        return rng.choice(["%d" % rng.randint(-3, 12), "%d.5" % rng.randint(-3, 12)])
    if kind == "text":
        return "'%s'" % rng.choice(["a", "b", "ab", "B", "", "a ", "zz"])
    return "DATE '2021-01-%02d'" % rng.randint(1, 9)


RIGHT = [("k", "int", "INTEGER"), ("k2", "big", "BIGINT"), ("s", "text", "TEXT"), ("d", "dec", "DECIMAL(6,2)"),
         ("dt", "date", "DATE"), ("x", "int", "INTEGER")]
LEFT = [("a", "int", "INTEGER"), ("b", "big", "BIGINT"), ("t", "text", "TEXT"), ("e", "dec", "DECIMAL(6,2)"),
        ("day", "date", "DATE")]
# The right columns each left column may be compared with.
PAIRS = {"a": ["k", "k2", "x", "d"], "b": ["k", "k2", "x"], "t": ["s"], "e": ["k", "d"], "day": ["dt"]}


def row(rng, columns):
    return "(%s)" % ", ".join(value(rng, kind) for _, kind, _ in columns)


def setup(rng):
    db = dsadb.connect()
    for name in ("r", "r0"):
        db.execute("CREATE TABLE %s (%s)" % (name, ", ".join("%s %s" % (c, t) for c, _, t in RIGHT)))
    db.execute("CREATE TABLE l (%s)" % ", ".join("%s %s" % (c, t) for c, _, t in LEFT))
    db.execute("CREATE TABLE m (a INTEGER, t TEXT)")
    rows = [row(rng, RIGHT) for _ in range(rng.randint(0, 60))]
    if rows:
        for name in ("r", "r0"):
            db.execute("INSERT INTO %s VALUES %s" % (name, ", ".join(rows)))
    db.execute("INSERT INTO l VALUES %s" % ", ".join(row(rng, LEFT) for _ in range(rng.randint(1, 25))))
    db.execute("INSERT INTO m VALUES %s" % ", ".join("(%s, %s)" % (value(rng, "int"), value(rng, "text"))
                                                    for _ in range(10)))
    shapes = [["k"], ["s"], ["k", "s"], ["dt"], ["k2"], ["s", "k"], ["d"], ["x", "k"], ["k", "dt", "s"]]
    for i, columns in enumerate(rng.sample(shapes, rng.randint(1, 4))):
        using = rng.choice(["", " USING hash", " USING btree"])
        db.execute("CREATE INDEX r_%d ON r%s (%s)" % (i, using, ", ".join(columns)))
    return db


def equality(rng, left="l"):
    column = rng.choice(list(PAIRS))
    right = rng.choice(PAIRS[column])
    if column == "a" and rng.random() < 0.2:
        return "{r}.%s = %s.a + 1" % (right, left)
    return "{r}.%s = %s.%s" % (right, left, column)


def condition(rng):
    keys = [equality(rng) for _ in range(rng.randint(1, 3))]
    if rng.random() < 0.3:
        keys.append(rng.choice(["{r}.x > 2", "{r}.s <> 'b'", "l.a < 9", "{r}.k IS NOT NULL",
                                "{r}.dt > DATE '2021-01-03'"]))
    return " AND ".join(keys)


def query(rng):
    on = condition(rng)
    cols = "l.a, l.t, {r}.k, {r}.s, {r}.d, {r}.x"
    shape = rng.randint(0, 9)
    if shape == 0:
        return "SELECT %s FROM l JOIN {r} ON %s" % (cols, on)
    if shape == 1:
        return "SELECT %s FROM l LEFT JOIN {r} ON %s" % (cols, on)
    if shape == 2:
        return "SELECT %s FROM l, {r} WHERE %s" % (cols, on)
    if shape == 3:
        return "SELECT l.a, l.t FROM l WHERE %sEXISTS (SELECT 1 FROM {r} WHERE %s)" % (rng.choice(["", "NOT "]), on)
    if shape == 4:
        column = rng.choice(["k", "k2", "x"])
        return "SELECT l.a FROM l WHERE l.a %sIN (SELECT {r}.%s FROM {r})" % (rng.choice(["", "NOT "]), column)
    if shape == 5:
        return ("SELECT l.a, m.t, {r}.k FROM l JOIN m ON m.a = l.a JOIN {r} ON {r}.k = m.a AND %s" %
                equality(rng, "l"))
    if shape == 6:
        return "SELECT count(*), count({r}.k), sum({r}.x) FROM l LEFT JOIN {r} ON %s" % on
    if shape == 7:
        return "SELECT l.a, count(*) FROM l JOIN {r} ON %s GROUP BY l.a" % on
    if shape == 8:
        return "SELECT DISTINCT {r}.s FROM l JOIN {r} ON %s WHERE l.t IS NOT NULL" % on
    return "SELECT %s FROM m JOIN l ON l.a = m.a LEFT JOIN {r} ON %s" % (cols, on)


def change(rng, db):
    """The same change to both tables."""
    kind = rng.randint(0, 4)
    if kind == 0:
        sql = "INSERT INTO {r} VALUES %s" % ", ".join(row(rng, RIGHT) for _ in range(rng.randint(1, 6)))
    elif kind == 1:
        sql = "DELETE FROM {r} WHERE k = %s OR s = %s" % (value(rng, "int"), value(rng, "text"))
    elif kind == 2:
        sql = "UPDATE {r} SET k = %s, s = %s WHERE x = %s" % (value(rng, "int"), value(rng, "text"), value(rng, "int"))
    elif kind == 3:
        sql = "UPDATE {r} SET dt = %s, k2 = k2 + 1 WHERE k > %s" % (value(rng, "date"), value(rng, "int"))
    else:
        sql = "DELETE FROM {r} WHERE x > %s" % value(rng, "int")
    for name in ("r", "r0"):
        db.execute(sql.replace("{r}", name))


def rounds(seed, count):
    rng = random.Random(seed)
    db = setup(rng)
    probed = 0
    for n in range(count):
        if rng.random() < 0.4:
            change(rng, db)
        if rng.random() < 0.15:
            # Changes rolled back, the index's chains with them.
            db.execute("BEGIN")
            for _ in range(rng.randint(1, 3)):
                change(rng, db)
            sql = query(rng)
            check(run(db, sql.replace("{r}", "r")), run(db, sql.replace("{r}", "r0")), ("in a transaction", sql))
            db.execute(rng.choice(["ROLLBACK", "COMMIT"]))
        sql = query(rng)
        plan = db.execute("EXPLAIN " + sql.replace("{r}", "r"))[0][0]
        probed += "USING INDEX" in plan
        check(run(db, sql.replace("{r}", "r")), run(db, sql.replace("{r}", "r0")), (sql, plan))
    db.close()
    return probed


def plans():
    """The probe in plans and its speed's cause: no hash table built."""
    db = dsadb.connect(memory_limit=256 << 20)
    db.execute("CREATE TABLE items (id INTEGER PRIMARY KEY, order_id INTEGER, sku TEXT, qty INTEGER)")
    db.execute("INSERT INTO items SELECT n, n / 4, 'sku' || (n % 50), n % 7 FROM generate_series(1, 100000) AS s(n)")
    db.execute("CREATE INDEX items_order ON items (order_id)")
    db.execute("CREATE TABLE orders (id INTEGER PRIMARY KEY, customer INTEGER)")
    db.execute("INSERT INTO orders SELECT n, n % 100 FROM generate_series(1, 25000) AS s(n)")
    sql = "SELECT count(*), sum(i.qty) FROM orders o JOIN items i ON i.order_id = o.id WHERE o.id = 7"
    check(db.execute("EXPLAIN " + sql)[0][0],
          "SEARCH USING INTEGER PRIMARY KEY | FILTER LEFT INPUT | INNER JOIN USING INDEX | AGGREGATE", "a probe")
    check(db.execute(sql), [(4, sum(n % 7 for n in range(28, 32)))], "its rows")
    for kind, plan in (("LEFT JOIN", "LEFT JOIN USING INDEX"), ("JOIN", "INNER JOIN USING INDEX")):
        sql = "SELECT o.id, i.id FROM orders o %s items i ON i.order_id = o.id WHERE o.id IN (1, 2)" % kind
        check(plan in db.execute("EXPLAIN " + sql)[0][0], True, sql)
    kept = {n // 4 for n in range(1, 100001) if n % 7 == 6 and 1 <= n // 4 <= 25000}
    for kind, count in (("SEMI", len(kept)), ("ANTI", 25000 - len(kept))):
        sql = "SELECT count(*) FROM orders o %s JOIN items i ON i.order_id = o.id AND i.qty = 6" % kind
        check(kind + " JOIN USING INDEX" in db.execute("EXPLAIN " + sql)[0][0], True, sql)
        check(db.execute(sql), [(count,)], kind + " JOIN rows")
    # A key of another type than the column's, as a hash join takes it.
    check(db.execute("SELECT count(*) FROM orders o JOIN items i ON i.order_id = CAST(o.id AS BIGINT) "
                     "WHERE o.id = 9"), [(4,)], "a BIGINT key")
    check(db.execute("SELECT count(*) FROM orders o JOIN items i ON i.order_id = o.id + 0.0 WHERE o.id = 9"),
          [(4,)], "a DECIMAL key")
    # RIGHT and FULL joins read every right row: the hash join.
    sql = "SELECT count(*) FROM orders o RIGHT JOIN items i ON i.order_id = o.id"
    check("RIGHT HASH JOIN" in db.execute("EXPLAIN " + sql)[0][0], True, "RIGHT JOIN")
    check(db.execute(sql), [(100000,)], "RIGHT JOIN rows")
    db.close()


def main():
    probed = 0
    for seed in range(1, 41):
        probed += rounds(seed, 40)
    check(probed > 500, True, "joins probed an index: %d" % probed)
    plans()
    print("index joins: %d checks passed (%d joins through an index)" % (CHECKS[0], probed))


if __name__ == "__main__":
    main()
