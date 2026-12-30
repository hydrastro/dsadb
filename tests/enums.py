"""Enumerated types: CREATE TYPE ... AS ENUM orders labels as declared.
Random types and rows are compared with a Python model through
comparisons with literals, parameters and columns, ORDER BY, MIN and
MAX, GROUP BY, BETWEEN, IN, GREATEST, derived tables and windows; then
the rules: invalid labels (22P02, a MySQL ENUM's 23514), ALTER TYPE
... ADD VALUE, DROP TYPE, MySQL's inline ENUM, and the live store, a
snapshot and the paged reader."""
import glob
import importlib.util
import os
import random
import shutil
import sys
import tempfile


def load_module(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


HERE = os.path.dirname(os.path.abspath(__file__))
dsadb = load_module(sys.argv[1] if len(sys.argv) > 1 else
                    glob.glob(os.path.join(HERE, "..", "build", "python", "dsadb*.so"))[0])

checks = 0


def same(db, sql, want, args=()):
    global checks
    got = db.execute(sql, args)
    assert got == want, (sql, args, got[:10], want[:10])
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


WORDS = ["zeta", "alpha", "mid", "b", "a", "low", "high", "x y", "it's", "Été", "ok", "Z", "aa"]


def quoted(text):
    return "'" + text.replace("'", "''") + "'"


def modeled(seed):
    rng = random.Random(seed)
    db = dsadb.connect(sort_memory=rng.choice([0, 512, 1 << 20]))
    labels = rng.sample(WORDS, rng.randint(1, 8))
    rank = {label: i for i, label in enumerate(labels)}
    db.execute("CREATE TYPE level AS ENUM (%s)" % ", ".join(quoted(l) for l in labels))
    db.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, a level, b level)")
    rows = []
    for i in range(rng.randint(0, 40)):
        row = (i, rng.choice(labels + [None]), rng.choice(labels + [None]))
        rows.append(row)
        db.execute("INSERT INTO t VALUES (?, ?, ?)", row)

    def key(value):
        return (0, 0) if value is None else (1, rank[value])
    same(db, "SELECT id FROM t ORDER BY a, id", [(r[0],) for r in sorted(rows, key=lambda r: (key(r[1]), r[0]))])
    same(db, "SELECT id FROM t ORDER BY a DESC, id",
         [(r[0],) for r in sorted(rows, key=lambda r: ((-key(r[1])[0], -key(r[1])[1]), r[0]))])
    present = [r[1] for r in rows if r[1] is not None]
    same(db, "SELECT MIN(a), MAX(a) FROM t",
         [(min(present, key=rank.get), max(present, key=rank.get)) if present else (None, None)])
    groups = sorted({r[1] for r in rows}, key=key)
    same(db, "SELECT a, COUNT(*) FROM t GROUP BY a ORDER BY a",
         [(g, sum(1 for r in rows if r[1] == g)) for g in groups])
    same(db, "SELECT id FROM t WHERE a < b ORDER BY id",
         [(r[0],) for r in rows if r[1] is not None and r[2] is not None and rank[r[1]] < rank[r[2]]])
    same(db, "SELECT id FROM (SELECT id, a FROM t) x WHERE x.a >= ALL (SELECT a FROM t WHERE a IS NOT NULL) "
             "ORDER BY id",
         [(r[0],) for r in rows if not present or (r[1] is not None and all(rank[r[1]] >= rank[p] for p in present))])
    same(db, "SELECT id, RANK() OVER (ORDER BY a) FROM t ORDER BY id",
         [(r[0], 1 + sum(1 for q in rows if key(q[1]) < key(r[1]))) for r in rows])
    for _ in range(8):
        x, y = rng.choice(labels), rng.choice(labels)
        op = rng.choice(["<", "<=", ">", ">=", "=", "<>"])
        test = {"<": lambda p, q: p < q, "<=": lambda p, q: p <= q, ">": lambda p, q: p > q,
                ">=": lambda p, q: p >= q, "=": lambda p, q: p == q, "<>": lambda p, q: p != q}[op]
        same(db, "SELECT id FROM t WHERE a %s %s ORDER BY id" % (op, quoted(x)),
             [(r[0],) for r in rows if r[1] is not None and test(rank[r[1]], rank[x])])
        same(db, "SELECT id FROM t WHERE ? %s a ORDER BY id" % op,
             [(r[0],) for r in rows if r[1] is not None and test(rank[x], rank[r[1]])], (x,))
        same(db, "SELECT id FROM t WHERE a BETWEEN %s AND %s ORDER BY id" % (quoted(x), quoted(y)),
             [(r[0],) for r in rows if r[1] is not None and rank[x] <= rank[r[1]] <= rank[y]])
        same(db, "SELECT id FROM t WHERE a IN (%s, %s) ORDER BY id" % (quoted(x), quoted(y)),
             [(r[0],) for r in rows if r[1] in (x, y)])
        same(db, "SELECT id, GREATEST(a, %s) FROM t ORDER BY id" % quoted(x),
             [(r[0], x if r[1] is None or rank[x] >= rank[r[1]] else r[1]) for r in rows])
    fails(db, "SELECT id FROM t WHERE a = 'no such label'", "22P02")
    fails(db, "INSERT INTO t VALUES (1000, 'no such label', NULL)", "22P02")
    db.close()
    return len(rows)


def rules(folder):
    db = dsadb.connect()
    db.execute("CREATE TYPE mood AS ENUM ('sad', 'ok', 'happy')")
    db.execute("CREATE TABLE person (name TEXT, m mood)")
    db.execute("INSERT INTO person VALUES ('Moe', 'happy'), ('Larry', 'sad'), ('Curly', 'ok')")
    same(db, "SELECT name FROM person ORDER BY m", [("Larry",), ("Curly",), ("Moe",)])
    same(db, "SELECT name FROM person WHERE m >= CAST('ok' AS mood) ORDER BY m", [("Curly",), ("Moe",)])
    db.execute("ALTER TYPE mood ADD VALUE 'ecstatic' AFTER 'happy'")
    db.execute("ALTER TYPE mood ADD VALUE 'meh' BEFORE 'ok'")
    db.execute("ALTER TYPE mood ADD VALUE IF NOT EXISTS 'ok'")
    fails(db, "ALTER TYPE mood ADD VALUE 'ok'", "42710")
    db.execute("INSERT INTO person VALUES ('Shemp', 'meh'), ('Joe', 'ecstatic')")
    same(db, "SELECT name FROM person ORDER BY m",
         [("Larry",), ("Shemp",), ("Curly",), ("Moe",), ("Joe",)])
    fails(db, "DROP TYPE mood", "2BP01")
    db.execute("CREATE TYPE color AS ENUM ('red', 'green')")
    db.execute("CREATE TABLE paint (c color, m mood)")
    fails(db, "SELECT * FROM paint WHERE c = m", "42883")
    # A composite type is no enumerated type (tests/pg_compat.py's composite_types).
    db.execute("CREATE TYPE pair AS (a INTEGER)")
    fails(db, "ALTER TYPE pair ADD VALUE 'x'", "42809")
    db.execute("DROP TYPE pair")
    fails(db, "CREATE TYPE dup AS ENUM ('a', 'a')", "42710")
    db.execute("DROP TABLE paint")
    db.execute("DROP TYPE color")
    same(db, "SELECT COUNT(*) FROM information_schema.domains WHERE domain_name = 'color'", [(0,)])
    # MySQL's inline ENUM: the labels, checked; ordered as strings.
    db.execute("CREATE TABLE shirts (name VARCHAR(20), size ENUM('small', 'medium', 'large'))")
    db.execute("INSERT INTO shirts VALUES ('t', 'medium'), ('u', 'large')")
    fails(db, "INSERT INTO shirts VALUES ('v', 'huge')", "23514")
    same(db, "SELECT size FROM shirts ORDER BY size", [("large",), ("medium",)])
    db.close()
    live = os.path.join(folder, "live")
    snap = os.path.join(folder, "e.snap")
    db = dsadb.connect(live=live)
    db.execute("CREATE TYPE size AS ENUM ('s', 'm', 'l')")
    db.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, z size)")
    db.execute("INSERT INTO t VALUES (1, 'l'), (2, 's'), (3, 'm')")
    db.execute("CHECKPOINT")
    db.execute("ALTER TYPE size ADD VALUE 'xl'")
    db.execute("INSERT INTO t VALUES (4, 'xl')")
    db.save(snap)
    db.close()
    for opened in (dsadb.connect(live=live), dsadb.connect(load=snap), dsadb.connect(snapshot=snap)):
        same(opened, "SELECT id FROM t ORDER BY z", [(2,), (3,), (1,), (4,)])
        same(opened, "SELECT id FROM t WHERE z > 'm' ORDER BY id", [(1,), (4,)])
        opened.close()


folder = tempfile.mkdtemp()
try:
    total = sum(modeled(seed) for seed in range(int(sys.argv[2]) if len(sys.argv) > 2 else 200))
    rules(folder)
finally:
    shutil.rmtree(folder, ignore_errors=True)
print("enumerated types: %d rows compared with the model, %d checks" % (total, checks))
