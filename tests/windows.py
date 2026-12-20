#!/usr/bin/env python3
"""Window functions, frames, named windows and QUALIFY against sqlite3.

Queries order peer-sensitive windows by a unique key so the oracle result is
deterministic. DECIMAL and DOUBLE results (AVG, PERCENT_RANK, CUME_DIST) compare within
a small absolute tolerance because SQLite computes them in binary floating
point. QUALIFY and IGNORE NULLS have hand-written SQLite equivalents.
"""
import ctypes as C
import decimal
import random
import sqlite3
import sys


class Text(C.Structure):
    _fields_ = [("data", C.c_void_p), ("size", C.c_size_t)]


class Vector(C.Structure):
    _fields_ = [("type", C.c_int), ("valid", C.POINTER(C.c_ubyte)),
                ("integers", C.POINTER(C.c_long)), ("texts", C.POINTER(Text)),
                ("reals", C.POINTER(C.c_double))]


class Batch(C.Structure):
    _fields_ = [("row_count", C.c_size_t), ("column_count", C.c_size_t),
                ("columns", C.POINTER(Vector))]


class Error(C.Structure):
    _fields_ = [("code", C.c_int), ("offset", C.c_size_t), ("message", C.c_char * 192),
                ("sqlstate", C.c_char * 6)]


class Engine:
    def __init__(self, path, sort_memory=0):
        lib = C.CDLL(path)
        signatures = {
            "db_open": ([C.c_void_p, C.POINTER(C.c_void_p)], C.c_int),
            "db_close": ([C.c_void_p], C.c_int),
            "db_prepare": ([C.c_void_p, C.c_char_p, C.POINTER(C.c_void_p)], C.c_int),
            "db_execute": ([C.c_void_p], C.c_int),
            "db_next": ([C.c_void_p, C.POINTER(C.POINTER(Batch))], C.c_int),
            "db_finalize": ([C.c_void_p], None),
            "db_reset": ([C.c_void_p], None),
            "db_set_sort_memory": ([C.c_void_p, C.c_size_t], None),
            "db_last_error": ([C.c_void_p], C.POINTER(Error)),
        }
        for name, (args, result) in signatures.items():
            function = getattr(lib, name)
            function.argtypes, function.restype = args, result
        self.lib = lib
        self.db = C.c_void_p()
        assert lib.db_open(None, C.byref(self.db)) == 0
        lib.db_set_sort_memory(self.db, sort_memory)

    def error(self):
        e = self.lib.db_last_error(self.db).contents
        return e.code, e.message.decode()

    def run(self, sql):
        lib = self.lib
        stmt = C.c_void_p()
        status = lib.db_prepare(self.db, sql.encode(), C.byref(stmt))
        if status != 0:
            return ("error", status, self.error()[1])
        try:
            status = lib.db_execute(stmt)
            if status != 0:
                return ("error", status, self.error()[1])
            rows = []
            batch = C.POINTER(Batch)()
            while True:
                status = lib.db_next(stmt, C.byref(batch))
                if status == 2:
                    break
                if status != 1:
                    return ("error", status, self.error()[1])
                b = batch.contents
                for r in range(b.row_count):
                    row = []
                    for c in range(b.column_count):
                        v = b.columns[c]
                        if not v.valid[r]:
                            row.append(None)
                        elif v.type in (3, 6, 7, 8, 10, 11, 13, 14):
                            t = v.texts[r]
                            row.append(C.string_at(t.data, t.size).decode())
                        elif v.type in (4, 5):
                            t = v.texts[r]
                            row.append(decimal.Decimal(C.string_at(t.data, t.size).decode()))
                        elif v.type == 9:
                            t = v.texts[r]
                            row.append(float(C.string_at(t.data, t.size).decode()))
                        elif v.type == 2:
                            row.append(bool(v.integers[r]))
                        else:
                            row.append(v.integers[r])
                    rows.append(tuple(row))
            return rows
        finally:
            lib.db_finalize(stmt)


def same(a, b):
    if a is None or b is None:
        return a is b
    if isinstance(a, decimal.Decimal) or isinstance(b, float):
        return abs(float(a) - float(b)) < 1e-6
    if isinstance(a, bool):
        return int(a) == b
    return a == b


def check(engine, oracle, sql, oracle_sql=None, counter=[0]):
    """Return the running comparison count."""
    actual = engine.run(sql)
    expected = oracle.execute(oracle_sql or sql).fetchall()
    ok = not (isinstance(actual, tuple) and actual and actual[0] == "error")
    ok = ok and len(actual) == len(expected) and all(
        len(x) == len(y) and all(same(p, q) for p, q in zip(x, y)) for x, y in zip(actual, expected))
    if not ok:
        raise AssertionError("\n".join([sql, "dsadb:  %r" % (actual,), "sqlite: %r" % (expected,)]))
    counter[0] += 1
    return counter[0]


def expect_error(engine, sql, code):
    result = engine.run(sql)
    assert isinstance(result, tuple) and result[0] == "error" and result[1] == code, (sql, result)


BOUNDS_START = ["UNBOUNDED PRECEDING", "{n} PRECEDING", "CURRENT ROW", "{n} FOLLOWING"]
BOUNDS_END = ["{n} PRECEDING", "CURRENT ROW", "{n} FOLLOWING", "UNBOUNDED FOLLOWING"]
EXCLUDES = ["", "", "", " EXCLUDE CURRENT ROW", " EXCLUDE GROUP", " EXCLUDE TIES", " EXCLUDE NO OTHERS"]


def frame(rng, mode, single_numeric_key):
    while True:
        a = rng.randrange(len(BOUNDS_START))
        b = rng.randrange(len(BOUNDS_END))
        # start must not come after end in bound order
        if (a == 2 and b == 0) or (a == 3 and b <= 1):
            continue
        break
    if mode == "RANGE" and not single_numeric_key:
        start = BOUNDS_START[a] if "{n}" not in BOUNDS_START[a] else "UNBOUNDED PRECEDING"
        end = BOUNDS_END[b] if "{n}" not in BOUNDS_END[b] else "UNBOUNDED FOLLOWING"
    else:
        start = BOUNDS_START[a].format(n=rng.randrange(0, 4))
        end = BOUNDS_END[b].format(n=rng.randrange(0, 4))
    return "%s BETWEEN %s AND %s%s" % (mode, start, end, rng.choice(EXCLUDES))


def main(path):
    rng = random.Random(20261210)
    for sort_memory in (0, 1):
        engine = Engine(path, sort_memory)
        oracle = sqlite3.connect(":memory:")
        schema = "CREATE TABLE t(id INTEGER PRIMARY KEY, g INTEGER, h TEXT, v INTEGER, w INTEGER)"
        assert engine.run(schema) == []
        oracle.execute(schema)
        for i in range(1, 61):
            g = rng.choice([None, 1, 2, 3])
            h = rng.choice([None, "a", "b", "c", "d"])
            v = rng.choice([None, None] + list(range(-6, 7)))
            w = rng.randrange(-20, 21)
            values = "(%d, %s, %s, %s, %d)" % (
                i, "NULL" if g is None else g, "NULL" if h is None else "'%s'" % h,
                "NULL" if v is None else v, w)
            assert engine.run("INSERT INTO t VALUES " + values) == []
            oracle.execute("INSERT INTO t VALUES " + values)
        start = check.__defaults__[1][0]

        fixed = [
            "SELECT id, ROW_NUMBER() OVER () FROM t ORDER BY id",
            "SELECT id, ROW_NUMBER() OVER (ORDER BY v, id) FROM t ORDER BY id",
            "SELECT id, ROW_NUMBER() OVER (PARTITION BY g ORDER BY v DESC, id) FROM t ORDER BY id",
            "SELECT id, RANK() OVER (ORDER BY v), DENSE_RANK() OVER (ORDER BY v) FROM t ORDER BY id",
            "SELECT id, RANK() OVER (PARTITION BY h ORDER BY v DESC NULLS FIRST) FROM t ORDER BY id",
            "SELECT id, PERCENT_RANK() OVER (PARTITION BY g ORDER BY v), CUME_DIST() OVER (ORDER BY h) FROM t ORDER BY id",
            "SELECT id, NTILE(4) OVER (ORDER BY id), NTILE(7) OVER (PARTITION BY g ORDER BY w, id) FROM t ORDER BY id",
            "SELECT id, LAG(v) OVER (ORDER BY id), LEAD(v, 2) OVER (ORDER BY id), LAG(w, 3, 99) OVER (PARTITION BY g ORDER BY id) FROM t ORDER BY id",
            "SELECT id, LEAD(h, 0) OVER (ORDER BY id), LAG(h, 1, 'none') OVER (PARTITION BY h ORDER BY id) FROM t ORDER BY id",
            "SELECT id, FIRST_VALUE(v) OVER (PARTITION BY g ORDER BY id), LAST_VALUE(v) OVER (PARTITION BY g ORDER BY id) FROM t ORDER BY id",
            "SELECT id, NTH_VALUE(w, 3) OVER (ORDER BY id), NTH_VALUE(h, 2) OVER (PARTITION BY g ORDER BY id ROWS BETWEEN UNBOUNDED PRECEDING AND UNBOUNDED FOLLOWING) FROM t ORDER BY id",
            "SELECT id, SUM(w) OVER (), COUNT(*) OVER (), COUNT(v) OVER (PARTITION BY g), AVG(w) OVER (PARTITION BY h) FROM t ORDER BY id",
            "SELECT id, SUM(w) OVER (ORDER BY v), MIN(h) OVER (ORDER BY v), MAX(w) OVER (PARTITION BY g ORDER BY v DESC) FROM t ORDER BY id",
            "SELECT id, SUM(w) FILTER (WHERE v > 0) OVER (ORDER BY id), COUNT(*) FILTER (WHERE h = 'a') OVER (PARTITION BY g) FROM t ORDER BY id",
            "SELECT id, SUM(w) OVER w, MAX(v) OVER w FROM t WINDOW w AS (PARTITION BY g ORDER BY id ROWS 2 PRECEDING) ORDER BY id",
            "SELECT id, SUM(w) OVER (w ORDER BY id), FIRST_VALUE(id) OVER (w ORDER BY v, id) FROM t WINDOW w AS (PARTITION BY h) ORDER BY id",
            "SELECT id, w - LAG(w, 1, 0) OVER (ORDER BY id) AS delta, 100 * w / SUM(w) OVER () FROM t WHERE w <> 0 ORDER BY id",
            "SELECT id, CASE WHEN ROW_NUMBER() OVER (ORDER BY id) % 2 = 0 THEN 'even' ELSE 'odd' END FROM t ORDER BY id",
            "SELECT g, SUM(w), RANK() OVER (ORDER BY SUM(w) DESC), SUM(SUM(w)) OVER () FROM t GROUP BY g ORDER BY g",
            "SELECT g, h, COUNT(*), ROW_NUMBER() OVER (PARTITION BY g ORDER BY COUNT(*) DESC, h) FROM t GROUP BY g, h ORDER BY g, h",
            "SELECT DISTINCT g, COUNT(*) OVER (PARTITION BY g) FROM t ORDER BY g",
            "SELECT id, ROW_NUMBER() OVER (ORDER BY id) AS r FROM t ORDER BY r DESC LIMIT 5",
            "SELECT id, ROW_NUMBER() OVER (ORDER BY id) AS r FROM t ORDER BY id LIMIT 4 OFFSET 7",
            "SELECT id FROM t ORDER BY ROW_NUMBER() OVER (ORDER BY w, id) DESC LIMIT 6",
            "SELECT id, SUM(v) OVER (ORDER BY v RANGE BETWEEN 2 PRECEDING AND 1 FOLLOWING) FROM t ORDER BY id",
            "SELECT id, COUNT(*) OVER (ORDER BY v DESC RANGE BETWEEN 1 PRECEDING AND 3 FOLLOWING) FROM t ORDER BY id",
            "SELECT id, COUNT(*) OVER (ORDER BY v NULLS LAST RANGE BETWEEN 1 FOLLOWING AND UNBOUNDED FOLLOWING) FROM t ORDER BY id",
            "SELECT id, SUM(w) OVER (ORDER BY v GROUPS BETWEEN 1 PRECEDING AND 1 FOLLOWING EXCLUDE GROUP) FROM t ORDER BY id",
            "SELECT id, MIN(w) OVER (ORDER BY id ROWS BETWEEN 3 PRECEDING AND 1 PRECEDING), MAX(w) OVER (ORDER BY id ROWS BETWEEN 1 FOLLOWING AND 4 FOLLOWING) FROM t ORDER BY id",
            "SELECT a.id, b.id, ROW_NUMBER() OVER (PARTITION BY a.g ORDER BY b.id, a.id) FROM t a JOIN t b ON a.g = b.g AND b.id < 10 WHERE a.id < 20 ORDER BY 1, 2",
            "SELECT id, ROW_NUMBER() OVER (ORDER BY id) FROM (SELECT * FROM t WHERE v IS NOT NULL) s ORDER BY id",
            "WITH r AS (SELECT id, g, ROW_NUMBER() OVER (PARTITION BY g ORDER BY w DESC, id) AS n FROM t) SELECT id, g FROM r WHERE n <= 2 ORDER BY g, id",
            "SELECT id, (SELECT COUNT(*) FROM t) - ROW_NUMBER() OVER (ORDER BY id) FROM t ORDER BY id",
            "SELECT id, BOOL_AND(v > 0) OVER (PARTITION BY g ORDER BY id), BOOL_OR(v > 3) OVER (ORDER BY id ROWS 2 PRECEDING) FROM t ORDER BY id",
        ]
        oracle_fixed = {
            "SELECT id, BOOL_AND(v > 0) OVER (PARTITION BY g ORDER BY id), BOOL_OR(v > 3) OVER (ORDER BY id ROWS 2 PRECEDING) FROM t ORDER BY id":
            "SELECT id, MIN(v > 0) OVER (PARTITION BY g ORDER BY id), MAX(v > 3) OVER (ORDER BY id ROWS 2 PRECEDING) FROM t ORDER BY id",
        }
        for sql in fixed:
            compared = check(engine, oracle, sql, oracle_fixed.get(sql))

        # QUALIFY against an equivalent derived table.
        compared = check(engine, oracle,
            "SELECT id, g FROM t QUALIFY ROW_NUMBER() OVER (PARTITION BY g ORDER BY w DESC, id) = 1 ORDER BY g",
            "SELECT id, g FROM (SELECT id, g, ROW_NUMBER() OVER (PARTITION BY g ORDER BY w DESC, id) AS q FROM t) WHERE q = 1 ORDER BY g")
        compared = check(engine, oracle,
            "SELECT id, SUM(w) OVER (ORDER BY id) AS s FROM t QUALIFY s > 0 AND id % 3 = 0 ORDER BY id",
            "SELECT id, s FROM (SELECT id, SUM(w) OVER (ORDER BY id) AS s FROM t) WHERE s > 0 AND id % 3 = 0 ORDER BY id")
        compared = check(engine, oracle,
            "SELECT h, COUNT(*) AS n FROM t GROUP BY h QUALIFY RANK() OVER (ORDER BY COUNT(*) DESC) <= 2 ORDER BY n DESC, h",
            "SELECT h, n FROM (SELECT h, COUNT(*) AS n, RANK() OVER (ORDER BY COUNT(*) DESC) AS q FROM t GROUP BY h) WHERE q <= 2 ORDER BY n DESC, h")
        # IGNORE NULLS against correlated SQLite subqueries.
        compared = check(engine, oracle,
            "SELECT id, LAG(v) IGNORE NULLS OVER (ORDER BY id), LEAD(v, 2) IGNORE NULLS OVER (ORDER BY id) FROM t ORDER BY id",
            "SELECT id, (SELECT v FROM t b WHERE b.id < t.id AND v IS NOT NULL ORDER BY id DESC LIMIT 1), "
            "(SELECT v FROM t b WHERE b.id > t.id AND v IS NOT NULL ORDER BY id LIMIT 1 OFFSET 1) FROM t ORDER BY id")
        compared = check(engine, oracle,
            "SELECT id, FIRST_VALUE(v) IGNORE NULLS OVER (ORDER BY id ROWS BETWEEN 2 PRECEDING AND 2 FOLLOWING), "
            "LAST_VALUE(v) IGNORE NULLS OVER (ORDER BY id), NTH_VALUE(v, 2) IGNORE NULLS OVER (ORDER BY id) FROM t ORDER BY id",
            "SELECT id, (SELECT v FROM t b WHERE b.id BETWEEN t.id - 2 AND t.id + 2 AND v IS NOT NULL ORDER BY id LIMIT 1), "
            "(SELECT v FROM t b WHERE b.id <= t.id AND v IS NOT NULL ORDER BY id DESC LIMIT 1), "
            "(SELECT v FROM t b WHERE b.id <= t.id AND v IS NOT NULL ORDER BY id LIMIT 1 OFFSET 1) FROM t ORDER BY id")

        functions_peer_free = ["SUM(w)", "COUNT(*)", "COUNT(v)", "MIN(h)", "MAX(v)", "AVG(w)", "SUM(v) FILTER (WHERE w > 0)"]
        for _ in range(500):
            partition = rng.choice(["", "PARTITION BY g ", "PARTITION BY h ", "PARTITION BY g, h "])
            mode = rng.choice(["ROWS", "RANGE", "GROUPS"])
            numeric_key = mode == "RANGE" and rng.random() < 0.6
            if mode == "ROWS":
                order = rng.choice(["id", "v, id", "w DESC, id", "h NULLS LAST, id"])
            elif numeric_key:
                order = rng.choice(["v", "v DESC", "w", "v NULLS LAST", "v DESC NULLS FIRST"])
            else:
                order = rng.choice(["v", "h", "g, v DESC", "w"])
            spec = "%sORDER BY %s %s" % (partition, order, frame(rng, mode, numeric_key))
            function = rng.choice(functions_peer_free + ["FIRST_VALUE(w)", "LAST_VALUE(v)", "NTH_VALUE(w, 2)"])
            if function.startswith(("FIRST", "LAST", "NTH")) and mode != "ROWS":
                function = rng.choice(functions_peer_free)
            sql = "SELECT id, %s OVER (%s) FROM t ORDER BY id" % (function, spec)
            compared = check(engine, oracle, sql)
        for _ in range(150):
            partition = rng.choice(["", "PARTITION BY g ", "PARTITION BY h "])
            function = rng.choice(["ROW_NUMBER()", "NTILE(%d)" % rng.randrange(1, 9),
                                    "LAG(w, %d)" % rng.randrange(0, 4), "LEAD(h, %d, 'x')" % rng.randrange(0, 4)])
            sql = "SELECT id, %s OVER (%sORDER BY %s) FROM t ORDER BY id" % (
                function, partition, rng.choice(["id", "v, id", "w DESC, id"]))
            compared = check(engine, oracle, sql)
            sql = "SELECT id, %s OVER (%sORDER BY %s) FROM t ORDER BY id" % (
                rng.choice(["RANK()", "DENSE_RANK()", "PERCENT_RANK()", "CUME_DIST()"]), partition,
                rng.choice(["v", "h DESC", "g, v", "w NULLS LAST"]))
            compared = check(engine, oracle, sql)

        for sql, code in [
            ("SELECT ROW_NUMBER() FROM t", -4),
            ("SELECT id FROM t WHERE ROW_NUMBER() OVER () > 1", -5),
            ("SELECT id FROM t GROUP BY ROW_NUMBER() OVER ()", -5),
            ("SELECT SUM(ROW_NUMBER() OVER ()) FROM t", -5),
            ("SELECT LAG(ROW_NUMBER() OVER ()) OVER () FROM t", -5),
            ("SELECT COUNT(DISTINCT v) OVER () FROM t", -4),
            ("SELECT SUM(w) OVER x FROM t", -7),
            ("SELECT SUM(w) OVER (x ORDER BY id) FROM t WINDOW x AS (ORDER BY v)", -4),
            ("SELECT SUM(w) OVER (x) FROM t WINDOW x AS (ROWS 1 PRECEDING)", -4),
            ("SELECT id FROM t WINDOW x AS (ORDER BY id), x AS (ORDER BY v)", -8),
            ("SELECT SUM(w) OVER (ORDER BY v, id RANGE 1 PRECEDING) FROM t", -4),
            ("SELECT SUM(w) OVER (ORDER BY h RANGE 1 PRECEDING) FROM t", -5),
            ("SELECT SUM(w) OVER (ORDER BY id ROWS BETWEEN CURRENT ROW AND 1 PRECEDING) FROM t", -4),
            ("SELECT SUM(w) OVER (ORDER BY id ROWS BETWEEN UNBOUNDED FOLLOWING AND CURRENT ROW) FROM t", -4),
            ("SELECT SUM(w) OVER (ORDER BY id ROWS v PRECEDING) FROM t", -5),
            ("SELECT SUM(w) OVER (ORDER BY id ROWS -1 PRECEDING) FROM t", -6),
            ("SELECT NTILE(0) OVER () FROM t", -6),
            ("SELECT NTILE('a') OVER () FROM t", -5),
            ("SELECT LAG(w, -1) OVER (ORDER BY id) FROM t", -6),
            ("SELECT LAG(w, 1, 'x') OVER (ORDER BY id) FROM t", -5),
            ("SELECT NTH_VALUE(w, 0) OVER (ORDER BY id) FROM t", -6),
            ("SELECT ROW_NUMBER() IGNORE NULLS OVER () FROM t", -4),
            ("SELECT id FROM t QUALIFY id", -5),
            ("SELECT SUM(h) OVER () FROM t", -5),
            ("VALUES (ROW_NUMBER() OVER ())", -5),
        ]:
            expect_error(engine, sql, code)
        print("window queries compared with SQLite (sort memory %d): %d" % (sort_memory, compared - start))
        assert engine.lib.db_close(engine.db) == 0
    print("Window functions, frames, named windows and QUALIFY passed")


if __name__ == "__main__":
    main(sys.argv[1])
