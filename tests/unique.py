#!/usr/bin/env python3
"""UNIQUE constraints against sqlite3. Random single-row writes (SQLite
checks UNIQUE per row while this engine checks at the end of a statement,
so multi-row writes that pass through a transient duplicate are compared
in the C tests instead). Each statement must succeed or fail on both and
leave the same table."""
import collections
import random
import sqlite3
import sys

from windows import Engine

SCHEMA = ("CREATE TABLE u(id INTEGER PRIMARY KEY, email TEXT UNIQUE, a INTEGER, b INTEGER, "
          "note TEXT, CONSTRAINT pair UNIQUE (a, b))")


def text(rng):
    return "NULL" if rng.random() < 0.15 else "'%s'" % rng.choice(["ann", "bob", "cy", "dee", "eve", "fay"])


def number(rng):
    return "NULL" if rng.random() < 0.15 else str(rng.randint(0, 4))


def statement(rng, next_id):
    kind = rng.choice(["insert", "insert", "multi", "update", "delete", "upsert", "ignore"])
    if kind == "insert":
        next_id[0] += 1
        return "INSERT INTO u VALUES (%d, %s, %s, %s, 'n')" % (next_id[0], text(rng), number(rng), number(rng))
    if kind == "multi":
        rows = []
        for _ in range(rng.randint(2, 4)):
            next_id[0] += 1
            rows.append("(%d, %s, %s, %s, 'm')" % (next_id[0], text(rng), number(rng), number(rng)))
        return "INSERT INTO u VALUES " + ", ".join(rows)
    if kind == "ignore":
        next_id[0] += 1
        return "INSERT INTO u VALUES (%d, %s, %s, %s, 'i') ON CONFLICT DO NOTHING" % (
            next_id[0], text(rng), number(rng), number(rng))
    target = rng.randint(1, next_id[0] + 1)
    if kind == "update":
        change = rng.choice(["email = %s" % text(rng), "a = %s" % number(rng), "b = %s" % number(rng),
                             "a = %s, b = %s" % (number(rng), number(rng)), "note = 'u'"])
        return "UPDATE u SET %s WHERE id = %d" % (change, target)
    if kind == "delete":
        return "DELETE FROM u WHERE id = %d" % target
    return ("INSERT INTO u VALUES (%d, %s, %s, %s, 'p') ON CONFLICT (id) DO UPDATE SET note = 'q', "
            "email = excluded.email" % (target, text(rng), number(rng), number(rng)))


def main(path):
    rng = random.Random(20261214)
    engine = Engine(path)
    oracle = sqlite3.connect(":memory:")
    assert engine.run(SCHEMA) == []
    oracle.execute(SCHEMA)
    next_id = [0]
    accepted = rejected = 0
    for step in range(2000):
        sql = statement(rng, next_id)
        actual = engine.run(sql)
        try:
            oracle.execute(sql)
            oracle.commit()
            failed = False
        except sqlite3.IntegrityError:
            oracle.rollback()
            failed = True
        if failed != isinstance(actual, tuple):
            raise AssertionError("\n".join([sql, "dsadb: %r" % (actual,), "sqlite failed: %r" % failed]))
        if failed:
            assert "duplicate key value violates unique constraint" in actual[2], (sql, actual)
            rejected += 1
        else:
            accepted += 1
        if step % 50 == 0 or step == 1999:
            got = collections.Counter(engine.run("SELECT * FROM u"))
            want = collections.Counter(oracle.execute("SELECT * FROM u").fetchall())
            assert got == want, (step, got - want, want - got)
    print("UNIQUE writes compared with SQLite: %d accepted, %d rejected" % (accepted, rejected))


if __name__ == "__main__":
    main(sys.argv[1])
