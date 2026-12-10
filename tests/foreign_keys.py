#!/usr/bin/env python3
"""FOREIGN KEY constraints against sqlite3 with PRAGMA foreign_keys=ON.

Each round builds a schema with random referential actions: a parent
with a primary key and a UNIQUE column, a child referencing both, a
grandchild, a self-referencing table, and a composite key over a UNIQUE
pair. Random single-row and multi-row writes run on both engines; they
must succeed or fail together and leave the same rows. Some rounds run
inside a transaction that ends in COMMIT or ROLLBACK.

Statements stay within what both engines define the same way: key
updates touch one row (SQLite checks uniqueness row by row), and
RESTRICT appears only where no action of the same statement can also
change the referencing rows (SQLite checks it row by row, this engine
after the statement's own changes)."""
import random
import sqlite3
import sys

from windows import Engine

ACTIONS = ["NO ACTION", "CASCADE", "SET NULL", "SET DEFAULT"]
TABLES = {
    "p": "id, u, v",
    "c": "id, pid, pu, x",
    "g": "id, cid",
    "s": "id, up",
    "q": "id, a, b",
    "r": "id, a, b",
}
DROP_ORDER = ["g", "c", "r", "q", "s", "p"]


def maybe(rng, high=8, null=0.2):
    return "NULL" if rng.random() < null else str(rng.randint(1, high))


def deferral(rng):
    return " DEFERRABLE INITIALLY DEFERRED" if rng.random() < 0.3 else ""


def schema(rng):
    a = [rng.choice(ACTIONS) for _ in range(8)]
    b = [rng.choice(["NO ACTION", "RESTRICT", "CASCADE", "SET NULL"]) for _ in range(2)]
    d = [maybe(rng, 4, 0.5) for _ in range(3)]
    a = [x + (deferral(rng) if i % 2 else "") for i, x in enumerate(a)]
    b = [x + (deferral(rng) if i % 2 else "") for i, x in enumerate(b)]
    return [
        "CREATE TABLE p(id INTEGER PRIMARY KEY, u INTEGER UNIQUE, v INTEGER)",
        "CREATE TABLE c(id INTEGER PRIMARY KEY, "
        "pid INTEGER DEFAULT %s REFERENCES p(id) ON DELETE %s ON UPDATE %s, "
        "pu INTEGER DEFAULT %s REFERENCES p(u) ON DELETE %s ON UPDATE %s, x INTEGER)"
        % (d[0], a[0], a[1], d[1], a[2], a[3]),
        "CREATE TABLE g(id INTEGER PRIMARY KEY, cid INTEGER REFERENCES c ON DELETE %s ON UPDATE %s)"
        % (b[0], b[1]),
        "CREATE TABLE s(id INTEGER PRIMARY KEY, up INTEGER DEFAULT %s REFERENCES s(id) "
        "ON DELETE %s ON UPDATE %s)" % (d[2], a[4], a[5]),
        "CREATE TABLE q(id INTEGER PRIMARY KEY, a INTEGER, b INTEGER, UNIQUE (a, b))",
        "CREATE TABLE r(id INTEGER PRIMARY KEY, a INTEGER, b INTEGER, "
        "CONSTRAINT r_q FOREIGN KEY (a, b) REFERENCES q(a, b) ON DELETE %s ON UPDATE %s)" % (a[6], a[7]),
    ]


def seed(rng):
    """Valid rows, so that actions have something to work on."""
    out = []
    us = list(range(1, 7))
    rng.shuffle(us)
    for i in range(1, 7):
        u = "NULL" if rng.random() < 0.15 else str(us[i - 1])
        out.append("INSERT INTO p VALUES (%d, %s, %d)" % (i, u, rng.randint(0, 9)))
    us = [int(x.split(", ")[1]) for x in out if ", NULL," not in x]
    for i in range(1, 9):
        pid = "NULL" if rng.random() < 0.15 else str(rng.randint(1, 6))
        pu = "NULL" if rng.random() < 0.15 or not us else str(rng.choice(us))
        out.append("INSERT INTO c VALUES (%d, %s, %s, %d)" % (i, pid, pu, rng.randint(0, 9)))
    for i in range(1, 7):
        out.append("INSERT INTO g VALUES (%d, %s)" % (i, "NULL" if rng.random() < 0.2 else rng.randint(1, 8)))
    for i in range(1, 9):
        up = "NULL" if i == 1 or rng.random() < 0.2 else str(rng.randint(1, i - 1))
        out.append("INSERT INTO s VALUES (%d, %s)" % (i, up))
    pairs = rng.sample([(a, b) for a in range(1, 4) for b in range(1, 4)], 5)
    for i, (a, b) in enumerate(pairs, 1):
        out.append("INSERT INTO q VALUES (%d, %d, %d)" % (i, a, b))
    for i in range(1, 7):
        if rng.random() < 0.2:
            out.append("INSERT INTO r VALUES (%d, NULL, %d)" % (i, rng.randint(1, 3)))
        else:
            a, b = rng.choice(pairs)
            out.append("INSERT INTO r VALUES (%d, %d, %d)" % (i, a, b))
    return out


def statement(rng):
    k, n = rng.randint(1, 8), rng.randint(1, 8)
    choices = [
        lambda: "INSERT INTO p VALUES (%d, %s, %d)" % (k, maybe(rng), rng.randint(0, 9)),
        lambda: "INSERT INTO p VALUES (%d, %s, %d), (%d, %s, %d)" % (
            k, maybe(rng), rng.randint(0, 9), n, maybe(rng), rng.randint(0, 9)),
        lambda: "INSERT INTO c VALUES (%d, %s, %s, %d)" % (k, maybe(rng), maybe(rng), rng.randint(0, 9)),
        lambda: "INSERT INTO c VALUES (%d, %s, %s, %d), (%d, %s, %s, %d)" % (
            k, maybe(rng), maybe(rng), rng.randint(0, 9), n, maybe(rng), maybe(rng), rng.randint(0, 9)),
        lambda: "INSERT INTO g VALUES (%d, %s)" % (k, maybe(rng)),
        lambda: "INSERT INTO s VALUES (%d, %s)" % (k, maybe(rng)),
        lambda: "INSERT INTO s VALUES (%d, %s), (%d, %d)" % (k, maybe(rng), n, k),
        lambda: "INSERT INTO q VALUES (%d, %s, %s)" % (k, maybe(rng, 3), maybe(rng, 3)),
        lambda: "INSERT INTO r VALUES (%d, %s, %s)" % (k, maybe(rng, 3), maybe(rng, 3)),
        lambda: "UPDATE p SET id = %d WHERE id = %d" % (n, k),
        lambda: "UPDATE p SET u = %s WHERE id = %d" % (maybe(rng), k),
        lambda: "UPDATE p SET v = v + 1",
        lambda: "DELETE FROM p WHERE id = %d" % k,
        lambda: "DELETE FROM p WHERE v < %d" % rng.randint(0, 9),
        lambda: "UPDATE c SET pid = %s, pu = %s WHERE id = %d" % (maybe(rng), maybe(rng), k),
        lambda: "UPDATE c SET x = x + 1 WHERE pid IS NOT NULL",
        lambda: "UPDATE c SET id = %d WHERE id = %d" % (n, k),
        lambda: "DELETE FROM c WHERE x < %d" % rng.randint(0, 9),
        lambda: "DELETE FROM g WHERE id = %d" % k,
        lambda: "UPDATE g SET cid = %s WHERE id = %d" % (maybe(rng), k),
        lambda: "DELETE FROM s WHERE id = %d" % k,
        lambda: "DELETE FROM s WHERE id > %d" % k,
        lambda: "UPDATE s SET id = %d WHERE id = %d" % (n, k),
        lambda: "UPDATE s SET up = %s WHERE id = %d" % (maybe(rng), k),
        lambda: "DELETE FROM q WHERE a = %d" % rng.randint(1, 3),
        lambda: "UPDATE q SET a = %s WHERE id = %d" % (maybe(rng, 3), k),
        lambda: "UPDATE q SET b = %s WHERE id = %d" % (maybe(rng, 3), k),
        lambda: "UPDATE r SET a = %s, b = %s WHERE id = %d" % (maybe(rng, 3), maybe(rng, 3), k),
        lambda: "INSERT INTO p VALUES (%d, %s, %d) ON CONFLICT (id) DO UPDATE SET u = excluded.u" % (
            k, maybe(rng), rng.randint(0, 9)),
        lambda: "INSERT INTO p VALUES (%d, %s, %d) ON CONFLICT (id) DO UPDATE SET v = excluded.v" % (
            k, maybe(rng), rng.randint(0, 9)),
    ]
    return rng.choice(choices)()


def snapshot_engine(engine):
    out = {}
    for name, columns in TABLES.items():
        out[name] = engine.run("SELECT %s FROM %s ORDER BY id" % (columns, name))
    return out


def snapshot_oracle(oracle):
    out = {}
    for name, columns in TABLES.items():
        out[name] = oracle.execute("SELECT %s FROM %s ORDER BY id" % (columns, name)).fetchall()
    return out


def main(path):
    rng = random.Random(20261211)
    engine = Engine(path)
    accepted = rejected = 0
    deferred_failures = [0]
    for round_ in range(160):
        oracle = sqlite3.connect(":memory:", isolation_level=None)
        oracle.execute("PRAGMA foreign_keys = ON")
        for name in DROP_ORDER:
            assert engine.run("DROP TABLE IF EXISTS %s" % name) == [], name
        indexes = [sql for sql in ["CREATE INDEX c_pid ON c (pid)", "CREATE INDEX c_pu ON c (pu)",
                                   "CREATE INDEX g_cid ON g (cid)", "CREATE INDEX s_up ON s (up)",
                                   "CREATE INDEX r_ba ON r (b, a)"]
                   if rng.random() < 0.5]
        for sql in schema(rng) + indexes + seed(rng):
            assert engine.run(sql) == [], (sql, engine.run(sql))
            try:
                oracle.execute(sql)
            except sqlite3.IntegrityError:
                assert False, sql
        transaction = rng.random() < 0.5
        if transaction:
            assert engine.run("BEGIN") == []
            oracle.execute("BEGIN")
            before = snapshot_oracle(oracle)
        for _ in range(40):
            sql = statement(rng)
            try:
                oracle.execute(sql)
                expected_ok = True
            except sqlite3.IntegrityError:
                expected_ok = False
            actual = engine.run(sql)
            failed = isinstance(actual, tuple) and actual[0] == "error"
            assert failed != expected_ok, (round_, sql, actual, snapshot_oracle(oracle))
            if failed:
                assert actual[1] == -8, (sql, actual)
                rejected += 1
            else:
                accepted += 1
            mine, theirs = snapshot_engine(engine), snapshot_oracle(oracle)
            assert mine == theirs, (round_, sql, mine, theirs)
        if transaction:
            end = rng.choice(["COMMIT", "COMMIT", "ROLLBACK"])
            result = engine.run(end)
            try:
                oracle.execute(end)
                committed = True
            except sqlite3.IntegrityError:
                # SQLite keeps the transaction open; this engine rolls back.
                oracle.execute("ROLLBACK")
                committed = False
                deferred_failures[0] += 1
            assert (result == []) == committed, (round_, end, result)
            if not committed:
                assert result[1] == -8, result
            mine, theirs = snapshot_engine(engine), snapshot_oracle(oracle)
            assert mine == theirs, (round_, end, mine, theirs)
            if end == "ROLLBACK" or not committed:
                assert theirs == before
        assert engine.run("SELECT COUNT(*) FROM information_schema.referential_constraints") == [(5,)]
        oracle.close()
    print("FOREIGN KEY checks passed: %d accepted, %d rejected, %d commits refused by deferred constraints"
          % (accepted, rejected, deferred_failures[0]))


if __name__ == "__main__":
    main(sys.argv[1])
