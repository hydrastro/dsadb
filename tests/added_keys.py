#!/usr/bin/env python3
"""A PRIMARY KEY added by ALTER TABLE as the table's own INTEGER key.

pgbench and pg_restore create their tables without keys, load the rows
and then run ALTER TABLE ... ADD PRIMARY KEY. A key on one INTEGER or
BIGINT column becomes the table's own, as CREATE TABLE makes it, so
ranges, key order and point lookups read its map; DROP CONSTRAINT takes
it away again. Random rounds of inserts (duplicates where no key refuses
them), updates of values and keys, deletes, ADD and DROP of the key,
transactions that commit or roll back, VACUUM and reopening a live store
compare the rows with a model after every statement, check the plans of
a range and a point lookup, the constraint the information schema shows
and the integrity check. A copy that replays the store's change stream
makes and drops the key as the store did, and answers the same. A key
whose column holds a duplicate or a NULL is refused, a key another
table's foreign key references does not drop, and a key on TEXT or on
two columns stays a UNIQUE map.

Usage: added_keys.py PYTHON_MODULE LIBDSADB [ROUNDS]
"""
import ctypes
import importlib.util
import os
import random
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

CHECKS = [0]
RANGE = "SELECT count(*), sum(v) FROM k WHERE id BETWEEN ? AND ?"
POINT = "SELECT v, w FROM k WHERE id = ?"


def check(got, want, context):
    CHECKS[0] += 1
    assert got == want, (context, got, want)


def load(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def fails(db, sql, args=()):
    try:
        db.execute(sql, args)
    except Exception as e:
        return str(e)
    return None


class Round:
    """The table k and its model: rows (id, v, w) in a list, since without
    a key two rows may share an id."""

    def __init__(self, dsadb, path, rng, kind):
        self.dsadb, self.path, self.rng, self.kind = dsadb, path, rng, kind
        self.db = dsadb.connect(live=path, memory_limit=1 << 28)
        self.db.execute("CREATE TABLE k (id %s NOT NULL, v INTEGER, w TEXT)" % kind)
        self.rows = []
        for i in self.rng.sample(range(1, 400), 120):
            self.db.execute("INSERT INTO k VALUES (?, ?, ?)", (i, i % 7, "w%d" % i))
            self.rows.append((i, i % 7, "w%d" % i))
        self.keyed = False
        self.saved = None        # (rows, keyed) at BEGIN

    def unique(self):
        ids = [r[0] for r in self.rows]
        return len(ids) == len(set(ids))

    def verify(self, context):
        got = sorted(self.db.execute("SELECT id, v, w FROM k"))
        check(got, sorted(self.rows), ("rows", context))
        lo = self.rng.randint(1, 300)
        want = [r for r in self.rows if lo <= r[0] <= lo + 60]
        check(self.db.execute(RANGE, (lo, lo + 60)), [(len(want), sum(r[1] for r in want) if want else None)],
              ("a range", context))
        plan = self.db.execute("EXPLAIN " + RANGE.replace("?", "1", 1).replace("?", "61"))[0][0]
        check("PRIMARY KEY RANGE" in plan, self.keyed, ("the range's plan", context, plan))
        if self.rows:
            r = self.rng.choice(self.rows)
            check(sorted(self.db.execute(POINT, (r[0],))), sorted((x[1], x[2]) for x in self.rows if x[0] == r[0]),
                  ("a point", context))
        kinds = self.db.execute("SELECT constraint_type FROM information_schema.table_constraints "
                                "WHERE table_name = 'k'")
        check(kinds, [("PRIMARY KEY",)] if self.keyed else [], ("the constraint", context))

    def step(self, n):
        rng, db = self.rng, self.db
        op = rng.choice(["insert"] * 4 + ["update"] * 3 + ["key"] * 2 + ["delete"] * 2 +
                        ["add", "add", "drop", "txn", "vacuum", "reopen", "integrity"])
        context = (n, op, self.kind, self.keyed)
        if op == "insert":
            i = rng.choice([rng.randint(1, 450), rng.choice(self.rows)[0] if self.rows else 1])
            row = (i, rng.randint(0, 9), "n%d" % n)
            error = fails(db, "INSERT INTO k VALUES (?, ?, ?)", row)
            taken = any(r[0] == i for r in self.rows)
            check(error is not None, self.keyed and taken, ("insert", context, error))
            if error is None:
                self.rows.append(row)
        elif op == "update" and self.rows:
            i = rng.choice(self.rows)[0]
            db.execute("UPDATE k SET v = v + 1 WHERE id = ?", (i,))
            self.rows = [(r[0], r[1] + 1, r[2]) if r[0] == i else r for r in self.rows]
        elif op == "key" and self.rows:
            i, j = rng.choice(self.rows)[0], rng.randint(1, 450)
            error = fails(db, "UPDATE k SET id = ? WHERE id = ?", (j, i))
            clash = self.keyed and j != i and any(r[0] == j for r in self.rows)
            check(error is not None, clash, ("a key's update", context, error))
            if error is None:
                self.rows = [(j, r[1], r[2]) if r[0] == i else r for r in self.rows]
        elif op == "delete" and self.rows:
            i = rng.choice(self.rows)[0]
            db.execute("DELETE FROM k WHERE id = ?", (i,))
            self.rows = [r for r in self.rows if r[0] != i]
        elif op == "add":
            error = fails(db, "ALTER TABLE k ADD CONSTRAINT k_pkey PRIMARY KEY (id)")
            check(error is None, not self.keyed and self.unique(), ("ADD PRIMARY KEY", context, error))
            if error is None:
                self.keyed = True
        elif op == "drop":
            error = fails(db, "ALTER TABLE k DROP CONSTRAINT k_pkey")
            check(error is None, self.keyed, ("DROP CONSTRAINT", context, error))
            self.keyed = False
        elif op == "txn":
            if self.saved is None:
                db.execute("BEGIN")
                self.saved = (list(self.rows), self.keyed)
            else:
                if rng.random() < 0.5:
                    db.execute("COMMIT")
                else:
                    db.execute("ROLLBACK")
                    self.rows, self.keyed = self.saved
                self.saved = None
        elif op == "vacuum" and self.saved is None:
            db.execute("VACUUM")
        elif op == "reopen" and self.saved is None:
            db.close()
            self.db = self.dsadb.connect(live=self.path, memory_limit=1 << 28)
        elif op == "integrity" and self.saved is None:
            db.integrity_check()
        self.verify(context)

    def finish(self):
        if self.saved is not None:
            self.db.execute("COMMIT")
            self.saved = None
        self.db.integrity_check()
        self.db.close()


def rounds(dsadb, root, count, rng):
    for n in range(count):
        r = Round(dsadb, os.path.join(root, "r%d" % n), rng, rng.choice(["INTEGER", "BIGINT"]))
        for s in range(160):
            r.step(s)
        r.finish()


def fixed(dsadb, root):
    db = dsadb.connect(live=os.path.join(root, "fixed"), memory_limit=1 << 28)
    db.execute("CREATE TABLE d (id INTEGER NOT NULL, v INTEGER)")
    db.execute("INSERT INTO d VALUES (1, 1), (1, 2)")
    check('could not create unique index "d_pkey"' in (fails(db, "ALTER TABLE d ADD PRIMARY KEY (id)") or ""), True,
          "a duplicate refuses it")
    db.execute("CREATE TABLE z (id INTEGER, v INTEGER)")
    db.execute("INSERT INTO z VALUES (NULL, 1)")
    check('column "id" of relation "z" contains null values' in (fails(db, "ALTER TABLE z ADD PRIMARY KEY (id)") or ""),
          True, "a NULL refuses it")
    db.integrity_check()
    # A key another table references stays.
    db.execute("CREATE TABLE p (id INTEGER NOT NULL)")
    db.execute("INSERT INTO p SELECT g FROM generate_series(1, 50) g")
    db.execute("ALTER TABLE p ADD CONSTRAINT p_key PRIMARY KEY (id)")
    db.execute("CREATE TABLE c (pid INTEGER REFERENCES p (id))")
    db.execute("INSERT INTO c VALUES (3)")
    check("other objects depend on it" in (fails(db, "ALTER TABLE p DROP CONSTRAINT p_key") or ""), True,
          "a referenced key stays")
    check(fails(db, "INSERT INTO c VALUES (99)") is not None, True, "the foreign key reads the key")
    # TEXT and two columns stay UNIQUE maps; the plans say so.
    db.execute("CREATE TABLE t (name TEXT NOT NULL, a INTEGER NOT NULL, b INTEGER NOT NULL)")
    db.execute("INSERT INTO t VALUES ('x', 1, 1), ('y', 2, 2)")
    db.execute("ALTER TABLE t ADD PRIMARY KEY (name)")
    check("INTEGER PRIMARY KEY" in db.execute("EXPLAIN SELECT * FROM t WHERE a = 1")[0][0], False, "a TEXT key")
    db.execute("CREATE TABLE ab (a INTEGER NOT NULL, b INTEGER NOT NULL)")
    db.execute("INSERT INTO ab VALUES (1, 1), (1, 2)")
    db.execute("ALTER TABLE ab ADD PRIMARY KEY (a, b)")
    check("duplicate" in (fails(db, "INSERT INTO ab VALUES (1, 2)") or ""), True, "two columns, a UNIQUE map")
    # An omitted key is numbered after the largest, as CREATE TABLE's key.
    db.execute("INSERT INTO p (id) VALUES (DEFAULT)")
    check(db.execute("SELECT max(id) FROM p"), [(51,)], "a key numbered")
    # A wide range reads a current column mirror; after a write, the key.
    db.execute("CREATE TABLE m (id INTEGER NOT NULL, v INTEGER)")
    db.execute("INSERT INTO m SELECT g, g % 5 FROM generate_series(1, 4000) g")
    db.execute("ALTER TABLE m ADD PRIMARY KEY (id)")
    wide = "SELECT count(*), sum(v) FROM m WHERE id BETWEEN 100 AND 1100"
    want = [(1001, sum(g % 5 for g in range(100, 1101)))]
    for _ in range(2):
        db.execute("SELECT sum(v) FROM m")
    check(("USED COLUMN MIRROR" in db.execute("EXPLAIN ANALYZE " + wide)[0][0], db.execute(wide)), (True, want),
          "a wide range on a current mirror")
    db.execute("UPDATE m SET v = v + 5 WHERE id = 1")
    check(("USED KEY RANGE" in db.execute("EXPLAIN ANALYZE " + wide)[0][0], db.execute(wide)), (True, want),
          "a wide range after a write")
    narrow = "SELECT count(*) FROM m WHERE id BETWEEN 100 AND 110"
    check("USED KEY RANGE" in db.execute("EXPLAIN ANALYZE " + narrow)[0][0], True, "a narrow range")
    # Key order with a limit reads the key.
    plan = db.execute("EXPLAIN SELECT id FROM p ORDER BY id LIMIT 3")[0][0]
    check("KEY" in plan, True, ("key order", plan))
    check(db.execute("SELECT id FROM p ORDER BY id LIMIT 3"), [(1,), (2,), (3,)], "key order's rows")
    db.integrity_check()
    db.close()


Record = None


def replay(library, root, rng):
    """A copy applying the store's change stream follows the key's ADD and
    DROP, a rolled back one too."""
    import replication as rp
    from concurrency import Database, Engine
    engine = Engine(library)
    rp.bind(engine.lib)
    lib = engine.lib
    vp = ctypes.c_void_p
    lib.db_save_snapshot.argtypes = [vp, ctypes.c_char_p]
    lib.db_save_snapshot.restype = ctypes.c_int
    lib.db_open_snapshot_sized.argtypes = [vp, ctypes.c_size_t, ctypes.c_char_p, ctypes.POINTER(vp)]
    lib.db_open_snapshot_sized.restype = ctypes.c_int
    lib.db_reader_copy_begin.argtypes = [vp, ctypes.c_ulong]
    lib.db_reader_copy_begin.restype = ctypes.c_int
    primary = rp.Primary(engine, os.path.join(root, "primary"), os.path.join(root, "archive"))
    primary.db.run("CREATE TABLE k (id INTEGER NOT NULL, v INTEGER)")
    primary.db.run("INSERT INTO k SELECT g, g FROM generate_series(1, 300) g")
    primary.db.run("VACUUM")
    snap = os.path.join(root, "copy.snap")
    check(lib.db_save_snapshot(primary.db.handle, snap.encode()), 0, "the copy's snapshot")
    serial = primary.serial()
    primary.records.clear()
    copy = Database.__new__(Database)
    copy.e = engine
    copy.handle = vp()
    check(lib.db_open_snapshot_sized(None, 0, snap.encode(), ctypes.byref(copy.handle)), 0, "the copy opens")
    check(lib.db_reader_copy_begin(copy.handle, serial), 0, "the copy begins")
    statements = [
        "ALTER TABLE k ADD CONSTRAINT k_pkey PRIMARY KEY (id)",
        "UPDATE k SET v = v + 1 WHERE id = 7",
        "DELETE FROM k WHERE id = 9",
        "BEGIN", "ALTER TABLE k DROP CONSTRAINT k_pkey", "INSERT INTO k VALUES (9, 0)", "ROLLBACK",
        "INSERT INTO k VALUES (9, 1)",
        "ALTER TABLE k DROP CONSTRAINT k_pkey",
        "INSERT INTO k VALUES (9, 2)",
        "DELETE FROM k WHERE id = 9 AND v = 2",
        "ALTER TABLE k ADD PRIMARY KEY (id)",
    ]
    plan = "EXPLAIN SELECT count(*) FROM k WHERE id BETWEEN 10 AND 80"
    inside = False
    keyed = []
    for sql in statements:
        primary.db.run(sql)
        inside = sql == "BEGIN" or (inside and sql != "ROLLBACK")
        if inside:
            continue
        # Between transactions: the copy has what the store committed.
        rp.apply(engine, copy, primary.records)
        primary.records.clear()
        check(sorted(copy.run("SELECT id, v FROM k")), sorted(primary.db.run("SELECT id, v FROM k")),
              ("the copy's rows", sql))
        mine = copy.run(plan)[0][0].split(" |")[0]
        check(mine, primary.db.run(plan)[0][0].split(" |")[0], ("the copy's plan", sql))
        keyed.append("PRIMARY KEY RANGE" in mine)
    check(keyed, [True, True, True, True, True, False, False, False, True], "the copy's key, then none, then again")
    check(lib.db_integrity_check(copy.handle), 0, "the copy's integrity")
    primary.close()


def main():
    dsadb = load(os.path.abspath(sys.argv[1]))
    library = os.path.abspath(sys.argv[2])
    count = int(sys.argv[3]) if len(sys.argv) > 3 else 6
    rng = random.Random(int(os.environ.get("DSADB_TEST_SEED", "11")))
    with tempfile.TemporaryDirectory() as root:
        rounds(dsadb, root, count, rng)
        fixed(dsadb, root)
        replay(library, root, rng)
    print("added keys: %d checks passed" % CHECKS[0])


if __name__ == "__main__":
    main()
