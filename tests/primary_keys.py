#!/usr/bin/env python3
"""PRIMARY KEY constraints of any type and width, and upserts on any key.

A primary key that is not one INTEGER column is a UNIQUE map flagged as
the primary key; its columns are NOT NULL. Random INSERT, upsert
(`ON CONFLICT (columns) DO UPDATE | NOTHING`), UPDATE and DELETE
statements run against sqlite3 on composite and TEXT keys, with a
composite foreign key that cascades; each statement must succeed or fail
on both engines, which must then hold the same rows. Fixed cases cover
ALTER TABLE ADD and DROP PRIMARY KEY, the information schema, named
INTEGER keys, persistence through the log, a checkpoint and reopening,
and stored images that break the rules."""
import collections
import ctypes as C
import os
import random
import shutil
import sqlite3
import sys
import tempfile
import zlib

from windows import Engine

SCHEMA = [
    ("CREATE TABLE p (a INTEGER, b TEXT, v INTEGER, PRIMARY KEY (a, b))",
     "CREATE TABLE p (a INTEGER NOT NULL, b TEXT NOT NULL, v INTEGER, PRIMARY KEY (a, b))"),
    ("CREATE TABLE s (k TEXT PRIMARY KEY, n INTEGER, UNIQUE (n))",
     "CREATE TABLE s (k TEXT NOT NULL PRIMARY KEY, n INTEGER, UNIQUE (n))"),
    ("CREATE TABLE c (id INTEGER PRIMARY KEY, x INTEGER, y TEXT, "
     "FOREIGN KEY (x, y) REFERENCES p ON DELETE CASCADE ON UPDATE CASCADE)",) * 2,
]
WORDS = ["x", "y", "z"]


def lit(v):
    return "NULL" if v is None else "'%s'" % v if isinstance(v, str) else str(v)


def expect(e, sql, expected):
    got = e.run(sql)
    if isinstance(expected, str):
        assert isinstance(got, tuple) and expected in got[2], (sql, got)
    elif isinstance(expected, int):
        assert isinstance(got, tuple) and got[1] == expected, (sql, got)
    else:
        assert got == expected, (sql, got, expected)


class Runner:
    def __init__(self, library, rng):
        self.e = Engine(library)
        self.lite = sqlite3.connect(":memory:", isolation_level=None)
        self.lite.execute("PRAGMA foreign_keys = ON")
        self.rng = rng
        self.stats = collections.Counter()
        for mine, theirs in SCHEMA:
            assert self.e.run(mine) == [], mine
            self.lite.execute(theirs)

    def compare(self):
        # The child's generated keys may differ: a failed insert uses one up.
        for sql in ("SELECT * FROM p", "SELECT * FROM s", "SELECT x, y FROM c"):
            mine = sorted(self.e.run(sql), key=repr)
            theirs = sorted(self.lite.execute(sql).fetchall(), key=repr)
            assert mine == theirs, (sql, mine, theirs)

    def key(self):
        rng = self.rng
        b = None if rng.random() < 0.03 else rng.choice(WORDS)
        return rng.randint(0, 4), b

    def row(self):
        a, b = self.key()
        return "(%d, %s, %d)" % (a, lit(b), self.rng.randint(0, 9))

    def statement(self):
        rng = self.rng
        roll = rng.random()
        if roll < 0.2:
            rows = [self.row() for _ in range(rng.randint(1, 3))]
            return "INSERT INTO p VALUES " + ", ".join(rows), "insert"
        if roll < 0.4:
            rows = [self.row() for _ in range(rng.randint(1, 3))]
            target = rng.choice(["(a, b)", "(b, a)", ""])
            if rng.random() < 0.25:
                return "INSERT INTO p VALUES %s ON CONFLICT %s DO NOTHING" % (", ".join(rows), target), "nothing"
            action = rng.choice(["v = p.v + excluded.v", "v = excluded.v * 2", "v = NULL",
                                 "v = p.v + 1 WHERE p.v < %d" % rng.randint(0, 9)])
            return "INSERT INTO p VALUES %s ON CONFLICT %s DO UPDATE SET %s" % (
                ", ".join(rows), target or "(a, b)", action), "upsert"
        if roll < 0.5:
            a, b = self.key()
            return "UPDATE p SET %s WHERE a = %d AND b = %s" % (
                rng.choice(["a = a + 1", "b = 'z'", "b = NULL", "a = %d, b = 'y'" % rng.randint(0, 4)]), a, lit(b)), \
                "update key"
        if roll < 0.6:
            return "UPDATE p SET v = v + 1 WHERE a > %d" % rng.randint(0, 4), "update"
        if roll < 0.7:
            return "DELETE FROM p WHERE a = %d AND (b = %s OR v > 5)" % (rng.randint(0, 4), lit(rng.choice(WORDS))), \
                "delete"
        if roll < 0.85:
            x, y = self.key()
            if rng.random() < 0.1:
                x = None
            return "INSERT INTO c (x, y) VALUES (%s, %s)" % (lit(x), lit(y)), "child"
        k = rng.choice(["a", "b", "c", "d"])
        n = rng.randint(0, 5)
        if rng.random() < 0.5:
            return "INSERT INTO s VALUES (%s, %d) ON CONFLICT (k) DO UPDATE SET n = excluded.n" % (lit(k), n), "upsert"
        if rng.random() < 0.5:
            return "INSERT INTO s VALUES (%s, %d) ON CONFLICT (n) DO UPDATE SET k = excluded.k" % (lit(k), n), "upsert"
        return "INSERT INTO s VALUES (%s, %d)" % (lit(k), n), "insert"

    def round(self):
        sql, kind = self.statement()
        got = self.e.run(sql)
        try:
            self.lite.execute(sql)
            theirs = None
        except sqlite3.IntegrityError as error:
            theirs = str(error)
        if theirs is None:
            assert got == [], (sql, got)
            self.stats[kind] += 1
        else:
            assert isinstance(got, tuple) and got[1] == -8, (sql, got, theirs)
            self.stats["refused"] += 1
        self.compare()


def random_rounds(library, rounds):
    totals = collections.Counter()
    for seed in range(4):
        runner = Runner(library, random.Random(seed))
        for _ in range(rounds // 4):
            runner.round()
        totals.update(runner.stats)
    return totals


def fixed(library):
    e = Engine(library)
    count = 0

    def case(sql, expected):
        nonlocal count
        expect(e, sql, expected)
        count += 1

    constraints = ("SELECT constraint_name, constraint_type FROM information_schema.table_constraints "
                   "WHERE table_name = '%s' ORDER BY 1")
    keys = ("SELECT constraint_name, column_name, ordinal_position FROM information_schema.key_column_usage "
            "WHERE table_name = '%s' ORDER BY 1, 3")
    nullable = "SELECT column_name, is_nullable FROM information_schema.columns WHERE table_name = '%s'"
    # Declarations.
    case("CREATE TABLE t (a INTEGER, b TEXT, c DATE, PRIMARY KEY (b, a))", [])
    case(constraints % "t", [("t_pkey", "PRIMARY KEY")])
    case(keys % "t", [("t_pkey", "b", 1), ("t_pkey", "a", 2)])
    case(nullable % "t", [("a", "NO"), ("b", "NO"), ("c", "YES")])
    case("INSERT INTO t VALUES (1, 'x', NULL), (2, 'x', NULL), (1, 'y', NULL)", [])
    case("INSERT INTO t VALUES (1, 'x', NULL)", 'duplicate key value violates unique constraint "t_pkey"')
    case("INSERT INTO t VALUES (NULL, 'x', NULL)", "violates not-null constraint")
    case("UPDATE t SET a = 2 WHERE b = 'x' AND a = 1", 'duplicate key value violates unique constraint "t_pkey"')
    case("UPDATE t SET a = a + 10", [])
    case("SELECT a, b FROM t ORDER BY b, a", [(11, "x"), (12, "x"), (11, "y")])
    case("CREATE TABLE d (day DATE CONSTRAINT days PRIMARY KEY, note TEXT)", [])
    case("INSERT INTO d VALUES (DATE '2020-01-01', 'a'), (DATE '2020-01-02', 'b')", [])
    case("INSERT INTO d VALUES (DATE '2020-01-01', 'c')", 'unique constraint "days"')
    case(constraints % "d", [("days", "PRIMARY KEY")])
    case("CREATE TABLE n (id INTEGER CONSTRAINT n_key PRIMARY KEY, v INTEGER)", [])
    case(constraints % "n", [("n_key", "PRIMARY KEY")])
    case(keys % "n", [("n_key", "id", 1)])
    case("CREATE TABLE big (k BIGINT, v INTEGER, CONSTRAINT big_k PRIMARY KEY (k))", [])
    case("INSERT INTO big (v) VALUES (1), (2)", [])
    case("SELECT * FROM big", [(1, 1), (2, 2)])
    case(constraints % "big", [("big_k", "PRIMARY KEY")])
    many = ", ".join("u%d INTEGER UNIQUE" % i for i in range(16))
    case("CREATE TABLE wide (%s, k TEXT PRIMARY KEY)" % many, "too many UNIQUE constraints")
    case("CREATE TABLE wide (%s, k TEXT, PRIMARY KEY (k))" % many, "too many UNIQUE constraints")
    case("CREATE TABLE wide (%s, k INTEGER PRIMARY KEY)" % many, [])
    case("CREATE TABLE dec (k DECIMAL(6, 2) PRIMARY KEY)", [])
    case("INSERT INTO dec VALUES (1.5), (1.50)", 'unique constraint "dec_pkey"')
    for sql, error in [
            ("CREATE TABLE bad (a INTEGER PRIMARY KEY, b TEXT PRIMARY KEY)", "multiple primary keys"),
            ("CREATE TABLE bad (a TEXT, PRIMARY KEY (a), PRIMARY KEY (a))", "multiple primary keys"),
            ("CREATE TABLE bad (a TEXT, PRIMARY KEY (a, a))", "duplicate PRIMARY KEY column"),
            ("CREATE TABLE bad (a TEXT, PRIMARY KEY (z))", "unknown primary key column"),
            ("CREATE TABLE bad (a TEXT, b TEXT, CONSTRAINT k PRIMARY KEY (a), CONSTRAINT k UNIQUE (b))",
             "duplicate constraint name"),
            ("CREATE TABLE bad (a INTEGER CONSTRAINT k PRIMARY KEY, b INTEGER CONSTRAINT k CHECK (b > 0))",
             "duplicate constraint name"),
            ("CREATE TABLE bad (a INTEGER CONSTRAINT k PRIMARY KEY, b INTEGER CONSTRAINT k UNIQUE)",
             "duplicate constraint name"),
            ("CREATE TABLE bad (a TEXT, PRIMARY KEY ())", -4),
            ("CREATE TABLE bad (a TEXT, PRIMARY KEY (%s))" % ", ".join(["a"] * 65), "too many PRIMARY KEY columns"),
            ("ALTER TABLE t ADD PRIMARY KEY (%s)" % ", ".join(["a"] * 65), "too many PRIMARY KEY columns"),
            ("INSERT INTO t VALUES (1, 'a', NULL) ON CONFLICT (%s) DO NOTHING" % ", ".join(["a"] * 65),
             "too many conflict target columns")]:
        case(sql, error)
    # Foreign keys reference the primary key by default, whatever its width.
    case("CREATE TABLE child (b TEXT, a INTEGER, FOREIGN KEY (b, a) REFERENCES t ON DELETE CASCADE)", [])
    case("INSERT INTO child VALUES ('x', 11), (NULL, 99)", [])
    case("INSERT INTO child VALUES ('x', 99)", "violates foreign key")
    case("SELECT constraint_name, unique_constraint_name FROM information_schema.referential_constraints "
         "WHERE constraint_name LIKE 'child%'", [("child_b_a_fkey", "t_pkey")])
    case("CREATE TABLE narrow (a INTEGER REFERENCES t)", "foreign key and primary key widths differ")
    case("CREATE TABLE keyless (a INTEGER)", [])
    case("CREATE TABLE narrow (a INTEGER REFERENCES keyless)", "referenced table has no primary key")
    case("CREATE TABLE refs_n (r INTEGER REFERENCES n)", [])
    case("SELECT unique_constraint_name FROM information_schema.referential_constraints "
         "WHERE constraint_name LIKE 'refs_n%'", [("n_key",)])
    case("DELETE FROM t WHERE a = 11 AND b = 'x'", [])
    case("SELECT * FROM child", [(None, 99)])
    # Dropping and adding a primary key.
    case("ALTER TABLE t DROP CONSTRAINT t_pkey", "cannot drop constraint t_pkey on table t because other")
    case("DROP TABLE child", [])
    case("ALTER TABLE t DROP CONSTRAINT t_pkey", [])
    case(constraints % "t", [])
    case(nullable % "t", [("a", "NO"), ("b", "NO"), ("c", "YES")])
    case("INSERT INTO t VALUES (12, 'x', NULL)", [])
    case("ALTER TABLE t ADD PRIMARY KEY (a, b)", 'could not create unique index "t_pkey"')
    case("DELETE FROM t WHERE a = 12 AND b = 'x' AND c IS NULL AND ROW_ID() = (SELECT MAX(ROW_ID()) FROM t)", [])
    case("ALTER TABLE t ALTER COLUMN c SET DEFAULT DATE '2000-01-01'", [])
    case("ALTER TABLE t ADD CONSTRAINT tk PRIMARY KEY (c)", 'column "c" of relation "t" contains null values')
    case("ALTER TABLE t ADD CONSTRAINT tk PRIMARY KEY (a, c)", 'column "c" of relation "t" contains null values')
    case("BEGIN", [])
    case("UPDATE t SET c = DATE '2020-01-01' + a", [])
    case("ALTER TABLE t ADD CONSTRAINT tk PRIMARY KEY (c)", [])
    case(nullable % "t", [("a", "NO"), ("b", "NO"), ("c", "NO")])
    case("ALTER TABLE t ADD PRIMARY KEY (a)", "multiple primary keys for table")
    case(constraints % "t", [("tk", "PRIMARY KEY")])
    case("ROLLBACK", [])
    case(nullable % "t", [("a", "NO"), ("b", "NO"), ("c", "YES")])
    case("BEGIN", [])
    case("UPDATE t SET c = DATE '2020-01-01' + a", [])
    case("ALTER TABLE t ADD CONSTRAINT tk PRIMARY KEY (a, c)", [])
    case(nullable % "t", [("a", "NO"), ("b", "NO"), ("c", "NO")])
    case("ROLLBACK", [])
    case(nullable % "t", [("a", "NO"), ("b", "NO"), ("c", "YES")])
    case("ALTER TABLE t ADD PRIMARY KEY (a, b)", [])
    case(constraints % "t", [("t_pkey", "PRIMARY KEY")])
    case("ALTER TABLE t ALTER COLUMN b DROP NOT NULL", "primary key columns are NOT NULL")
    case("ALTER TABLE t ALTER COLUMN c DROP NOT NULL", [])
    case("ALTER TABLE t ADD PRIMARY KEY (zz)", "unknown PRIMARY KEY column")
    case("ALTER TABLE t ADD PRIMARY KEY (a, a)", "duplicate PRIMARY KEY column")
    case("ALTER TABLE t ADD CONSTRAINT t_pkey UNIQUE (c)", "duplicate constraint name")
    # The table's own INTEGER key drops as any key does (refs_n holds this
    # one), and comes back with a rollback.
    case("ALTER TABLE n DROP CONSTRAINT n_key", "cannot drop constraint n_key on table n because other")
    case("CREATE TABLE free_n (id INTEGER CONSTRAINT free_key PRIMARY KEY)", [])
    case("BEGIN", [])
    case("ALTER TABLE free_n DROP CONSTRAINT free_key", [])
    case(constraints % "free_n", [])
    case("ROLLBACK", [])
    case(constraints % "free_n", [("free_key", "PRIMARY KEY")])
    case("ALTER TABLE n ADD CONSTRAINT n_key CHECK (v > 0)", "duplicate constraint name")
    case("ALTER TABLE n ADD PRIMARY KEY (v)", "multiple primary keys for table")
    # A key column goes with its key, as in PostgreSQL; a rollback brings both back.
    case("BEGIN", [])
    case("ALTER TABLE t DROP COLUMN a", [])
    case(constraints % "t", [])
    case("ROLLBACK", [])
    case(constraints % "t", [("t_pkey", "PRIMARY KEY")])
    # Upserts on any key.
    case("CREATE TABLE u (id INTEGER PRIMARY KEY, a INTEGER, b TEXT, n INTEGER, UNIQUE (a, b))", [])
    case("INSERT INTO u VALUES (1, 1, 'x', 0)", [])
    case("INSERT INTO u VALUES (2, 1, 'x', 0) ON CONFLICT (b, a) DO UPDATE SET n = u.n + 1", [])
    case("INSERT INTO u VALUES (1, 2, 'y', 0) ON CONFLICT (a, b) DO UPDATE SET n = u.n + 1",
         "duplicate key value violates unique constraint")
    case("INSERT INTO u VALUES (2, NULL, 'y', 0), (3, NULL, 'y', 0) ON CONFLICT (a, b) DO UPDATE SET n = 9", [])
    case("INSERT INTO u VALUES (1, 5, 'q', 0) ON CONFLICT (id) DO UPDATE SET n = 7", [])
    case("SELECT * FROM u ORDER BY id", [(1, 1, "x", 7), (2, None, "y", 0), (3, None, "y", 0)])
    case("INSERT INTO u VALUES (4, 1, 'x', 0) ON CONFLICT (a) DO UPDATE SET n = 1",
         "there is no unique or exclusion constraint matching the ON CONFLICT specification")
    case("INSERT INTO u VALUES (4, 1, 'x', 0) ON CONFLICT (a, b, n) DO UPDATE SET n = 1",
         "there is no unique or exclusion constraint matching the ON CONFLICT specification")
    case("INSERT INTO u VALUES (4, 1, 'x', 0) ON CONFLICT (nope) DO NOTHING", "unknown conflict target column")
    case("INSERT INTO u VALUES (1, 1, 'x', 0) ON CONFLICT (id, a) DO UPDATE SET n = 1",
         "there is no unique or exclusion constraint matching the ON CONFLICT specification")
    case("CREATE TABLE free (a INTEGER, b INTEGER)", [])
    case("INSERT INTO free VALUES (1, 1) ON CONFLICT DO UPDATE SET b = 2",
         "DO UPDATE needs a conflict target or a primary key")
    case("INSERT INTO free VALUES (1, 1) ON CONFLICT DO NOTHING", [])
    case("INSERT INTO t VALUES (11, 'y', NULL) ON CONFLICT DO UPDATE SET c = DATE '1999-12-31'", [])
    case("SELECT c FROM t WHERE a = 11 AND b = 'y'", [("1999-12-31",)])
    case("SELECT * FROM FINAL TABLE (INSERT INTO u VALUES (9, 1, 'x', 0) ON CONFLICT (a, b) "
         "DO UPDATE SET n = u.n + 100) AS f", [(1, 1, "x", 107)])
    return count


class Config(C.Structure):
    _fields_ = [("memory_limit", C.c_size_t), ("max_sql_bytes", C.c_size_t),
                ("max_expression_nodes", C.c_size_t), ("max_expression_depth", C.c_size_t),
                ("batch_rows", C.c_size_t), ("allocate", C.c_void_p), ("release", C.c_void_p),
                ("allocator_user", C.c_void_p)]


def live(library):
    """Keys and their names survive the log, a checkpoint and reopening;
    added and dropped keys replay."""
    e = Engine(library)
    lib = e.lib
    lib.db_open_live.argtypes = [C.c_void_p, C.c_char_p, C.POINTER(C.c_void_p)]
    lib.db_open_live.restype = C.c_int
    assert lib.db_close(e.db) == 0
    e.db = None
    path = tempfile.mkdtemp(prefix="dsadb-keys-")
    checks = ("SELECT table_name, constraint_name, constraint_type FROM information_schema.table_constraints "
              "ORDER BY 1, 2")
    try:
        def reopen():
            if e.db:
                assert lib.db_close(e.db) == 0
            e.db = C.c_void_p()
            assert lib.db_open_live(None, path.encode(), C.byref(e.db)) == 0
        reopen()
        for sql in ["CREATE TABLE a (x INTEGER, y TEXT, PRIMARY KEY (x, y))",
                    "CREATE TABLE b (id INTEGER CONSTRAINT b_id PRIMARY KEY, z TEXT)",
                    "CREATE TABLE c (k TEXT, v INTEGER)",
                    "INSERT INTO a VALUES (1, 'p'), (1, 'q')", "INSERT INTO c VALUES ('k', 1)",
                    "ALTER TABLE c ADD CONSTRAINT c_key PRIMARY KEY (k)"]:
            assert e.run(sql) == [], sql
        state = e.run(checks)
        assert state == [("a", "a_pkey", "PRIMARY KEY"), ("b", "b_id", "PRIMARY KEY"),
                         ("c", "c_key", "PRIMARY KEY")], state
        for step in range(3):
            reopen()
            assert e.run(checks) == state
            expect(e, "INSERT INTO a VALUES (1, 'p')", 'unique constraint "a_pkey"')
            expect(e, "INSERT INTO c VALUES (NULL, 2)", "violates not-null constraint")
            expect(e, "INSERT INTO c VALUES ('k', 2)", 'unique constraint "c_key"')
            assert e.run("INSERT INTO c VALUES ('k', 3) ON CONFLICT (k) DO UPDATE SET v = c.v + excluded.v") == []
            if step == 1:
                assert e.run("CHECKPOINT") == []
        assert e.run("SELECT * FROM c") == [("k", 10)]
        assert e.run("ALTER TABLE c DROP CONSTRAINT c_key") == []
        assert e.run("INSERT INTO c VALUES ('k', 1)") == []
        reopen()
        assert e.run("SELECT COUNT(*) FROM c") == [(2,)]
        assert e.run("SELECT is_nullable FROM information_schema.columns WHERE table_name = 'c' "
                     "AND column_name = 'k'") == [("NO",)]
        # A UNIQUE index stays an index, not a constraint.
        assert e.run("CREATE UNIQUE INDEX bz ON b (z)") == []
        reopen()
        assert e.run("SELECT COUNT(*) FROM information_schema.table_constraints WHERE constraint_name = 'bz'") == \
            [(0,)]
        assert e.run("DROP INDEX bz") == []
        assert lib.db_close(e.db) == 0
    finally:
        shutil.rmtree(path)
    return 4


def corrupt(library):
    """A stored primary key needs NOT NULL columns and is the only one; a
    stored key name needs an INTEGER key."""
    e = Engine(library)
    lib = e.lib
    lib.db_save_snapshot.argtypes = [C.c_void_p, C.c_char_p]
    lib.db_save_snapshot.restype = C.c_int
    lib.db_open_snapshot.argtypes = [C.c_void_p, C.c_char_p, C.POINTER(C.c_void_p)]
    lib.db_open_snapshot.restype = C.c_int
    for sql in ["CREATE TABLE tk (aa INTEGER, bb TEXT, cc INTEGER NOT NULL, CONSTRAINT kk PRIMARY KEY (aa, bb), "
                "CONSTRAINT uu UNIQUE (cc))",
                "CREATE TABLE ik (ii INTEGER CONSTRAINT nn PRIMARY KEY)",
                "INSERT INTO tk VALUES (1, 'b', 2)"]:
        assert e.run(sql) == [], sql
    path = tempfile.mktemp(prefix="dsadb-keys-", suffix=".snap")
    try:
        assert lib.db_save_snapshot(e.db, path.encode()) == 0
        image = bytearray(open(path, "rb").read())
        variants = [
            (b"\x02kk\x04", b"\x02kk\x06"),     # a primary key that is an index
            (b"\x02uu\x00", b"\x02uu\x04"),     # two primary keys
            (b"\x02aa\x01\x81", b"\x02aa\x01\x80"),  # a nullable key column
            (b"\x02ii\x01\x83", b"\x02ii\x01\x81"),  # a key name without an INTEGER key
            (b"\x00\x00\x00\x10\x02nn", b"\x00\x00\x00\x30\x02nn"),  # an unknown section bit
        ]
        for old, new in variants:
            at = image.find(old)
            assert at >= 0 and image.find(old, at + 1) < 0, old
            bad = bytearray(image)
            bad[at:at + len(old)] = new
            for page in range(0, len(bad), 4096):
                crc = zlib.crc32(bytes(bad[page:page + 4092])) & 0xFFFFFFFF
                bad[page + 4092:page + 4096] = crc.to_bytes(4, "little")
            open(path, "wb").write(bytes(bad))
            db = C.c_void_p()
            assert lib.db_open_snapshot(None, path.encode(), C.byref(db)) == -13, new
        open(path, "wb").write(bytes(image))
        db = C.c_void_p()
        assert lib.db_open_snapshot(None, path.encode(), C.byref(db)) == 0
        assert lib.db_close(db) == 0
    finally:
        os.remove(path)
    return len(variants)


def main():
    library = sys.argv[1] if len(sys.argv) > 1 else "build/libdsadb.so"
    rounds = int(sys.argv[2]) if len(sys.argv) > 2 else 3000
    totals = random_rounds(library, rounds)
    count = fixed(library) + live(library) + corrupt(library)
    print("primary keys: %d inserts, %d upserts, %d DO NOTHING, %d key updates, %d updates, %d deletes, "
          "%d child rows, %d refused; %d fixed cases" %
          (totals["insert"], totals["upsert"], totals["nothing"], totals["update key"], totals["update"],
           totals["delete"], totals["child"], totals["refused"], count))


if __name__ == "__main__":
    main()
