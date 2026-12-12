"""Oracle's hierarchical queries (CONNECT BY) against a Python model of
Oracle's rules on random forests and graphs with loops: depth-first
order with siblings by ORDER SIBLINGS BY (or by the PRIOR columns),
LEVEL, PRIOR, SYS_CONNECT_BY_PATH, CONNECT_BY_ROOT, CONNECT_BY_ISLEAF,
CONNECT_BY_ISCYCLE, NOCYCLE, the loop error, WHERE after the walk, LEVEL
bounds, walks upward and parameters. Then joins written as FROM a, b
WHERE a.x = b.y, which become hash joins, against SQLite."""
import glob
import importlib.util
import os
import random
import sqlite3
import sys


def load_module(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


HERE = os.path.dirname(os.path.abspath(__file__))
dsadb = load_module(sys.argv[1] if len(sys.argv) > 1 else
                    glob.glob(os.path.join(HERE, "..", "build", "python", "dsadb*.so"))[0])

checks = 0


class Loop(Exception):
    pass


def walk(rows, roots, children_of, key, cycle_key, nocycle):
    """The rows of a hierarchical query, depth first: (row, level, path of
    rows, is leaf, is cycle)."""
    out = []

    def visit(row, path):
        entry = [row, len(path), path, 1, 0]
        out.append(entry)
        for child in sorted(children_of(row, len(path) + 1), key=key):
            if cycle_key and any(cycle_key(child) == cycle_key(a) for a in path):
                if not nocycle:
                    raise Loop()
                entry[4] = 1
                continue
            entry[3] = 0
            visit(child, path + [child])

    for root in sorted(roots, key=key):
        visit(root, [root])
    return out


def nulls_first(value):
    return (0, 0) if value is None else (1, value)


def nulls_last(value):
    return (1, 0) if value is None else (0, value)


class Reverse:
    def __init__(self, key):
        self.key = key

    def __lt__(self, other):
        return self.key > other.key

    def __eq__(self, other):
        return self.key == other.key


def same(db, sql, want, args=()):
    global checks
    got = db.execute(sql, args)
    assert got == want, (sql, args, got[:12], want[:12])
    checks += 1


def fails(db, sql, state, args=()):
    global checks
    try:
        db.execute(sql, args)
    except dsadb.Error as error:
        assert error.sqlstate == state, (sql, error.sqlstate, str(error))
        checks += 1
        return
    raise AssertionError("no error: " + sql)


def path_text(path, field, separator):
    return "".join(separator + ("" if r[field] is None else str(r[field])) for r in path)


def forests(seed):
    rng = random.Random(seed)
    db = dsadb.connect(sort_memory=rng.choice([0, 512, 1 << 20]))
    db.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, parent INTEGER, v INTEGER, name VARCHAR(8))")
    n = rng.randint(1, 40)
    rows = []
    cyclic = rng.random() < 0.4
    for i in range(1, n + 1):
        parent = None if i == 1 or rng.random() < 0.15 else rng.randint(1, i - 1)
        if cyclic and rng.random() < 0.1:
            parent = rng.randint(1, n)
        row = {"id": i, "parent": parent, "v": rng.choice([None, 1, 2, 3, 4]),
               "name": None if rng.random() < 0.1 else rng.choice(["ann", "bo", "cy", "di", "ed"]) + str(i % 3)}
        rows.append(row)
        db.execute("INSERT INTO t VALUES (?, ?, ?, ?)", (row["id"], row["parent"], row["v"], row["name"]))

    def downward(row, level):
        return [c for c in rows if c["parent"] == row["id"]]

    def by_id(r):
        return r["id"]

    # The full walk from the roots, every pseudocolumn.
    sql = ("SELECT id, LEVEL, SYS_CONNECT_BY_PATH(id, '/'), CONNECT_BY_ROOT name, PRIOR name, CONNECT_BY_ISLEAF, "
           "SYS_CONNECT_BY_PATH(name, '>') FROM t START WITH parent IS NULL CONNECT BY PRIOR id = parent")
    try:
        want = [(r["id"], level, path_text(path, "id", "/"), path[0]["name"],
                 path[-2]["name"] if len(path) > 1 else None, leaf, path_text(path, "name", ">"))
                for r, level, path, leaf, cycle in
                walk(rows, [r for r in rows if r["parent"] is None], downward, by_id, by_id, False)]
        same(db, sql, want)
    except Loop:
        fails(db, sql, "22000")
    # NOCYCLE from chosen roots, with CONNECT_BY_ISCYCLE.
    starts = rng.sample(range(1, n + 1), min(n, rng.randint(1, 3)))
    sql = ("SELECT id, LEVEL, CONNECT_BY_ISLEAF, CONNECT_BY_ISCYCLE FROM t START WITH id IN (%s) "
           "CONNECT BY NOCYCLE PRIOR id = parent" % ", ".join(str(s) for s in starts))
    want = [(r["id"], level, leaf, cycle) for r, level, path, leaf, cycle in
            walk(rows, [r for r in rows if r["id"] in starts], downward, by_id, by_id, True)]
    same(db, sql, want)
    # Without NOCYCLE a loop is an error.
    sql = "SELECT id FROM t START WITH id = ? CONNECT BY PRIOR id = parent"
    try:
        want = [(r["id"],) for r, *_ in walk(rows, [rows[starts[0] - 1]], downward, by_id, by_id, False)]
        same(db, sql, want, (starts[0],))
    except Loop:
        fails(db, sql, "22000", (starts[0],))
    # ORDER SIBLINGS BY, NULLs last ascending and first descending.
    descending = rng.random() < 0.5
    sql = ("SELECT id FROM t START WITH id IN (%s) CONNECT BY NOCYCLE PRIOR id = parent ORDER SIBLINGS BY v%s, id"
           % (", ".join(str(s) for s in starts), " DESC" if descending else ""))
    if descending:
        def order(r):
            return (Reverse(nulls_last(r["v"])), r["id"])
    else:
        def order(r):
            return (nulls_last(r["v"]), r["id"])
    want = [(r["id"],) for r, *_ in walk(rows, [r for r in rows if r["id"] in starts], downward, order, by_id, True)]
    same(db, sql, want)
    # WHERE filters after the walk; LEVEL bounds it.
    bound = rng.randint(1, 4)
    sql = ("SELECT id, LEVEL, CONNECT_BY_ISLEAF FROM t WHERE v IS NOT NULL START WITH id IN (%s) "
           "CONNECT BY NOCYCLE PRIOR id = parent AND LEVEL <= %d" % (", ".join(str(s) for s in starts), bound))

    def bounded(row, level):
        return downward(row, level) if level <= bound else []
    want = [(r["id"], level, leaf) for r, level, path, leaf, cycle in
            walk(rows, [r for r in rows if r["id"] in starts], bounded, by_id, by_id, True) if r["v"] is not None]
    same(db, sql, want)
    # Upward from a row to its root.
    start = rng.randint(1, n)
    sql = "SELECT id, LEVEL FROM t START WITH id = %d CONNECT BY NOCYCLE id = PRIOR parent" % start

    def upward(row, level):
        return [c for c in rows if c["id"] == row["parent"]]

    def by_parent(r):
        return nulls_first(r["parent"])
    want = [(r["id"], level) for r, level, *_ in walk(rows, [rows[start - 1]], upward, by_parent, by_parent, True)]
    same(db, sql, want)
    # Every row a root; an aggregate over the walk.
    sql = "SELECT COUNT(*), MAX(LEVEL) FROM t CONNECT BY NOCYCLE PRIOR id = parent"
    full = walk(rows, rows, downward, by_id, by_id, True)
    same(db, sql, [(len(full), max(level for _, level, *_ in full))])
    db.close()
    return n


def rules():
    db = dsadb.connect()
    db.execute("CREATE TABLE emp (empno INTEGER PRIMARY KEY, ename VARCHAR(10), mgr INTEGER, sal INTEGER)")
    db.execute("INSERT INTO emp VALUES (1, 'king', NULL, 5000), (2, 'jones', 1, 2975), (3, 'blake', 1, 2850), "
               "(4, 'scott', 2, 3000), (5, 'adams', 4, 1100), (6, 'ford', 2, 3000), (7, 'allen', 3, 1600)")
    same(db, "SELECT LPAD(' ', 2 * (LEVEL - 1)) || ename FROM emp START WITH mgr IS NULL CONNECT BY PRIOR empno = mgr",
         [("king",), ("  jones",), ("    scott",), ("      adams",), ("    ford",), ("  blake",), ("    allen",)])
    same(db, "SELECT * FROM emp START WITH ename = 'jones' CONNECT BY PRIOR empno = mgr",
         [(2, "jones", 1, 2975), (4, "scott", 2, 3000), (5, "adams", 4, 1100), (6, "ford", 2, 3000)])
    same(db, "SELECT e.ename FROM emp e START WITH e.mgr IS NULL CONNECT BY PRIOR e.empno = e.mgr "
             "ORDER SIBLINGS BY e.ename DESC", [("king",), ("jones",), ("scott",), ("adams",), ("ford",), ("blake",),
                                                ("allen",)])
    same(db, "SELECT ename, LEVEL FROM emp START WITH mgr IS NULL CONNECT BY PRIOR empno = mgr ORDER BY LEVEL DESC, ename",
         [("adams", 4), ("allen", 3), ("ford", 3), ("scott", 3), ("blake", 2), ("jones", 2), ("king", 1)])
    same(db, "SELECT LEVEL FROM DUAL CONNECT BY LEVEL <= 4", [(1,), (2,), (3,), (4,)])
    same(db, "SELECT * FROM dual", [("X",)])
    same(db, "SELECT x.ename FROM (SELECT * FROM emp WHERE sal > 2000) x START WITH x.mgr IS NULL "
             "CONNECT BY PRIOR x.empno = x.mgr", [("king",), ("jones",), ("scott",), ("ford",), ("blake",)])
    # Parameters in START WITH and CONNECT BY keep their places.
    same(db, "SELECT ?, ename FROM emp START WITH empno = ? CONNECT BY PRIOR empno = mgr AND sal > ? ORDER BY ename",
         [("a", "ford"), ("a", "jones"), ("a", "king"), ("a", "scott")], ("a", 1, 2900))
    same(db, "SELECT ename FROM emp WHERE sal > ? START WITH mgr IS NULL CONNECT BY PRIOR empno = mgr",
         [("king",), ("jones",), ("scott",), ("ford",)], (2900,))
    fails(db, "SELECT ename FROM emp WHERE sal > ? START WITH empno = ? CONNECT BY PRIOR empno = mgr", "0A000", (1, 1))
    fails(db, "SELECT ename FROM emp, dual START WITH mgr IS NULL CONNECT BY PRIOR empno = mgr", "0A000")
    fails(db, "SELECT ename FROM emp START WITH PRIOR empno = 1 CONNECT BY PRIOR empno = mgr", "42601")
    fails(db, "SELECT ename FROM emp START WITH mgr IS NULL CONNECT BY PRIOR nosuch = mgr", "42703")
    # Views keep the query; * lists the item's columns.
    db.execute("CREATE VIEW chain AS SELECT ename, LEVEL AS depth, SYS_CONNECT_BY_PATH(ename, '/') AS path "
               "FROM emp START WITH empno = 2 CONNECT BY PRIOR empno = mgr")
    same(db, "SELECT * FROM chain WHERE depth = 3", [("adams", 3, "/jones/scott/adams")])
    same(db, "SELECT COUNT(*) FROM information_schema.columns WHERE table_name = 'chain'", [(3,)])
    db.close()


def joins(seed):
    """FROM a, b, c WHERE equalities and filters, with explicit joins
    among them, against SQLite."""
    rng = random.Random(500 + seed)
    ours = dsadb.connect()
    lite = sqlite3.connect(":memory:")
    for name in ("a", "b", "c"):
        sql = "CREATE TABLE %s (id INTEGER PRIMARY KEY, %s_x INTEGER, y INTEGER, s TEXT)" % (name, name)
        ours.execute(sql)
        lite.execute(sql)
        for i in range(rng.randint(0, 25)):
            row = (i, rng.choice([None, 0, 1, 2, 3]), rng.randint(0, 5), rng.choice([None, "p", "q"]))
            ours.execute("INSERT INTO %s VALUES (?, ?, ?, ?)" % name, row)
            lite.execute("INSERT INTO %s VALUES (?, ?, ?, ?)" % name, row)
    for _ in range(30):
        froms = rng.choice(["a, b", "a, b, c", "a JOIN b ON a.y = b.y, c", "a LEFT JOIN b ON a.id = b.b_x, c",
                            "a, b LEFT JOIN c ON b.y = c.c_x", "a, b RIGHT JOIN c ON b.id = c.y",
                            "a CROSS JOIN b, c", "a, b FULL JOIN c ON b.s = c.s"])
        names = [n for n in "abc" if n in froms.replace("JOIN", "").split()] or ["a", "b"]
        terms = []
        for _ in range(rng.randint(1, 3)):
            x, y = rng.sample([n for n in "abc" if (n + ",") in froms + "," or (" " + n + " ") in " " + froms + " "
                               or froms.endswith(n)], 2)
            left = rng.choice(["%s.id" % x, "%s.y" % x, "%s_x" % x, "%s.s" % x])
            right = rng.choice(["%s.id" % y, "%s.y" % y, "%s_x" % y, "%s.s" % y])
            if left.endswith(".s") != right.endswith(".s"):
                right = "%s.s" % y if left.endswith(".s") else "%s.y" % y
            terms.append("%s = %s" % (left, right))
        if rng.random() < 0.5:
            terms.append("a.y %s %d" % (rng.choice(["<", ">", "<>"]), rng.randint(0, 5)))
        if rng.random() < 0.3:
            terms.append("(a.id = 1 OR a.y = 2)")
        sql = "SELECT COUNT(*), SUM(a.id), MIN(a.y) FROM %s WHERE %s" % (froms, " AND ".join(terms))
        want = [tuple(r) for r in lite.execute(sql)]
        same(ours, sql, want)
    ours.close()
    lite.close()


total = sum(forests(seed) for seed in range(int(sys.argv[2]) if len(sys.argv) > 2 else 300))
rules()
for seed in range(60):
    joins(seed)
print("hierarchical queries: %d rows walked against the model, %d checks" % (total, checks))
