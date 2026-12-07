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
                ("integers", C.POINTER(C.c_long)), ("texts", C.POINTER(Text))]


class Batch(C.Structure):
    _fields_ = [("row_count", C.c_size_t), ("column_count", C.c_size_t),
                ("columns", C.POINTER(Vector))]


class Error(C.Structure):
    _fields_ = [("code", C.c_int), ("offset", C.c_size_t), ("message", C.c_char * 192)]


def main(path):
    lib = C.CDLL(path)
    signatures = {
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

    def compare(sql, bindings=(), retained=None):
        nonlocal compared
        actual = query(sql, bindings, retained)
        expected = oracle.execute(sql, bindings).fetchall()
        assert collections.Counter(actual) == collections.Counter(expected), (sql, bindings, actual, expected)
        compared += 1

    try:
        compare("CREATE TABLE sample(id INTEGER PRIMARY KEY, n INTEGER, label TEXT, b BOOLEAN)")
        for i in range(-100, 301):
            compare("INSERT INTO sample VALUES (?, ?, ?, ?)", (
                i, None if rng.randrange(4) == 0 else rng.randrange(-1000, 1001),
                rng.choice([None, "", "one", "it's two", "three; -- /*", "a\x00b", "caf\u00e9"]),
                rng.choice([None, True, False])))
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
        print(f"SQLite differential comparisons passed: {compared} (seed 20261207)")
    finally:
        oracle.close()
        assert lib.db_close(db) == 0


if __name__ == "__main__":
    main(sys.argv[1])
