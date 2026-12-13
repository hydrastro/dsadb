#!/usr/bin/env python3
"""Deterministic differential tests of the common SQL subset, using sqlite3.

SQLite's dynamic typing/overflow behavior is deliberately outside this oracle.
Rows without ORDER BY are compared as multisets, never by accidental order.
"""
import collections
import ctypes as C
import itertools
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
    _fields_ = [("code", C.c_int), ("offset", C.c_size_t), ("message", C.c_char * 192)]


def main(path):
    lib = C.CDLL(path)
    signatures = {
        "db_set_sort_memory": ([C.c_void_p, C.c_size_t], None),
        "db_open": ([C.c_void_p, C.POINTER(C.c_void_p)], C.c_int),
        "db_close": ([C.c_void_p], C.c_int),
        "db_prepare": ([C.c_void_p, C.c_char_p, C.POINTER(C.c_void_p)], C.c_int),
        "db_execute": ([C.c_void_p], C.c_int),
        "db_next": ([C.c_void_p, C.POINTER(C.POINTER(Batch))], C.c_int),
        "db_finalize": ([C.c_void_p], None),
        "db_reset": ([C.c_void_p], None),
        "db_bind_integer": ([C.c_void_p, C.c_size_t, C.c_long], C.c_int),
        "db_bind_null": ([C.c_void_p, C.c_size_t], C.c_int),
        "db_bind_boolean": ([C.c_void_p, C.c_size_t, C.c_int], C.c_int),
        "db_bind_text": ([C.c_void_p, C.c_size_t, C.c_char_p, C.c_size_t], C.c_int),
        "db_last_error": ([C.c_void_p], C.POINTER(Error)),
    }
    for name, (args, result) in signatures.items():
        function = getattr(lib, name)
        function.argtypes, function.restype = args, result
    db = C.c_void_p()
    assert lib.db_open(None, C.byref(db)) == 0
    oracle = sqlite3.connect(":memory:")
    rng = random.Random(20261207)
    compared = 0

    def ok(code, sql):
        if code != 0:
            error = lib.db_last_error(db).contents
            raise AssertionError((sql, code, error.offset, error.message.decode()))

    def query(sql, bindings=(), retained=None):
        stmt = retained or C.c_void_p()
        if retained is None:
            ok(lib.db_prepare(db, sql.encode(), C.byref(stmt)), sql)
        else:
            lib.db_reset(stmt)
        try:
            for index, value in enumerate(bindings, 1):
                if value is None:
                    status = lib.db_bind_null(stmt, index)
                elif isinstance(value, bool):
                    status = lib.db_bind_boolean(stmt, index, value)
                elif isinstance(value, int):
                    status = lib.db_bind_integer(stmt, index, value)
                else:
                    encoded = value.encode()
                    status = lib.db_bind_text(stmt, index, encoded, len(encoded))
                ok(status, sql)
            ok(lib.db_execute(stmt), sql)
            result = []
            batch = C.POINTER(Batch)()
            while True:
                status = lib.db_next(stmt, C.byref(batch))
                if status == 2:
                    break
                assert status == 1, (sql, status, lib.db_last_error(db).contents.message)
                b = batch.contents
                for row in range(b.row_count):
                    values = []
                    for column in range(b.column_count):
                        vector = b.columns[column]
                        if not vector.valid[row]:
                            value = None
                        elif vector.type == 3:
                            text = vector.texts[row]
                            value = C.string_at(text.data, text.size).decode()
                        else:
                            value = vector.integers[row]
                        values.append(value)
                    result.append(tuple(values))
            return result
        finally:
            if retained is None:
                lib.db_finalize(stmt)

    def compare(sql, bindings=(), retained=None, oracle_sql=None):
        nonlocal compared
        actual = query(sql, bindings, retained)
        expected = oracle.execute(oracle_sql or sql, bindings).fetchall()
        if " ORDER BY " in sql.upper():
            assert actual == expected, (sql, bindings, actual, expected)
        else:
            assert collections.Counter(actual) == collections.Counter(expected), (sql, bindings, actual, expected)
        compared += 1

    try:
        compare("CREATE TABLE sample(id INTEGER PRIMARY KEY, n INTEGER, label TEXT, b BOOLEAN)")
        for i in range(-100, 301):
            compare("INSERT INTO sample VALUES (?, ?, ?, ?)", (
                i, None if rng.randrange(4) == 0 else rng.randrange(-1000, 1001),
                rng.choice([None, "", "one", "it's two", "three; -- /*", "a\x00b", "caf\u00e9"]),
                rng.choice([None, True, False])))
        # Check membership/range truth tables, conditional evaluation and operand precedence.
        for value, low, high in itertools.product((None, -1, 0, 2), repeat=3):
            for op in ("", "NOT "):
                compare(f"SELECT ? {op}BETWEEN ? AND ?, ? {op}IN (?,?)",
                        [value, low, high] * 2)
        compare("SELECT CASE WHEN b THEN ABS(n) WHEN n IS NULL THEN 0 ELSE n%17 END, "
                "CASE label WHEN 'one' THEN 1 WHEN '' THEN 2 END, COALESCE(n,id,1/0), "
                "NULLIF(n,id),trim(label) FROM sample ORDER BY id")
        compare("SELECT CASE WHEN COUNT(*)>1 THEN COALESCE(MAX(n),0) ELSE 9 END "
                "FROM sample GROUP BY b ORDER BY 1")
        compare("SELECT CASE WHEN b THEN 1 ELSE 2 END,COUNT(*) FROM sample GROUP BY 1 ORDER BY 1")
        for value, pattern in itertools.product(("", "ab", "a_b", "a%%", "baab"), repeat=2):
            for suffix in ("", "%", "_", "!_"):
                compare("SELECT ? LIKE ? ESCAPE '!'", [value, pattern+suffix])

        # All three candidate access methods, including holes, empty inputs and duplicate keys.
        for name in ("lhs", "rhs", "third", "empty_rel"):
            compare(f"CREATE TABLE {name}(id INTEGER PRIMARY KEY, k INTEGER)")
        compare("INSERT INTO lhs VALUES (1,1),(2,1),(3,NULL),(4,7)")
        compare("INSERT INTO rhs VALUES (2,1),(3,3),(4,NULL),(5,3),(6,2)")
        compare("DELETE FROM rhs WHERE id=5")
        compare("INSERT INTO third VALUES (6,3),(7,NULL),(8,20)")
        for join in ("RIGHT JOIN", "FULL OUTER JOIN"):
            for lhs, rhs in (("lhs", "rhs"), ("empty_rel", "rhs"), ("lhs", "empty_rel"),
                             ("empty_rel", "empty_rel")):
                for on in ("a.k=b.k", "a.k=b.id", "a.id<b.id AND a.k<>b.k",
                           "a.k IS NOT DISTINCT FROM b.k", "FALSE"):
                    compare(f"SELECT a.*,b.* FROM {lhs} a {join} {rhs} b ON {on} ORDER BY 1,3")
            for tail in ("INNER JOIN", "LEFT JOIN", "RIGHT JOIN", "FULL JOIN"):
                for predicate in ("TRUE", "a.id IS NULL", "a.id IS NOT DISTINCT FROM NULL",
                                  "b.id IS NULL", "c.id IS NULL"):
                    compare(f"SELECT a.id,b.id,c.id FROM lhs a {join} rhs b ON a.k=b.k "
                            f"{tail} third c ON COALESCE(b.k,a.k) IS NOT DISTINCT FROM c.k "
                            f"WHERE {predicate} ORDER BY 1,2,3")

        compare("CREATE TABLE copies(id INTEGER PRIMARY KEY, label TEXT)")
        compare("CREATE TABLE IF NOT EXISTS copies(ignored TEXT)")
        compare("INSERT INTO copies(label,id) SELECT trim(label),id FROM sample WHERE id IN (1,2,3)")
        compare("INSERT INTO copies SELECT id+1,label FROM copies WHERE TRUE ON CONFLICT(id) DO NOTHING")
        compare("SELECT * FROM copies ORDER BY 1")
        compare("INSERT INTO copies SELECT id,label FROM sample WHERE TRUE ORDER BY id "
                "ON CONFLICT DO NOTHING")
        compare("SELECT * FROM copies ORDER BY 1")
        compare("INSERT INTO copies SELECT id,label FROM sample WHERE id BETWEEN 0 AND 12 "
                "ON CONFLICT(id) DO UPDATE SET label=excluded.label")
        compare("INSERT INTO copies VALUES(11,'changed'),(11,'again') ON CONFLICT DO UPDATE SET label=excluded.label")
        compare("SELECT * FROM copies ORDER BY 1")
        compare("CREATE TABLE blanks(n INTEGER,s TEXT)")
        compare("INSERT INTO blanks DEFAULT VALUES")
        compare("SELECT * FROM blanks")
        compare("SELECT id FROM sample ORDER BY id LIMIT ? OFFSET ?", [5, 2])
        # Map VALUES by target name across all orders and nullable omissions.
        next_id = 1000
        for width in range(1, 5):
            for targets in itertools.permutations(["id", "n", "label", "b"], width):
                if "id" not in targets:
                    continue
                cols = ",".join(targets)
                params = ",".join("?" for _ in targets)
                rows = [{"id": next_id, "n": -5, "label": "a\x00b", "b": False},
                        {"id": next_id + 1, "n": None, "label": "", "b": True}]
                compare(f"INSERT INTO sample({cols}) VALUES ({params}),({params})",
                        [row[col] for row in rows for col in targets])
                compare("SELECT * FROM sample WHERE id >= ? AND id <= ?", (next_id, next_id + 1))
                next_id += 2
        predicates = [
            "n IS NULL", "n IS NOT NULL", "b", "NOT b", "b IS NULL",
            "label IS NULL", "label = 'one'", "label < 'three'", "label <> ''",
            "NOT n < 0", "n > 0 AND b", "n < 0 OR b", "n = NULL",
            "(n < 0 OR b) AND label IS NOT NULL", "NULL OR b", "NULL AND b",
            "id = -100", "id = 0", "id = 300", "id = 301", "FALSE", "TRUE",
        ]
        projections = ["*", "id", "id, n, label, b", "n+17 AS plus, -n AS minus",
                       "id, n/7, n*-3", "id, n >= 0, b AND NULL, label IS NULL"]
        for predicate in predicates:
            for projection in projections:
                compare(f"SELECT {projection} FROM sample WHERE {predicate}")
        for _ in range(500):
            threshold, multiplier = rng.randrange(-1000, 1000), rng.randrange(-10, 11)
            op = rng.choice(["<", "<=", "=", ">=", ">", "<>"])
            compare(f"SELECT id, n*{multiplier}, label FROM sample WHERE n {op} {threshold}")
        stmt = C.c_void_p()
        point_sql = "SELECT id, n, label, b FROM sample WHERE id = ?"
        ok(lib.db_prepare(db, point_sql.encode(), C.byref(stmt)), point_sql)
        try:
            for _ in range(300):
                compare(point_sql, [rng.randrange(-150, 350)], stmt)
            compare(point_sql, [None], stmt)
        finally:
            lib.db_finalize(stmt)
        for a in ["FALSE", "TRUE", "NULL"]:
            for b in ["FALSE", "TRUE", "NULL"]:
                compare(f"SELECT {a} AND {b}, {a} OR {b}, NOT {a}")
        # LIMIT/OFFSET oracle queries have at most one qualifying row.
        # General unordered LIMIT queries need a set-membership test instead.
        for limit in [0, 1, 2]:
            for offset in [0, 1, 2]:
                compare(f"SELECT label FROM sample WHERE id = 1 LIMIT {limit} OFFSET {offset}")
        compare("SELECT label FROM sample WHERE label = ?", ["a\x00b"])
        # Exact ordering, including NULL placement, binary text and batch boundaries.
        for key in ["b", "n", "label", "n+id", "n IS NULL", "id/3"]:
            for direction in ["ASC", "DESC"]:
                for placement in ["", " NULLS FIRST", " NULLS LAST"]:
                    for window in ["", " LIMIT 1", " LIMIT 131 OFFSET 17", " LIMIT 7 OFFSET 999"]:
                        compare(f"SELECT id, label FROM sample ORDER BY {key} {direction}{placement}, id{window}")
        for cols in ["n", "b", "label", "b, label", "label, b", "n+1 AS x"]:
            compare(f"SELECT DISTINCT {cols} FROM sample")
        compare("SELECT DISTINCT label,b FROM sample ORDER BY 1 DESC NULLS FIRST, 2")
        compare("SELECT DISTINCT n+1 AS x FROM sample ORDER BY n+1")
        compare("SELECT id AS n FROM sample ORDER BY n DESC")
        compare("SELECT b, label FROM sample GROUP BY b, label ORDER BY 1, 2")
        for keys in ["label", "b", "label,b", "n,b"]:
            for filt in ["", " WHERE id<0", " WHERE id<-100", " WHERE n IS NULL"]:
                for having in ["", " HAVING COUNT(*) > 1", " HAVING SUM(id)>1 OR MIN(n) IS NULL"]:
                    compare(f"SELECT {keys}, COUNT(*), COUNT(n), SUM(n+1), MIN(label), MAX(b)"
                            f" FROM sample{filt} GROUP BY {keys}{having} ORDER BY {keys}")
        for filt in ["", " WHERE id=2", " WHERE id=12345", " WHERE n IS NULL"]:
            compare("SELECT COUNT(*), COUNT(n), SUM(n), MIN(label), MAX(id), "
                    f"COUNT(*)-COUNT(n) FROM sample{filt}")
        compare("SELECT COUNT(*), MIN(NULL), SUM(1) WHERE FALSE")
        compare("SELECT COUNT(*) HAVING COUNT(*)>0")
        compare("SELECT COUNT(*) FROM sample GROUP BY b HAVING COUNT(*) > 7 ORDER BY 1")
        compare("SELECT DISTINCT COUNT(n)>0 FROM sample GROUP BY label ORDER BY 1")
        compare("CREATE TABLE lookup(id INTEGER PRIMARY KEY, label TEXT, b BOOLEAN)")
        for i in range(-10, 17):
            compare("INSERT INTO lookup VALUES (?,?,?)", (i, rng.choice([None, "", "one", "a\x00b"]),
                                                          rng.choice([True, False, None])))
        compare("DELETE FROM lookup WHERE id=1 OR id=6")
        compare("CREATE TABLE empty(k INT)")
        for join in ["JOIN", "LEFT JOIN", "LEFT OUTER JOIN"]:
            for cond in ["s.id=l.id", "l.id=s.n", "s.n=l.id", "s.label=l.label AND s.b=l.b"]:
                for filt in ["", " WHERE l.id IS NULL", " WHERE s.id<0", " WHERE s.id=2"]:
                    compare(f"SELECT s.id,l.id,l.label FROM sample AS s {join} lookup l "
                            f"ON {cond}{filt} ORDER BY s.id,l.id")
                    compare(f"SELECT s.b,COUNT(l.id),MIN(l.label),SUM(l.id) FROM sample s "
                            f"{join} lookup l ON {cond}{filt} GROUP BY s.b ORDER BY 1")
        compare("SELECT x.id, y.id FROM lookup x CROSS JOIN lookup y ORDER BY 1,2 LIMIT 139 OFFSET 3")
        compare("SELECT * FROM lookup x LEFT JOIN lookup y ON y.id=x.id ORDER BY x.id")
        compare("SELECT x.id FROM lookup x LEFT JOIN empty e ON x.id=e.k WHERE e.k IS NULL ORDER BY 1")
        compare("SELECT COUNT(*) FROM empty e LEFT JOIN lookup l ON e.k=l.id")
        compare("SELECT x.id FROM lookup x JOIN lookup y ON NULL")
        compare("SELECT COUNT(*) FROM sample s LEFT JOIN lookup l ON l.b WHERE l.id IS NULL")
        compare("SELECT b, COUNT(n) AS c FROM sample GROUP BY b HAVING COUNT(*)>0 ORDER BY c, b")
        compare("SELECT MIN(?), MAX(?), SUM(?) FROM lookup", ["a\x00b", 7, None])
        compare("SELECT ? AS k, COUNT(*) FROM lookup HAVING MAX(id)>? ORDER BY k", ["text", 0])
        for distinct_arg in ["n", "label", "b", "id/3", "NULL"]:
            for where in ["", " WHERE id<0", " WHERE id=12345"]:
                compare(f"SELECT COUNT(DISTINCT {distinct_arg}),COUNT(ALL {distinct_arg}) "
                        f"FROM sample{where}")
                compare(f"SELECT b, COUNT(DISTINCT {distinct_arg}), SUM(DISTINCT n), MIN(DISTINCT label) "
                        f"FROM sample{where} GROUP BY b HAVING COUNT(DISTINCT {distinct_arg})>=0 "
                        "ORDER BY 2,1 LIMIT 2 OFFSET 1")
        compare("SELECT DISTINCT label,b FROM sample ORDER BY 1 DESC NULLS FIRST,2 LIMIT 7 OFFSET 3")
        compare("SELECT label, COUNT(DISTINCT n), COUNT(DISTINCT b), SUM(DISTINCT n) FROM sample "
                "GROUP BY label ORDER BY COUNT(DISTINCT n) DESC,label")
        compare("SELECT s.label, COUNT(DISTINCT l.label), SUM(DISTINCT l.id), MAX(DISTINCT s.n) "
                "FROM sample s LEFT JOIN lookup l ON l.b=s.b GROUP BY s.label ORDER BY 1")
        # Group keys are evaluated on each input row. A final expression can
        # use the complete key or combine multiple keys after aggregation.
        for key in ["id/17", "n IS NULL", "id+n", "n<0 OR b", "label"]:
            for group in [key, "bucket", "1"]:
                for window in ["", " LIMIT 5 OFFSET 2"]:
                    compare(f"SELECT {key} AS bucket, COUNT(*) AS hits, "
                            "COUNT(DISTINCT label) FILTER (WHERE n>0) AS labels, "
                            "SUM(id) FILTER (WHERE b IS NULL) AS subtotal "
                            f"FROM sample GROUP BY {group} HAVING COUNT(*)>0 "
                            f"ORDER BY hits DESC, bucket{window}")
        compare("SELECT (id/17)+1 AS k, MAX(n) FROM sample GROUP BY id/17 "
                "HAVING id/17>=0 ORDER BY id/17+1")
        compare("SELECT (id/17)+(id/19),COUNT(*) FROM sample GROUP BY id/17,id/19 ORDER BY 1,2")
        compare("SELECT b AS n, COUNT(*) FROM sample GROUP BY n,b ORDER BY 1,2")
        compare("SELECT COUNT(*) FILTER (WHERE FALSE), SUM(1/0) FILTER (WHERE FALSE), "
                "COUNT(*) FILTER (WHERE NULL), MIN(n) FILTER (WHERE TRUE) FROM sample")
        for cond in ["TRUE", "FALSE", "NULL", "n>0", "b", "b IS NULL", "id>n"]:
            for filt in ["", " WHERE id=12345", " WHERE id>0"]:
                compare(f"SELECT COUNT(*) FILTER (WHERE {cond}), COUNT(DISTINCT n) FILTER (WHERE {cond}), "
                        f"SUM(n) FILTER (WHERE {cond}), MAX(label) FILTER (WHERE {cond}) FROM sample{filt}")
        compare("SELECT s.id/10 AS k, COUNT(l.id) FILTER (WHERE l.b), "
                "COUNT(DISTINCT s.n) FILTER (WHERE l.id IS NULL) FROM sample s LEFT JOIN lookup l "
                "ON l.id=s.id GROUP BY 1 HAVING COUNT(*) FILTER (WHERE s.b)>0 ORDER BY k")
        compare("SELECT COUNT(*) FROM sample GROUP BY ? ORDER BY 1", [None])
        compare("SELECT id/? AS bucket, COUNT(*) FILTER (WHERE n>?) FROM sample "
                "GROUP BY 1 ORDER BY 1", [17, 100])
        for left, right in [("s.label","l.label"), ("s.b","l.b"), ("s.n","l.id")]:
            for join in ["JOIN", "LEFT JOIN"]:
                compare(f"SELECT s.id,l.id FROM sample s {join} lookup l ON {left}={right} "
                        "WHERE s.id<0 ORDER BY 1,2")
                compare(f"SELECT s.id,COUNT(l.id) FILTER (WHERE l.id>=0) FROM sample s {join} "
                        f"lookup l ON {right}={left} GROUP BY 1 ORDER BY 1 DESC LIMIT 8")
        # Chained joins resume across batches and null-extend each input independently.
        for first in ["JOIN", "LEFT JOIN"]:
            for second in ["JOIN", "LEFT JOIN"]:
                for on in ["l.id=r.id", "s.n=r.id", "l.label=r.label", "l.b AND r.b"]:
                    compare(f"SELECT s.id,l.*,r.* FROM sample s {first} lookup l ON l.id=s.id "
                            f"{second} lookup r ON {on} ORDER BY s.id,l.id,r.id")
                    compare(f"SELECT l.b,COUNT(r.id),SUM(l.id) FROM sample s "
                            f"{first} lookup l ON l.id=s.id {second} lookup r ON {on} "
                            "GROUP BY l.b ORDER BY 2 DESC,1 LIMIT 2 OFFSET 1")
        compare("SELECT a.id,b.id,c.id FROM lookup a CROSS JOIN lookup b LEFT JOIN lookup c "
                "ON c.id=a.id+b.id ORDER BY 1 DESC, 2 ASC, 3 LIMIT 143 OFFSET 77")
        # Explicit transactions on both engines. Inspect the full result
        # after each release, partial rollback and final commit or rollback.
        oracle.commit()
        for iteration in range(50):
            compare("BEGIN")
            compare("UPDATE sample SET label=?, n=n+1 WHERE id=?", [f"v{iteration}", iteration])
            compare("SAVEPOINT s")
            compare("DELETE FROM sample WHERE id>=? AND id<=?", (iteration, iteration + 2))
            compare("SELECT * FROM sample")
            if iteration % 3:
                compare("ROLLBACK TO s")
            compare("RELEASE s")
            compare("COMMIT" if iteration % 2 else "ROLLBACK")
            compare("SELECT * FROM sample")
        compare("CREATE TABLE totals(id INTEGER PRIMARY KEY,qty SMALLINT,prev SMALLINT)")
        for _ in range(60):
            entries = tuple(v for _ in range(3) for v in (rng.randrange(8), rng.randrange(-8, 12)))
            compare("INSERT INTO totals(id,qty) VALUES(?,?),(?,?),(?,?) "
                    "ON CONFLICT(id) DO UPDATE SET qty=totals.qty+excluded.qty,prev=qty "
                    "WHERE excluded.qty>?", (*entries, -4))
            compare("SELECT * FROM totals ORDER BY id")
        for _ in range(100):
            value = "".join(rng.choices("é🐈bà", k=rng.randrange(16)))
            start, length = rng.randrange(1, 18), rng.randrange(18)
            compare("SELECT SUBSTRING(?,?,?)", (value, start, length))
            needle = rng.choice(("", "🐈", "éé", "x", value[:3]))
            expected = oracle.execute("SELECT instr(?,?)", (value, needle)).fetchall()
            assert query("SELECT POSITION(? IN ?)", (needle, value)) == expected
            compared += 1
        # The same public queries run through forced one-row tapes, intermediate
        # run sizes and memory-only execution. Compare ordered rows byte-for-byte.
        # Duplicate keys, NULLs, residuals and disjoint right/left rows.
        for table, tag in [("jn_a", "pa"), ("jn_b", "pb"), ("jn_c", "pc")]:
            compare(f"CREATE TABLE {table}(bucket INT, k TEXT, {tag} INT)")
            for idx in range(24):
                compare(f"INSERT INTO {table} VALUES (?,?,?)",
                        [rng.choice([0, 1, 2, None]), rng.choice([None, "", "a\x00b", "b"]), idx])
        for method in ["INNER", "LEFT", "RIGHT", "FULL"]:
            for key in ["USING (bucket)", "USING (bucket,k)"]:
                projection = "bucket,a.k,b.k,pa,pb" if key == "USING (bucket)" else "bucket,k,pa,pb"
                compare(f"SELECT {projection} FROM jn_a a {method} JOIN jn_b b {key}")
                # Use explicit physical columns in the oracle. SQLite can merge
                # a.* keys on unmatched RIGHT JOIN rows even when a.k is NULL.
                source = f" FROM jn_a a {method} JOIN jn_b b {key}"
                compare("SELECT a.*,b.*" + source, oracle_sql=
                        "SELECT a.bucket,a.k,a.pa,b.bucket,b.k,b.pb" + source)
            compare(f"SELECT bucket,k,pa,pb FROM jn_a a NATURAL {method} JOIN jn_b b")
            for eq1, eq2 in itertools.product(["=", "IS NOT DISTINCT FROM"], repeat=2):
                compare(f"SELECT a.pa,b.pb FROM jn_a a {method} JOIN jn_b b "
                        f"ON a.bucket {eq1} b.bucket AND b.k {eq2} a.k AND a.pa>b.pb")
            for tail in ["INNER", "LEFT", "RIGHT", "FULL"]:
                compare(f"SELECT bucket,k,pa,pb,pc FROM jn_a a {method} JOIN jn_b b USING(bucket,k) "
                        f"{tail} JOIN jn_c c USING(k,bucket)")
                compare(f"SELECT a.bucket,b.bucket,c.bucket,pa,pb,pc FROM jn_a a NATURAL {method} JOIN jn_b b "
                        f"{tail} JOIN jn_c c ON c.bucket=b.bucket AND c.k=b.k")
        compare("SELECT bucket,k,COUNT(*),COUNT(pa),COUNT(pb) FROM jn_a FULL JOIN jn_b USING(k,bucket) "
                "GROUP BY bucket,k ORDER BY 1,2")
        compare("CREATE TABLE jn_only(q INT)")
        compare("SELECT * FROM jn_a NATURAL FULL JOIN jn_only")
        compare("INSERT INTO jn_only VALUES(1),(2)")
        compare("SELECT * FROM jn_a NATURAL JOIN jn_only")
        for budget in (0, 1, 200, 4096):
            lib.db_set_sort_memory(db, budget)
            compare("SELECT SUM(DISTINCT n),COUNT(DISTINCT label),COUNT(DISTINCT b) FROM sample")
            compare("SELECT b,SUM(DISTINCT n) FILTER (WHERE id>0), COUNT(DISTINCT label) "
                    "FROM sample GROUP BY b HAVING COUNT(*)>1")
            compare("SELECT id/10, COUNT(DISTINCT label), SUM(DISTINCT n) "
                    "FROM sample WHERE id<0 GROUP BY id/10")
            compare("SELECT COALESCE(label,'missing'),CASE WHEN COUNT(*)>1 THEN MAX(n) END "
                    "FROM sample GROUP BY COALESCE(label,'missing') ORDER BY 1")
            assert query("SELECT OCTET_LENGTH(TRIM(?)), ? LIKE ?, ? NOT LIKE ?",
                         [" a\x00b ", "a\x00b", "a_b", "ab", "A%"]) == [(3,1,1)]
            for left, right in ((True, False), (None, True), (False, None)):
                compare("SELECT CASE WHEN ? THEN ABS(-23) WHEN ? THEN 16 ELSE 5 END + "
                        "CASE WHEN ? THEN 2 ELSE COALESCE(NULL,3) END", [left,right,left])
            for cols in ("label", "b", "n/17", "b,label", "label,b,n/79"):
                width = cols.count(",") + 1
                keys = ",".join(f"{i} DESC NULLS LAST" for i in range(1, width + 1))
                for window in ("", " LIMIT 7 OFFSET 3", " LIMIT 9 OFFSET 999"):
                    compare(f"SELECT DISTINCT {cols} FROM sample ORDER BY {keys}{window}")
                compare(f"SELECT DISTINCT {cols} FROM sample")
            compare("SELECT DISTINCT COUNT(*), b FROM sample GROUP BY label,b ORDER BY 1 DESC,2")
            compare("SELECT label,COUNT(DISTINCT n),SUM(DISTINCT n),MIN(label),"
                    "COUNT(*) FILTER (WHERE b) FROM sample GROUP BY label ORDER BY label")
            compare("SELECT label,COUNT(DISTINCT n),COUNT(DISTINCT b) FROM sample "
                    "WHERE id < 0 GROUP BY label ORDER BY label")
            compare("SELECT ?, COUNT(DISTINCT label), MAX(label) FROM sample GROUP BY 1", ["a\x00b"])
            compare("SELECT a.id,b.id FROM lookup a LEFT JOIN lookup b "
                    "ON a.b IS NOT DISTINCT FROM b.b ORDER BY 1,2")
            for val in (None, 42, "a\x00b", True):
                compare("SELECT DISTINCT ? AS v FROM sample ORDER BY v", [val])
            for negation in ("", "NOT "):
                compare(f"SELECT b IS {negation}TRUE,b IS {negation}FALSE FROM sample")
                compare(f"SELECT n IS {negation}DISTINCT FROM ? FROM sample", (None,))
            ordered = "SELECT label,b FROM sample ORDER BY label DESC NULLS FIRST,b NULLS LAST"
            expected = oracle.execute(ordered).fetchall()
            for offset, limit in ((0,0), (0,1), (2,1), (7,12), (43,73), (999,1)):
                prefix = f"{ordered} OFFSET {offset} ROWS FETCH NEXT {limit} ROWS"
                end = min(offset + limit, len(expected))
                assert query(prefix + " ONLY") == expected[offset:end]
                if limit:
                    while end and end < len(expected) and expected[end] == expected[end-1]:
                        end += 1
                assert query(prefix + " WITH TIES") == expected[offset:end]
                compared += 2
        print(f"SQLite differential comparisons passed: {compared} (seed 20261207)")
    finally:
        oracle.close()
        assert lib.db_close(db) == 0


if __name__ == "__main__":
    main(sys.argv[1])
