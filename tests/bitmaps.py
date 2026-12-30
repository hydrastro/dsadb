#!/usr/bin/env python3
"""Bitmap OR scans: disjunctions over indexed columns.

Random tables with an INTEGER primary key, one-column indexes, a UNIQUE
column and an index of two columns; random disjunctions of terms (=, IN
lists, <, <=, >, >=, BETWEEN, on indexed columns and the key, with NULLs,
DECIMAL and text values among the constants), alone or beside other
conditions. Each query must give what the same condition gives when no
index can answer it (wrapped in IS TRUE: every row read); UPDATE and
DELETE with such conditions must change a twin's rows the same way; the
plans must name a bitmap OR where every term has an index; the integrity
check must pass.

Usage: bitmaps.py DSADB_MODULE.so [ROUNDS] [SEED]
"""
import importlib.util
import random
import sys

CHECKS = [0]


def load(path, name="dsadb"):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def check(got, want, context):
    CHECKS[0] += 1
    if got != want:
        raise AssertionError((context, got, want))


def make(db, rng, n):
    db.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER, b INTEGER, u INTEGER UNIQUE, c TEXT, "
               "d INTEGER, e DECIMAL(10,2))")
    rows = []
    for x in range(1, n + 1):
        rows.append((x, rng.randrange(200) if rng.random() < 0.95 else None,
                     rng.randrange(5000), x * 3 if rng.random() < 0.9 else None,
                     "w%d" % rng.randrange(40), rng.randrange(13), rng.randrange(10000) / 100))
    db.executemany("INSERT INTO t VALUES (?, ?, ?, ?, ?, ?, ?)", rows)
    db.execute("CREATE INDEX ta ON t (a)")
    db.execute("CREATE INDEX tb ON t (b)")
    db.execute("CREATE INDEX tcd ON t (c, d)")
    db.execute("CREATE INDEX te ON t (e)")


def constant(rng, column):
    r = rng.random()
    if r < 0.05:
        return "NULL"
    if column == "c":
        return "'w%d'" % rng.randrange(45)
    if column == "e":
        return "%d.%02d" % (rng.randrange(100), rng.randrange(100))
    top = {"id": 3000, "a": 210, "b": 5100, "u": 9000, "d": 14}[column]
    value = rng.randrange(top)
    if r < 0.1:
        return "%d.5" % value
    if r < 0.13:
        return "'%d'" % value
    return str(value)


def term(rng):
    column = rng.choice(("id", "a", "b", "u", "c", "e", "a", "b"))
    kind = rng.random()
    if kind < 0.4:
        return "%s = %s" % (column, constant(rng, column))
    if kind < 0.55:
        return "%s IN (%s)" % (column, ", ".join(constant(rng, column) for _ in range(rng.randrange(1, 5))))
    if kind < 0.8:
        return "%s %s %s" % (column, rng.choice(("<", "<=", ">", ">=")), constant(rng, column))
    return "%s BETWEEN %s AND %s" % (column, constant(rng, column), constant(rng, column))


def condition(rng):
    text = " OR ".join(term(rng) for _ in range(rng.randrange(2, 5)))
    if rng.random() < 0.3:
        text = "d = %d AND (%s)" % (rng.randrange(13), text)
    elif rng.random() < 0.2:
        text = "(%s) AND c <> 'w3'" % text
    return text


def hash_leading(dsadb):
    """A USING hash index keeps no ordered view: no term reads a range of
    its first column from it."""
    db = dsadb.connect()
    for sql in ("CREATE TABLE h (k INTEGER, s TEXT)", "INSERT INTO h VALUES (1, 'a'), (8, 'b'), (NULL, 'b'), (3, 'c')",
                "CREATE INDEX h_k ON h (k)", "CREATE INDEX h_sk ON h USING hash (s, k)"):
        db.execute(sql)
    for where in ("k = 8 OR s = 'b'", "k = 1 OR s > 'c'", "k > 5 OR s = 'a'"):
        check(db.execute("SELECT k, s FROM h WHERE %s ORDER BY k, s" % where),
              db.execute("SELECT k, s FROM h WHERE (%s) IS TRUE ORDER BY k, s" % where), where)
        db.execute("DELETE FROM h WHERE %s" % where)
    check(db.execute("SELECT k, s FROM h ORDER BY k"), [(3, "c")], "the rows the deletes left")
    db.close()


def main():
    module = sys.argv[1]
    rounds = int(sys.argv[2]) if len(sys.argv) > 2 else 6
    seed = int(sys.argv[3]) if len(sys.argv) > 3 else 5
    dsadb = load(module)
    rng = random.Random(seed)
    bitmaps = 0
    for _ in range(rounds):
        n = rng.choice((500, 3000, 20000))
        db = dsadb.connect(memory_limit=1 << 30)
        twin = dsadb.connect(memory_limit=1 << 30)
        state = rng.getstate()
        make(db, rng, n)
        rng.setstate(state)
        make(twin, rng, n)
        for k in range(40):
            where = condition(rng)
            query = "SELECT id, a, b, u, c, d, e FROM t WHERE %s ORDER BY id" % where
            scan = "SELECT id, a, b, u, c, d, e FROM t WHERE (%s) IS TRUE ORDER BY id" % where
            check(db.execute(query), db.execute(scan), query)
            check(db.execute("SELECT count(*) FROM t WHERE " + where),
                  db.execute("SELECT count(*) FROM t WHERE (%s) IS TRUE" % where), "count: " + where)
            if "BITMAP OR" in db.execute("EXPLAIN " + query)[0][0]:
                bitmaps += 1
            if k % 5 == 0:
                change = rng.choice(("UPDATE t SET b = b + 1, d = MOD(d + 1, 13) WHERE {}",
                                     "DELETE FROM t WHERE {}", "UPDATE t SET a = NULL WHERE {}"))
                db.execute(change.replace("{}", where))
                twin.execute(change.replace("{}", "(%s) IS TRUE" % where))
                check(db.execute("SELECT * FROM t ORDER BY id"), twin.execute("SELECT * FROM t ORDER BY id"),
                      change.replace("{}", where))
        check(db.integrity_check(), None, "integrity")
        db.close()
        twin.close()
    check(bitmaps > rounds * 10, True, "bitmap plans (%d)" % bitmaps)
    hash_leading(dsadb)
    print("bitmaps: %d checks passed, %d queries read by bitmap OR" % (CHECKS[0], bitmaps))


if __name__ == "__main__":
    main()
