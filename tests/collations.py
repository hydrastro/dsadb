"""Collations (SQL:2023 F690). ASCII strings under NOCASE, RTRIM and the
default compare with SQLite's collations of those names, through
comparisons, ORDER BY, DISTINCT, GROUP BY, joins, IN, EXISTS, scalar
subqueries, set operations, windows, CASE, LIKE and UNIQUE constraints.
Unicode strings under NOCASE, NOACCENT and UNICODE compare with Python
models of their rules. Rules: COLLATE's precedence, CREATE and DROP
COLLATION, information_schema, ALTER and the stored collations of a
live store, a snapshot and the paged reader."""
import glob
import importlib.util
import os
import random
import shutil
import sqlite3
import sys
import tempfile
import unicodedata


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
    assert got == want, (sql, args, got, want)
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


# ---------------------------------------------------------------- SQLite

ASCII = "aAbBcCzZ_09 -"


def ascii_text(rng):
    n = rng.choice([0, 1, 2, 2, 3, 3, 4])
    text = "".join(rng.choice(ASCII) for _ in range(n))
    if rng.random() < 0.3:
        text += " " * rng.randint(1, 2)
    return text


def tuples(rows):
    return [tuple(r) for r in rows]


def compared(seed):
    """Random rows and queries, against SQLite's NOCASE, RTRIM and BINARY."""
    rng = random.Random(seed)
    ours = dsadb.connect(sort_memory=rng.choice([0, 512, 1 << 20]))
    lite = sqlite3.connect(":memory:", isolation_level=None)
    for db in (ours, lite):
        db.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, a TEXT COLLATE NOCASE, b TEXT COLLATE RTRIM, c TEXT)")
        db.execute("CREATE TABLE u (id INTEGER PRIMARY KEY, a TEXT COLLATE NOCASE, c TEXT)")
    if rng.random() < 0.5:
        for db in (ours, lite):
            db.execute("CREATE INDEX t_c ON t (c)")
            db.execute("CREATE INDEX u_c ON u (c)")
    rows = rng.randint(5, 60)
    for i in range(rows):
        row = (i, ascii_text(rng), ascii_text(rng), ascii_text(rng))
        if rng.random() < 0.05:
            row = (i, None, None, None)
        ours.execute("INSERT INTO t VALUES (?, ?, ?, ?)", row)
        lite.execute("INSERT INTO t VALUES (?, ?, ?, ?)", row)
    for i in range(rng.randint(3, 30)):
        row = (i, ascii_text(rng), ascii_text(rng))
        ours.execute("INSERT INTO u VALUES (?, ?, ?)", row)
        lite.execute("INSERT INTO u VALUES (?, ?, ?)", row)
    queries = [
        "SELECT id FROM t WHERE a = ? ORDER BY id",
        "SELECT id FROM t WHERE ? = a ORDER BY id",
        "SELECT id FROM t WHERE a <> ? ORDER BY id",
        "SELECT id FROM t WHERE a < ? ORDER BY id",
        "SELECT id FROM t WHERE a >= ? ORDER BY id",
        "SELECT id FROM t WHERE b = ? ORDER BY id",
        "SELECT id FROM t WHERE b > ? ORDER BY id",
        "SELECT id FROM t WHERE c = ? ORDER BY id",
        "SELECT id FROM t WHERE c COLLATE NOCASE = ? ORDER BY id",
        "SELECT id FROM t WHERE a COLLATE BINARY = ? ORDER BY id",
        "SELECT id FROM t WHERE a IN (?, 'a', 'B') ORDER BY id",
        "SELECT id FROM t WHERE a BETWEEN ? AND 'zz' ORDER BY id",
        "SELECT id FROM t WHERE a LIKE ? ORDER BY id",
        "SELECT id, CASE a WHEN ? THEN 1 ELSE 0 END FROM t ORDER BY id",
        "SELECT id FROM t WHERE a = ? OR b = ? ORDER BY id",
    ]
    plain = [
        "SELECT id FROM t ORDER BY a, id",
        "SELECT id FROM t ORDER BY a DESC, id",
        "SELECT id FROM t ORDER BY b, id",
        "SELECT id FROM t ORDER BY c COLLATE NOCASE, id",
        "SELECT id FROM t ORDER BY a COLLATE BINARY, id",
        "SELECT COUNT(DISTINCT a), COUNT(DISTINCT b), COUNT(DISTINCT c) FROM t",
        "SELECT COUNT(*) FROM (SELECT DISTINCT a FROM t) x",
        "SELECT COUNT(*) FROM (SELECT DISTINCT a, b FROM t) x",
        "SELECT COUNT(*) FROM t GROUP BY a ORDER BY 1",
        "SELECT COUNT(*) FROM t GROUP BY b ORDER BY 1",
        "SELECT COUNT(*) FROM t GROUP BY a, b ORDER BY 1",
        "SELECT LOWER(MIN(a)), LOWER(MAX(a)), RTRIM(MIN(b)), RTRIM(MAX(b)) FROM t",
        "SELECT t.id, u.id FROM t JOIN u ON t.a = u.a ORDER BY 1, 2",
        "SELECT t.id, u.id FROM t JOIN u ON u.a = t.a ORDER BY 1, 2",
        "SELECT t.id, u.id FROM t LEFT JOIN u ON t.a = u.a ORDER BY 1, 2",
        "SELECT x.id, y.id FROM t x JOIN t y ON x.a = y.a AND x.id < y.id ORDER BY 1, 2",
        "SELECT x.id, y.id FROM t x JOIN t y ON x.b = y.b AND x.id < y.id ORDER BY 1, 2",
        "SELECT id FROM t WHERE a IN (SELECT a FROM u) ORDER BY id",
        "SELECT id FROM t WHERE a NOT IN (SELECT a FROM u WHERE a IS NOT NULL) ORDER BY id",
        "SELECT id FROM t WHERE EXISTS (SELECT 1 FROM u WHERE u.a = t.a) ORDER BY id",
        "SELECT id FROM t WHERE NOT EXISTS (SELECT 1 FROM u WHERE t.a = u.a) ORDER BY id",
        "SELECT id, (SELECT MIN(u.id) FROM u WHERE u.a = t.a) FROM t ORDER BY id",
        "SELECT id, (SELECT COUNT(*) FROM u WHERE u.a = t.a) FROM t ORDER BY id",
        "SELECT COUNT(*) FROM (SELECT a FROM t UNION SELECT a FROM u) x",
        "SELECT COUNT(*) FROM (SELECT a FROM t INTERSECT SELECT a FROM u) x",
        "SELECT COUNT(*) FROM (SELECT a FROM t EXCEPT SELECT a FROM u) x",
        "SELECT id, COUNT(*) OVER (PARTITION BY a) FROM t ORDER BY id",
        "SELECT id, COUNT(*) OVER (PARTITION BY b) FROM t ORDER BY id",
        "SELECT id, RANK() OVER (ORDER BY a) FROM t ORDER BY id",
        "SELECT id FROM (SELECT id, a FROM t) x WHERE x.a IN (SELECT a FROM u) ORDER BY id",
        "SELECT COUNT(*) FROM (SELECT a FROM t GROUP BY a) x",
        "SELECT COUNT(*) FROM t WHERE a IN (SELECT a FROM t GROUP BY a HAVING COUNT(*) > 1)",
    ]
    if rng.random() < 0.5:
        lite.execute("PRAGMA case_sensitive_like = OFF")
    for sql in plain:
        want = tuples(lite.execute(sql))
        same(ours, sql, want)
    for _ in range(40):
        sql = rng.choice(queries)
        if "LIKE" in sql:
            pattern = "".join(rng.choice("aAbB%_ ") for _ in range(rng.randint(0, 4)))
            args = (pattern,)
        else:
            args = tuple(ascii_text(rng) for _ in range(sql.count("?")))
        want = tuples(lite.execute(sql, args))
        same(ours, sql, want, args)
    # A UNIQUE constraint under NOCASE and RTRIM.
    for db in (ours, lite):
        db.execute("CREATE TABLE k (a TEXT COLLATE NOCASE UNIQUE, b TEXT COLLATE RTRIM UNIQUE, n INTEGER)")
    for i in range(60):
        row = (ascii_text(rng), ascii_text(rng), i)
        error = None
        try:
            ours.execute("INSERT INTO k VALUES (?, ?, ?)", row)
        except dsadb.Error as e:
            error = e.sqlstate
        try:
            lite.execute("INSERT INTO k VALUES (?, ?, ?)", row)
            assert error is None, (row, error)
        except sqlite3.IntegrityError:
            assert error == "23505", (row, error)
        global checks
        checks += 1
    same(ours, "SELECT n FROM k ORDER BY n", tuples(lite.execute("SELECT n FROM k ORDER BY n")))
    ours.close()
    lite.close()
    return rows


# ---------------------------------------------------------------- Unicode

FOLD, STRIP, CASE = 1, 2, 4
POOL = [c for c in ("aAbBeEzZ09 _" + "àÀéÉèÈêÊëËîÏôÖüÜçÇñÑßøØåÅæÆ" + "āĀčČěĚłŁœŒšŠžŽ" +
                     "αΑβΒσΣςωΩάΆ" + "́̈")
        if len(c.lower()) == 1]


def model_read(text, mode):
    out = []
    for ch in text:
        if ord(ch) < 0x80:
            upper = "A" <= ch <= "Z"
            if mode & CASE:
                out.append(1 if upper else 0)
            else:
                out.append(ord(ch) + 32 if mode & FOLD and upper else ord(ch))
            continue
        for d in unicodedata.normalize("NFD", ch):
            if mode & STRIP and unicodedata.combining(d):
                continue
            lower = d.lower()
            if mode & CASE:
                out.append(1 if lower != d else 0)
            else:
                out.append(ord(lower) if mode & FOLD else ord(d))
    return out


def model_key(collation, text):
    if collation == "NOCASE":
        return model_read(text, FOLD)
    if collation == "NOACCENT":
        return model_read(text, FOLD | STRIP)
    if collation == "UNICODE":
        return (model_read(text, FOLD | STRIP), model_read(text, FOLD), model_read(text, CASE),
                text.encode("utf-8"))
    if collation == "RTRIM":
        return text.rstrip(" ").encode("utf-8")
    return text.encode("utf-8")


def model_equal(collation, x, y):
    if collation == "UNICODE":
        return x == y
    return model_key(collation, x) == model_key(collation, y)


def like_fold(collation, text):
    if collation == "NOACCENT":
        return "".join(chr(c) for c in model_read(text, FOLD | STRIP))
    if collation == "NOCASE":
        return "".join(c.lower() for c in text)
    return text


def model_like(value, pattern):
    """LIKE without ESCAPE: % any run, _ one character."""
    def match(v, p):
        if not p:
            return not v
        if p[0] == "%":
            return any(match(v[k:], p[1:]) for k in range(len(v) + 1))
        if not v:
            return False
        return (p[0] == "_" or p[0] == v[0]) and match(v[1:], p[1:])
    return match(value, pattern)


def unicode_text(rng):
    return "".join(rng.choice(POOL) for _ in range(rng.choice([0, 1, 2, 3, 3, 4])))


def modeled(seed):
    """Unicode strings under NOCASE, NOACCENT and UNICODE against Python."""
    global checks
    rng = random.Random(1000 + seed)
    db = dsadb.connect(sort_memory=rng.choice([0, 512, 1 << 20]))
    names = ["NOCASE", "NOACCENT", "UNICODE", "RTRIM", "UCS_BASIC"]
    db.execute("CREATE TABLE w (id INTEGER PRIMARY KEY, " +
               ", ".join("c%d TEXT COLLATE %s" % (i, n) for i, n in enumerate(names)) + ")")
    db.execute("CREATE TABLE v (id INTEGER PRIMARY KEY, " +
               ", ".join("c%d TEXT COLLATE %s" % (i, n) for i, n in enumerate(names)) + ")")
    rows = {}
    others = {}
    for i in range(rng.randint(5, 50)):
        texts = [unicode_text(rng) for _ in names]
        if rng.random() < 0.4 and rows:
            # Variants of an earlier row: another case, or decomposed.
            base = rows[rng.choice(list(rows))]
            texts = [rng.choice([t.upper() if len(t.upper()) == len(t) else t,
                                 unicodedata.normalize("NFD", t), t.swapcase() if len(t.swapcase()) == len(t) else t])
                     for t in base]
        rows[i] = texts
        db.execute("INSERT INTO w VALUES (?" + ", ?" * len(names) + ")", (i,) + tuple(texts))
    for i in range(rng.randint(3, 20)):
        texts = [unicode_text(rng) for _ in names]
        if rng.random() < 0.5:
            base = rows[rng.choice(list(rows))]
            texts = [t.lower() for t in base]
        others[i] = texts
        db.execute("INSERT INTO v VALUES (?" + ", ?" * len(names) + ")", (i,) + tuple(texts))
    for k, name in enumerate(names):
        col = "c%d" % k
        order = sorted(rows, key=lambda i: (model_key(name, rows[i][k]), i))
        same(db, "SELECT id FROM w ORDER BY %s, id" % col, [(i,) for i in order])
        same(db, "SELECT id FROM w ORDER BY %s DESC, id" % col,
             [(i,) for i in sorted(rows, key=lambda i: (tuple_desc(model_key(name, rows[i][k])), i))])
        groups = {}
        for i in rows:
            groups.setdefault(repr(model_key(name, rows[i][k])) if name != "UNICODE" else rows[i][k], []).append(i)
        same(db, "SELECT COUNT(DISTINCT %s) FROM w" % col, [(len(groups),)])
        same(db, "SELECT COUNT(*) FROM w GROUP BY %s ORDER BY 1" % col,
             sorted((len(g),) for g in groups.values()))
        same(db, "SELECT MIN(id) FROM w GROUP BY %s ORDER BY 1" % col,
             sorted((min(g),) for g in groups.values()))
        pairs = sorted((i, j) for i in rows for j in others if model_equal(name, rows[i][k], others[j][k]))
        same(db, "SELECT w.id, v.id FROM w JOIN v ON w.%s = v.%s ORDER BY 1, 2" % (col, col), pairs)
        same(db, "SELECT id FROM w WHERE %s IN (SELECT %s FROM v) ORDER BY id" % (col, col),
             sorted({(i,) for i, _ in pairs}))
        same(db, "SELECT id FROM w WHERE EXISTS (SELECT 1 FROM v WHERE v.%s = w.%s) ORDER BY id" % (col, col),
             sorted({(i,) for i, _ in pairs}))
        same(db, "SELECT COUNT(*) FROM (SELECT %s FROM w UNION SELECT %s FROM v) x" % (col, col),
             [(len({(repr(model_key(name, t)) if name != "UNICODE" else t)
                    for t in [r[k] for r in rows.values()] + [r[k] for r in others.values()]}),)])
        for _ in range(6):
            probe = rng.choice([unicode_text(rng), rng.choice(list(rows.values()))[k].upper()])
            same(db, "SELECT id FROM w WHERE %s = ? ORDER BY id" % col,
                 [(i,) for i in sorted(rows) if model_equal(name, rows[i][k], probe)], (probe,))
            same(db, "SELECT id FROM w WHERE %s < ? ORDER BY id" % col,
                 [(i,) for i in sorted(rows) if model_key(name, rows[i][k]) < model_key(name, probe)
                  and not model_equal(name, rows[i][k], probe)], (probe,))
            if name in ("NOCASE", "NOACCENT", "UCS_BASIC"):
                pattern = "".join(rng.choice(POOL[:12] + ["%", "_", "é", "É"]) for _ in range(rng.randint(0, 3)))
                pattern = rng.choice([pattern, probe[:2] + "%", "%" + probe[-1:]])
                same(db, "SELECT id FROM w WHERE %s LIKE ? ORDER BY id" % col,
                     [(i,) for i in sorted(rows) if model_like(like_fold(name, rows[i][k]), like_fold(name, pattern))],
                     (pattern,))
    # Explicit COLLATE wins over the columns' own.
    probe = rng.choice(list(rows.values()))[0]
    same(db, "SELECT id FROM w WHERE c0 = ? COLLATE UCS_BASIC ORDER BY id",
         [(i,) for i in sorted(rows) if rows[i][0] == probe], (probe,))
    same(db, "SELECT id FROM w WHERE c4 = ? COLLATE NOCASE ORDER BY id",
         [(i,) for i in sorted(rows) if model_equal("NOCASE", rows[i][4], probe)], (probe,))
    checks += 1
    db.close()


def tuple_desc(key):
    """A key that sorts in descending order of key."""
    class Reverse:
        def __init__(self, k):
            self.k = k

        def __lt__(self, other):
            return self.k > other.k

        def __eq__(self, other):
            return self.k == other.k
    return Reverse(key)


# ----------------------------------------------------------------- rules

def rules(folder):
    db = dsadb.connect()
    # Precedence: an explicit collation, else an operand's, the left first.
    db.execute("CREATE TABLE r (n TEXT COLLATE NOCASE, a TEXT COLLATE NOACCENT, p TEXT)")
    db.execute("INSERT INTO r VALUES ('Abc', 'éa', 'Abc')")
    same(db, "SELECT n = 'ABC', p = 'ABC', n COLLATE UCS_BASIC = 'ABC', p = 'ABC' COLLATE NOCASE FROM r",
         [(True, False, False, True)])
    same(db, "SELECT a = 'EA', n = p, p = n, 'ABC' = n FROM r", [(True, True, True, True)])
    same(db, "SELECT UPPER(n) = 'abc', n || 'X' = 'abcx', SUBSTRING(n FROM 1 FOR 2) = 'ab', "
             "TRIM(n) = 'ABC' FROM r", [(True, True, True, True)])
    same(db, "SELECT 'a' COLLATE NOCASE = 'A', 'a' < 'B' COLLATE NOCASE, 'é' COLLATE NOACCENT = 'E', "
             "'ab ' COLLATE RTRIM = 'ab', 'é' COLLATE UNICODE < 'f', 'a' COLLATE UNICODE < 'B'",
         [(True, True, True, True, True, True)])
    same(db, "SELECT 'Straße' COLLATE NOCASE LIKE 'STRAßE', 'Œuvre' COLLATE NOACCENT LIKE 'œUV%', "
             "'A%B' COLLATE NOCASE LIKE 'aX%b' ESCAPE 'X'", [(True, True, True)])
    fails(db, "SELECT 1 COLLATE NOCASE", "42804")
    fails(db, "SELECT 'a' COLLATE nonesuch", "42704")
    fails(db, "CREATE TABLE bad (n INTEGER COLLATE NOCASE)", "42804")
    # Aliases other engines use.
    same(db, "SELECT 'a' COLLATE \"C\" = 'A', 'a' COLLATE \"POSIX\" < 'B', 'a' COLLATE utf8mb4_general_ci = 'Á', "
             "'a' COLLATE \"und-u-ks-level2\" = 'A', 'a' COLLATE case_insensitive = 'A', 'a' COLLATE BINARY = 'a'",
         [(False, False, True, True, True, True)])
    # Collations flow through views, derived tables and CTEs.
    db.execute("CREATE VIEW rv AS SELECT n, p FROM r")
    same(db, "SELECT n = 'aBC', p = 'aBC' FROM rv", [(True, False)])
    same(db, "WITH c AS (SELECT n FROM r) SELECT n = 'ABC' FROM c", [(True,)])
    same(db, "SELECT x.n = 'ABC' FROM (SELECT n FROM r) x", [(True,)])
    # CREATE COLLATION and DROP COLLATION.
    db.execute("CREATE COLLATION ci (provider = icu, locale = 'und-u-ks-level2', deterministic = false)")
    db.execute("CREATE COLLATION ai FROM NOACCENT")
    db.execute("CREATE TABLE c (s TEXT COLLATE ci, t TEXT COLLATE ai)")
    db.execute("INSERT INTO c VALUES ('Mix', 'Dé'), ('MIX', 'de')")
    same(db, "SELECT COUNT(DISTINCT s), COUNT(DISTINCT t) FROM c", [(1, 1)])
    fails(db, "CREATE COLLATION ci FROM NOCASE", "42710")
    fails(db, "DROP COLLATION nonesuch", "42704")
    db.execute("DROP COLLATION IF EXISTS nonesuch")
    fails(db, "DROP COLLATION NOCASE", "42501")
    same(db, "SELECT collation_name, pad_attribute FROM information_schema.collations ORDER BY 1",
         [("NOACCENT", "NO PAD"), ("NOCASE", "NO PAD"), ("RTRIM", "PAD SPACE"), ("UCS_BASIC", "NO PAD"),
          ("UNICODE", "NO PAD"), ("ai", "NO PAD"), ("ci", "NO PAD")])
    db.execute("DROP COLLATION ai")
    same(db, "SELECT COUNT(*) FROM information_schema.collations", [(6,)])
    same(db, "SELECT column_name, collation_name FROM information_schema.columns WHERE table_name = 'r' "
             "ORDER BY ordinal_position", [("n", "NOCASE"), ("a", "NOACCENT"), ("p", None)])
    same(db, "SELECT character_set_name, default_collate_name FROM information_schema.character_sets",
         [("UTF8", "UCS_BASIC")])
    same(db, "SELECT is_supported FROM information_schema.sql_features WHERE feature_id = 'F690'", [("YES",)])
    # Domains carry a collation; ALTER sets a column's.
    db.execute("CREATE DOMAIN tag AS VARCHAR(10) COLLATE NOCASE")
    db.execute("CREATE TABLE d (x tag UNIQUE)")
    db.execute("INSERT INTO d VALUES ('One')")
    fails(db, "INSERT INTO d VALUES ('ONE')", "23505")
    db.execute("CREATE TABLE e (x TEXT)")
    db.execute("INSERT INTO e VALUES ('Two')")
    db.execute("ALTER TABLE e ALTER COLUMN x SET DATA TYPE VARCHAR(5) COLLATE NOCASE")
    same(db, "SELECT x = 'TWO' FROM e", [(True,)])
    db.execute("ALTER TABLE e ALTER COLUMN x SET DATA TYPE VARCHAR(5)")
    same(db, "SELECT x = 'TWO' FROM e", [(False,)])
    db.execute("ALTER TABLE e ADD COLUMN y TEXT COLLATE NOACCENT")
    db.execute("UPDATE e SET y = 'Ça'")
    same(db, "SELECT y = 'ca' FROM e", [(True,)])
    # A primary key under NOCASE finds its rows from any case.
    db.execute("CREATE TABLE pk (k VARCHAR(8) COLLATE NOCASE PRIMARY KEY, v INTEGER)")
    db.execute("INSERT INTO pk VALUES ('Key', 1)")
    fails(db, "INSERT INTO pk VALUES ('KEY', 2)", "23505")
    same(db, "SELECT v FROM pk WHERE k = 'kEy'", [(1,)])
    same(db, "SELECT v FROM pk WHERE k = 'kEy' COLLATE UCS_BASIC", [])
    db.execute("INSERT INTO pk VALUES ('x', 2) ON CONFLICT (k) DO NOTHING")
    db.execute("INSERT INTO pk VALUES ('X', 3) ON CONFLICT (k) DO UPDATE SET v = 30")
    same(db, "SELECT k, v FROM pk ORDER BY k", [("Key", 1), ("x", 30)])
    # Foreign keys match parents under the parent key's collation.
    db.execute("CREATE TABLE child (k VARCHAR(8) COLLATE NOCASE REFERENCES pk (k))")
    db.execute("INSERT INTO child VALUES ('KEY')")
    fails(db, "INSERT INTO child VALUES ('nope')", "23503")
    fails(db, "DELETE FROM pk WHERE k = 'key'", "23503")
    db.close()
    # The collations of columns survive the live store, a snapshot and
    # the paged reader.
    live = os.path.join(folder, "live")
    snap = os.path.join(folder, "c.snap")
    db = dsadb.connect(live=live)
    db.execute("CREATE TABLE s (id INTEGER PRIMARY KEY, n VARCHAR(20) COLLATE NOCASE UNIQUE, z TEXT COLLATE NOACCENT)")
    db.execute("INSERT INTO s VALUES (1, 'Alice', 'é'), (2, 'bob', 'e')")
    db.execute("CHECKPOINT")
    db.execute("CREATE TABLE q (a TEXT)")
    db.execute("ALTER TABLE q ADD COLUMN b TEXT COLLATE NOCASE")
    db.execute("ALTER TABLE q ALTER COLUMN a TYPE VARCHAR(10) COLLATE NOACCENT")
    db.execute("INSERT INTO q VALUES ('Ü', 'XY')")
    db.execute("CREATE COLLATION ci2 (provider = icu, locale = 'und-u-ks-level2', deterministic = false)")
    db.execute("CREATE TABLE r2 (s TEXT COLLATE ci2)")
    db.execute("INSERT INTO r2 VALUES ('A'), ('a')")
    db.save(snap)
    db.close()
    for opened in (dsadb.connect(live=live), dsadb.connect(load=snap), dsadb.connect(snapshot=snap)):
        same(opened, "SELECT id FROM s WHERE n = 'ALICE'", [(1,)])
        same(opened, "SELECT COUNT(DISTINCT z), COUNT(DISTINCT n) FROM s", [(1, 2)])
        same(opened, "SELECT a = 'u', b = 'xy' FROM q", [(True, True)])
        same(opened, "SELECT COUNT(DISTINCT s) FROM r2", [(1,)])
        same(opened, "SELECT s FROM r2 WHERE s = 'A' COLLATE ci2 ORDER BY s COLLATE \"C\"", [("A",), ("a",)])
        opened.integrity_check()
        opened.close()
    db = dsadb.connect(live=live)
    fails(db, "INSERT INTO s VALUES (3, 'BOB', 'x')", "23505")
    db.close()


ROUNDS = int(sys.argv[2]) if len(sys.argv) > 2 else 60
folder = tempfile.mkdtemp()
try:
    total = sum(compared(seed) for seed in range(ROUNDS))
    for seed in range(ROUNDS * 2 // 3):
        modeled(seed)
    rules(folder)
finally:
    shutil.rmtree(folder, ignore_errors=True)
print("collations: %d rows compared with SQLite, %d checks" % (total, checks))
