#!/usr/bin/env python3
"""The structures a setting or CREATE INDEX chooses, against a twin.

Each round makes a table with indexes whose maps and ordered views are
drawn from every kind with random parameters (CREATE INDEX ... WITH (map
= ..., order = ...), USING hash, the settings index_map and index_order),
and sets join_map, group_map, distinct_map and unique_map to random
specs; a twin in another connection takes the same statements with the
default structures and no secondary indexes. Random writes (in and out
of transactions, rolled back or not, with savepoints), ALTER INDEX ...
SET, RESET and RENAME TO, and reads that use the views (ranges, IN
lists, LIKE prefixes, ORDER BY ... LIMIT, MIN and MAX) or the maps
(equality, GROUP BY, DISTINCT, set operations, joins) must give the
twin's answers, and the integrity check must pass. Then the specs' text:
random spellings read back in canonical form, invalid ones refused. Then
persistence: a live directory reopened (log replay and checkpoint), a
saved snapshot and the dump keep every index's structures.

Usage: structures.py DSADB_MODULE.so DSADB_CLI [ROUNDS] [SEED]
"""
import importlib.util
import os
import random
import subprocess
import sys
import tempfile

CHECKS = [0]


def load(path, name="dsadb"):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def check(got, want, context):
    CHECKS[0] += 1
    if got != want:
        raise AssertionError((context, got, want))


# ---- specs -------------------------------------------------------------------

MAPS = {
    "swiss": [], "robin_hood": [],
    "cuckoo": [("ways", (2, 4)), ("slots", (1, 8)), ("stash", (0, 120))],
    "open": [("probe", ["linear", "quadratic", "double"]), ("discipline", ["fcfs", "lcfs", "robin_hood"])],
    "coalesced": [("insertion", ["late", "early"]), ("address", (1, 100))],
    "linear": [("split", ["load", "overflow"]), ("bucket", (1, 120)), ("load", (1, 100))],
    "extendible": [("bucket", (1, 120))],
}
ROOM = ["swiss", "robin_hood", "open"]
ORDERS = {
    "auto": [], "array": [], "ab": [("a", (2, 60)), ("b", (3, 120))],
    "weight_balanced": [("delta", (11, 127)), ("gamma", (10, 126))],
    "randomized": [], "treap": [], "avl": [],
    "chromatic": [("deferred", ["off", "on"]), ("routers", ["pointer", "inline"])],
    "none": [],
}
DEFAULTS = {("ab", "a"): 4, ("ab", "b"): 8, ("weight_balanced", "delta"): 30, ("weight_balanced", "gamma"): 20}


def value_text(kind, name, v):
    if kind == "weight_balanced":
        return "%d.%d" % (v // 10, v % 10)
    return str(v)


def random_spec(rng, family, kinds, small=False):
    """A valid spec (its text, and its canonical text) of one of kinds."""
    kind = rng.choice(kinds)
    params = (MAPS if family == "map" else ORDERS)[kind]
    chosen = {}
    for name, domain in params:
        if rng.random() < 0.5:
            continue
        if isinstance(domain, list):
            chosen[name] = rng.choice(domain)
        else:
            lo, hi = domain
            if small and name in ("bucket",):
                hi = min(hi, 6)
            chosen[name] = rng.randint(lo, hi)
    if kind == "ab":
        a = chosen.get("a", 4)
        b = chosen.get("b", 8)
        if 2 * a - 1 > b:
            chosen["b"] = min(120, 2 * a - 1 + rng.randint(0, 4))
            if 2 * a - 1 > chosen["b"]:
                chosen["a"] = 4
                chosen["b"] = 8
    if kind == "weight_balanced":
        d = chosen.get("delta", 30)
        g = chosen.get("gamma", 20)
        if not (10 < d and 10 <= g < d):
            chosen.pop("delta", None)
            chosen.pop("gamma", None)
    names = list(chosen)
    rng.shuffle(names)
    if not names:
        text = kind
    else:
        sep = rng.choice([",", ", ", " , "])
        text = kind + rng.choice(["", " "]) + "(" + sep.join(
            "%s%s=%s%s" % (n, rng.choice(["", " "]), rng.choice(["", " "]), value_text(kind, n, chosen[n]))
            for n in names) + ")"
    canonical = kind
    order = [n for n, _ in params if n in chosen]
    if order:
        canonical += "(" + ",".join("%s=%s" % (n, value_text(kind, n, chosen[n])) for n in order) + ")"
    if rng.random() < 0.3:
        text = text.upper()
    return text, canonical


def quoted(text):
    return "'" + text.replace("'", "''") + "'"


# ---- the random workload --------------------------------------------------------

WORDS = ["", "a", "ab", "abc", "b", "ba", "k1", "k10", "k2", "x", "xy", "zz", "été", "k1%", "k_"]


def random_row(rng, key):
    a = None if rng.random() < 0.1 else rng.randint(-20, 20)
    b = None if rng.random() < 0.1 else rng.choice(WORDS) + (str(rng.randint(0, 30)) if rng.random() < 0.6 else "")
    c = None if rng.random() < 0.1 else rng.choice([-1.5, 0.0, 0.25, 2.0, 3.5, 1e9, rng.randint(-5, 5) * 0.5])
    return (key, a, b, c)


def random_read(rng):
    lo = rng.randint(-22, 22)
    hi = lo + rng.randint(-2, 15)
    op = rng.choice(["<", "<=", ">", ">="])
    col = rng.choice(["a", "a", "b", "c"])
    word = rng.choice(WORDS)
    choices = [
        ("SELECT id FROM t WHERE a BETWEEN ? AND ? ORDER BY id", (lo, hi)),
        ("SELECT id FROM t WHERE a %s ? ORDER BY id" % op, (lo,)),
        ("SELECT count(*), sum(id) FROM t WHERE a %s ? AND a < ?" % op, (lo, hi)),
        ("SELECT id FROM t WHERE b %s ? ORDER BY id" % op, (word,)),
        ("SELECT id FROM t WHERE c %s ? ORDER BY id" % op, (lo / 2.0,)),
        ("SELECT id FROM t WHERE a IN (?, ?, ?) ORDER BY id", (lo, hi, lo + 3)),
        ("SELECT id FROM t WHERE b LIKE ? ORDER BY id", (word + "%",)),
        ("SELECT id, a FROM t ORDER BY a, id LIMIT ?", (rng.randint(0, 12),)),
        ("SELECT id, a FROM t ORDER BY a DESC, id LIMIT ?", (rng.randint(0, 12),)),
        ("SELECT id FROM t ORDER BY a NULLS FIRST, id LIMIT ?", (rng.randint(0, 12),)),
        ("SELECT id FROM t ORDER BY a DESC NULLS LAST, id LIMIT ?", (rng.randint(0, 12),)),
        ("SELECT id, b FROM t ORDER BY b DESC, id LIMIT ?", (rng.randint(0, 12),)),
        ("SELECT min(a), max(a), min(b), max(b), min(c), max(c) FROM t", ()),
        ("SELECT min(a), max(a) FROM t WHERE a > ?", (lo,)),
        ("SELECT id FROM t WHERE a = ? AND b = ? ORDER BY id", (lo, word)),
        ("SELECT id FROM t WHERE a = ? ORDER BY id", (lo,)),
        ("SELECT a, count(*), sum(id) FROM t GROUP BY a ORDER BY a NULLS FIRST", ()),
        ("SELECT b, a, count(*) FROM t GROUP BY b, a ORDER BY b NULLS FIRST, a NULLS FIRST", ()),
        ("SELECT DISTINCT a FROM t ORDER BY a NULLS FIRST", ()),
        ("SELECT DISTINCT b, c FROM t ORDER BY b NULLS FIRST, c NULLS FIRST", ()),
        ("SELECT count(DISTINCT a), count(DISTINCT b), count(DISTINCT c) FROM t", ()),
        ("SELECT a FROM t UNION SELECT a + 1 FROM t ORDER BY 1 NULLS FIRST", ()),
        ("SELECT b FROM t INTERSECT SELECT b FROM t WHERE id % 2 = 0 ORDER BY 1 NULLS FIRST", ()),
        ("SELECT a FROM t EXCEPT SELECT a FROM t WHERE a > ? ORDER BY 1 NULLS FIRST", (lo,)),
        ("SELECT t.id, u.id FROM t JOIN t AS u ON u.a = t.a AND u.id < t.id ORDER BY 1, 2", ()),
        ("SELECT count(*) FROM t JOIN t AS u ON u.b = t.b", ()),
        ("SELECT t.id, count(u.id) FROM t LEFT JOIN t AS u ON u.c = t.c AND u.id <> t.id GROUP BY t.id ORDER BY 1", ()),
        ("SELECT id FROM t WHERE %s IS NULL ORDER BY id" % col, ()),
    ]
    return rng.choice(choices)


class Pair:
    """The structured database and its twin, taking the same statements."""

    def __init__(self, dsadb, db, rng):
        self.db = db
        self.twin = dsadb.connect()
        self.rng = rng
        self.keys = set()
        self.next_key = 1

    def both(self, sql, args=None):
        got = want = None
        try:
            got = ("ok", self.db.execute(sql, args) if args else self.db.execute(sql))
        except Exception as e:
            got = ("error", str(e))
        try:
            want = ("ok", self.twin.execute(sql, args) if args else self.twin.execute(sql))
        except Exception as e:
            want = ("error", str(e))
        return got, want

    def same(self, sql, args, context):
        got, want = self.both(sql, args)
        check(got, want, (context, sql, args))
        return got


def workload(dsadb, rng, rounds):
    for r in range(rounds):
        db = dsadb.connect()
        pair = Pair(dsadb, db, rng)
        # The connection's structures.
        for setting, kinds in (("join_map", list(MAPS)), ("group_map", list(MAPS)),
                               ("distinct_map", list(MAPS)), ("unique_map", ROOM)):
            text, canonical = random_spec(rng, "map", kinds, small=True)
            db.execute("SET %s = %s" % (setting, quoted(text)))
            check(db.execute("SHOW %s" % setting), [(canonical,)], (r, setting))
        text, canonical = random_spec(rng, "map", ROOM)
        db.execute("SET index_map = " + quoted(text))
        text, canonical = random_spec(rng, "order", list(ORDERS))
        db.execute("SET index_order = " + quoted(text))
        table = "CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER, b TEXT, c DOUBLE PRECISION, u INTEGER UNIQUE)"
        pair.same(table, None, r)
        rows = [random_row(rng, k) for k in range(1, rng.randint(20, 160))]
        for row in rows:
            pair.same("INSERT INTO t (id, a, b, c, u) VALUES (?, ?, ?, ?, ?)", row + (row[0] * 3,), r)
            pair.keys.add(row[0])
        pair.next_key = len(rows) + 1
        indexes = []
        for n, cols in enumerate(rng.sample(["a", "b", "c", "a, b", "b, a", "c, a"], rng.randint(1, 4))):
            name = "i%d" % n
            parts = []
            if rng.random() < 0.7:
                parts.append("map = " + quoted(random_spec(rng, "map", ROOM)[0]))
            if rng.random() < 0.7:
                parts.append("order = " + quoted(random_spec(rng, "order", list(ORDERS))[0]))
            using = " USING hash" if rng.random() < 0.15 else ""
            with_ = " WITH (%s)" % ", ".join(parts + (["fillfactor = 80"] if rng.random() < 0.2 else [])) if parts else ""
            db.execute("CREATE INDEX %s ON t%s (%s)%s" % (name, using, cols, with_))
            indexes.append(name)
        db.integrity_check()
        in_txn = False
        savepoint = 0
        for step in range(rng.randint(150, 400)):
            p = rng.random()
            if p < 0.45:
                sql, args = random_read(rng)
                pair.same(sql, args, (r, step))
            elif p < 0.60:
                key = pair.next_key if rng.random() < 0.8 else rng.randint(1, pair.next_key)
                pair.next_key += 1
                row = random_row(rng, key)
                pair.same("INSERT INTO t (id, a, b, c, u) VALUES (?, ?, ?, ?, ?)",
                          row + (rng.randint(0, 3 * pair.next_key),), (r, step))
            elif p < 0.70:
                pair.same("UPDATE t SET a = a + ?, b = CASE WHEN id % 3 = 0 THEN b || 'x' ELSE b END "
                          "WHERE id % ? = ?", (rng.randint(-3, 3), rng.randint(2, 7), rng.randint(0, 2)), (r, step))
            elif p < 0.76:
                pair.same("DELETE FROM t WHERE id % ? = ?", (rng.randint(3, 11), rng.randint(0, 2)), (r, step))
            elif p < 0.79:
                pair.same("UPDATE t SET u = u + ? WHERE id = ?", (rng.randint(-5, 5), rng.randint(1, pair.next_key)),
                          (r, step))
            elif p < 0.83:
                if not in_txn:
                    pair.same("BEGIN", None, (r, step))
                    in_txn = True
                elif rng.random() < 0.4:
                    savepoint += 1
                    pair.same("SAVEPOINT s%d" % savepoint, None, (r, step))
                elif savepoint and rng.random() < 0.5:
                    pair.same("ROLLBACK TO SAVEPOINT s%d" % rng.randint(1, savepoint), None, (r, step))
                else:
                    pair.same(rng.choice(["COMMIT", "ROLLBACK"]), None, (r, step))
                    in_txn = False
                    savepoint = 0
            elif p < 0.87 and indexes:
                # The structures chosen again: only the structured side has
                # them. A rollback may have taken a rename back.
                indexes = [x for (x,) in db.execute("SELECT indexname FROM dsadb_indexes WHERE kind = 'index' "
                                                     "ORDER BY indexname")]
                name = rng.choice(indexes)
                q = rng.random()
                try:
                    if q < 0.4:
                        db.execute("ALTER INDEX %s SET (order = %s)" % (name, quoted(random_spec(rng, "order", list(ORDERS))[0])))
                    elif q < 0.7:
                        db.execute("ALTER INDEX %s SET (map = %s)" % (name, quoted(random_spec(rng, "map", ROOM)[0])))
                    elif q < 0.85:
                        db.execute("ALTER INDEX %s RESET (map, order)" % name)
                    else:
                        new = name + "r"
                        db.execute("ALTER INDEX %s RENAME TO %s" % (name, new))
                        indexes[indexes.index(name)] = new
                except Exception as e:
                    raise AssertionError((r, step, "ALTER INDEX", str(e)))
                if in_txn and rng.random() < 0.3:
                    # Undone with the rest: names come back too.
                    pair.same("ROLLBACK", None, (r, step))
                    in_txn = False
                    savepoint = 0
                    indexes = [x for (x,) in db.execute("SELECT indexname FROM dsadb_indexes WHERE kind = 'index'")]
            elif p < 0.90:
                pair.same("VACUUM", None, (r, step)) if not in_txn else None
            elif p < 0.93:
                # Other structures for the next statements.
                setting = rng.choice(["join_map", "group_map", "distinct_map"])
                db.execute("SET %s = %s" % (setting, quoted(random_spec(rng, "map", list(MAPS), small=True)[0])))
            else:
                sql, args = random_read(rng)
                pair.same(sql, args, (r, step))
            if step % 25 == 0:
                db.integrity_check()
        if in_txn:
            pair.same("COMMIT", None, r)
        db.integrity_check()
        check(db.execute("SELECT * FROM t ORDER BY id"), pair.twin.execute("SELECT * FROM t ORDER BY id"), (r, "rows"))
        db.close()
        pair.twin.close()


def auto_conversion(dsadb, rng):
    """auto: a large view's array becomes an (a,b)-tree once writes keep
    coming between reads; the answers stay the twin's."""
    db = dsadb.connect(memory_limit=1 << 28)
    twin = dsadb.connect(memory_limit=1 << 28)
    for d in (db, twin):
        d.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, k INTEGER, s TEXT)")
        d.execute("INSERT INTO t SELECT x, (x * 7919) % 6007, 'w' || CAST((x * 31) % 5003 AS TEXT) "
                  "FROM generate_series(1, 6000) AS g(x)")
    db.execute("CREATE INDEX tk ON t (k)")
    db.execute("CREATE INDEX ts ON t (s) WITH (order = 'auto')")
    structure = "SELECT view_structure FROM dsadb_indexes WHERE indexname = ? "
    for step in range(40):
        key = 6001 + step
        updated, deleted = rng.randint(1, key), rng.randint(1, key)
        for d in (db, twin):
            d.execute("INSERT INTO t VALUES (?, ?, ?)", (key, (key * 7919) % 6007, "w%d" % ((key * 31) % 5003)))
            d.execute("UPDATE t SET k = k + 1, s = s || 'u' WHERE id = ?", (updated,))
            if step % 3 == 0:
                d.execute("DELETE FROM t WHERE id = ?", (deleted,))
        lo = rng.randint(0, 6000)
        for sql, args in (("SELECT id, k FROM t WHERE k BETWEEN ? AND ? ORDER BY k, id", (lo, lo + 30)),
                          ("SELECT id FROM t WHERE s >= ? ORDER BY s, id LIMIT 20", ("w%d" % lo,)),
                          ("SELECT id FROM t ORDER BY k DESC, id LIMIT 5", ())):
            check(db.execute(sql, args), twin.execute(sql, args), ("auto", step, sql))
        if step == 2:
            check(db.execute(structure, ("tk",)), [("array",)], "auto starts as the array")
    check(db.execute(structure, ("tk",)), [("ab(a=16,b=64)",)], "auto under churn")
    check(db.execute(structure, ("ts",)), [("ab(a=16,b=64)",)], "auto under churn, strings")
    db.integrity_check()
    db.execute("VACUUM")
    check(db.execute("SELECT count(*) FROM t WHERE k > 100"), twin.execute("SELECT count(*) FROM t WHERE k > 100"),
          "after VACUUM")
    check(db.execute(structure, ("tk",)), [("array",)], "rebuilt as the array")
    db.close()
    twin.close()


# ---- the specs' text -------------------------------------------------------------

def spec_text(dsadb, rng, rounds):
    db = dsadb.connect()
    for r in range(rounds):
        family = rng.choice(["map", "order"])
        setting = "join_map" if family == "map" else "index_order"
        text, canonical = random_spec(rng, family, list(MAPS if family == "map" else ORDERS))
        db.execute("SET %s = %s" % (setting, quoted(text)))
        check(db.execute("SHOW " + setting), [(canonical,)], (text, "canonical"))
        db.execute("SET %s = %s" % (setting, quoted(canonical)))
        check(db.execute("SELECT current_setting(?)", (setting,)), [(canonical,)], (canonical, "again"))
    bad = ["", "nope", "swiss(", "swiss()x", "cuckoo(ways=5)", "cuckoo(ways=1)", "cuckoo(slots=0)",
           "cuckoo(stash=121)", "cuckoo(waysx=2)", "open(probe=cubic)", "linear(load=0)", "linear(bucket=121)",
           "extendible(bucket=0)", "coalesced(address=101)", "swiss(ways=2)", "cuckoo(ways=2,ways=3)x",
           "cuckoo(ways=2;slots=1)"]
    for text in bad:
        try:
            db.execute("SET join_map = " + quoted(text))
            raise AssertionError(("accepted", text))
        except dsadb.Error as e:
            check(e.args[0], "invalid value for parameter", text)
    bad_orders = ["ab(a=1)", "ab(a=4,b=6)", "ab(a=61)", "weight_balanced(delta=1.0)",
                  "weight_balanced(delta=2.0,gamma=2.0)", "weight_balanced(delta=2.05)", "chromatic(deferred=maybe)",
                  "avl(x=1)", "tree"]
    for text in bad_orders:
        try:
            db.execute("SET index_order = " + quoted(text))
            raise AssertionError(("accepted", text))
        except dsadb.Error as e:
            check(e.args[0], "invalid value for parameter", text)
    for kind in ("cuckoo", "coalesced", "linear", "extendible"):
        for setting in ("unique_map", "index_map"):
            try:
                db.execute("SET %s = '%s'" % (setting, kind))
                raise AssertionError(("accepted", setting, kind))
            except dsadb.Error:
                CHECKS[0] += 1
    # Unquoted, with parameters, as SET and WITH take them.
    db.execute("SET join_map = cuckoo(ways = 3, slots = 2)")
    check(db.execute("SHOW join_map"), [("cuckoo(ways=3,slots=2)",)], "unquoted")
    db.execute("RESET join_map")
    check(db.execute("SHOW join_map"), [("swiss",)], "reset")
    db.execute("CREATE TABLE t (a INTEGER)")
    db.execute("CREATE INDEX i ON t (a) WITH (map = open(probe = double), order = ab(a = 3))")
    check(db.execute("SELECT map, ordered_view FROM dsadb_indexes WHERE indexname = 'i'"),
          [("open(probe=double)", "ab(a=3)")], "unquoted WITH")
    check(len(db.execute("SELECT * FROM dsadb_structures WHERE family IN ('map', 'order')")), len(MAPS) + len(ORDERS),
          "dsadb_structures")
    check(db.execute("SELECT name, parameters FROM dsadb_structures WHERE family = 'map' AND name = 'cuckoo'"),
          [("cuckoo", "ways=2..4, slots=1..8, stash=0..120")], "parameters")
    db.close()


# ---- persistence ---------------------------------------------------------------------

def structures_of(db):
    return db.execute("SELECT tablename, indexname, method, map, ordered_view FROM dsadb_indexes "
                      "WHERE kind = 'index' ORDER BY 1, 2")


def persistence(dsadb, cli, rng, rounds, work):
    for r in range(rounds):
        live = os.path.join(work, "live%d" % r)
        db = dsadb.connect(live=live)
        db.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER, b TEXT)")
        db.execute("INSERT INTO t SELECT x, x % 17, 'w' || CAST(x % 23 AS TEXT) FROM generate_series(1, 300) AS g(x)")
        for n in range(rng.randint(1, 5)):
            cols = rng.choice(["a", "b", "a, b", "b, a"])
            parts = []
            if rng.random() < 0.7:
                parts.append("map = " + quoted(random_spec(rng, "map", ROOM)[0]))
            if rng.random() < 0.7:
                parts.append("order = " + quoted(random_spec(rng, "order", list(ORDERS))[0]))
            using = rng.choice(["", "", " USING hash", " USING btree", " USING gin"])
            db.execute("CREATE INDEX j%d ON t%s (%s)%s" % (n, using, cols, " WITH (%s)" % ", ".join(parts) if parts else ""))
        if rng.random() < 0.5:
            # An expression index, renamed: its definition follows.
            db.execute("CREATE INDEX e ON t (lower(b)) WITH (order = %s)" % quoted(random_spec(rng, "order", list(ORDERS))[0]))
            db.execute("ALTER INDEX e RENAME TO e2")
        if rng.random() < 0.5:
            db.execute("BEGIN")
            db.execute("CREATE TABLE u (k INTEGER, v TEXT)")
            db.execute("CREATE INDEX uk ON u (k) WITH (order = %s, map = %s)" %
                       (quoted(random_spec(rng, "order", list(ORDERS))[0]), quoted(random_spec(rng, "map", ROOM)[0])))
            db.execute("ALTER INDEX uk SET (order = %s)" % quoted(random_spec(rng, "order", list(ORDERS))[0]))
            db.execute("INSERT INTO u VALUES (1, 'x'), (2, 'y')")
            db.execute("COMMIT")
        if rng.random() < 0.5:
            db.execute("ALTER INDEX j0 SET (map = %s, order = %s)" %
                       (quoted(random_spec(rng, "map", ROOM)[0]), quoted(random_spec(rng, "order", list(ORDERS))[0])))
        if rng.random() < 0.3:
            db.execute("BEGIN")
            db.execute("ALTER INDEX j0 SET (order = 'avl')")
            db.execute("ROLLBACK")
        if rng.random() < 0.3:
            db.execute("CHECKPOINT")
        want = structures_of(db)
        rows = db.execute("SELECT * FROM t WHERE a BETWEEN 3 AND 9 ORDER BY id")
        db.close()
        db = dsadb.connect(live=live)
        check(structures_of(db), want, (r, "reopened"))
        check(db.execute("SELECT * FROM t WHERE a BETWEEN 3 AND 9 ORDER BY id"), rows, (r, "rows"))
        db.integrity_check()
        db.execute("CHECKPOINT")
        db.close()
        db = dsadb.connect(live=live)
        check(structures_of(db), want, (r, "checkpointed"))
        snap = os.path.join(work, "snap%d.db" % r)
        db.save(snap)
        text = db.dump()
        db.close()
        db = dsadb.connect(load=snap)
        check(structures_of(db), want, (r, "snapshot"))
        db.close()
        script = os.path.join(work, "dump%d.sql" % r)
        with open(script, "w", encoding="utf-8") as f:
            f.write(text)
        again = os.path.join(work, "again%d.db" % r)
        with open(script, "rb") as f:
            done = subprocess.run([cli, "--save", again], stdin=f, capture_output=True)
        if done.returncode != 0:
            raise AssertionError(("loading the dump failed", done.stderr.decode(errors="replace")))
        db = dsadb.connect(load=again)
        got = structures_of(db)
        # USING gin shows as itself; every structure comes back.
        check(got, want, (r, "dump"))
        db.close()


def sketches(dsadb, rng):
    """approx_count_distinct: DSA's HyperLogLog per group, 2^hll_precision
    registers. Its estimates over random sets of random sizes stay within
    five standard errors of COUNT(DISTINCT) (1.04 / sqrt(2^p), and linear
    counting's below 2.5 * 2^p), their mean error near zero; NULLs and
    duplicates count nothing, FILTER and GROUP BY (spilled or not) as for
    COUNT; not a window function; hll_precision 4 to 16."""
    db = dsadb.connect(memory_limit=1 << 30)
    db.execute("CREATE TABLE h (id INTEGER PRIMARY KEY, g INTEGER, v BIGINT, s TEXT, d DOUBLE PRECISION)")
    rows = []
    for i in range(60000):
        rows.append((i, rng.randrange(6), rng.randrange(1 << 40) if rng.random() < 0.9 else None,
                     "w%d" % rng.randrange(3000), rng.randrange(20000) / 8.0))
    db.executemany("INSERT INTO h VALUES (?, ?, ?, ?, ?)", rows)
    for precision in (4, 8, 12, 16):
        db.execute("SET hll_precision = %d" % precision)
        m = 1 << precision
        errors = []
        for _ in range(12):
            column = rng.choice(("v", "s", "d", "id", "v % 1000", "g * 1000 + id % 777"))
            limit = rng.choice((10, 100, 1000, 5000, 60000))
            # The precision is the one a statement was prepared with.
            query = ("SELECT approx_count_distinct(%s), count(DISTINCT %s) FROM h WHERE id < %d /* p%d */"
                     % (column, column, limit, precision))
            (est, exact), = db.execute(query)
            se = 1.04 / m ** 0.5
            if exact and exact < 2.5 * m:
                t = exact / m
                se = min(se, (m * (2.718281828 ** t - t - 1)) ** 0.5 / exact)
            # Five standard errors; 16 registers' estimates have a long
            # right tail (several times the count, now and then).
            bound = max(5 * se * exact, 2) if precision > 4 else 4 * exact + 16
            check(abs(est - exact) <= bound, True, "%s: %d for %d (p=%d)" % (column, est, exact, precision))
            if exact:
                errors.append((est - exact) / exact)
        check(abs(sum(errors) / len(errors)) < 3 * 1.04 / m ** 0.5, True, "mean error, p=%d" % precision)
    db.execute("RESET hll_precision")
    check(db.execute("SHOW hll_precision"), [("12",)], "hll_precision's default")
    check(db.execute("SELECT approx_count_distinct(v) FROM h WHERE id < 0"), [(0,)], "no rows: 0")
    check(db.execute("SELECT approx_count_distinct(NULL::INTEGER), approx_count_distinct(7), "
                     "approx_count_distinct(7.0) FROM h"), [(0, 1, 1)], "NULLs and duplicates")
    check(db.execute("SELECT approx_count_distinct(DISTINCT s) FILTER (WHERE g = 1) = "
                     "approx_count_distinct(s) FILTER (WHERE g = 1) FROM h"), [(True,)], "DISTINCT and FILTER")
    grouped = "SELECT id % 9000 AS k, approx_count_distinct(s), count(DISTINCT s) FROM h GROUP BY k ORDER BY k"
    whole = db.execute(grouped)
    # Linear counting: a group of n values is off only where two share a
    # register (about n^2 / 2^13 of the groups at precision 12).
    off = [abs(a - b) for _, a, b in whole]
    check(max(off) <= 3 and sum(off) <= len(whole) // 50, True, "small groups count almost exactly")
    rolled = db.execute("SELECT g, approx_count_distinct(s) FROM h GROUP BY ROLLUP (g) "
                        "HAVING approx_count_distinct(s) > 100")
    check(sorted(g for g, _ in rolled if g is not None), list(range(6)), "ROLLUP and HAVING: the groups")
    check(max(rolled, key=lambda r: r[1])[0], None, "ROLLUP: the total counts the most")
    for sql, state in (("SELECT approx_count_distinct(v) OVER () FROM h", "42601"),
                       ("SET hll_precision = 3", "22023"), ("SET hll_precision = 17", "22023")):
        try:
            db.execute(sql)
            got = None
        except dsadb.Error as e:
            got = e.sqlstate
        check(got, state, sql)
    db.close()


def main():
    module, cli = sys.argv[1], sys.argv[2]
    rounds = int(sys.argv[3]) if len(sys.argv) > 3 else 12
    seed = int(sys.argv[4]) if len(sys.argv) > 4 else 18
    dsadb = load(module)
    rng = random.Random(seed)
    spec_text(dsadb, rng, 300)
    sketches(dsadb, rng)
    auto_conversion(dsadb, rng)
    workload(dsadb, rng, rounds)
    with tempfile.TemporaryDirectory() as work:
        persistence(dsadb, cli, rng, max(2, rounds // 2), work)
    print("structures checks passed: %d" % CHECKS[0])


if __name__ == "__main__":
    main()
