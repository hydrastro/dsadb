#!/usr/bin/env python3
"""RETURNING and CHECK constraints against sqlite3.

Random INSERT, UPDATE, DELETE and upsert statements run on both engines.
Each statement must succeed or fail on both; on success the RETURNING rows
must match as multisets and the tables must hold the same rows afterwards.
Failures from explicitly named CHECK constraints must name the same one."""
import collections
import random
import sqlite3
import sys

from windows import Engine

TABLES = {
    "t": "CREATE TABLE t(id INTEGER PRIMARY KEY, a INTEGER CONSTRAINT a_range CHECK (a BETWEEN -40 AND 40), "
         "b TEXT CHECK (b <> 'bad'), c INTEGER, "
         "CONSTRAINT ordered CHECK (c IS NULL OR a IS NULL OR c >= a))",
    "u": "CREATE TABLE u(k INTEGER PRIMARY KEY, label TEXT NOT NULL, "
         "CONSTRAINT label_short CHECK (length(label) <= 4))",
}
WORDS = ["ab", "bad", "cat", "dog", "emu", "fig", "gnu", "hen", None]
RETURN_LISTS = [
    "*", "id", "id, a", "a, b, c", "id * 2 AS twice", "b || '!'", "upper(b) AS up",
    "coalesce(b, '-') AS label", "a IS NULL AS missing",
    "CASE WHEN a > 0 THEN 'pos' WHEN a < 0 THEN 'neg' ELSE 'zero' END AS sign",
    "id, (SELECT max(k) FROM u) AS top",
    "(SELECT count(*) FROM u) AS others, id",
    "abs(a) + coalesce(c, 0) AS total",
]


def normal(rows):
    return collections.Counter(tuple(int(v) if hasattr(v, "as_tuple") else
                                     int(v) if isinstance(v, bool) else v for v in row)
                               for row in rows)


def value(rng, low=-50, high=50):
    return "NULL" if rng.random() < 0.1 else str(rng.randint(low, high))


def text(rng):
    word = rng.choice(WORDS)
    return "NULL" if word is None else "'%s'" % word


def insert(rng, next_id, upsert):
    rows = []
    for _ in range(rng.randint(1, 4)):
        ident = rng.randint(1, next_id[0] + 2) if upsert else next_id[0]
        next_id[0] += 1
        rows.append("(%d, %s, %s, %s)" % (ident, value(rng), text(rng), value(rng)))
    sql = "INSERT INTO t(id, a, b, c) VALUES " + ", ".join(rows)
    if upsert:
        action = rng.choice([
            "DO NOTHING",
            "DO UPDATE SET a = excluded.a",
            "DO UPDATE SET c = coalesce(t.c, 0) + 1",
            "DO UPDATE SET b = excluded.b, a = t.a WHERE t.a IS NOT NULL AND t.a > 0",
        ])
        sql += " ON CONFLICT (id) " + action
    return sql


def statement(rng, next_id):
    kind = rng.choice(["insert", "insert", "upsert", "update", "update", "delete", "child"])
    if kind == "insert":
        sql = insert(rng, next_id, False)
    elif kind == "upsert":
        sql = insert(rng, next_id, True)
    elif kind == "update":
        target = rng.choice(["a = a + %d" % rng.randint(-15, 15), "b = %s" % text(rng),
                             "c = %s" % value(rng), "a = c, c = a", "b = upper(b)"])
        where = rng.choice(["", " WHERE id %% 3 = %d" % rng.randint(0, 2), " WHERE a > %d" % rng.randint(-30, 30),
                            " WHERE b IS NULL", " WHERE id IN (SELECT k FROM u)"])
        sql = "UPDATE t SET " + target + where
    elif kind == "delete":
        sql = "DELETE FROM t" + rng.choice([" WHERE id %% 5 = %d" % rng.randint(0, 4),
                                           " WHERE a < %d" % rng.randint(-40, 0), " WHERE c IS NULL"])
    else:
        label = rng.choice(["x", "yy", "long", "toolong", "zz"])
        sql = "INSERT INTO u(k, label) VALUES (%d, '%s') ON CONFLICT (k) DO UPDATE SET label = excluded.label" % (
            rng.randint(1, 30), label)
        return sql + rng.choice(["", " RETURNING k, label", " RETURNING *"])
    if rng.random() < 0.85:
        sql += " RETURNING " + rng.choice(RETURN_LISTS)
    return sql


def compare(engine, oracle, sql):
    actual = engine.run(sql)
    try:
        expected = oracle.execute(sql).fetchall()
        oracle.commit()
        failed = None
    except sqlite3.IntegrityError as error:
        oracle.rollback()
        failed = str(error)
    if failed is not None:
        if not isinstance(actual, tuple):
            raise AssertionError("\n".join([sql, "dsadb accepted: %r" % (actual,), "sqlite: " + failed]))
        # Row order may differ when several rows violate different
        # constraints, so compare the kind of failure here and the names in
        # the single-row cases of named().
        kind = ("violates check constraint" if "CHECK" in failed else
                "violates not-null constraint" if "NOT NULL" in failed else
                "duplicate key value violates unique constraint")
        if kind not in actual[2]:
            raise AssertionError("\n".join([sql, "dsadb: %r" % (actual,), "sqlite: " + failed]))
        return 0
    if isinstance(actual, tuple):
        raise AssertionError("\n".join([sql, "dsadb failed: %r" % (actual,), "sqlite: %r" % (expected,)]))
    if normal(actual) != normal(expected):
        raise AssertionError("\n".join([sql, "dsadb:  %r" % (actual,), "sqlite: %r" % (expected,)]))
    return 1


def same_tables(engine, oracle):
    for table in ("t", "u"):
        sql = "SELECT * FROM %s" % table
        actual, expected = engine.run(sql), oracle.execute(sql).fetchall()
        if normal(actual) != normal(expected):
            raise AssertionError("\n".join([sql, "dsadb:  %r" % (actual,), "sqlite: %r" % (expected,)]))


def named(engine, oracle):
    """Single-row violations report the same constraint name."""
    cases = [
        ("INSERT INTO t VALUES (9001, 99, 'ab', 100)", "a_range"),
        ("INSERT INTO t VALUES (9002, 5, 'ab', 1)", "ordered"),
        ("INSERT INTO u VALUES (9003, 'lengthy')", "label_short"),
        ("INSERT INTO t VALUES (9004, NULL, 'ab', NULL) RETURNING id", None),
        ("UPDATE t SET a = 77 WHERE id = 9004 RETURNING *", "a_range"),
        ("UPDATE t SET c = -1, a = 3 WHERE id = 9004", "ordered"),
        ("DELETE FROM t WHERE id = 9004 RETURNING id, a IS NULL", None),
    ]
    for sql, name in cases:
        actual = engine.run(sql)
        try:
            expected = oracle.execute(sql).fetchall()
            oracle.commit()
            failed = None
        except sqlite3.IntegrityError as error:
            oracle.rollback()
            failed = str(error)
        if name is None:
            assert failed is None and normal(actual) == normal(expected), (sql, actual, expected)
        else:
            assert failed == "CHECK constraint failed: " + name, (sql, failed)
            assert isinstance(actual, tuple) and actual[2].endswith('violates check constraint "%s"' % name), \
                (sql, actual)
    return len(cases)


def errors(engine):
    cases = [
        ("CREATE TABLE e1(a INTEGER CHECK (a))", "BOOLEAN"),
        ("CREATE TABLE e2(a INTEGER CHECK (a > (SELECT CAST(? AS INTEGER))))", "parameter"),
        ("CREATE TABLE e3(a INTEGER CHECK (a > ?))", "parameter"),
        ("CREATE TABLE e4(a INTEGER CHECK (count(a) > 0))", "aggregate"),
        ("CREATE TABLE e5(a DATE CHECK (a < CURRENT_DATE))", "clock"),
        ("CREATE TABLE e6(a INTEGER CHECK (e6.a > 0))", "unqualified"),
        ("CREATE TABLE e7(a INTEGER CHECK (zz > 0))", "unknown column"),
        ("CREATE TABLE e8(a INTEGER, CONSTRAINT x CHECK (a > 0), CONSTRAINT x CHECK (a < 9))", "duplicate"),
        ("CREATE TABLE e9(a INTEGER CONSTRAINT x)", "column constraint"),
        ("CREATE TABLE e10(a INTEGER NOT NULL NULL)", "conflicting"),
        ("UPDATE t SET a = 1 RETURNING count(*)", "aggregate"),
        ("UPDATE t SET a = 1 RETURNING row_number() OVER ()", "window"),
        ("DELETE FROM t RETURNING zz", "unknown column"),
        ("INSERT INTO u VALUES (99, 'ok') ON CONFLICT (k) DO NOTHING RETURNING excluded.k", "unknown column"),
        ("ALTER TABLE t RENAME COLUMN a TO aa", "CHECK"),
    ]
    for sql, fragment in cases:
        result = engine.run(sql)
        if not isinstance(result, tuple) or fragment not in result[2]:
            raise AssertionError((sql, result))
    # A rename that no CHECK source mentions is allowed, and named constraints
    # survive table renames because their sources are unqualified.
    assert engine.run("CREATE TABLE r(x INTEGER CHECK (x > 0), y TEXT)") == []
    assert engine.run("ALTER TABLE r RENAME COLUMN y TO z") == []
    assert engine.run("ALTER TABLE r RENAME TO r2") == []
    assert isinstance(engine.run("INSERT INTO r2 VALUES (0, 'q')"), tuple)
    assert engine.run("INSERT INTO r2 VALUES (1, 'q') RETURNING x, z") == [(1, "q")]
    rows = engine.run("SELECT constraint_name, check_clause FROM information_schema.check_constraints "
                      "WHERE constraint_name LIKE 'r_%'")
    assert rows == [("r_x_check", "x > 0")], rows
    return len(cases)


def main(path):
    rng = random.Random(20261210)
    engine = Engine(path)
    oracle = sqlite3.connect(":memory:")
    for sql in TABLES.values():
        assert engine.run(sql) == [], sql
        oracle.execute(sql)
    next_id = [1]
    compared = rejected = 0
    for step in range(1500):
        sql = statement(rng, next_id)
        if compare(engine, oracle, sql):
            compared += 1
        else:
            rejected += 1
        if step % 25 == 0:
            same_tables(engine, oracle)
    same_tables(engine, oracle)
    cases = named(engine, oracle) + errors(engine)
    same_tables(engine, oracle)
    print("RETURNING/CHECK statements compared with SQLite: %d accepted, %d rejected, %d error cases"
          % (compared, rejected, cases))


if __name__ == "__main__":
    main(sys.argv[1])
