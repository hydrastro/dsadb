"""WHERE's disjunctions: a conjunct every branch holds comes out of the
OR ((A AND B) OR (A AND C) is A AND (B OR C)), so it may join tables or
read an index, and each table every branch restricts gains the OR of
those restrictions, read before the joins. Random disjunctions over one
to three tables, with conjuncts shared between branches, NULLs, IN
lists, ranges and joins written in WHERE, ON or both, are compared with
SQLite; plans show the joins they make.

Usage: disjunctions.py MODULE"""
import importlib.util
import random
import sqlite3
import sys

spec = importlib.util.spec_from_file_location("dsadb", sys.argv[1])
dsadb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dsadb)
CHECKS = [0]
TABLES = {"a": ["id", "x", "s"], "b": ["id", "y", "t"], "c": ["id", "z", "u"]}


def check(got, want, context):
    CHECKS[0] += 1
    assert got == want, (context, got, want)


def rows(cursor_rows):
    return sorted(tuple("\x00" if v is None else str(v) for v in row) for row in cursor_rows)


def value(rng, text):
    if rng.random() < 0.1:
        return "NULL"
    if text:
        return "'%s'" % rng.choice(["p", "q", "r", "pq", ""])
    return str(rng.randint(-3, 9))


def fill(rng, dbs):
    for name, (key, num, txt) in TABLES.items():
        sql = "CREATE TABLE %s (%s INTEGER, %s INTEGER, %s TEXT)" % (name, key, num, txt)
        for db in dbs:
            db.execute(sql)
        values = ["(%s, %s, %s)" % (value(rng, False), value(rng, False), value(rng, True))
                  for _ in range(rng.randint(0, 40))]
        if values:
            for db in dbs:
                db.execute("INSERT INTO %s VALUES %s" % (name, ", ".join(values)))
    if rng.random() < 0.5:
        dbs[0].execute("CREATE INDEX b_id ON b (id)")
    if rng.random() < 0.5:
        dbs[0].execute("CREATE INDEX c_z ON c (z)")


def term(rng, used):
    """A conjunct over the tables in use."""
    t = rng.choice(used)
    key, num, txt = TABLES[t]
    k = rng.randint(0, 7)
    if k == 0 and len(used) > 1:
        other = rng.choice([u for u in used if u != t])
        return "%s.%s = %s.%s" % (t, key, other, TABLES[other][0])
    if k == 1 and len(used) > 1:
        other = rng.choice([u for u in used if u != t])
        return "%s.%s %s %s.%s" % (t, num, rng.choice(["<", ">=", "<>"]), other, TABLES[other][1])
    if k == 2:
        return "%s.%s IN (%s, %s, %s)" % (t, num, value(rng, False), value(rng, False), value(rng, False))
    if k == 3:
        low = rng.randint(-3, 7)
        return "%s.%s BETWEEN %d AND %d" % (t, num, low, low + rng.randint(0, 4))
    if k == 4:
        return "%s.%s IS %sNULL" % (t, rng.choice([num, txt]), rng.choice(["", "NOT "]))
    if k == 5:
        return "%s.%s = %s" % (t, txt, value(rng, True))
    return "%s.%s %s %s" % (t, rng.choice([key, num]), rng.choice(["=", "<", ">", "<=", ">=", "<>"]),
                            value(rng, False))


def disjunction(rng, used):
    shared = [term(rng, used) for _ in range(rng.randint(0, 2))]
    branches = []
    for _ in range(rng.randint(2, 4)):
        own = [term(rng, used) for _ in range(rng.randint(0, 3))]
        mine = shared + own
        if not mine:
            mine = [term(rng, used)]
        rng.shuffle(mine)
        branches.append("(%s)" % " AND ".join(mine))
    if rng.random() < 0.2:
        # A branch of the shared conjuncts alone.
        branches.append("(%s)" % " AND ".join(shared or [term(rng, used)]))
    text = " OR ".join(branches)
    return "(%s)" % text if rng.random() < 0.5 else text


def query(rng):
    used = rng.sample(sorted(TABLES), rng.randint(1, 3))
    cols = ", ".join("%s.%s" % (t, c) for t in used for c in TABLES[t][:2])
    where = disjunction(rng, used)
    if rng.random() < 0.4:
        where = "(%s) AND %s" % (where, term(rng, used))
    if len(used) > 1 and rng.random() < 0.4:
        on = "%s.%s = %s.%s" % (used[1], TABLES[used[1]][0], used[0], TABLES[used[0]][0])
        source = "%s JOIN %s ON %s" % (used[0], used[1], on) + "".join(", " + t for t in used[2:])
    else:
        source = ", ".join(used)
    if rng.random() < 0.2:
        return "SELECT count(*) FROM %s WHERE %s" % (source, where)
    return "SELECT %s FROM %s WHERE %s" % (cols, source, where)


def main():
    joined = 0
    for seed in range(1, 41):
        rng = random.Random(seed)
        db = dsadb.connect()
        lite = sqlite3.connect(":memory:")
        fill(rng, [db, lite])
        for _ in range(60):
            sql = query(rng)
            got = rows(db.execute(sql))
            check(got, rows(lite.execute(sql).fetchall()), sql)
            plan = db.execute("EXPLAIN " + sql)[0][0]
            joined += "HASH JOIN" in plan or "USING INDEX" in plan or "PRIMARY KEY" in plan
        db.close()
        lite.close()
    check(joined > 200, True, "joins found in disjunctions: %d" % joined)
    # The common conjunct joins the tables; each table's restriction reads it first.
    db = dsadb.connect()
    db.execute("CREATE TABLE part (id INTEGER PRIMARY KEY, brand TEXT, size INTEGER)")
    db.execute("CREATE TABLE line (part INTEGER, qty INTEGER, mode TEXT)")
    db.execute("INSERT INTO part SELECT n, 'B' || (n % 25), n % 50 FROM generate_series(1, 2000) AS s(n)")
    db.execute("INSERT INTO line SELECT n % 2000 + 1, n % 50, 'M' || (n % 7) FROM generate_series(1, 60000) AS s(n)")
    db.execute("CREATE INDEX line_part ON line (part)")
    sql = ("SELECT count(*) FROM line, part WHERE (id = part AND brand = 'B12' AND size < 5 AND qty < 10) OR "
           "(id = part AND brand = 'B13' AND size > 40 AND qty > 40)")
    plan = db.execute("EXPLAIN " + sql)[0][0]
    check("FILTER LEFT INPUT" in plan and "JOIN USING" in plan and "NESTED LOOP" not in plan, True, plan)
    want = sum(1 for n in range(1, 60001) for p in [n % 2000 + 1]
               if (p % 25 == 12 and p % 50 < 5 and n % 50 < 10) or (p % 25 == 13 and p % 50 > 40 and n % 50 > 40))
    check(db.execute(sql), [(want,)], "its count")
    db.close()
    print("disjunctions: %d checks passed (%d queries joined through a key)" % (CHECKS[0], joined))


if __name__ == "__main__":
    main()
