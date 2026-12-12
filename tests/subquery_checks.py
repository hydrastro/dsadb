"""CHECK constraints with subqueries (F671): random changes to a table and
the tables its CHECKs read, against a model of the rows; a statement that
would leave a row making a condition false fails with 23514 and changes
nothing."""
import glob
import importlib.util
import os
import random
import sys


def load_module(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


HERE = os.path.dirname(os.path.abspath(__file__))
dsadb = load_module(sys.argv[1] if len(sys.argv) > 1 else
                    glob.glob(os.path.join(HERE, "..", "build", "python", "dsadb*.so"))[0])


def attempt(db, sql, args=()):
    try:
        db.execute(sql, args) if args else db.execute(sql)
        return None
    except dsadb.Error as error:
        return error.sqlstate


def holds(codes, items, tree):
    for code, qty in items.values():
        # x IN (no rows) is false even for a NULL x; NULL IN (rows) is unknown.
        if (code is None and not codes) or (code is not None and code not in codes):
            return False
        if qty is not None and qty > len(codes) + 1:
            return False
    for node, parent in tree.items():
        if parent is not None and parent not in tree:
            return False
    return True


def run(seed):
    rng = random.Random(seed)
    db = dsadb.connect()
    db.execute("CREATE TABLE codes (code VARCHAR(4) PRIMARY KEY)")
    db.execute("CREATE TABLE items (id INTEGER PRIMARY KEY, code VARCHAR(4) "
               "CHECK (code IN (SELECT code FROM codes)), qty INTEGER)")
    db.execute("ALTER TABLE items ADD CONSTRAINT few CHECK (qty <= (SELECT COUNT(*) FROM codes) + 1)")
    db.execute("CREATE TABLE tree (id INTEGER PRIMARY KEY, parent INTEGER)")
    db.execute("ALTER TABLE tree ADD CONSTRAINT rooted CHECK "
               "(parent IS NULL OR EXISTS (SELECT 1 FROM tree AS t WHERE t.id = tree.parent))")
    codes, items, tree = set(), {}, {}
    names = ["a", "b", "c", "d", "e"]
    checks = refused = 0
    in_transaction = False
    saved = None
    for step in range(300):
        new_codes, new_items, new_tree = set(codes), dict(items), dict(tree)
        kind = rng.randrange(9)
        if kind == 0:
            c = rng.choice(names)
            sql, args = "INSERT INTO codes VALUES (?)", (c,)
            if c in new_codes:
                expect = "23505"
            else:
                new_codes.add(c)
                expect = None
        elif kind == 1:
            c = rng.choice(names)
            sql, args = "DELETE FROM codes WHERE code = ?", (c,)
            new_codes.discard(c)
            expect = None
        elif kind in (2, 3):
            rows = []
            for _ in range(rng.randint(1, 3)):
                k = rng.randint(1, 30)
                rows.append((k, rng.choice(names + [None, "zz"]), rng.choice([None, 0, 1, 2, 3, 6])))
            sql = "INSERT INTO items VALUES " + ", ".join(["(?, ?, ?)"] * len(rows))
            args = tuple(v for r in rows for v in r)
            keys = [r[0] for r in rows]
            if len(set(keys)) != len(keys) or any(k in new_items for k in keys):
                expect = "23505"
            else:
                for k, c, q in rows:
                    new_items[k] = (c, q)
                expect = None
        elif kind == 4:
            c = rng.choice(names + [None, "zz"])
            lo = rng.randint(1, 30)
            sql, args = "UPDATE items SET code = ? WHERE id >= ?", (c, lo)
            for k in new_items:
                if k >= lo:
                    new_items[k] = (c, new_items[k][1])
            expect = None
        elif kind == 5:
            k = rng.randint(1, 30)
            sql, args = "DELETE FROM items WHERE id <= ?", (k,)
            for key in list(new_items):
                if key <= k:
                    del new_items[key]
            expect = None
        elif kind == 6:
            node, parent = rng.randint(1, 12), rng.choice([None] + list(range(1, 13)))
            sql, args = "INSERT INTO tree VALUES (?, ?)", (node, parent)
            if node in new_tree:
                expect = "23505"
            else:
                new_tree[node] = parent
                expect = None
        elif kind == 7:
            node = rng.randint(1, 12)
            sql, args = "DELETE FROM tree WHERE id = ?", (node,)
            new_tree.pop(node, None)
            expect = None
        else:
            if not in_transaction:
                db.execute("START TRANSACTION")
                in_transaction, saved = True, (set(codes), dict(items), dict(tree))
            elif rng.random() < 0.5:
                db.execute("ROLLBACK")
                codes, items, tree = saved
                in_transaction = False
            else:
                db.execute("COMMIT")
                in_transaction = False
            continue
        if expect is None and not holds(new_codes, new_items, new_tree):
            expect = "23514"
        got = attempt(db, sql, args)
        assert got == expect, (seed, step, sql, args, got, expect, codes, items, tree)
        if got is None:
            codes, items, tree = new_codes, new_items, new_tree
        else:
            refused += 1
        checks += 1
        assert sorted(r[0] for r in db.execute("SELECT code FROM codes")) == sorted(codes)
        assert dict((r[0], (r[1], r[2])) for r in db.execute("SELECT id, code, qty FROM items")) == items
        assert dict(db.execute("SELECT id, parent FROM tree")) == tree
    if in_transaction:
        db.execute("COMMIT")
    return checks, refused


def rules():
    db = dsadb.connect()
    db.execute("CREATE TABLE codes (code VARCHAR(4) PRIMARY KEY)")
    db.execute("INSERT INTO codes VALUES ('a')")
    db.execute("CREATE TABLE items (id INTEGER, code VARCHAR(4) CHECK (code IN (SELECT code FROM codes)))")
    db.execute("INSERT INTO items VALUES (1, 'a')")
    assert attempt(db, "DROP TABLE codes") == "2BP01"
    assert attempt(db, "ALTER TABLE codes RENAME TO codes2") == "2BP01"
    assert db.execute("SELECT check_clause FROM information_schema.check_constraints "
                      "WHERE constraint_name = 'items_code_check'") == [("code IN (SELECT code FROM codes)",)]
    assert attempt(db, "ALTER TABLE items ADD CONSTRAINT none CHECK (code NOT IN (SELECT code FROM codes))") == "23514"
    db.execute("ALTER TABLE items ADD CONSTRAINT lax CHECK (code IN (SELECT 'z' FROM codes)) NOT ENFORCED")
    db.execute("INSERT INTO items VALUES (2, 'a')")
    db.execute("ALTER TABLE items DROP CONSTRAINT items_code_check")
    db.execute("INSERT INTO items VALUES (3, 'q')")
    assert attempt(db, "CREATE TABLE p (x INTEGER CHECK (x IN (SELECT ? FROM codes)))") is not None
    # A procedure's statements are checked as each ends.
    db.execute("CREATE TABLE kinds (k INTEGER PRIMARY KEY)")
    db.execute("CREATE TABLE things (k INTEGER CHECK (EXISTS (SELECT 1 FROM kinds WHERE kinds.k = things.k)))")
    db.execute("CREATE PROCEDURE add_thing(IN n INTEGER) BEGIN INSERT INTO things VALUES (n); END")
    assert attempt(db, "CALL add_thing(1)") == "23514"
    db.execute("INSERT INTO kinds VALUES (1)")
    db.execute("CALL add_thing(1)")
    assert db.execute("SELECT COUNT(*) FROM things") == [(1,)]
    return 9


if __name__ == "__main__":
    total = refused = 0
    for seed in range(12):
        c, r = run(seed)
        total += c
        refused += r
    print("subquery checks: %d statements over the model (%d refused), %d rule checks" % (total, refused, rules()))
