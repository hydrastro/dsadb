#!/usr/bin/env python3
"""Ranges and ORDER BY ... LIMIT through secondary indexes.

An index keeps, once a statement wants it, an ordered view of its first
column's values. WHERE bounds on that column (<, <=, >, >=, BETWEEN, and
= on the first column of a longer index) read their rows from it, as do
IN lists and LIKE patterns with a literal prefix; bounds, list values and
patterns may be computed once per run (CAST(? AS DATE), ? || ?). ORDER BY
the column under a row limit reads the view in order and stops once no
later row can enter the result; MIN and MAX of the column read its ends.
All of this works on expression indexes through the expression.
Every check compares the indexed table with an unindexed copy that takes
the same writes: random inserts, updates, deletes (also through index
ranges), transactions that commit or roll back, VACUUM and DELETE of all
rows, with NULLs, ties, DESC, NULLS FIRST/LAST, OFFSET, several ORDER BY
keys, bounds of other types, joins, correlated subqueries, GROUP BY and
DISTINCT. EXPLAIN names the paths; integrity_check verifies the views.
DOUBLE results reach Python as the exact binary64 values.

Usage: ordered_indexes.py DSADB_MODULE.so [ROUNDS]
"""
import importlib.util
import random
import sys


def load(path, name="dsadb"):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


CHECKS = [0]


def check(got, want, context):
    CHECKS[0] += 1
    assert got == want, (context, got, want)


def rows(db, sql, params=()):
    return [tuple(r) for r in db.execute(sql, params)]


def plan(db, sql, params=()):
    return rows(db, "EXPLAIN " + sql, params)[0][0]


COLS = ("id INTEGER PRIMARY KEY, p DOUBLE PRECISION, n INTEGER, s TEXT, d DATE, ts TIMESTAMP, "
        "c CHAR(4), b BIGINT, m DECIMAL(8,2)")
VCOLS = ["p", "n", "s", "d", "ts", "c", "b", "m"]
CASTS = {"d": "CAST(? AS DATE)", "ts": "CAST(? AS TIMESTAMP)", "m": "CAST(? AS DECIMAL(8,2))"}
INSERT = ("INSERT INTO %s VALUES (?, ?, ?, ?, CAST(? AS DATE), CAST(? AS TIMESTAMP), ?, ?, "
          "CAST(? AS DECIMAL(8,2)))")


class Twin:
    """The indexed table a and its unindexed copy z, written alike."""

    def __init__(self, dsadb, seed):
        self.db = dsadb.connect()
        self.rnd = random.Random(seed)
        self.seed = seed
        self.next_id = 0
        for t in "az":
            self.db.execute("CREATE TABLE %s(%s)" % (t, COLS))
        for col in VCOLS:
            self.db.execute("CREATE INDEX a_%s ON a(%s)" % (col, col))
        self.db.execute("CREATE INDEX a_ns ON a(n, s)")

    def value(self, col):
        rnd = self.rnd
        if rnd.random() < 0.1:
            return None
        if col == "p":
            return rnd.choice([rnd.randint(-5, 30), round(rnd.uniform(-5, 30), 1)])
        if col == "n":
            return rnd.randint(-3, 25)
        if col == "s":
            return rnd.choice(["", "a", "ab", "b", "abc", "zz", "B", "m%d" % rnd.randint(0, 30), "a%b", "a_c",
                               "\u00e9", "\u00e9t\u00e9", "ab\u00e9", "!x", "m1!"])
        if col == "d":
            return "2024-01-%02d" % rnd.randint(1, 28)
        if col == "ts":
            return "2024-01-%02d %02d:00:00" % (rnd.randint(1, 28), rnd.randint(0, 23))
        if col == "c":
            return rnd.choice(["x", "xy", "xy ", "q", "aa"])
        if col == "b":
            return rnd.randint(-10 ** 12, 10 ** 12) if rnd.random() < 0.3 else rnd.randint(-5, 30)
        return "%d.%02d" % (rnd.randint(-5, 30), rnd.randint(0, 99))

    def bound(self, col):
        v = self.value(col)
        if v is None and self.rnd.random() < 0.7:
            v = self.value(col)
        return v

    def both(self, sql, params=()):
        for t in "az":
            self.db.execute(sql.replace("%s", t).replace("%%", "%"), params)

    def insert(self):
        self.next_id += 1
        row = [self.next_id] + [self.value(c) for c in VCOLS]
        for t in "az":
            self.db.execute(INSERT % t, row)

    def compare(self, sql, params=(), ordered=False):
        got = {}
        for t in "az":
            try:
                got[t] = rows(self.db, sql.replace("%s", t).replace("%%", "%"), params)
            except Exception as e:  # both must fail alike
                got[t] = ("error", str(e))
        a, z = got["a"], got["z"]
        if not ordered and isinstance(a, list) and isinstance(z, list):
            a, z = sorted(a, key=repr), sorted(z, key=repr)
        check(a, z, (self.seed, sql, params, plan(self.db, sql.replace("%s", "a").replace("%%", "%"), params)
                     if isinstance(a, list) else ""))

    def write(self):
        rnd = self.rnd
        act = rnd.random()
        if act < 0.15:
            self.insert()
        elif act < 0.22:
            col = rnd.choice(VCOLS)
            v = self.value(col)
            lo = rnd.randint(0, self.next_id)
            self.both("UPDATE %%s SET %s = %s WHERE id BETWEEN ? AND ?" % (col, CASTS.get(col, "?")),
                      (v, lo, lo + rnd.randint(0, 20)))
        elif act < 0.27:
            lo = rnd.randint(0, self.next_id)
            self.both("DELETE FROM %s WHERE id BETWEEN ? AND ?", (lo, lo + rnd.randint(0, 10)))
        elif act < 0.30:
            self.db.execute("BEGIN")
            for _ in range(rnd.randint(1, 5)):
                self.insert()
            col = rnd.choice(VCOLS)
            lo = rnd.randint(0, self.next_id)
            self.both("UPDATE %%s SET %s = NULL WHERE id BETWEEN ? AND ?" % col, (lo, lo + 30))
            self.both("DELETE FROM %s WHERE id %% 7 = ?", (rnd.randint(0, 6),))
            col = rnd.choice(VCOLS)
            self.compare("SELECT * FROM %%s WHERE %s >= %s" % (col, CASTS.get(col, "?")), (self.bound(col),))
            self.db.execute(rnd.choice(["ROLLBACK", "COMMIT"]))
        elif act < 0.31:
            self.db.execute("VACUUM")
        elif act < 0.312:
            self.both("DELETE FROM %s")
        elif act < 0.33:
            col = rnd.choice(VCOLS)
            lo = rnd.randint(0, self.next_id)
            self.both("UPDATE %%s SET %s = %s WHERE %s IS NOT NULL AND id > ?" % (col, CASTS.get(col, "?"), col),
                      (self.value(col), lo))
        elif act < 0.37:
            col, col2 = rnd.choice(VCOLS), rnd.choice(VCOLS)
            ph, ph2 = CASTS.get(col, "?"), CASTS.get(col2, "?")
            lo, hi = self.bound(col), self.bound(col)
            if rnd.random() < 0.5:
                self.both("UPDATE %%s SET %s = %s WHERE %s BETWEEN %s AND %s" % (col2, ph2, col, ph, ph),
                          (self.value(col2), lo, hi))
            else:
                self.both("DELETE FROM %%s WHERE %s > %s AND %s < %s" % (col, ph, col, ph), (lo, hi))
        elif act < 0.39:
            col = rnd.choice(["n", "p", "b"])
            self.both("UPDATE %%s SET %s = %s + 1 WHERE %s >= ?" % (col, col, col), (self.bound(col),))
        elif act < 0.41:
            col = rnd.choice(VCOLS)
            self.both("DELETE FROM %%s WHERE %s IN (%s)" % (col, ", ".join([CASTS.get(col, "?")] * 2)),
                      (self.bound(col), self.bound(col)))
        elif act < 0.43:
            self.both("UPDATE %s SET n = n + 1, s = s || 'x' WHERE s LIKE ?", (self.pattern(),))

    def query(self):
        rnd = self.rnd
        col = rnd.choice(VCOLS)
        ph = CASTS.get(col, "?")
        kind = rnd.randint(0, 19)
        lo, hi = self.bound(col), self.bound(col)
        if kind == 0:
            self.compare("SELECT * FROM %%s WHERE %s < %s" % (col, ph), (lo,))
        elif kind == 1:
            self.compare("SELECT * FROM %%s WHERE %s BETWEEN %s AND %s" % (col, ph, ph), (lo, hi))
        elif kind == 2:
            op1, op2 = rnd.choice([">", ">="]), rnd.choice(["<", "<="])
            self.compare("SELECT id, %s FROM %%s WHERE %s %s %s AND %s %s %s" % (col, col, op1, ph, col, op2, ph),
                         (lo, hi))
        elif kind == 3:
            self.compare("SELECT id, %s FROM %%s ORDER BY %s%s%s LIMIT %d" % (
                col, col, rnd.choice(["", " DESC", " ASC"]), rnd.choice(["", " NULLS FIRST", " NULLS LAST"]),
                rnd.choice([1, 2, 3, 5, 10, 40])), (), True)
        elif kind == 4:
            self.compare("SELECT id, %s FROM %%s WHERE %s > %s ORDER BY %s%s LIMIT %d OFFSET %d" % (
                col, col, ph, col, rnd.choice(["", " DESC"]), rnd.choice([1, 3, 7]), rnd.choice([0, 1, 4])),
                (lo,), True)
        elif kind == 5:
            self.compare("SELECT id, n, s FROM %%s ORDER BY n%s, s%s LIMIT %d" % (
                rnd.choice(["", " DESC"]), rnd.choice(["", " DESC"]), rnd.choice([2, 5, 9])), (), True)
        elif kind == 6:
            self.compare("SELECT id, %s FROM %%s WHERE n = ? ORDER BY s, id LIMIT %d" % (col, rnd.choice([2, 5, 9])),
                         (rnd.randint(-3, 25),), True)
        elif kind == 7:
            col2 = rnd.choice(VCOLS)
            self.compare("SELECT id FROM %%s WHERE %s <= %s ORDER BY %s DESC, id LIMIT %d" % (
                col, ph, col2, rnd.choice([1, 5, 20])), (lo,), True)
        elif kind == 8:
            self.compare("SELECT id FROM %%s WHERE %s > %s ORDER BY id LIMIT 4" % (col, ph), (lo,), True)
        elif kind == 9:
            if col in ("p", "n", "b", "m"):
                v = rnd.choice([rnd.randint(-5, 30), rnd.uniform(-5, 30), None])
                self.compare("SELECT id FROM %%s WHERE %s >= ? AND %s < ?" % (col, col),
                             (v, None if v is None else v + 7))
            elif col in ("d", "ts"):
                self.compare("SELECT id FROM %%s WHERE %s >= TIMESTAMP '2024-01-10 12:00:00' AND %s < "
                             "DATE '2024-01-20'" % (col, col))
            else:
                self.compare("SELECT id FROM %%s WHERE %s > 'a' AND %s <= 'm2'" % (col, col))
        elif kind == 10:
            self.compare("SELECT x.id, y.id FROM %%s x JOIN %%s y ON x.n = y.n WHERE x.%s < %s AND y.id < 60"
                         % (col, ph), (lo,))
        elif kind == 11:
            self.compare("SELECT id, (SELECT count(*) FROM %s y WHERE y.p > x.p) FROM %s x WHERE id < 80")
        elif kind == 12:
            self.compare("SELECT n, count(*), min(p) FROM %%s WHERE %s >= %s GROUP BY n" % (col, ph), (lo,))
        elif kind == 13:
            self.compare("SELECT DISTINCT n FROM %%s WHERE %s <= %s" % (col, ph), (lo,))
        elif kind == 14:
            values = [self.bound(col) for _ in range(rnd.randint(1, 6))]
            self.compare("SELECT * FROM %%s WHERE %s IN (%s)" % (col, ", ".join([ph] * len(values))), values)
        elif kind == 15:
            values = [self.bound(col) for _ in range(rnd.randint(1, 4))]
            tail = rnd.choice(["", " AND id > 40", " AND n IS NOT NULL", " ORDER BY id LIMIT 3",
                               " ORDER BY %s DESC, id LIMIT 5" % col])
            self.compare("SELECT id, %s FROM %%s WHERE %s IN (%s)%s" % (col, col, ", ".join([ph] * len(values)), tail),
                         values, "ORDER BY" in tail)
        elif kind == 16:
            pattern = self.pattern()
            tail = rnd.choice(["", " AND n < 10", " ORDER BY id LIMIT 4", " ORDER BY s, id LIMIT 6"])
            how = rnd.random()
            if how < 0.35:
                self.compare("SELECT id, s FROM %%s WHERE s LIKE ?%s" % tail, (pattern,), "ORDER BY" in tail)
            elif how < 0.6:
                cut = rnd.randint(0, len(pattern))
                self.compare("SELECT id, s FROM %%s WHERE s LIKE ? || ?%s" % tail, (pattern[:cut], pattern[cut:]),
                             "ORDER BY" in tail)
            else:
                self.compare("SELECT id, s FROM %%s WHERE s LIKE '%s'%s" % (pattern.replace("'", "''").replace("%", "%%"), tail),
                             (), "ORDER BY" in tail)
        elif kind == 18:
            extra = rnd.choice(["", ", count(*)", ", count(%s)" % col, ", min(id)", ", max(%s) - min(%s)" % (col, col)
                                if col in ("p", "n", "b", "m") else ""])
            self.compare("SELECT min(%s), max(%s)%s FROM %%s" % (col, col, extra))
        elif kind == 19:
            where = rnd.choice(["%s >= %s", "%s < %s", "%s > %s AND %s <= %s", "%s BETWEEN %s AND %s"])
            where = where.replace("%s", col, 1).replace("%s", ph, 1).replace("%s", col, 1).replace("%s", ph, 1)
            params = (lo, hi)[:where.count("?")]
            self.compare("SELECT max(%s), min(%s) FROM %%s WHERE %s" % (col, col, where), params)
        else:
            esc = rnd.choice(["!", "!", "\\", "a", "", "!!", None])
            pattern = self.pattern(esc if esc and len(esc) == 1 else "!")
            if rnd.random() < 0.15:
                pattern += esc or "!"
            self.compare("SELECT count(*), min(id) FROM %s WHERE s LIKE ? ESCAPE ?", (pattern, esc))
            self.compare("SELECT id FROM %s WHERE s LIKE ? ESCAPE '!' AND id < 200", (pattern,))

    def pattern(self, esc="!"):
        rnd = self.rnd
        head = rnd.choice(["", "a", "ab", "m", "m1", "m2", "z", "B", "\u00e9", "a" + esc + "%", "a" + esc + "_",
                           esc + "!", esc + esc, "ab\u00e9"])
        return head + rnd.choice(["%", "%", "_", "", "%b", "_%", "%%", esc + "%"])


def random_rounds(dsadb, rounds):
    for seed in range(1, rounds + 1):
        twin = Twin(dsadb, seed)
        for _ in range(300):
            twin.insert()
        for _ in range(150):
            twin.write()
            twin.query()
        twin.db.integrity_check()
        twin.db.close()


def plans(dsadb):
    db = dsadb.connect()
    db.execute("CREATE TABLE t(id INTEGER PRIMARY KEY, price DOUBLE PRECISION, name TEXT, n INTEGER, "
               "tag TEXT COLLATE \"NOCASE\")")
    db.execute("CREATE INDEX t_price ON t(price)")
    db.execute("CREATE INDEX t_name ON t(name)")
    db.execute("CREATE INDEX t_nn ON t(n, name)")
    db.execute("CREATE INDEX t_tag ON t(tag)")
    db.execute("BEGIN")
    for i in range(1, 2001):
        db.execute("INSERT INTO t VALUES (?, ?, ?, ?, ?)",
                   (i, None if i % 17 == 0 else (i * 37) % 1000 / 10.0, "n%04d" % ((i * 53) % 2000),
                    None if i % 11 == 0 else i % 50, "Tag%d" % (i % 5)))
    db.execute("COMMIT")
    expect = [
        ("SELECT id FROM t WHERE price < 5", "RANGE USING INDEX t_price"),
        ("SELECT id FROM t WHERE price BETWEEN 10 AND 11", "RANGE USING INDEX t_price"),
        ("SELECT id FROM t WHERE n = 7", "RANGE USING INDEX t_nn"),
        ("SELECT id FROM t ORDER BY price LIMIT 5", "ORDER USING INDEX t_price | TOP-N IN INDEX ORDER"),
        ("SELECT id FROM t WHERE price > 50 ORDER BY price DESC LIMIT 5",
         "RANGE IN ORDER USING INDEX t_price | TOP-N IN INDEX ORDER"),
        ("SELECT id FROM t WHERE name > 'n1' ORDER BY id LIMIT 5",
         "ADAPTIVE RANGE USING INDEX t_name OR PRIMARY KEY ORDER | TOP-N IN PRIMARY KEY ORDER"),
        ("SELECT id FROM t WHERE price < 3 ORDER BY name LIMIT 5",
         "ADAPTIVE RANGE USING INDEX t_price OR ORDER USING INDEX t_name | TOP-N IN INDEX ORDER"),
        ("SELECT id FROM t WHERE name = 'n0001'", "SEARCH USING INDEX t_name"),
        # A collated column's values are not compared as stored: no view.
        ("SELECT id FROM t WHERE tag > 'tag2'", "SCAN TABLE"),
        ("SELECT id FROM t ORDER BY tag LIMIT 3", "SCAN TABLE | TOP-N"),
        ("SELECT count(*) FROM t WHERE price >= 1 AND price < 2", "RANGE USING INDEX t_price | AGGREGATE"),
        ("SELECT id FROM t WHERE n IN (3, 4)", "IN-LIST RANGE USING INDEX t_nn"),
        ("SELECT id FROM t WHERE price IN (1.1, 2.2, 3.7)", "IN-LIST RANGE USING INDEX t_price"),
        ("SELECT id FROM t WHERE name LIKE 'n01%'", "PREFIX RANGE USING INDEX t_name"),
        ("SELECT id FROM t WHERE name LIKE 'n01%' ORDER BY name LIMIT 4",
         "PREFIX RANGE IN ORDER USING INDEX t_name | TOP-N IN INDEX ORDER"),
        # No prefix, or a collated column: the WHERE reads every row.
        ("SELECT id FROM t WHERE name LIKE '%1'", "SCAN TABLE"),
        ("SELECT id FROM t WHERE tag LIKE 'Tag1%'", "SCAN TABLE"),
        ("SELECT max(price), min(price) FROM t", "SCAN TABLE | MIN/MAX FROM INDEX"),
        ("SELECT max(price), count(*) FROM t", "SCAN TABLE | AGGREGATE"),
        ("SELECT max(price) FROM t WHERE price < 50", "RANGE USING INDEX t_price | MIN/MAX FROM INDEX"),
        ("SELECT max(tag) FROM t", "SCAN TABLE | AGGREGATE"),
        ("SELECT id FROM t WHERE price < CAST('5' AS DOUBLE PRECISION)", "RANGE USING INDEX t_price"),
    ]
    for sql, want in expect:
        check(plan(db, sql), want, sql)
    # A bound that changes from row to row is no range.
    check(plan(db, "SELECT id FROM t WHERE price < random() * 10"), "SCAN TABLE", "volatile bound")
    # Equality on a one-column index stays a hash probe.
    db.execute("CREATE INDEX t_n ON t(n)")
    check(plan(db, "SELECT id FROM t WHERE n = 7"), "SEARCH USING INDEX t_n", "hash probe")
    # The answers, against the same queries without indexes.
    db.execute("CREATE TABLE u AS SELECT * FROM t WITH DATA")
    for sql, _ in expect:
        for limit_free in (sql,):
            a = rows(db, limit_free)
            u = rows(db, limit_free.replace(" FROM t", " FROM u"))
            if "ORDER BY" in sql:
                check(a, u, sql)
            else:
                check(sorted(a, key=repr), sorted(u, key=repr), sql)
    check(rows(db, "SELECT id FROM t WHERE tag > 'tag2' ORDER BY id"),
          rows(db, "SELECT id FROM t WHERE tag COLLATE \"NOCASE\" > 'tag2' ORDER BY id"), "collated range")
    db.integrity_check()
    db.close()


def edges(dsadb):
    db = dsadb.connect()
    db.execute("CREATE TABLE e(id INTEGER PRIMARY KEY, v INTEGER, w DOUBLE PRECISION)")
    db.execute("CREATE INDEX e_v ON e(v)")
    db.execute("CREATE INDEX e_w ON e(w)")
    data = [(1, 5, 1.5), (2, None, None), (3, 5, -0.0), (4, 2, 2.25), (5, None, 7.0), (6, 9, 1e300),
            (7, 5, 5e-324), (8, 2, -1e-300)]
    db.execute("INSERT INTO e VALUES " + ", ".join(["(?, ?, ?)"] * len(data)), [x for r in data for x in r])
    # NULL bounds keep nothing; comparisons with NULL are unknown.
    check(rows(db, "SELECT id FROM e WHERE v > ?", (None,)), [], "null bound")
    check(rows(db, "SELECT id FROM e WHERE v BETWEEN ? AND 9", (None,)), [], "null between")
    # Ties keep slot order both ways; NULLs where the ORDER BY puts them.
    check(rows(db, "SELECT id FROM e ORDER BY v LIMIT 8"), [(2,), (5,), (4,), (8,), (1,), (3,), (7,), (6,)],
          "asc nulls first")
    check(rows(db, "SELECT id FROM e ORDER BY v DESC LIMIT 8"), [(6,), (1,), (3,), (7,), (4,), (8,), (2,), (5,)],
          "desc nulls last")
    check(rows(db, "SELECT id FROM e ORDER BY v NULLS LAST LIMIT 3"), [(4,), (8,), (1,)], "asc nulls last")
    check(rows(db, "SELECT id FROM e ORDER BY v DESC NULLS FIRST LIMIT 3"), [(2,), (5,), (6,)], "desc nulls first")
    check(rows(db, "SELECT id FROM e WHERE v >= 5 ORDER BY v LIMIT 2 OFFSET 1"), [(3,), (7,)], "offset")
    check(rows(db, "SELECT id FROM e WHERE v = 5 ORDER BY v LIMIT 10"), [(1,), (3,), (7,)], "equal range")
    # Bounds of another type than the column.
    check(rows(db, "SELECT id FROM e WHERE v > 4.5 AND v < 5.5 ORDER BY id"), [(1,), (3,), (7,)], "double bounds")
    check(rows(db, "SELECT id FROM e WHERE w >= 1 AND w < 3 ORDER BY id"), [(1,), (4,)], "integer bounds")
    check(rows(db, "SELECT id FROM e WHERE w > ? ORDER BY w LIMIT 3", (-1,)), [(8,), (3,), (7,)], "signed zero")
    # DOUBLE values reach Python exactly.
    got = dict(rows(db, "SELECT id, w FROM e WHERE w IS NOT NULL"))
    for i, _, w in data:
        if w is not None:
            check(got[i], w, "double %r" % w)
    check(rows(db, "SELECT 0.1E0 + 0.2E0"), [(0.1 + 0.2,)], "double arithmetic")
    check(rows(db, "SELECT CAST(? AS DOUBLE PRECISION)", (2.0 ** -1074,)), [(5e-324,)], "subnormal")
    # Writes and rollbacks between reads of the view.
    check(rows(db, "SELECT id FROM e WHERE v BETWEEN 2 AND 5 ORDER BY id"), [(1,), (3,), (4,), (7,), (8,)], "before")
    db.execute("BEGIN")
    db.execute("UPDATE e SET v = 3 WHERE id = 6")
    db.execute("DELETE FROM e WHERE id = 4")
    db.execute("INSERT INTO e VALUES (9, 4, 0.5)")
    check(rows(db, "SELECT id FROM e WHERE v BETWEEN 2 AND 5 ORDER BY id"), [(1,), (3,), (6,), (7,), (8,), (9,)],
          "inside")
    db.execute("ROLLBACK")
    check(rows(db, "SELECT id FROM e WHERE v BETWEEN 2 AND 5 ORDER BY id"), [(1,), (3,), (4,), (7,), (8,)], "after")
    db.execute("DELETE FROM e WHERE id IN (1, 4)")
    db.execute("VACUUM")
    check(rows(db, "SELECT id FROM e WHERE v BETWEEN 2 AND 5 ORDER BY id"), [(3,), (7,), (8,)], "vacuum")
    check(rows(db, "SELECT id FROM e ORDER BY v DESC LIMIT 2"), [(6,), (3,)], "vacuum order")
    db.execute("DROP INDEX e_v")
    check(plan(db, "SELECT id FROM e WHERE v > 3"), "SCAN TABLE", "dropped")
    check(rows(db, "SELECT id FROM e WHERE v > 3 ORDER BY id"), [(3,), (6,), (7,)], "dropped answers")
    db.execute("CREATE INDEX e_v2 ON e(v)")
    check(rows(db, "SELECT id FROM e WHERE v > 3 ORDER BY id"), [(3,), (6,), (7,)], "recreated")
    db.execute("DELETE FROM e")
    check(rows(db, "SELECT id FROM e WHERE v > 3"), [], "emptied")
    db.execute("INSERT INTO e VALUES (20, 4, 1.0)")
    check(rows(db, "SELECT id FROM e WHERE v > 3"), [(20,)], "refilled")
    db.integrity_check()
    db.close()


def expressions(dsadb):
    db = dsadb.connect()
    db.execute("CREATE TABLE c(id INTEGER PRIMARY KEY, name TEXT, v INTEGER)")
    db.execute("INSERT INTO c VALUES (1, 'Apple', 5), (2, 'apple', -3), (3, 'banana', 7), (4, 'APPLE', 1), "
               "(5, 'cherry', 2), (6, NULL, 0)")
    db.execute("CREATE INDEX c_low ON c(lower(name))")
    db.execute("CREATE INDEX c_abs ON c(abs(v))")
    check(plan(db, "SELECT id FROM c WHERE lower(name) > 'b'"), "RANGE USING INDEX c_low", "expr range plan")
    check(sorted(rows(db, "SELECT id FROM c WHERE lower(name) > 'b'")), [(3,), (5,)], "expr range")
    check(sorted(rows(db, "SELECT id FROM c WHERE lower(name) BETWEEN 'apple' AND 'b'")), [(1,), (2,), (4,)],
          "expr between")
    check(plan(db, "SELECT id FROM c ORDER BY lower(name) DESC LIMIT 3"),
          "ORDER USING INDEX c_low | TOP-N IN INDEX ORDER", "expr order plan")
    check(rows(db, "SELECT id, lower(name) FROM c ORDER BY lower(name) DESC LIMIT 3"),
          [(5, "cherry"), (3, "banana"), (1, "apple")], "expr order")
    check(rows(db, "SELECT id FROM c ORDER BY abs(v) LIMIT 2"), [(6,), (4,)], "abs order")
    check(rows(db, "SELECT id FROM c WHERE abs(v) >= 3 ORDER BY abs(v) LIMIT 2"), [(2,), (1,)], "abs range order")
    # IN lists, LIKE prefixes and MIN/MAX through the expression.
    check(plan(db, "SELECT id FROM c WHERE lower(name) IN ('apple', 'cherry')"), "IN-LIST RANGE USING INDEX c_low",
          "expr in-list plan")
    check(sorted(rows(db, "SELECT id FROM c WHERE lower(name) IN ('apple', 'cherry')")), [(1,), (2,), (4,), (5,)],
          "expr in-list")
    check(plan(db, "SELECT id FROM c WHERE lower(name) LIKE 'ap%'"), "PREFIX RANGE USING INDEX c_low",
          "expr prefix plan")
    check(sorted(rows(db, "SELECT id FROM c WHERE lower(name) LIKE ? || '%'", ("ap",))), [(1,), (2,), (4,)],
          "expr prefix")
    check(plan(db, "SELECT min(abs(v)), max(lower(name)) FROM c"), "SCAN TABLE | MIN/MAX FROM INDEX", "expr edges plan")
    check(rows(db, "SELECT min(abs(v)), max(abs(v)), min(lower(name)), max(lower(name)) FROM c"),
          [(0, 7, "apple", "cherry")], "expr edges")
    db.execute("UPDATE c SET v = -9 WHERE id = 5")
    check(rows(db, "SELECT id FROM c WHERE abs(v) >= 3 ORDER BY abs(v) DESC LIMIT 2"), [(5,), (3,)], "after update")
    check(rows(db, "SELECT max(abs(v)) FROM c WHERE abs(v) < 8"), [(7,)], "expr edge in a range after update")
    check(rows(db, "SELECT max(abs(v)) FROM c"), [(9,)], "expr edge after update")
    # An expression under a collation is no stored value to probe: the
    # WHERE decides, and a UNIQUE key compares under the collation.
    db.execute("CREATE INDEX c_nc ON c((name COLLATE NOCASE))")
    check(sorted(rows(db, "SELECT id FROM c WHERE name COLLATE NOCASE = 'apple'")), [(1,), (2,), (4,)],
          "collated expression")
    check(sorted(rows(db, "SELECT id FROM c WHERE name COLLATE NOCASE > 'b'")), [(3,), (5,)], "collated range")
    try:
        db.execute("CREATE UNIQUE INDEX c_u ON c((name COLLATE NOCASE))")
        check("created", "refused", "unique under the collation")
    except dsadb.Error as e:
        check("could not create unique index" in str(e), True, "unique under the collation")
    db.execute("DELETE FROM c WHERE id IN (1, 4)")
    db.execute("CREATE UNIQUE INDEX c_u ON c((name COLLATE NOCASE))")
    try:
        db.execute("INSERT INTO c VALUES (7, 'APPLE', 1)")
        check("inserted", "refused", "unique insert under the collation")
    except dsadb.Error as e:
        check("duplicate key" in str(e), True, "unique insert under the collation")
    db.integrity_check()
    db.close()


def subqueries(dsadb):
    db = dsadb.connect()
    db.execute("CREATE TABLE s(id INTEGER PRIMARY KEY, g INTEGER, x INTEGER)")
    db.execute("CREATE INDEX s_x ON s(x)")
    rnd = random.Random(9)
    data = [(i, i % 7, rnd.randint(0, 300)) for i in range(1, 400)]
    db.execute("BEGIN")
    for r in data:
        db.execute("INSERT INTO s VALUES (?, ?, ?)", r)
    db.execute("COMMIT")
    got = rows(db, "SELECT id, (SELECT count(*) FROM s y WHERE y.x > o.x AND y.x < o.x + 10) FROM s o "
                   "WHERE id < 50 ORDER BY id")
    want = [(i, sum(1 for _, _, x in data if xo < x < xo + 10)) for i, _, xo in data if i < 50]
    check(got, want, "correlated range")
    got = rows(db, "SELECT g, (SELECT max(y.x) FROM s y WHERE y.x <= 100 + o.g) FROM s o WHERE id < 8 ORDER BY g")
    want = sorted((g, max(x for _, _, x in data if x <= 100 + g)) for i, g, _ in data if i < 8)
    check(got, want, "correlated upper bound")
    db.close()


def main():
    dsadb = load(sys.argv[1])
    rounds = int(sys.argv[2]) if len(sys.argv) > 2 else 6
    plans(dsadb)
    edges(dsadb)
    expressions(dsadb)
    subqueries(dsadb)
    random_rounds(dsadb, rounds)
    print("ordered index checks passed:", CHECKS[0], "over", rounds, "rounds")


if __name__ == "__main__":
    main()
