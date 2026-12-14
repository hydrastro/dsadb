#!/usr/bin/env python3
"""Simple queries prepared by shape (server.c), against the text itself.

Two servers hold the same rows; one prepares simple queries by shape (its
literals in comparisons, expressions, VALUES, IN lists, BETWEEN, LIMIT
and OFFSET bound as parameters), the other (--no-shapes) prepares each
query from its text. Random statements with literals of every kind in
every place (select lists, ORDER BY and GROUP BY ordinals, CASE, LIKE,
subqueries, typed literals, mismatched types, errors) must give both the
same columns (names and types), rows, row counts and errors (SQLSTATE and
message), and leave the same rows.

Usage: shapes.py DSADB_PROGRAM [statements]
"""
import os
import random
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from server import Server  # noqa: E402

CHECKS = [0]

COLUMNS = {
    "i": "INTEGER", "b": "BIGINT", "d": "DECIMAL(10,2)", "f": "DOUBLE PRECISION", "s": "TEXT",
    "v": "VARCHAR(10)", "dt": "DATE", "bo": "BOOLEAN",
}


def literal(rng):
    kind = rng.random()
    if kind < 0.35:
        return str(rng.choice([0, 1, 2, 5, 7, 42, 99, 100, 2147483647, 2147483648, 3000000000, rng.randint(0, 200)]))
    if kind < 0.45:
        return "-" + str(rng.randint(0, 50))
    if kind < 0.75:
        return "'%s'" % rng.choice(["abc", "it''s", "", "5", "42", "2024-01-02", "true", "x%", "1.5",
                                    "notadate", "  padded", "Zz", "2147483648"])
    if kind < 0.82:
        return rng.choice(["1.5", "2.25", "1e3", "0.0"])
    if kind < 0.9:
        return rng.choice(["DATE '2024-01-02'", "TRUE", "FALSE", "NULL", "INTERVAL '1 day'"])
    return rng.choice(["5::bigint", "'7'::integer", "'2024-02-03'::date"])


def condition(rng, depth=0):
    col = rng.choice(list(COLUMNS))
    roll = rng.random()
    if roll < 0.45:
        return "%s %s %s" % (col, rng.choice(["=", "<>", "<", "<=", ">", ">=", "!="]), literal(rng))
    if roll < 0.55:
        return "%s %s %s" % (literal(rng), rng.choice(["=", "<", ">="]), col)
    if roll < 0.62:
        return "%s IN (%s)" % (col, ", ".join(literal(rng) for _ in range(rng.randint(1, 4))))
    if roll < 0.68:
        return "%s BETWEEN %s AND %s" % (col, literal(rng), literal(rng))
    if roll < 0.74:
        return "%s %s %s %s %s" % (col, rng.choice(["+", "-", "*", "/", "%"]), literal(rng),
                                   rng.choice(["=", ">", "<"]), literal(rng))
    if roll < 0.78:
        return "s LIKE %s" % rng.choice(["'a%'", "'%c'", "'x%'"])
    if roll < 0.82:
        return "CASE WHEN %s THEN %s ELSE %s END = %s" % (condition(rng, depth + 1) if depth < 2 else "i = 1",
                                                       literal(rng), literal(rng), literal(rng))
    if roll < 0.86 and depth < 2:
        return "i IN (SELECT i FROM t WHERE %s)" % condition(rng, depth + 1)
    if roll < 0.92 and depth < 2:
        return "(%s %s %s)" % (condition(rng, depth + 1), rng.choice(["AND", "OR"]), condition(rng, depth + 1))
    return "%s IS NULL" % col


def query(rng):
    roll = rng.random()
    if roll < 0.55:
        items = rng.sample(["id", "i", "b", "d", "f", "s", "v", "dt", "bo", "i + 1", "'k'", "5", "i * 2 AS twice"],
                           rng.randint(1, 4))
        sql = "SELECT %s FROM t" % ", ".join(items)
        if rng.random() < 0.85:
            sql += " WHERE " + condition(rng)
        if rng.random() < 0.15:
            sql = "SELECT i, COUNT(*) FROM t WHERE %s GROUP BY 1" % condition(rng)
            if rng.random() < 0.5:
                sql += " HAVING COUNT(*) > %s" % rng.choice(["0", "1", "'1'"])
        if rng.random() < 0.6:
            sql += " ORDER BY %s" % rng.choice(["1", "id", "1 DESC", "2", "i, 1"])
        if rng.random() < 0.4:
            sql += " LIMIT %s" % rng.choice(["1", "3", "10", "0", "'2'", "-1"])
            if rng.random() < 0.4:
                sql += " OFFSET %s" % rng.choice(["1", "2", "0"])
        return sql
    if roll < 0.7:
        n = rng.randint(1000, 1100)
        return "INSERT INTO t (id, i, b, d, f, s, v, dt, bo) VALUES (%d, %s, %s, %s, %s, %s, %s, %s, %s)" % (
            n, literal(rng), literal(rng), literal(rng), literal(rng), literal(rng), literal(rng),
            rng.choice(["'2024-03-04'", "DATE '2024-05-06'", "NULL", literal(rng)]),
            rng.choice(["TRUE", "FALSE", "'t'", "NULL", literal(rng)]))
    if roll < 0.85:
        col = rng.choice(["i", "b", "d", "s", "v", "dt", "bo"])
        return "UPDATE t SET %s = %s WHERE %s" % (col, literal(rng), condition(rng))
    if roll < 0.9:
        return "UPDATE t SET i = i + %s WHERE id = %s" % (rng.choice(["1", "-1", "2147483647", "'3'"]),
                                                         rng.randint(0, 60))
    return "DELETE FROM t WHERE %s" % condition(rng)


def run(conn, sql):
    try:
        cur = conn.execute(sql)
        cols = [(d.name, d.type_code) for d in cur.description] if cur.description else None
        rows = cur.fetchall() if cur.description else None
        return ("ok", cols, rows, cur.rowcount)
    except Exception as e:
        return ("error", getattr(e, "sqlstate", None), str(e).split("\n")[0])


def setup(conn, rng):
    conn.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, %s)" %
                 ", ".join("%s %s" % (c, t) for c, t in COLUMNS.items()))
    for k in range(60):
        conn.execute("INSERT INTO t VALUES (%d, %s, %s, %s, %s, %s, %s, %s, %s)" % (
            k, rng.choice(["NULL", str(k % 13)]), str(k * 1000), "%d.%02d" % (k, k % 100), "%d.5" % k,
            rng.choice(["NULL", "'abc'", "'Zz'", "'it''s'", "'x%d'" % k, "''"]), "'v%d'" % (k % 7),
            rng.choice(["NULL", "'2024-01-%02d'" % (1 + k % 28)]), rng.choice(["NULL", "TRUE", "FALSE"])))


def main():
    try:
        import psycopg
    except ImportError:
        # The comparison talks to two servers as a driver would; without
        # psycopg (a Nix build's check phase) there is nothing to drive.
        print("shapes: skipped (psycopg missing)")
        return
    program = os.path.abspath(sys.argv[1])
    count = int(sys.argv[2]) if len(sys.argv) > 2 else 3000
    shaped = Server(program)
    plain = Server(program, extra=["--no-shapes"])
    try:
        a = psycopg.connect(shaped.dsn(), autocommit=True)
        b = psycopg.connect(plain.dsn(), autocommit=True)
        seed = int(sys.argv[3]) if len(sys.argv) > 3 else 11
        rng = random.Random(seed)
        setup(a, random.Random(seed + 1))
        setup(b, random.Random(seed + 1))
        for k in range(count):
            sql = query(rng)
            got, want = run(a, sql), run(b, sql)
            CHECKS[0] += 1
            assert got == want, (sql, got, want)
            if k % 200 == 199:
                state = "SELECT * FROM t ORDER BY id"
                CHECKS[0] += 1
                assert run(a, state) == run(b, state), ("rows", k)
        # The same query again and again: bound, not prepared, and right.
        for k in range(300):
            sql = "SELECT id, s FROM t WHERE id = %d AND s <> '%s'" % (k % 70, "q" * (k % 3))
            CHECKS[0] += 1
            assert run(a, sql) == run(b, sql), sql
        a.close()
        b.close()
    finally:
        shaped.stop()
        plain.stop()
    print("shape checks passed: %d" % CHECKS[0])


if __name__ == "__main__":
    main()
