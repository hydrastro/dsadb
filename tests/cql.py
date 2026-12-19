#!/usr/bin/env python3
"""CQL: Cassandra's query language over dsadb's tables (cql.c).

Checks, under SET language = cql:
  - token(): Cassandra's Murmur3Partitioner tokens (the values Cassandra
    gives int keys 1 to 5, and a Python model of its hash, signed tail
    bytes included, for int, bigint, text and composite keys);
  - a model of Cassandra's semantics over a random run of INSERT, INSERT
    IF NOT EXISTS, UPDATE (values, set, list and map changes, IF EXISTS,
    IF conditions), DELETE (rows, partitions, clustering ranges, columns,
    elements) and BATCH, read back with partition reads in clustering
    order (DESC and ASC columns), reversed ORDER BY, slices, LIMIT, full
    scans in token order, PER PARTITION LIMIT, DISTINCT, GROUP BY and
    count(*);
  - counters, as a model adds them up;
  - Cassandra's refusals: ALLOW FILTERING, missing key parts, INSERT into
    counters, ORDER BY outside clustering columns, bind markers in BATCH;
  - timeuuid order, minTimeuuid/maxTimeuuid ranges and toTimestamp;
  - bind markers of every kind, sets and dicts from Python;
  - SET language switching with cached statements, and a live directory
    reopened: its tables' key layouts and CQL types kept.

Usage: cql.py DSADB_MODULE.so [SEED] [STEPS]
"""
import datetime
import decimal
import importlib.util
import json
import os
import random
import shutil
import sys
import tempfile
import uuid

CHECKS = [0]
M64 = (1 << 64) - 1


def load(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def check(ok, what):
    CHECKS[0] += 1
    assert ok, what


def raises(fn, fragment):
    """fn fails with an error naming fragment (or one of a tuple of them)."""
    fragments = fragment if isinstance(fragment, tuple) else (fragment,)
    try:
        fn()
    except Exception as e:  # dsadb.Error
        check(any(f.lower() in str(e).lower() for f in fragments), ("the error", fragment, str(e)))
        return
    check(False, ("expected an error", fragment))


# ---- Cassandra's Murmur3Partitioner, as its Java code computes it ----------

def rotl(x, r):
    return ((x << r) | (x >> (64 - r))) & M64


def fmix(k):
    k ^= k >> 33
    k = (k * 0xff51afd7ed558ccd) & M64
    k ^= k >> 33
    k = (k * 0xc4ceb9fe1a85ec53) & M64
    return k ^ (k >> 33)


def murmur3(data):
    c1, c2 = 0x87c37b91114253d5, 0x4cf5ad432745937f
    n = len(data)
    h1 = h2 = 0
    for i in range(n // 16):
        k1 = int.from_bytes(data[i * 16:i * 16 + 8], "little")
        k2 = int.from_bytes(data[i * 16 + 8:i * 16 + 16], "little")
        k1 = rotl((k1 * c1) & M64, 31) * c2 & M64
        h1 ^= k1
        h1 = (rotl(h1, 27) + h2) & M64
        h1 = (h1 * 5 + 0x52dce729) & M64
        k2 = rotl((k2 * c2) & M64, 33) * c1 & M64
        h2 ^= k2
        h2 = (rotl(h2, 31) + h1) & M64
        h2 = (h2 * 5 + 0x38495ab5) & M64
    tail = data[(n // 16) * 16:]
    signed = [b - 256 if b >= 128 else b for b in tail]   # Java's (long) of a byte
    k1 = k2 = 0
    if len(tail) > 8:
        for i in range(len(tail) - 1, 7, -1):
            k2 ^= (signed[i] << (8 * (i - 8))) & M64
        k2 = rotl((k2 * c2) & M64, 33) * c1 & M64
        h2 ^= k2
    if tail:
        for i in range(min(len(tail), 8) - 1, -1, -1):
            k1 ^= (signed[i] << (8 * i)) & M64
        k1 = rotl((k1 * c1) & M64, 31) * c2 & M64
        h1 ^= k1
    h1 ^= n
    h2 ^= n
    h1 = (h1 + h2) & M64
    h2 = (h2 + h1) & M64
    h1 = fmix(h1)
    h2 = fmix(h2)
    h1 = (h1 + h2) & M64
    token = h1 - (1 << 64) if h1 >= (1 << 63) else h1
    return (1 << 63) - 1 if token == -(1 << 63) else token


def serialize(kind, v):
    if kind == "int":
        return (v & 0xFFFFFFFF).to_bytes(4, "big")
    if kind == "bigint":
        return (v & M64).to_bytes(8, "big")
    return v.encode("utf-8")


def token(kinds, values):
    parts = [serialize(k, v) for k, v in zip(kinds, values)]
    if len(parts) == 1:
        return murmur3(parts[0])
    return murmur3(b"".join(len(p).to_bytes(2, "big") + p + b"\x00" for p in parts))


# ---- the model --------------------------------------------------------------

COLUMNS = ["p1", "p2", "c1", "c2", "l", "mp", "s", "v"]   # SELECT *: keys, then the rest by name


def cql_text(v):
    return "'" + v.replace("'", "''") + "'"


def map_text(d):
    if not d:
        return None
    return "{" + ",".join('"%s":%d' % (k, d[k]) for k in sorted(d)) + "}"


class Model:
    def __init__(self):
        self.rows = {}

    def row_out(self, key):
        r = self.rows[key]
        return (key[0], key[1], key[2], key[3], list(r["l"]) if r["l"] else None, map_text(r["mp"]),
                sorted(r["s"]) if r["s"] else None, r["v"])

    def ordered(self, keys):
        return sorted(keys, key=lambda k: (token(["int", "text"], [k[0], k[1]]), -k[2], k[3]))

    def partition(self, p1, p2):
        return sorted([k for k in self.rows if k[0] == p1 and k[1] == p2], key=lambda k: (-k[2], k[3]))

    def empty(self):
        return {"v": None, "s": set(), "l": [], "mp": {}}


def random_set(rng):
    return set(rng.sample(range(10), rng.randint(0, 3)))


def set_literal(s):
    return "{" + ", ".join(str(x) for x in sorted(s, key=lambda _: random.random())) + "}"


def list_literal(items):
    return "[" + ", ".join(cql_text(x) for x in items) + "]"


def map_literal(d):
    return "{" + ", ".join("%s: %d" % (cql_text(k), v) for k, v in d.items()) + "}"


def run_model(db, rng, steps):
    db.execute("CREATE TABLE m (p1 int, p2 text, c1 int, c2 text, v int, s set<int>, l list<text>, mp map<text, int>, "
               "PRIMARY KEY ((p1, p2), c1, c2)) WITH CLUSTERING ORDER BY (c1 DESC, c2 ASC)")
    model = Model()
    parts = [(p1, p2) for p1 in (1, 2, -7) for p2 in ("a", "b", "é")]
    letters = ["x", "y", "z", "w"]

    def key():
        p1, p2 = rng.choice(parts)
        return (p1, p2, rng.randint(0, 4), rng.choice(["k", "j", "q"]))

    def where(k):
        return "p1 = %d AND p2 = %s AND c1 = %d AND c2 = %s" % (k[0], cql_text(k[1]), k[2], cql_text(k[3]))

    def statement(op, k):
        """One write as CQL, and its effect on the model (a function)."""
        r = model.rows.get(k)
        if op == "insert":
            cols, vals, effect = [], [], {}
            if rng.random() < 0.7:
                v = None if rng.random() < 0.15 else rng.randint(-9, 9)
                cols.append("v"); vals.append("null" if v is None else str(v)); effect["v"] = v
            if rng.random() < 0.4:
                s = random_set(rng)
                cols.append("s"); vals.append(set_literal(s)); effect["s"] = s
            if rng.random() < 0.4:
                items = [rng.choice(letters) for _ in range(rng.randint(0, 3))]
                cols.append("l"); vals.append(list_literal(items)); effect["l"] = items
            if rng.random() < 0.4:
                d = {rng.choice(letters): rng.randint(0, 9) for _ in range(rng.randint(0, 3))}
                cols.append("mp"); vals.append(map_literal(d)); effect["mp"] = d
            text = "INSERT INTO m (p1, p2, c1, c2%s) VALUES (%d, %s, %d, %s%s)" % (
                "".join(", " + c for c in cols), k[0], cql_text(k[1]), k[2], cql_text(k[3]),
                "".join(", " + v for v in vals))

            def apply():
                row = model.rows.setdefault(k, model.empty())
                for c, v in effect.items():
                    row[c] = v if c != "s" else set(v)
            return text, apply
        if op == "update_v":
            v = None if rng.random() < 0.2 else rng.randint(-9, 9)
            text = "UPDATE m SET v = %s WHERE %s" % ("null" if v is None else v, where(k))

            def apply():
                if k in model.rows:
                    model.rows[k]["v"] = v
                elif v is not None:
                    model.rows[k] = model.empty()
                    model.rows[k]["v"] = v
            return text, apply
        if op == "set_add":
            s = random_set(rng) or {1}
            text = "UPDATE m SET s = s + %s WHERE %s" % (set_literal(s), where(k))

            def apply():
                model.rows.setdefault(k, model.empty())["s"] |= s
            return text, apply
        if op == "set_remove":
            s = random_set(rng) or {1}
            text = "UPDATE m SET s = s - %s WHERE %s" % (set_literal(s), where(k))

            def apply():
                if k in model.rows:
                    model.rows[k]["s"] -= s
            return text, apply
        if op == "list_add":
            items = [rng.choice(letters) for _ in range(rng.randint(1, 2))]
            front = rng.random() < 0.4
            text = ("UPDATE m SET l = %s + l WHERE %s" if front else "UPDATE m SET l = l + %s WHERE %s") % (
                list_literal(items), where(k))

            def apply():
                row = model.rows.setdefault(k, model.empty())
                row["l"] = items + row["l"] if front else row["l"] + items
            return text, apply
        if op == "list_remove":
            items = [rng.choice(letters)]
            text = "UPDATE m SET l = l - %s WHERE %s" % (list_literal(items), where(k))

            def apply():
                if k in model.rows:
                    model.rows[k]["l"] = [x for x in model.rows[k]["l"] if x not in items]
            return text, apply
        if op == "map_put":
            name, v = rng.choice(letters), rng.randint(0, 9)
            text = "UPDATE m SET mp[%s] = %d WHERE %s" % (cql_text(name), v, where(k))

            def apply():
                model.rows.setdefault(k, model.empty())["mp"][name] = v
            return text, apply
        if op == "map_merge":
            d = {rng.choice(letters): rng.randint(0, 9) for _ in range(2)}
            text = "UPDATE m SET mp = mp + %s WHERE %s" % (map_literal(d), where(k))

            def apply():
                model.rows.setdefault(k, model.empty())["mp"].update(d)
            return text, apply
        if op == "map_remove":
            names = {rng.choice(letters)}
            text = "UPDATE m SET mp = mp - {%s} WHERE %s" % (", ".join(cql_text(x) for x in names), where(k))

            def apply():
                if k in model.rows:
                    for x in names:
                        model.rows[k]["mp"].pop(x, None)
            return text, apply
        if op == "delete_row":
            text = "DELETE FROM m WHERE %s" % where(k)

            def apply():
                model.rows.pop(k, None)
            return text, apply
        if op == "delete_partition":
            text = "DELETE FROM m WHERE p1 = %d AND p2 = %s" % (k[0], cql_text(k[1]))

            def apply():
                for x in [x for x in model.rows if x[0] == k[0] and x[1] == k[1]]:
                    del model.rows[x]
            return text, apply
        if op == "delete_range":
            bound, op2 = rng.randint(0, 4), rng.choice(["<", "<=", ">", ">="])
            text = "DELETE FROM m WHERE p1 = %d AND p2 = %s AND c1 %s %d" % (k[0], cql_text(k[1]), op2, bound)
            test = {"<": lambda c: c < bound, "<=": lambda c: c <= bound, ">": lambda c: c > bound,
                    ">=": lambda c: c >= bound}[op2]

            def apply():
                for x in [x for x in model.rows if x[0] == k[0] and x[1] == k[1] and test(x[2])]:
                    del model.rows[x]
            return text, apply
        if op == "delete_columns":
            text = "DELETE v, s FROM m WHERE %s" % where(k)

            def apply():
                if k in model.rows:
                    model.rows[k]["v"] = None
                    model.rows[k]["s"] = set()
            return text, apply
        if op == "delete_element":
            name = rng.choice(letters)
            text = "DELETE mp[%s] FROM m WHERE %s" % (cql_text(name), where(k))

            def apply():
                if k in model.rows:
                    model.rows[k]["mp"].pop(name, None)
            return text, apply
        raise ValueError(op)

    writes = ["insert", "insert", "update_v", "set_add", "set_remove", "list_add", "list_remove", "map_put",
              "map_merge", "map_remove", "delete_row", "delete_partition", "delete_range", "delete_columns",
              "delete_element"]
    for step in range(steps):
        choice = rng.random()
        k = key()
        if choice < 0.1:
            # INSERT IF NOT EXISTS: applied when the row is not there.
            v = rng.randint(0, 9)
            got = db.execute("INSERT INTO m (p1, p2, c1, c2, v) VALUES (%d, %s, %d, %s, %d) IF NOT EXISTS" % (
                k[0], cql_text(k[1]), k[2], cql_text(k[3]), v))
            check(got == [(k not in model.rows,)], ("IF NOT EXISTS", k, got))
            if k not in model.rows:
                model.rows[k] = model.empty()
                model.rows[k]["v"] = v
        elif choice < 0.17:
            v = rng.randint(0, 9)
            if rng.random() < 0.5:
                got = db.execute("UPDATE m SET v = %d WHERE %s IF EXISTS" % (v, where(k)))
                applied = k in model.rows
            else:
                want = rng.randint(0, 3)
                got = db.execute("UPDATE m SET v = %d WHERE %s IF v = %d" % (v, where(k), want))
                applied = k in model.rows and model.rows[k]["v"] == want
            check(got == [(applied,)], ("conditional update", k, got, applied))
            if applied:
                model.rows[k]["v"] = v
        elif choice < 0.25:
            # A BATCH: all of it, atomically.
            texts, effects = [], []
            for _ in range(rng.randint(2, 4)):
                text, apply = statement(rng.choice(writes), key())
                texts.append(text)
                effects.append(apply)
            db.execute("BEGIN BATCH " + "; ".join(texts) + "; APPLY BATCH")
            for apply in effects:
                apply()
        else:
            text, apply = statement(rng.choice(writes), k)
            db.execute(text)
            apply()
        for row in model.rows.values():
            if not row["l"]:
                row["l"] = []
        if step % 7 == 0 or step == steps - 1:
            verify(db, model, rng, parts)


def verify(db, model, rng, parts):
    p1, p2 = rng.choice(parts)
    keys = model.partition(p1, p2)
    got = db.execute("SELECT * FROM m WHERE p1 = ? AND p2 = ?", (p1, p2))
    want = [model.row_out(k) for k in keys]
    check(got == want, ("partition read", p1, p2, got, want))
    got = db.execute("SELECT c1, c2 FROM m WHERE p1 = ? AND p2 = ? ORDER BY c1 ASC, c2 DESC", (p1, p2))
    check(got == [(k[2], k[3]) for k in reversed(keys)], ("reversed", got))
    bound = rng.randint(0, 4)
    got = db.execute("SELECT c1, c2 FROM m WHERE p1 = ? AND p2 = ? AND c1 >= ? LIMIT 3", (p1, p2, bound))
    check(got == [(k[2], k[3]) for k in keys if k[2] >= bound][:3], ("slice", bound, got))
    got = db.execute("SELECT c1, c2 FROM m WHERE p1 = ? AND p2 = ? AND (c1, c2) > (?, ?)", (p1, p2, bound, "k"))
    check(got == [(k[2], k[3]) for k in keys if (k[2], k[3]) > (bound, "k")], ("tuple slice", got))
    got = db.execute("SELECT c2 FROM m WHERE p1 = ? AND p2 = ? AND c1 = ? AND c2 IN ('k', 'q')", (p1, p2, bound))
    check(got == [(k[3],) for k in keys if k[2] == bound and k[3] in ("k", "q")], ("IN", got))
    every = model.ordered(model.rows)
    got = db.execute("SELECT * FROM m")
    check(got == [model.row_out(k) for k in every], ("full scan in token order", got))
    got = db.execute("SELECT p1, p2, c1, c2 FROM m PER PARTITION LIMIT 1")
    firsts, seen = [], set()
    for k in every:
        if (k[0], k[1]) not in seen:
            seen.add((k[0], k[1]))
            firsts.append(k)
    check(got == firsts, ("per partition limit", got))
    got = db.execute("SELECT DISTINCT p1, p2 FROM m")
    check(got == [(k[0], k[1]) for k in firsts], ("distinct", got))
    got = db.execute("SELECT p1, p2, count(*) FROM m GROUP BY p1, p2")
    check(got == [(k[0], k[1], sum(1 for x in every if x[:2] == k[:2])) for k in firsts], ("group by", got))
    check(db.execute("SELECT count(*) FROM m") == [(len(model.rows),)], "count")
    got = db.execute("SELECT p1, p2, token(p1, p2) FROM m PER PARTITION LIMIT 1")
    check(all(t == token(["int", "text"], [a, b]) for a, b, t in got), ("tokens", got))
    got = db.execute("SELECT p1, p2 FROM m WHERE token(p1, p2) > ? PER PARTITION LIMIT 1", (0,))
    check(got == [(k[0], k[1]) for k in firsts if token(["int", "text"], [k[0], k[1]]) > 0], ("token range", got))


def run_counters(db, rng):
    db.execute("CREATE TABLE hits (page text, day int, views counter, likes counter, PRIMARY KEY (page, day))")
    model = {}
    for _ in range(300):
        page, day = rng.choice(["home", "about", "blog"]), rng.randint(1, 3)
        dv, dl = rng.randint(-3, 5), rng.randint(-2, 2)
        which = rng.random()
        if which < 0.4:
            db.execute("UPDATE hits SET views = views + ? WHERE page = ? AND day = ?", (dv, page, day))
            row = model.setdefault((page, day), [None, None])
            row[0] = (row[0] or 0) + dv
        elif which < 0.7:
            db.execute("UPDATE hits SET views = views - %d, likes = likes + %d WHERE page = '%s' AND day IN (%d, %d)"
                       % (dv, dl, page, day, day % 3 + 1))
            for d in sorted({day, day % 3 + 1}):
                row = model.setdefault((page, d), [None, None])
                row[0] = (row[0] or 0) - dv
                row[1] = (row[1] or 0) + dl
        else:
            db.execute("UPDATE hits SET likes += ? WHERE page = ? AND day = ?", (dl, page, day))
            row = model.setdefault((page, day), [None, None])
            row[1] = (row[1] or 0) + dl
    for (page, day), (views, likes) in model.items():
        got = db.execute("SELECT likes, views FROM hits WHERE page = ? AND day = ?", (page, day))
        check(got == [(likes, views)], ("counter", page, day, got, likes, views))
    raises(lambda: db.execute("INSERT INTO hits (page, day, views) VALUES ('x', 1, 1)"),
           "INSERT statements are not allowed on counter tables")
    raises(lambda: db.execute("UPDATE hits SET views = 5 WHERE page = 'x' AND day = 1"),
           "cannot set the value of counter column")


def run_refusals(db):
    db.execute("CREATE TABLE r (a int, b int, c int, d text, n tinyint, PRIMARY KEY ((a, b), c))")
    filtering = "use ALLOW FILTERING"
    raises(lambda: db.execute("SELECT * FROM r WHERE d = 'x'"), filtering)
    raises(lambda: db.execute("SELECT * FROM r WHERE a = 1"), filtering)
    raises(lambda: db.execute("SELECT * FROM r WHERE c = 1"), filtering)
    db.execute("SELECT * FROM r WHERE d = 'x' ALLOW FILTERING")
    db.execute("SELECT * FROM r WHERE a = 1 AND b = 2 AND c > 3")
    raises(lambda: db.execute("SELECT * FROM r WHERE a = 1 AND b = 2 ORDER BY d"), "clustered columns")
    raises(lambda: db.execute("SELECT * FROM r ORDER BY c"), "partition key is restricted")
    raises(lambda: db.execute("INSERT INTO r (a, c) VALUES (1, 2)"), "partition key parts are missing: b")
    raises(lambda: db.execute("INSERT INTO r (a, b) VALUES (1, 2)"), "clustering keys are missing: c")
    raises(lambda: db.execute("UPDATE r SET d = 'x' WHERE a = 1 AND b = 2"), "clustering keys are missing: c")
    raises(lambda: db.execute("UPDATE r SET d = 'x' WHERE a = 1 AND b = 2 AND c > 1"), "slice restrictions")
    raises(lambda: db.execute("UPDATE r SET a = 1 WHERE a = 1 AND b = 2 AND c = 3"), "PRIMARY KEY part a")
    raises(lambda: db.execute("DELETE FROM r WHERE a = 1"), "partition key parts are missing: b")
    raises(lambda: db.execute("SELECT nope FROM r"), "undefined column name nope")
    raises(lambda: db.execute("SELECT * FROM nope"), "does not exist")
    raises(lambda: db.execute("BEGIN BATCH INSERT INTO r (a, b, c) VALUES (?, 1, 1) APPLY BATCH"),
           "bind markers in a BATCH")
    raises(lambda: db.execute("INSERT INTO r (a, b, c) VALUES (1, 1, 1) USING TTL 10"), "TTL is not supported")
    raises(lambda: db.execute("CREATE TABLE bad (a int PRIMARY KEY, n counter, x int)"), "cannot mix counter")
    raises(lambda: db.execute("CREATE TABLE bad (a int PRIMARY KEY, x int static)"), "static columns")
    raises(lambda: db.execute("CREATE TABLE r (a int PRIMARY KEY)"), "already exists")
    db.execute("CREATE TABLE IF NOT EXISTS r (a int PRIMARY KEY)")
    # A batch is atomic: a failing statement leaves none of it.
    raises(lambda: db.execute("BEGIN BATCH INSERT INTO r (a, b, c) VALUES (5, 5, 5); "
                              "INSERT INTO r (a, b, c, n) VALUES (5, 5, 6, 300) APPLY BATCH"), "check constraint")
    check(db.execute("SELECT count(*) FROM r WHERE a = 5 AND b = 5") == [(0,)], "batch atomic")


def run_types(db):
    db.execute("CREATE TABLE ev (k int, at timeuuid, u uuid, t timestamp, n tinyint, f float, a ascii, "
               "PRIMARY KEY (k, at)) WITH CLUSTERING ORDER BY (at DESC)")
    for i in range(6):
        db.execute("INSERT INTO ev (k, at, n) VALUES (1, now(), ?)", (i,))
    got = db.execute("SELECT at, n FROM ev WHERE k = 1")
    check([n for _, n in got] == [5, 4, 3, 2, 1, 0], ("timeuuid DESC: newest first", got))
    mid = got[2][0]
    check(len(db.execute("SELECT at FROM ev WHERE k = 1 AND at > ?", (mid,))) == 2, "timeuuid >")
    check(len(db.execute("SELECT at FROM ev WHERE k = 1 AND at <= ?", (mid,))) == 4, "timeuuid <=")
    now = datetime.datetime.now(datetime.timezone.utc)
    early = (now - datetime.timedelta(hours=1)).strftime("%Y-%m-%d %H:%M:%S+0000")
    late = (now + datetime.timedelta(hours=1)).strftime("%Y-%m-%d %H:%M:%S+0000")
    got = db.execute("SELECT count(*) FROM ev WHERE k = 1 AND at > maxTimeuuid('%s') AND at < minTimeuuid('%s')"
                     % (early, late))
    check(got == [(6,)], ("minTimeuuid/maxTimeuuid", got))
    ts = db.execute("SELECT toTimestamp(at), toUnixTimestamp(at) FROM ev WHERE k = 1 LIMIT 1")[0]
    stamp = datetime.datetime.fromisoformat(ts[0])
    check(abs((stamp - now).total_seconds()) < 60, ("toTimestamp", ts))
    check(abs(ts[1] / 1000 - now.timestamp()) < 60, ("toUnixTimestamp", ts))
    raises(lambda: db.execute("INSERT INTO ev (k, at) VALUES (2, %s)" % uuid.uuid4()), "check constraint")
    raises(lambda: db.execute("INSERT INTO ev (k, at, n) VALUES (2, now(), 300)"), "check constraint")
    raises(lambda: db.execute("INSERT INTO ev (k, at, a) VALUES (2, now(), 'é')"), "check constraint")
    raises(lambda: db.execute("INSERT INTO ev (k, at, n) VALUES (2, now(), 'x')"), "invalid string constant")
    db.execute("INSERT INTO ev (k, at, u, t, f) VALUES (3, ?, ?, 1700000000123, 1.5)", (str(uuid.uuid1()),
                                                                                        str(uuid.uuid4())))
    got = db.execute("SELECT t, f FROM ev WHERE k = 3")
    check(got == [("2023-11-14 22:13:20.123+00:00", 1.5)], ("a timestamp in milliseconds", got))
    db.execute("CREATE TABLE bag (k int PRIMARY KEY, s set<text>, l list<bigint>, m map<int, text>)")
    db.execute("INSERT INTO bag (k, s, l, m) VALUES (?, ?, ?, ?)", (1, {"b", "a"}, [3, 1, 3], {"10": "x", "9": "y"}))
    got = db.execute("SELECT s, l, m FROM bag WHERE k = 1")
    check(got == [(["a", "b"], [3, 1, 3], '{"9":"y","10":"x"}')], ("collections from Python", got))
    db.execute("UPDATE bag SET m[2] = 'two', l[0] = 7, s = s + ? WHERE k = 1", ({"c"},))
    got = db.execute("SELECT s, l, m FROM bag WHERE k = 1")
    check(got == [(["a", "b", "c"], [7, 1, 3], '{"2":"two","9":"y","10":"x"}')], ("element updates", got))
    raises(lambda: db.execute("UPDATE bag SET l[9] = 1 WHERE k = 1"), "out of bound")
    raises(lambda: db.execute("UPDATE bag SET l[0] = 1 WHERE k = 2"), "list which is null")
    db.execute("INSERT INTO bag (k, s) VALUES (3, {})")
    check(db.execute("SELECT s FROM bag WHERE k = 3") == [(None,)], "an empty set is null")
    check(db.execute("SELECT k FROM bag WHERE s CONTAINS 'c' ALLOW FILTERING") == [(1,)], "CONTAINS")
    check(db.execute("SELECT k FROM bag WHERE m CONTAINS KEY 9 ALLOW FILTERING") == [(1,)], "CONTAINS KEY")
    # A decimal keeps its fraction: 38 digits, 18 after the point.
    db.execute("CREATE TABLE money (k int PRIMARY KEY, d decimal, v varint)")
    db.execute("INSERT INTO money (k, d, v) VALUES (1, 12.345, 123456789012345678901234567890)")
    db.execute("INSERT INTO money (k, d) VALUES (2, ?)", (decimal.Decimal("-98765432109876543.000000000000000001"),))
    got = db.execute("SELECT d, v FROM money WHERE k IN (1, 2)")
    check(got == [(decimal.Decimal("12.345"), 123456789012345678901234567890),
                  (decimal.Decimal("-98765432109876543.000000000000000001"), None)], ("decimals", got))


def run_schema(db, path, module):
    db.execute("CREATE KEYSPACE app WITH replication = {'class': 'SimpleStrategy', 'replication_factor': 3}")
    db.execute("USE app")
    db.execute("CREATE TABLE log (who text, at int, what list<text>, PRIMARY KEY (who, at)) "
               "WITH CLUSTERING ORDER BY (at DESC) AND comment = 'a log'")
    db.execute("CREATE INDEX ON log (at)")
    for i in range(4):
        db.execute("INSERT INTO log (who, at, what) VALUES ('ada', ?, ?)", (i, ["e%d" % i]))
    db.execute("ALTER TABLE log ADD tags set<int>")
    db.execute("ALTER TABLE log RENAME at TO seq")
    db.execute("UPDATE log SET tags = tags + {1} WHERE who = 'ada' AND seq = 2")
    raises(lambda: db.execute("ALTER TABLE log RENAME tags TO t"), "non PRIMARY KEY")
    raises(lambda: db.execute("ALTER TABLE log DROP seq"), "PRIMARY KEY column")
    want = [("ada", 3, None, ["e3"]), ("ada", 2, [1], ["e2"]), ("ada", 1, None, ["e1"]), ("ada", 0, None, ["e0"])]
    check(db.execute("SELECT * FROM log WHERE who = 'ada'") == want, "altered table")
    db.execute("SET language = sql")
    got = db.execute("SELECT column_name, domain_name FROM information_schema.columns WHERE table_schema = 'app' "
                     "AND table_name = 'log' ORDER BY ordinal_position")
    check(got == [("who", None), ("seq", None), ("what", "list<text>"), ("tags", "set<int>")], ("domains", got))
    db.close()
    # Reopened: the key layout and the CQL types are the database's.
    db = module.connect(live=path)
    db.execute("SET language = cql")
    db.execute("USE app")
    check(db.execute("SELECT * FROM log WHERE who = 'ada'") == want, "reopened")
    check(db.execute("SELECT seq FROM log WHERE who = 'ada' ORDER BY seq ASC LIMIT 1") == [(0,)], "reopened ORDER BY")
    db.execute("UPDATE log SET what = what + ['more'] WHERE who = 'ada' AND seq = 0")
    check(db.execute("SELECT what FROM log WHERE who = 'ada' AND seq = 0") == [(["e0", "more"],)], "reopened update")
    db.execute("DROP KEYSPACE app")
    # Prepared before, USE app is SET SCHEMA's to refuse; new, CQL's.
    raises(lambda: db.execute("USE app"), ("does not exist", "unknown schema"))
    raises(lambda: db.execute("USE  app"), "does not exist")
    return db


def main():
    dsadb = load(sys.argv[1])
    seed = int(sys.argv[2]) if len(sys.argv) > 2 else 11
    steps = int(sys.argv[3]) if len(sys.argv) > 3 else 400
    rng = random.Random(seed)
    db = dsadb.connect()
    db.execute("SET language = cql")
    # Cassandra's tokens of int keys 1 to 5, as its documentation shows them.
    db.execute("CREATE TABLE ints (id int PRIMARY KEY)")
    for i in range(1, 6):
        db.execute("INSERT INTO ints (id) VALUES (?)", (i,))
    got = db.execute("SELECT id, token(id) FROM ints")
    want = [(5, -7509452495886106294), (1, -4069959284402364209), (2, -3248873570005575792),
            (4, -2729420104000364805), (3, 9010454139840013625)]
    check(got == want, ("Cassandra's int tokens, in token order", got))
    for kinds, gen in ((["int"], lambda: [rng.randint(-2 ** 31, 2 ** 31 - 1)]),
                       (["bigint"], lambda: [rng.randint(-2 ** 63, 2 ** 63 - 1)]),
                       (["text"], lambda: ["".join(rng.choice("aé€😀z") for _ in range(rng.randint(0, 40)))]),
                       (["int", "text"], lambda: [rng.randint(-99, 99), "".join(rng.choice("ab\xff")
                                                                               for _ in range(rng.randint(0, 30)))])):
        for _ in range(60):
            values = gen()
            db.execute("SET language = sql")
            got = db.execute("SELECT cql_token(?%s)" % (", ?" * len(values)), [",".join(kinds)] + values)[0][0]
            db.execute("SET language = cql")
            check(got == token(kinds, values), ("token", kinds, values, got))
    run_model(db, rng, steps)
    run_counters(db, rng)
    run_refusals(db)
    run_types(db)
    # The session's language: SQL reads the same tables; cached statements
    # are prepared again in the language now set.
    cql_count = db.execute("SELECT count(*) FROM m")
    db.execute("SET language = sql")
    check(db.execute("SELECT count(*) FROM m") == cql_count, "SQL reads the CQL table")
    check(db.execute("SELECT count(*) FROM m WHERE p1 = 1") == db.execute("SELECT count(*) FROM m WHERE p1 = 1"), "")
    db.execute("SET language = cql")
    check(db.execute("SELECT count(*) FROM m") == cql_count, "CQL again, the statement prepared again")
    # The same text means another statement in each language: CQL's INSERT
    # writes over the row, SQL's refuses a duplicate key.
    db.execute("INSERT INTO ints (id) VALUES (1)")
    db.execute("SET language = sql")
    raises(lambda: db.execute("INSERT INTO ints (id) VALUES (1)"), "duplicate")
    db.execute("SET language = cql")
    db.execute("INSERT INTO ints (id) VALUES (1)")
    db.close()
    directory = tempfile.mkdtemp(prefix="dsadb-cql-")
    try:
        live = os.path.join(directory, "db")
        db = dsadb.connect(live=live)
        db.execute("SET language = cql")
        db = run_schema(db, live, dsadb)
        db.close()
    finally:
        shutil.rmtree(directory, ignore_errors=True)
    print("cql: %d checks passed" % CHECKS[0])


if __name__ == "__main__":
    main()
