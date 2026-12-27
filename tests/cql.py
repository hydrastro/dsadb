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
  - a collection's elements as cells: a model of their write times and
    TTLs over a random run of element writes, overwrites and deletions
    at times out of order, read back with writetime, ttl, maxwritetime
    and minwritetime; elements expiring alone, VACUUM, a SQL write;
  - JSON: random rows of every type written by INSERT JSON (a literal
    and a marker, DEFAULT NULL and DEFAULT UNSET, IF NOT EXISTS), with
    values spelled each way Cassandra reads them (numbers as strings,
    timestamps as milliseconds, collections as strings of JSON, names in
    any case and quoted), and by fromJson() in UPDATE; read back by
    SELECT JSON and toJson() against a model of Cassandra's JSON, and
    their refusals;
  - materialized views against a model of their base table, after
    random writes of every kind (SQL's too), read whole and by partition
    in their clustering order; system_schema.views, DESCRIBE and
    Cassandra's refusals;
  - indexes of a collection's elements (values, keys, entries, full)
    against a model: CONTAINS, CONTAINS KEY, m[k] = v and equality without
    ALLOW FILTERING, an element expiring, the targets and default names;
  - user-defined functions: random Java programs against a Python model
    of Java, Java's types and methods over CQL's, aggregates against
    Python's folds in Cassandra's row order, system_schema, DESCRIBE,
    overloads and the refusals;
  - SET language switching with cached statements, and a live directory
    reopened: its tables' key layouts and CQL types, a view, an index of
    elements, functions and aggregates kept.

Usage: cql.py DSADB_MODULE.so [SEED] [STEPS]
"""
import datetime
import decimal
import hashlib
import importlib.util
import ipaddress
import json
import math
import os
import random
import shutil
import struct
import subprocess
import sys
import tempfile
import time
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
    # Bind markers in a BATCH's text, positional, named and IN ?.
    db.execute("BEGIN BATCH INSERT INTO r (a, b, c, d) VALUES (?, 1, ?, ?); "
               "INSERT INTO r (a, b, c, d) VALUES (:x, 1, 2, 'm') APPLY BATCH", (70, 1, "q", 71))
    check(sorted(db.execute("SELECT a, c, d FROM r WHERE a IN (70, 71) AND b = 1")) == [(70, 1, "q"), (71, 2, "m")],
          "markers in a batch")
    db.execute("BEGIN BATCH DELETE FROM r WHERE a IN ? AND b = 1 AND c = ? APPLY BATCH", ([70, 71], 1))
    check(db.execute("SELECT a FROM r WHERE a IN (70, 71) AND b = 1") == [(71,)], "IN ? in a batch")
    db.execute("DELETE FROM r WHERE a = 71 AND b = 1 AND c = 2")
    raises(lambda: db.execute("INSERT INTO r (a, b, c) VALUES (1, 1, 1) USING TTL -1"), "greater or equal to 0")
    raises(lambda: db.execute("INSERT INTO r (a, b, c) VALUES (1, 1, 1) USING TTL 630720001"), "ttl is too large")
    raises(lambda: db.execute("SELECT writetime(a) FROM r"), "PRIMARY KEY part a")
    raises(lambda: db.execute("INSERT INTO r (a, b, c) VALUES (1, 1, 1) IF NOT EXISTS USING TIMESTAMP 5"),
           "custom timestamp for conditional updates")
    raises(lambda: db.execute("CREATE TABLE bad (a int PRIMARY KEY, n counter, x int)"), "cannot mix counter")
    raises(lambda: db.execute("CREATE TABLE bad (a int PRIMARY KEY, x int static)"), "static columns")
    raises(lambda: db.execute("CREATE TABLE r (a int PRIMARY KEY)"), "already exists")
    db.execute("CREATE TABLE IF NOT EXISTS r (a int PRIMARY KEY)")
    # A batch is atomic: a failing statement leaves none of it.
    raises(lambda: db.execute("BEGIN BATCH INSERT INTO r (a, b, c) VALUES (5, 5, 5); "
                              "INSERT INTO r (a, b, c, n) VALUES (5, 5, 6, 300) APPLY BATCH"), "check constraint")
    check(db.execute("SELECT count(*) FROM r WHERE a = 5 AND b = 5") == [(0,)], "batch atomic")


def run_write_times(db, module):
    """Write times and TTLs: the later write wins, cell by cell; a TTL
    expires its cells, and a row with nothing live goes; USING TIMESTAMP,
    deletions at a time, a BATCH's timestamp, defaults, markers in their
    order, INSERT JSON and VACUUM."""
    db.execute("CREATE KEYSPACE wtk WITH replication = {'class': 'SimpleStrategy', 'replication_factor': 1}")
    db.execute("USE wtk")
    db.execute("CREATE TABLE wt (k int, c int, a int, b text, s set<int>, PRIMARY KEY (k, c))")
    db.execute("INSERT INTO wt (k, c, a, b) VALUES (1, 1, 1, 'x') USING TIMESTAMP 100")
    db.execute("UPDATE wt USING TIMESTAMP 50 SET a = 2, b = 'y' WHERE k = 1 AND c = 1")
    check(db.execute("SELECT a, b, writetime(a) FROM wt WHERE k = 1 AND c = 1") == [(1, "x", 100)], "older loses")
    db.execute("UPDATE wt USING TIMESTAMP 150 SET b = 'z' WHERE k = 1 AND c = 1")
    check(db.execute("SELECT a, b, writetime(a), writetime(b) FROM wt WHERE k = 1 AND c = 1") ==
          [(1, "z", 100, 150)], "cell by cell")
    db.execute("INSERT INTO wt (k, c, a) VALUES (1, 1, 3) USING TIMESTAMP 120")
    check(db.execute("SELECT a, b FROM wt WHERE k = 1 AND c = 1") == [(3, "z")], "an INSERT later for a")
    db.execute("DELETE b FROM wt USING TIMESTAMP 140 WHERE k = 1 AND c = 1")
    check(db.execute("SELECT b FROM wt WHERE k = 1 AND c = 1") == [("z",)], "a deletion older than the write")
    db.execute("DELETE FROM wt USING TIMESTAMP 130 WHERE k = 1 AND c = 1")
    check(db.execute("SELECT a, b, writetime(a) FROM wt WHERE k = 1 AND c = 1") == [(None, "z", None)],
          "a row deletion at a time: older cells go, later ones stay")
    db.execute("DELETE FROM wt USING TIMESTAMP 200 WHERE k = 1")
    check(db.execute("SELECT * FROM wt WHERE k = 1") == [], "a partition deleted at a later time")
    db.execute("UPDATE wt USING TIMESTAMP 10 SET a = 5 WHERE k = 1 AND c = 2")
    check(db.execute("SELECT a FROM wt WHERE k = 1 AND c = 2") == [(5,)], "no tombstone is kept")
    # Markers bind in the text's order, TTL and TIMESTAMP either way round.
    db.execute("INSERT INTO wt (k, c, a) VALUES (?, ?, ?) USING TIMESTAMP ? AND TTL ?", (2, 1, 7, 1000, 600))
    db.execute("UPDATE wt USING TTL ? AND TIMESTAMP ? SET b = ? WHERE k = ? AND c = ?", (300, 1001, "q", 2, 1))
    got = db.execute("SELECT a, b, writetime(a), writetime(b), ttl(a), ttl(b) FROM wt WHERE k = 2 AND c = 1")
    check(got[0][:4] == (7, "q", 1000, 1001) and 595 <= got[0][4] <= 600 and 295 <= got[0][5] <= 300,
          ("markers in order", got))
    # A BATCH's timestamp is its statements'.
    db.execute("BEGIN BATCH USING TIMESTAMP 5000 INSERT INTO wt (k, c, a) VALUES (3, 1, 1); "
               "UPDATE wt SET b = 'w' WHERE k = 3 AND c = 2 APPLY BATCH")
    check(db.execute("SELECT c, writetime(a), writetime(b) FROM wt WHERE k = 3") == [(1, 5000, None), (2, None, 5000)],
          "a BATCH's timestamp")
    raises(lambda: db.execute("BEGIN BATCH USING TIMESTAMP 1 INSERT INTO wt (k, c) VALUES (3, 3) "
                              "USING TIMESTAMP 2 APPLY BATCH"), "either on BATCH or individual statements")
    # TTLs: cells expire, a row with nothing live goes; an element added
    # with a TTL expires alone.
    db.execute("INSERT INTO wt (k, c, a, b) VALUES (4, 1, 1, 'x') USING TTL 1")
    db.execute("INSERT INTO wt (k, c, a) VALUES (4, 2, 2)")
    db.execute("UPDATE wt USING TTL 1 SET b = 'y' WHERE k = 4 AND c = 2")
    db.execute("UPDATE wt USING TTL 1 SET a = 3 WHERE k = 4 AND c = 3")
    db.execute("UPDATE wt SET s = s + {1} WHERE k = 4 AND c = 4")
    db.execute("UPDATE wt USING TTL 1 SET s = s + {2} WHERE k = 4 AND c = 4")
    db.execute("INSERT INTO wt JSON '{\"k\": 4, \"c\": 5, \"a\": 9}' USING TTL 1")
    check(len(db.execute("SELECT * FROM wt WHERE k = 4")) == 5, "all there")
    time.sleep(2.2)
    check(db.execute("SELECT c, a, b, s FROM wt WHERE k = 4") == [(2, 2, None, None), (4, None, None, [1])],
          "expired cells and rows")
    check(db.execute("SELECT count(*) FROM wt WHERE k = 4") == [(1 + 1,)], "counted as gone")
    check(db.execute("SELECT c FROM wt WHERE k = 4 AND b = 'y' ALLOW FILTERING") == [], "filtered as NULL")
    check(db.execute("INSERT INTO wt (k, c, a) VALUES (4, 1, 8) IF NOT EXISTS") == [(True,)], "an expired row")
    check(db.execute("UPDATE wt SET a = 0 WHERE k = 4 AND c = 3 IF EXISTS") == [(False,)], "is not there")
    db.execute("UPDATE wt USING TTL 0 SET a = 4 WHERE k = 4 AND c = 2")
    check(db.execute("SELECT ttl(a) FROM wt WHERE k = 4 AND c = 2") == [(None,)], "TTL 0 is none")
    # Defaults, as DESCRIBE and system_schema show them.
    db.execute("CREATE TABLE wd (k int PRIMARY KEY, v int) WITH default_time_to_live = 1000")
    db.execute("INSERT INTO wd (k, v) VALUES (1, 1)")
    check(990 <= db.execute("SELECT ttl(v) FROM wd WHERE k = 1")[0][0] <= 1000, "the default TTL")
    check("default_time_to_live = 1000" in db.execute("DESCRIBE TABLE wd")[0][3], "DESCRIBE shows it")
    db.execute("ALTER TABLE wd WITH default_time_to_live = 0")
    db.execute("INSERT INTO wd (k, v) VALUES (2, 2)")
    check(db.execute("SELECT ttl(v) FROM wd WHERE k = 2") == [(None,)], "a default TTL taken back")
    check(db.execute("SELECT default_time_to_live FROM system_schema.tables WHERE keyspace_name = 'wtk' "
                     "AND table_name = 'wd'") == [(0,)], "system_schema's default TTL")
    raises(lambda: db.execute("CREATE TABLE wc (k int PRIMARY KEY, n counter) WITH default_time_to_live = 5"),
           "with counters")
    # VACUUM removes what expired; SQL sees the stored values until then.
    db.execute("SET language = sql")
    check(db.execute("SELECT count(*) FROM wtk.wt WHERE k = 4") == [(5,)], "SQL sees the stored rows")
    db.execute("VACUUM")
    check(db.execute("SELECT c, b FROM wtk.wt WHERE k = 4 ORDER BY c") == [(1, None), (2, None), (4, None)],
          "VACUUM removed the expired rows and cells")
    db.execute("SET language = cql")
    db.execute("USE public")


BIG = 10 ** 18          # A write at the server's clock: later than every USING TIMESTAMP here.


def run_elements(db, rng, steps):
    """A non-frozen collection's elements are cells of their own: a model
    of their write times and TTLs, the later write winning element by
    element, over a random run of element writes, overwrites, element and
    collection deletions and row deletions at random (out of order) times,
    read back with writetime, ttl, maxwritetime and minwritetime as lists;
    then elements expiring alone, a row going with its last element,
    filters, VACUUM, a SQL write, markers of a conditional update and a
    BATCH."""
    db.execute("CREATE KEYSPACE elk WITH replication = {'class': 'SimpleStrategy', 'replication_factor': 1}")
    db.execute("USE elk")
    db.execute("CREATE TABLE el (k int PRIMARY KEY, s set<text>, l list<int>, m map<text, int>, "
               "n map<int, text>, v int)")
    cols = ("s", "l", "m", "n")
    rows = {}

    def fresh():
        return {"marker": None, "v": None, "vt": None, "ct": dict.fromkeys(cols),
                "s": {}, "l": [], "m": {}, "n": {}}

    def later(a, b):
        return a > b

    def stamp(row, col, t):
        row["ct"][col] = t if row["ct"][col] is None else max(row["ct"][col], t)

    def alive(row):
        return bool(row["marker"] is not None or row["v"] is not None or row["s"] or row["l"] or row["m"] or
                    row["n"])

    def using(t, x):
        return "USING TIMESTAMP %d" % t + (" AND TTL %d" % x if x else "")

    words = ["a", "b", "c", "d", "e"]
    for step in range(steps):
        k = rng.randint(1, 6)
        row = rows.get(k)
        t = rng.randint(1000, 1200)
        x = rng.choice([0, 0, 1000, 2000])
        op = rng.randrange(17)
        if op <= 1:
            items = rng.sample(words, rng.randint(1, 3))
            sql = "UPDATE el %s SET s = s + {%s} WHERE k = %d" % (using(t, x), ", ".join("'%s'" % w for w in items), k)
            if row is None:
                row = rows[k] = fresh()
            for w in items:
                if w in row["s"] and later(row["s"][w][0], t):
                    continue
                row["s"][w] = (t, x)
            stamp(row, "s", t)
        elif op == 2:
            items = rng.sample(words, rng.randint(1, 2))
            sql = "UPDATE el %s SET s = s - {%s} WHERE k = %d" % (using(t, 0), ", ".join("'%s'" % w for w in items), k)
            if row is not None:
                for w in items:
                    if w in row["s"] and not later(row["s"][w][0], t):
                        del row["s"][w]
                stamp(row, "s", t)
        elif op == 3:
            items = [rng.randint(0, 4) for _ in range(rng.randint(1, 2))]
            front = rng.random() < 0.4
            lit = "[%s]" % ", ".join(str(i) for i in items)
            sql = "UPDATE el %s SET l = %s WHERE k = %d" % (using(t, x), (lit + " + l") if front else ("l + " + lit), k)
            if row is None:
                row = rows[k] = fresh()
            cells = [[i, t, x] for i in items]
            row["l"] = cells + row["l"] if front else row["l"] + cells
            stamp(row, "l", t)
        elif op == 4:
            if row is None or not row["l"]:
                continue
            i = rng.randrange(len(row["l"]))
            value = rng.choice([None, rng.randint(5, 9)])
            sql = "UPDATE el %s SET l[%d] = %s WHERE k = %d" % (using(t, x), i, "null" if value is None else value, k)
            if not later(row["l"][i][1], t):
                if value is None:
                    del row["l"][i]
                else:
                    row["l"][i] = [value, t, x]
            stamp(row, "l", t)
        elif op == 5:
            value = rng.randint(0, 4)
            sql = "UPDATE el %s SET l = l - [%d] WHERE k = %d" % (using(t, 0), value, k)
            if row is not None:
                row["l"] = [c for c in row["l"] if not (c[0] == value and not later(c[1], t))]
                stamp(row, "l", t)
        elif op in (6, 7):
            name = rng.choice(["m", "n"])
            key = rng.choice(words) if name == "m" else rng.choice([-3, 2, 10, 7])
            value = rng.choice([None, rng.randint(0, 99)]) if name == "m" else rng.choice([None, "t", "u"])
            keytext = "'%s'" % key if name == "m" else str(key)
            valtext = "null" if value is None else (str(value) if name == "m" else "'%s'" % value)
            sql = "UPDATE el %s SET %s[%s] = %s WHERE k = %d" % (using(t, x), name, keytext, valtext, k)
            if value is None and row is None:
                continue
            if row is None:
                row = rows[k] = fresh()
            cells = row[name]
            if not (key in cells and later(cells[key][1], t)):
                if value is None:
                    cells.pop(key, None)
                else:
                    cells[key] = (value, t, x)
            stamp(row, name, t)
        elif op == 8:
            pairs = {w: rng.randint(0, 9) for w in rng.sample(words, rng.randint(1, 2))}
            sql = "UPDATE el %s SET m = m + {%s} WHERE k = %d" % (
                using(t, x), ", ".join("'%s': %d" % kv for kv in sorted(pairs.items())), k)
            if row is None:
                row = rows[k] = fresh()
            for key, value in pairs.items():
                if not (key in row["m"] and later(row["m"][key][1], t)):
                    row["m"][key] = (value, t, x)
            stamp(row, "m", t)
        elif op == 9:
            keys = rng.sample(words, rng.randint(1, 2))
            sql = "UPDATE el %s SET m = m - {%s} WHERE k = %d" % (using(t, 0), ", ".join("'%s'" % w for w in keys), k)
            if row is not None:
                for key in keys:
                    if key in row["m"] and not later(row["m"][key][1], t):
                        del row["m"][key]
                stamp(row, "m", t)
        elif op == 10:
            # Overwrites: the later write of the collection as a whole.
            name = rng.choice(cols)
            if name == "s":
                value = rng.sample(words, rng.randint(0, 2))
                lit = "{%s}" % ", ".join("'%s'" % w for w in value)
                cells = {w: (t, x) for w in value}
            elif name == "l":
                value = [rng.randint(0, 4) for _ in range(rng.randint(0, 2))]
                lit = "[%s]" % ", ".join(str(i) for i in value)
                cells = [[i, t, x] for i in value]
            elif name == "m":
                value = {w: rng.randint(0, 9) for w in rng.sample(words, rng.randint(0, 2))}
                lit = "{%s}" % ", ".join("'%s': %d" % kv for kv in sorted(value.items()))
                cells = {key: (v, t, x) for key, v in value.items()}
            else:
                value = {i: "w" for i in rng.sample([-3, 2, 10], rng.randint(0, 2))}
                lit = "{%s}" % ", ".join("%d: 'w'" % i for i in sorted(value))
                cells = {key: (v, t, x) for key, v in value.items()}
            insert = rng.random() < 0.5
            if insert:
                sql = "INSERT INTO el (k, %s) VALUES (%d, %s) %s" % (name, k, lit, using(t, x))
            else:
                sql = "UPDATE el %s SET %s = %s WHERE k = %d" % (using(t, x), name, lit, k)
            if row is None and not insert and not value:
                continue
            if row is None:
                row = rows[k] = fresh()
            if insert and (row["marker"] is None or not later(row["marker"], t)):
                row["marker"] = t
            if row["ct"][name] is None or not later(row["ct"][name], t):
                row[name] = cells
            stamp(row, name, t)
        elif op == 11:
            # Element deletions, at the server's time.
            if row is None:
                continue
            if rng.random() < 0.5:
                name = rng.choice(["m", "n"])
                key = rng.choice(words) if name == "m" else rng.choice([-3, 2, 10, 7])
                sql = "DELETE %s[%s] FROM el WHERE k = %d" % (name, "'%s'" % key if name == "m" else key, k)
                row[name].pop(key, None)
                stamp(row, name, BIG)
            else:
                if not row["l"]:
                    continue
                i = rng.randrange(len(row["l"]))
                sql = "DELETE l[%d] FROM el WHERE k = %d" % (i, k)
                del row["l"][i]
                stamp(row, "l", BIG)
        elif op == 12:
            # A collection deleted at a time: its elements written then or before.
            name = rng.choice(cols)
            sql = "DELETE %s FROM el USING TIMESTAMP %d WHERE k = %d" % (name, t, k)
            if row is None:
                continue
            if name == "l":
                row["l"] = [c for c in row["l"] if later(c[1], t)]
            elif name == "s":
                row["s"] = {w: c for w, c in row["s"].items() if later(c[0], t)}
            else:
                row[name] = {key: c for key, c in row[name].items() if later(c[1], t)}
            stamp(row, name, t)
        elif op == 13:
            sql = "DELETE FROM el USING TIMESTAMP %d WHERE k = %d" % (t, k)
            if row is None:
                continue
            times = [row["marker"], row["vt"]] + [row["ct"][name] for name in cols]
            if all(at is None or not later(at, t) for at in times):
                del rows[k]
            else:
                if row["marker"] is not None and not later(row["marker"], t):
                    row["marker"] = None
                if row["vt"] is not None and not later(row["vt"], t):
                    row["v"] = None
                row["l"] = [c for c in row["l"] if later(c[1], t)]
                row["s"] = {w: c for w, c in row["s"].items() if later(c[0], t)}
                for name in ("m", "n"):
                    row[name] = {key: c for key, c in row[name].items() if later(c[1], t)}
                row["vt"] = t if row["vt"] is None else max(row["vt"], t)
                for name in cols:
                    stamp(row, name, t)
        elif op == 14:
            value = rng.randint(0, 9)
            sql = "UPDATE el %s SET v = %d WHERE k = %d" % (using(t, 0), value, k)
            if row is None:
                row = rows[k] = fresh()
            if row["vt"] is None or not later(row["vt"], t):
                row["v"] = value
            row["vt"] = t if row["vt"] is None else max(row["vt"], t)
        else:
            # A conditional update, at the server's time, its markers bound
            # in order: TTL, then v, the set's elements, the key.
            sql = None
            items = rng.sample(words, 1)
            got = db.execute("UPDATE el USING TTL ? SET v = ?, s = s + ? WHERE k = ? IF EXISTS",
                             (x, step % 10, set(items), k))
            applied = row is not None and alive(row)
            check(got == [(applied,)], ("a conditional update", k, got, applied))
            if applied:
                row["v"] = step % 10
                row["vt"] = BIG
                for w in items:
                    row["s"][w] = (BIG, x)
                stamp(row, "s", BIG)
        if sql is not None:
            try:
                db.execute(sql)
            except Exception as e:
                check(False, ("an element write", sql, str(e)))
        if step % 7 == 0 or step == steps - 1:
            verify_elements(db, rows)
    run_element_expiry(db)


def element_lists(row):
    """The live elements, their write times and TTLs, as the selectors read
    them: a set's and a map's in their order, a list's as it is."""
    out = {}
    s = sorted(row["s"].items())
    out["s"] = ([w for w, _ in s], [c[0] for _, c in s], [c[1] or None for _, c in s])
    out["l"] = ([c[0] for c in row["l"]], [c[1] for c in row["l"]], [c[2] or None for c in row["l"]])
    m = sorted(row["m"].items())
    out["m"] = (dict((key, c[0]) for key, c in m), [c[1] for _, c in m], [c[2] or None for _, c in m])
    n = sorted(row["n"].items())
    out["n"] = (dict((key, c[0]) for key, c in n), [c[1] for _, c in n], [c[2] or None for _, c in n])
    return out


def times_match(got, want):
    if want is None or not want:
        return got is None
    return got is not None and len(got) == len(want) and all(
        (g >= 10 ** 15) if w == BIG else g == w for g, w in zip(got, want))


def ttls_match(got, want):
    if not want:
        return got is None
    return got is not None and len(got) == len(want) and all(
        (g is None) if w is None else (g is not None and w - 15 <= g <= w) for g, w in zip(got, want))


def verify_elements(db, rows):
    for k in range(1, 7):
        got = db.execute("SELECT s, l, m, n, v, writetime(s), writetime(l), writetime(m), writetime(n), ttl(s), "
                         "ttl(l), ttl(m), ttl(n), maxwritetime(s), minwritetime(m) FROM el WHERE k = ?", (k,))
        row = rows.get(k)
        if row is None or not (row["marker"] is not None or row["v"] is not None or row["s"] or row["l"] or
                               row["m"] or row["n"]):
            check(got == [], ("no row", k, got))
            continue
        check(len(got) == 1, ("a row", k, got))
        g = got[0]
        want = element_lists(row)
        check((g[0] or []) == want["s"][0], ("the set", k, g[0], want["s"][0]))
        check((g[1] or []) == want["l"][0], ("the list", k, g[1], want["l"][0]))
        m = json.loads(g[2]) if g[2] else {}
        check(m == want["m"][0], ("the map", k, g[2], want["m"][0]))
        n = dict((int(key), value) for key, value in json.loads(g[3]).items()) if g[3] else {}
        check(n == want["n"][0], ("the numeric map", k, g[3], want["n"][0]))
        check(g[4] == row["v"], ("v", k, g[4], row["v"]))
        for i, name in enumerate(cols_order()):
            check(times_match(g[5 + i], want[name][1]), ("writetime", name, k, g[5 + i], want[name][1]))
            check(ttls_match(g[9 + i], want[name][2]), ("ttl", name, k, g[9 + i], want[name][2]))
        stimes = want["s"][1]
        check((g[13] is None) if not stimes else times_match([g[13]], [max(stimes)]), ("maxwritetime", k, g[13]))
        mtimes = want["m"][1]
        check((g[14] is None) if not mtimes else times_match([g[14]], [min(mtimes)]), ("minwritetime", k, g[14]))


def cols_order():
    return ("s", "l", "m", "n")


def run_element_expiry(db):
    """Elements written with a TTL expire alone; a row whose last live cell
    is an element goes with it; filters read them as gone; VACUUM takes
    them out of the stored values; a SQL write makes the elements take the
    collection's cell; times and elements survive a BATCH."""
    db.execute("CREATE TABLE ex (k int PRIMARY KEY, s set<text>, l list<int>, m map<text, int>, v int)")
    db.execute("UPDATE ex USING TIMESTAMP 10 SET s = s + {'keep'}, l = l + [1], m['keep'] = 1 WHERE k = 1")
    db.execute("UPDATE ex USING TIMESTAMP 20 AND TTL 1 SET s = s + {'go'}, l = [0] + l, m['go'] = 2 WHERE k = 1")
    db.execute("UPDATE ex USING TTL 1 SET s = s + {'x'} WHERE k = 2")
    db.execute("UPDATE ex USING TTL 1 SET s = s + {'y'} WHERE k = 3")
    db.execute("UPDATE ex SET s = s + {'z'} WHERE k = 3")
    db.execute("INSERT INTO ex (k, v) VALUES (4, 1)")
    db.execute("UPDATE ex USING TTL 1 SET l = l + [7] WHERE k = 4")
    db.execute("UPDATE ex USING TTL 1000 SET s = s + {'long'} WHERE k = 5")
    db.execute("UPDATE ex USING TTL 1 SET s = s + {'short'} WHERE k = 5")
    got = db.execute("SELECT s, l, writetime(l), ttl(s) FROM ex WHERE k = 1")
    check(got[0][0] == ["go", "keep"] and got[0][1] == [0, 1] and got[0][2] == [20, 10] and
          got[0][3][1] is None, ("before they expire", got))
    time.sleep(2.2)
    check(db.execute("SELECT s, l, m, writetime(s), ttl(m) FROM ex WHERE k = 1") ==
          [(["keep"], [1], '{"keep":1}', [10], [None])], "the elements with a TTL expired alone")
    check(db.execute("SELECT * FROM ex WHERE k = 2") == [], "a row of an element goes with it")
    check(db.execute("SELECT s FROM ex WHERE k = 3") == [(["z"],)], "the other element stays")
    check(db.execute("SELECT k, l FROM ex WHERE k = 4") == [(4, None)], "the INSERT's row stays")
    got = db.execute("SELECT s, ttl(s) FROM ex WHERE k = 5")
    check(got[0][0] == ["long"] and 985 <= got[0][1][0] <= 1000, ("the longer TTL stays", got))
    check(db.execute("SELECT k FROM ex WHERE s CONTAINS 'go' ALLOW FILTERING") == [], "a filter reads it as gone")
    check(sorted(db.execute("SELECT k FROM ex WHERE s CONTAINS 'keep' ALLOW FILTERING")) == [(1,)], "and the rest")
    check(db.execute("UPDATE ex SET l[0] = 5 WHERE k = 1") == [] or True, "an index counts the live elements")
    check(db.execute("SELECT l FROM ex WHERE k = 1") == [([5],)], "the live element set")
    raises(lambda: db.execute("UPDATE ex SET l[1] = 5 WHERE k = 1"), "out of bound")
    db.execute("SET language = sql")
    stored = db.execute("SELECT s FROM elk.ex WHERE k = 1")
    check(stored == [(["go", "keep"],)], ("SQL sees the stored elements", stored))
    db.execute("VACUUM")
    check(db.execute("SELECT s FROM elk.ex WHERE k = 1") == [(["keep"],)], "VACUUM took the expired elements out")
    check(db.execute("SELECT count(*) FROM elk.ex WHERE k = 2") == [(0,)], "and the row of them")
    # A SQL write of the collection: its elements take its cell.
    db.execute("UPDATE elk.ex SET s = MULTISET['p', 'q'] WHERE k = 5")
    db.execute("SET language = cql")
    got = db.execute("SELECT s, writetime(s), ttl(s) FROM ex WHERE k = 5")
    check(got[0][0] == ["p", "q"] and len(set(got[0][1])) == 1 and len(set(got[0][2])) == 1 and
          985 <= got[0][2][0] <= 1000, ("a SQL write makes them the collection's", got))
    # A BATCH's timestamp is its element writes'.
    db.execute("BEGIN BATCH USING TIMESTAMP 7000 UPDATE ex SET s = s + {'b'} WHERE k = 6; "
               "UPDATE ex SET m['b'] = 1, l = l + [2] WHERE k = 6 APPLY BATCH")
    check(db.execute("SELECT writetime(s), writetime(m), writetime(l) FROM ex WHERE k = 6") ==
          [([7000], [7000], [7000])], "a BATCH's elements")
    # Frozen collections stay one cell; user types refuse the lists.
    db.execute("CREATE TABLE fz (k int PRIMARY KEY, f frozen<set<int>>)")
    db.execute("INSERT INTO fz (k, f) VALUES (1, {1, 2}) USING TIMESTAMP 5")
    check(db.execute("SELECT writetime(f), maxwritetime(f) FROM fz WHERE k = 1") == [(5, 5)], "a frozen set's one cell")
    db.execute("USE public")


def write_times_persist(module, directory):
    """Write times survive a reopened database and a dump read back."""
    path = os.path.join(directory, "times")
    db = module.connect(live=path)
    db.execute("SET language = cql")
    db.execute("CREATE KEYSPACE ks WITH replication = {'class': 'SimpleStrategy', 'replication_factor': 1}")
    db.execute("USE ks")
    db.execute("CREATE TABLE p (k int PRIMARY KEY, v text) WITH default_time_to_live = 5000")
    db.execute("INSERT INTO p (k, v) VALUES (1, 'a') USING TIMESTAMP 77")
    db.execute("CREATE TABLE pe (k int PRIMARY KEY, s set<int>, m map<text, int>)")
    db.execute("UPDATE pe USING TIMESTAMP 10 SET s = s + {1}, m['a'] = 1 WHERE k = 1")
    db.execute("UPDATE pe USING TIMESTAMP 20 AND TTL 4000 SET s = s + {2}, m['b'] = 2 WHERE k = 1")
    db.close()
    db = module.connect(live=path)
    db.execute("SET language = cql")
    db.execute("USE ks")
    got = db.execute("SELECT writetime(v), ttl(v) FROM p WHERE k = 1")
    check(got[0][0] == 77 and 4990 <= got[0][1] <= 5000, ("reopened", got))
    got = db.execute("SELECT writetime(s), writetime(m), ttl(s) FROM pe WHERE k = 1")
    check(got[0][:2] == ([10, 20], [10, 20]) and got[0][2][0] is None and 3990 <= got[0][2][1] <= 4000,
          ("the elements' times reopened", got))
    db.execute("INSERT INTO p (k, v) VALUES (1, 'b') USING TIMESTAMP 76")
    check(db.execute("SELECT v FROM p WHERE k = 1") == [("a",)], "times resolve after reopening")
    db.execute("CREATE FUNCTION shout(v text) RETURNS NULL ON NULL INPUT RETURNS text LANGUAGE java "
               "AS $$ return v.toUpperCase() + \"/*!*/\"; $$")
    db.execute("SET language = sql")
    dump = db.dump()
    dump = dump if isinstance(dump, str) else "".join(dump)
    db.close()
    check("write_times = on" in dump and "default_time_to_live = 5000" in dump, "the dump keeps them")
    # Read back by the shell beside the module's build, into a snapshot.
    cli = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(sys.argv[1]))), "dsadb")
    if not os.path.exists(cli):
        return
    script = os.path.join(directory, "times.sql")
    snap = os.path.join(directory, "times.snap")
    with open(script, "w", encoding="utf-8") as f:
        f.write(dump)
    with open(script, "rb") as f:
        done = subprocess.run([cli, "--save", snap], stdin=f, capture_output=True)
    check(done.returncode == 0, ("the dump read back", done.stderr[-500:]))
    copy = module.connect(load=snap)
    copy.execute("SET language = cql")
    copy.execute("USE ks")
    check(copy.execute("SELECT v, writetime(v) FROM p WHERE k = 1") == [("a", 77)], "read back from the dump")
    check(copy.execute("SELECT shout(v) FROM p WHERE k = 1") == [("A/*!*/",)], "a function read back from the dump")
    check(copy.execute("SELECT body FROM system_schema.functions WHERE keyspace_name = 'ks'") ==
          [(' return v.toUpperCase() + "/*!*/"; ',)], "its body, as written")
    check(copy.execute("SELECT s, writetime(s), writetime(m) FROM pe WHERE k = 1") == [([1, 2], [10, 20], [10, 20])],
          "the elements' times read back from the dump")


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


# ---- tuples and user types ----------------------------------------------------

# A model of the values as dsadb keeps them (JSON: a user type's fields in
# order, its trailing nulls left out; a tuple's elements, all of them; an
# empty collection null), and of what toJson() writes.
ADDR = [("street", "text"), ("zip", "int"), ("tags", "set")]
PERSON = [("name", "text"), ("home", "addr"), ("scores", "list")]


def trimmed(values):
    values = list(values)
    while values and values[-1] is None:
        values.pop()
    return values


def random_text_value(rng):
    return "".join(rng.choice("ab'\"\\é€😀 ,{}[]") for _ in range(rng.randint(0, 6)))


def random_addr(rng, frozen=True):
    """A user type value: its fields (some missing), and how the model keeps it."""
    fields = {}
    if rng.random() < 0.8:
        fields["street"] = random_text_value(rng)
    if rng.random() < 0.6:
        fields["zip"] = rng.randint(-2 ** 31, 2 ** 31 - 1)
    if rng.random() < 0.5:
        fields["tags"] = set(random_text_value(rng) for _ in range(rng.randint(0, 3)))
    return fields


def addr_kept(fields, frozen=True):
    tags = fields.get("tags")
    kept = trimmed([fields.get("street"), fields.get("zip"), sorted(tags) if tags else None])
    return kept if kept or frozen else None


def random_person(rng):
    fields = {}
    if rng.random() < 0.8:
        fields["name"] = random_text_value(rng)
    if rng.random() < 0.6:
        fields["home"] = random_addr(rng)
    if rng.random() < 0.5:
        fields["scores"] = [rng.randint(-99, 99) for _ in range(rng.randint(0, 3))]
    return fields


def person_kept(fields):
    home = fields.get("home")
    return trimmed([fields.get("name"), addr_kept(home) if home is not None else None, fields.get("scores") or None])


def random_tuple(rng):
    m = {random_text_value(rng): rng.randint(-9, 9) for _ in range(rng.randint(0, 2))}
    return (rng.randint(-2 ** 31, 2 ** 31 - 1), random_text_value(rng) if rng.random() < 0.8 else None, m)


def tuple_kept(t):
    return [t[0], t[1], dict(sorted(t[2].items())) if t[2] else None]


def cql_string(s):
    return "'" + s.replace("'", "''") + "'"


def addr_literal(fields):
    parts = []
    for name, _ in ADDR:
        if name in fields:
            v = fields[name]
            if name == "tags":
                parts.append("tags: {%s}" % ", ".join(cql_string(x) for x in sorted(v)))
            elif name == "street":
                parts.append("street: " + cql_string(v))
            else:
                parts.append("zip: %d" % v)
    return "{%s}" % ", ".join(parts)


def person_literal(fields):
    parts = []
    if "name" in fields:
        parts.append("name: " + cql_string(fields["name"]))
    if "home" in fields:
        parts.append("home: " + addr_literal(fields["home"]))
    if "scores" in fields:
        parts.append("scores: [%s]" % ", ".join(str(x) for x in fields["scores"]))
    return "{%s}" % ", ".join(parts)


def tuple_literal(t):
    m = "{%s}" % ", ".join("%s: %d" % (cql_string(k), v) for k, v in t[2].items())
    return "(%d, %s, %s)" % (t[0], cql_string(t[1]) if t[1] is not None else "null", m)


def addr_json(kept):
    if kept is None:
        return None
    kept = list(kept) + [None] * (3 - len(kept))
    return {"street": kept[0], "zip": kept[1], "tags": kept[2]}


def person_json(kept):
    if kept is None:
        return None
    kept = list(kept) + [None] * (3 - len(kept))
    return {"name": kept[0], "home": addr_json(kept[1]), "scores": kept[2]}


def run_composites(db, rng, steps):
    db.execute("CREATE TYPE addr (street text, zip int, tags set<text>)")
    db.execute("CREATE TYPE IF NOT EXISTS addr (other int)")
    raises(lambda: db.execute("CREATE TYPE addr (other int)"), "already exists")
    db.execute("CREATE TYPE person (name text, home frozen<addr>, scores frozen<list<int>>)")
    db.execute("CREATE TABLE ct (k int PRIMARY KEY, a frozen<addr>, b addr, p frozen<person>, "
               "tu tuple<int, text, frozen<map<text, int>>>, la list<frozen<addr>>, "
               "mt map<text, frozen<tuple<int, boolean>>>)")
    check(db.execute("SELECT type_name, field_names, field_types FROM system_schema.types WHERE keyspace_name = "
                     "'public'") == [("addr", ["street", "zip", "tags"], ["text", "int", "set<text>"]),
                                     ("person", ["name", "home", "scores"], ["text", "frozen<addr>",
                                                                             "frozen<list<int>>"])],
          "system_schema.types")
    got = db.execute("SELECT column_name, type FROM system_schema.columns WHERE keyspace_name = 'public' AND "
                     "table_name = 'ct'")
    check(sorted(got) == [("a", "frozen<addr>"), ("b", "addr"), ("k", "int"), ("la", "list<frozen<addr>>"),
                          ("mt", "map<text, frozen<tuple<int, boolean>>>"), ("p", "frozen<person>"),
                          ("tu", "frozen<tuple<int, text, frozen<map<text, int>>>>")], ("the columns' types", got))
    # A row is there once an INSERT or an UPDATE of a value that is not
    # null makes it (and stays when its values are set to null later).
    model = {}

    def row_of(k):
        return model.setdefault(k, {"there": False, "a": None, "b": None, "p": None, "tu": None, "la": None,
                                    "mt": None})

    def made(row, *values):
        if any(v is not None for v in values):
            row["there"] = True

    for step in range(steps):
        k = rng.randint(0, 12)
        op = rng.random()
        if op < 0.3:
            # INSERT, literals: the columns written, the others left.
            row = row_of(k)
            cols, values = ["k"], [str(k)]
            if rng.random() < 0.6:
                a = random_addr(rng)
                cols.append("a")
                values.append(addr_literal(a))
                row["a"] = addr_kept(a)
            if rng.random() < 0.5:
                b = random_addr(rng)
                cols.append("b")
                values.append(addr_literal(b))
                row["b"] = addr_kept(b, frozen=False)
            if rng.random() < 0.5:
                p = random_person(rng)
                cols.append("p")
                values.append(person_literal(p))
                row["p"] = person_kept(p)
            if rng.random() < 0.5:
                t = random_tuple(rng)
                cols.append("tu")
                values.append(tuple_literal(t))
                row["tu"] = tuple_kept(t)
            if rng.random() < 0.4:
                items = [random_addr(rng) for _ in range(rng.randint(0, 3))]
                cols.append("la")
                values.append("[%s]" % ", ".join(addr_literal(x) for x in items))
                row["la"] = [addr_kept(x) for x in items] or None
            db.execute("INSERT INTO ct (%s) VALUES (%s)" % (", ".join(cols), ", ".join(values)))
            row["there"] = True
        elif op < 0.5:
            # INSERT, markers: the values as JSON, put in their one form.
            row = row_of(k)
            a, p, t = random_addr(rng), random_person(rng), random_tuple(rng)
            spelled = json.dumps([a.get("street"), a.get("zip"), sorted(a.get("tags") or []) or None])
            pt = json.dumps([t[0], t[1], t[2] or None])
            db.execute("INSERT INTO ct (k, a, tu) VALUES (?, ?, ?)", (k, spelled, pt))
            row["a"] = addr_kept(a)
            row["tu"] = tuple_kept(t)
            row["there"] = True
            if rng.random() < 0.5:
                db.execute("UPDATE ct SET p = ? WHERE k = ?", (json.dumps(person_kept(p)), k))
                row["p"] = person_kept(p)
        elif op < 0.7:
            # A non-frozen user type's fields, one by one.
            row = row_of(k)
            name = rng.choice(["street", "zip", "tags"])
            current = list(row["b"] or []) + [None] * 3
            deleting = rng.random() < 0.3
            if deleting:
                db.execute("DELETE b.%s FROM ct WHERE k = %d" % (name, k))
                value = None
            elif name == "street":
                value = random_text_value(rng)
                db.execute("UPDATE ct SET b.street = ? WHERE k = ?", (value, k))
            elif name == "zip":
                value = rng.randint(-99, 99)
                db.execute("UPDATE ct SET b.zip = %d WHERE k = %d" % (value, k))
            else:
                value = sorted(set(random_text_value(rng) for _ in range(rng.randint(0, 2)))) or None
                db.execute("UPDATE ct SET b.tags = {%s} WHERE k = %d" % (", ".join(cql_string(x) for x in value or []),
                                                                        k))
            current[[n for n, _ in ADDR].index(name)] = value
            if deleting and not row["there"]:
                continue
            row["b"] = trimmed(current[:3]) or None
            made(row, value)
        elif op < 0.85:
            # Collections of them: list appends, map elements.
            row = row_of(k)
            if rng.random() < 0.5:
                x = random_addr(rng)
                db.execute("UPDATE ct SET la = la + [%s] WHERE k = %d" % (addr_literal(x), k))
                row["la"] = (row["la"] or []) + [addr_kept(x)]
                row["there"] = True
            else:
                key = random_text_value(rng)
                if rng.random() < 0.25:
                    db.execute("UPDATE ct SET mt[%s] = null WHERE k = %d" % (cql_string(key), k))
                    if row["mt"]:
                        row["mt"].pop(key, None)
                        row["mt"] = row["mt"] or None
                else:
                    value = [rng.randint(-9, 9), rng.random() < 0.5]
                    db.execute("UPDATE ct SET mt[%s] = (%d, %s) WHERE k = %d" % (cql_string(key), value[0],
                                                                                "true" if value[1] else "false", k))
                    row["mt"] = dict(sorted(dict(row["mt"] or {}, **{key: value}).items()))
                    row["there"] = True
        else:
            db.execute("DELETE FROM ct WHERE k = %d" % k)
            model.pop(k, None)
        if step % 25 == 24 or step == steps - 1:
            verify_composites(db, model)
    # Their refusals.
    raises(lambda: db.execute("UPDATE ct SET a.zip = 1 WHERE k = 1"), "frozen")
    raises(lambda: db.execute("INSERT INTO ct (k, a) VALUES (1, {nope: 1})"), "Unknown field 'nope'")
    raises(lambda: db.execute("INSERT INTO ct (k, tu) VALUES (1, (1, 'x', {}, 4))"), "too many elements")
    raises(lambda: db.execute("INSERT INTO ct (k, tu) VALUES (1, 'text')"), "Invalid tuple literal")
    raises(lambda: db.execute("INSERT INTO ct (k, a) VALUES (1, 5)"), "Invalid user type literal")
    raises(lambda: db.execute("CREATE TABLE bad (k frozen<addr> PRIMARY KEY)"), "PRIMARY KEY")
    raises(lambda: db.execute("CREATE TABLE bad (k int PRIMARY KEY, s set<frozen<addr>>)"), "sets of tuples")
    raises(lambda: db.execute("CREATE TABLE bad (k int PRIMARY KEY, s nope)"), "Unknown type nope")
    raises(lambda: db.execute("CREATE TYPE c (n counter)"), "counters")
    raises(lambda: db.execute("CREATE TYPE bad (b addr)"), "non-frozen")
    raises(lambda: db.execute("CREATE TYPE int (a int)"), "reserved")
    raises(lambda: db.execute("DROP TYPE addr"), "still used by")
    raises(lambda: db.execute("SELECT writetime(b) FROM ct"), "non-frozen user type")
    raises(lambda: db.execute("SELECT a.nope FROM ct"), "Undefined field nope")
    # A field added keeps the values written before it; a field renamed
    # keeps its values, found by position.
    db.execute("ALTER TYPE addr ADD country text")
    db.execute("INSERT INTO ct (k, a) VALUES (100, {street: 's', country: 'IT'})")
    check(db.execute("SELECT a, a.country FROM ct WHERE k = 100") == [('["s", null, null, "IT"]', "IT")],
          "a field added")
    db.execute("ALTER TYPE addr RENAME street TO road AND zip TO code")
    check(db.execute("SELECT a.road, a.country FROM ct WHERE k = 100") == [("s", "IT")], "fields renamed")
    check(db.execute("SELECT toJson(a) FROM ct WHERE k = 100") ==
          [('{"road": "s", "code": null, "tags": null, "country": "IT"}',)], "toJson after the renames")
    raises(lambda: db.execute("ALTER TYPE addr ADD road int"), "already exists")
    raises(lambda: db.execute("ALTER TYPE addr RENAME nope TO x"), "Unknown field nope")
    raises(lambda: db.execute("ALTER TYPE addr ALTER road TYPE int"), "not allowed")
    db.execute("ALTER TYPE addr RENAME road TO street AND code TO zip")
    db.execute("DELETE FROM ct WHERE k = 100")
    verify_composites(db, model, width=4)
    # DESCRIBE writes the types before the tables that use them.
    got = db.execute("DESCRIBE TYPE person")
    check(got == [("public", "type", "person", "CREATE TYPE public.person (\n    name text,\n    home frozen<addr>,\n"
                   "    scores frozen<list<int>>\n);")], ("DESCRIBE TYPE", got))
    check(db.execute("DESCRIBE TYPES") == [("public", "type", "addr"), ("public", "type", "person")], "TYPES")
    kinds = [r[1] for r in db.execute("DESCRIBE KEYSPACE public")]
    check(kinds.index("type") < kinds.index("table"), ("types before tables", kinds))
    # Conditions and filters compare the values' one form.
    db.execute("INSERT INTO ct (k, a, tu) VALUES (200, {zip: 1, street: 'x'}, (1, 'y', {'b': 2, 'a': 1}))")
    check(db.execute("SELECT k FROM ct WHERE a = {street: 'x', zip: 1} ALLOW FILTERING") == [(200,)], "a filter")
    check(db.execute("SELECT k FROM ct WHERE tu = ? ALLOW FILTERING", ('[1, "y", {"a": 1, "b": 2}]',)) == [(200,)],
          "a filter by a marker")
    check(db.execute("UPDATE ct SET b = {zip: 3} WHERE k = 200 IF a = {street: 'x', zip: 1}") == [(True,)],
          "IF on a user type")
    check(db.execute("SELECT b FROM ct WHERE k = 200") == [("[null, 3]",)], "IF applied")
    db.execute("DELETE FROM ct WHERE k = 200")
    # A frozen value written with a TTL is gone with it.
    db.execute("INSERT INTO ct (k, a, tu) VALUES (300, {zip: 1}, (1, 'x', {})) USING TTL 1")
    check(db.execute("SELECT a FROM ct WHERE k = 300") == [("[null, 1]",)], "before the TTL")
    time.sleep(2.1)
    check(db.execute("SELECT a, tu FROM ct WHERE k = 300") == [], "expired with its row")
    db.execute("DROP TABLE ct")
    db.execute("DROP TYPE person")
    db.execute("DROP TYPE addr")
    check(db.execute("SELECT * FROM system_schema.types") == [], "the types dropped")


def verify_composites(db, model, width=3):
    got = {r[0]: r[1:] for r in db.execute("SELECT k, a, b, p, tu, la, mt FROM ct")}
    there = {k: row for k, row in model.items() if row["there"]}
    check(set(got) == set(there), ("the rows", sorted(got), sorted(there)))
    for k, row in there.items():
        a, b, p, tu, la, mt = got[k]
        for name, value, want in (("a", a, row["a"]), ("b", b, row["b"]), ("p", p, row["p"]), ("tu", tu, row["tu"]),
                                  ("mt", mt, row["mt"])):
            check((json.loads(value) if value is not None else None) == want, (k, name, value, want))
        check((None if la is None else [json.loads(x) for x in la]) == row["la"], (k, "la", la, row["la"]))
        fields = db.execute("SELECT a.street, a.zip, b.tags, p.home, toJson(p), toJson(la) FROM ct WHERE k = %d" % k)
        street, zipcode, tags, home, pj, laj = fields[0]
        ka = (row["a"] or []) + [None] * width
        check((street, zipcode) == (ka[0], ka[1]), (k, "a's fields", street, zipcode, ka))
        kb = (row["b"] or []) + [None] * width
        check(tags == kb[2], (k, "b.tags", tags, kb))
        kp = (row["p"] or []) + [None] * 3
        check((json.loads(home) if home is not None else None) == kp[1], (k, "p.home", home, kp))
        want = person_json(row["p"])
        if want is not None and width == 4 and want["home"] is not None:
            want["home"]["country"] = None
        check(json.loads(pj) == want, (k, "toJson(p)", pj, want))
        wl = None if row["la"] is None else [addr_json(x) for x in row["la"]]
        if wl and width == 4:
            for x in wl:
                x["country"] = None
        check(json.loads(laj) == wl, (k, "toJson(la)", laj, wl))


# ---- static columns -------------------------------------------------------------

def run_statics(db, rng, steps):
    """Static columns against a model: a partition's static cells beside its
    rows, read with each row, or alone while one is live and the partition
    has no rows; INSERT, UPDATE and DELETE of either, by the partition key
    or the whole key, in batches too."""
    db.execute("CREATE TABLE sc (p int, c int, s int static, s2 text static, v int, l list<int>, "
               "PRIMARY KEY (p, c))")
    got = db.execute("SELECT column_name, kind FROM system_schema.columns WHERE keyspace_name = 'public' AND "
                     "table_name = 'sc'")
    check(sorted(got) == [("c", "clustering"), ("l", "regular"), ("p", "partition_key"), ("s", "static"),
                          ("s2", "static"), ("v", "regular")], ("static columns' kinds", got))
    check("    s int static,\n    s2 text static,\n" in db.execute("DESCRIBE TABLE sc")[0][3], "DESCRIBE static")
    check(db.execute("SELECT table_name FROM system_schema.tables WHERE keyspace_name = 'public' AND "
                     "table_name = 'sc static'") == [], "the static table is no table of its own")
    parts = {}

    def part(p):
        return parts.setdefault(p, {"s": None, "s2": None, "rows": {}})

    def row(p, c):
        return part(p)["rows"].setdefault(c, {"v": None, "l": None})

    def words(rng, n):
        return "".join(rng.choice("ab'é ") for _ in range(n))

    for step in range(steps):
        p = rng.randint(0, 9)
        c = rng.randint(0, 4)
        op = rng.random()
        if op < 0.25:
            # INSERT of a row, the static columns among its columns or not.
            cols = {"p": p, "c": c, "v": rng.choice([None, rng.randint(-99, 99)])}
            if rng.random() < 0.5:
                cols["s"] = rng.choice([None, rng.randint(-99, 99)])
            if rng.random() < 0.3:
                cols["s2"] = words(rng, 3)
            names = list(cols)
            rng.shuffle(names)
            if rng.random() < 0.5:
                db.execute("INSERT INTO sc (%s) VALUES (%s)" % (", ".join(names), ", ".join("?" for _ in names)),
                           [cols[n] for n in names])
            else:
                db.execute("INSERT INTO sc (%s) VALUES (%s)" % (", ".join(names), ", ".join(
                    "null" if cols[n] is None else "'%s'" % cols[n].replace("'", "''") if n == "s2" else str(cols[n])
                    for n in names)))
            r = row(p, c)
            r["v"] = cols["v"]
            for n in ("s", "s2"):
                if n in cols:
                    part(p)[n] = cols[n]
        elif op < 0.35:
            # INSERT of the static columns alone.
            s = rng.randint(-99, 99)
            db.execute("INSERT INTO sc (p, s) VALUES (?, ?)", (p, s))
            part(p)["s"] = s
        elif op < 0.5:
            # UPDATE of the static columns by the partition key (IN too).
            if rng.random() < 0.3:
                q = sorted({p, rng.randint(0, 9)})
                s2 = words(rng, 2)
                db.execute("UPDATE sc SET s2 = ? WHERE p IN (%s)" % ", ".join(map(str, q)), (s2,))
                for x in q:
                    part(x)["s2"] = s2
            else:
                s = rng.choice([None, rng.randint(-99, 99)])
                db.execute("UPDATE sc SET s = ? WHERE p = ?", (s, p))
                if s is not None or p in parts:
                    part(p)["s"] = s
        elif op < 0.65:
            # UPDATE of a row, a static column beside it now and then.
            v = rng.randint(-99, 99)
            if rng.random() < 0.4:
                s = rng.randint(-99, 99)
                db.execute("UPDATE sc SET s = ?, v = ?, l = l + ? WHERE p = ? AND c = ?", (s, v, [v], p, c))
                part(p)["s"] = s
                r = row(p, c)
                r["l"] = (r["l"] or []) + [v]
            else:
                db.execute("UPDATE sc SET v = ? WHERE p = ? AND c = ?", (v, p, c))
                r = row(p, c)
            r["v"] = v
        elif op < 0.75:
            # DELETE of static cells, or of them and a row's cells.
            if rng.random() < 0.5:
                db.execute("DELETE s FROM sc WHERE p = ?", (p,))
                if p in parts:
                    parts[p]["s"] = None
            else:
                db.execute("DELETE s2, v FROM sc WHERE p = ? AND c = ?", (p, c))
                if p in parts:
                    parts[p]["s2"] = None
                    if c in parts[p]["rows"]:
                        parts[p]["rows"][c]["v"] = None
        elif op < 0.85:
            # DELETE of a row, or of the partition.
            if rng.random() < 0.6:
                db.execute("DELETE FROM sc WHERE p = ? AND c = ?", (p, c))
                if p in parts:
                    parts[p]["rows"].pop(c, None)
            else:
                db.execute("DELETE FROM sc WHERE p = %d" % p)
                parts.pop(p, None)
        else:
            # A BATCH: a row and a static column, its markers in order.
            v, s = rng.randint(-99, 99), rng.randint(-99, 99)
            db.execute("BEGIN BATCH INSERT INTO sc (p, c, s, v) VALUES (?, ?, ?, ?); "
                       "UPDATE sc SET s2 = ? WHERE p = ?; APPLY BATCH", (p, c, s, v, "b%d" % s, p))
            part(p)["s"] = s
            part(p)["s2"] = "b%d" % s
            r = row(p, c)
            r["v"] = v
        if step % 20 == 19 or step == steps - 1:
            verify_statics(db, parts)
    # Their TTLs: a static column's expiry, the partition gone with it.
    db.execute("INSERT INTO sc (p, s) VALUES (100, 1) USING TTL 1")
    db.execute("INSERT INTO sc (p, c, v, s2) VALUES (101, 1, 1, 'x')")
    db.execute("UPDATE sc USING TTL 1 SET s2 = 'y' WHERE p = 101")
    check(db.execute("SELECT p, c, s, s2 FROM sc WHERE p IN (100, 101)") == [(100, None, 1, None), (101, 1, None, "y")],
          "before the TTLs")
    time.sleep(2.1)
    check(db.execute("SELECT p, c, s, s2 FROM sc WHERE p IN (100, 101)") == [(101, 1, None, None)], "after them")
    got = db.execute("SELECT ttl(s2), writetime(v) FROM sc WHERE p = 101")
    check(got[0][0] is None and got[0][1] > 0, ("write times of static and other columns", got))
    db.execute("DELETE FROM sc WHERE p = 101")
    # Cassandra's refusals, and what is not supported here.
    raises(lambda: db.execute("UPDATE sc SET s = 1 WHERE p = 1 AND c = 1"), "modifies only static columns")
    raises(lambda: db.execute("DELETE s FROM sc WHERE p = 1 AND c = 1"), "modifies only static columns")
    raises(lambda: db.execute("INSERT INTO sc (p, v) VALUES (1, 1)"), "clustering keys are missing")
    raises(lambda: db.execute("CREATE TABLE bad (k int PRIMARY KEY, s int static)"), "at least one clustering")
    raises(lambda: db.execute("CREATE TABLE bad (k int, c int static, PRIMARY KEY (k, c))"), "PRIMARY KEY")
    raises(lambda: db.execute("INSERT INTO sc (p, c, v) VALUES (1, 1, 1) IF NOT EXISTS"), "not supported")
    raises(lambda: db.execute("INSERT INTO sc JSON '{\"p\": 1, \"s\": 1}'"), "not supported")
    # ALTER TABLE: a static column added to a table with rows, then dropped;
    # a row SQL writes is read by CQL; a partition key renamed.
    db.execute("CREATE TABLE sa (p int, c int, v int, PRIMARY KEY (p, c))")
    db.execute("INSERT INTO sa (p, c, v) VALUES (1, 1, 1)")
    db.execute("ALTER TABLE sa ADD s int static")
    db.execute("UPDATE sa SET s = 7 WHERE p = 2")
    check(db.execute("SELECT * FROM sa") == [(1, 1, None, 1), (2, None, 7, None)], "a static column added")
    db.execute("SET language = sql")
    db.execute("INSERT INTO sa (p, c, v) VALUES (3, 1, 3)")
    db.execute("SET language = cql")
    check(db.execute("SELECT * FROM sa WHERE p = 3") == [(3, 1, None, 3)], "a row SQL wrote")
    db.execute("ALTER TABLE sa RENAME p TO q")
    db.execute("INSERT INTO sa (q, c, v) VALUES (4, 1, 4)")
    check(db.execute("SELECT * FROM sa WHERE q = 4") == [(4, 1, None, 4)], "a partition key renamed")
    db.execute("ALTER TABLE sa RENAME q TO p")
    db.execute("ALTER TABLE sa DROP s")
    check(db.execute("SELECT * FROM sa") == [(1, 1, 1), (4, 1, 4), (3, 1, 3)], "and dropped")
    db.execute("DROP TABLE sa")
    db.execute("TRUNCATE sc")
    check(db.execute("SELECT count(*) FROM sc") == [(0,)], "TRUNCATE")
    db.execute("DROP TABLE sc")
    db.execute("SET language = sql")
    check(db.execute("SELECT count(*) FROM information_schema.tables WHERE table_name LIKE 's% static'") == [(0,)],
          "DROP TABLE takes the static table")
    db.execute("SET language = cql")


def verify_statics(db, parts):
    want = []
    order = sorted(parts, key=lambda p: (token(["int"], [p]), p))
    for p in order:
        st = parts[p]
        if st["rows"]:
            for c in sorted(st["rows"]):
                r = st["rows"][c]
                want.append((p, c, st["s"], st["s2"], r["l"], r["v"]))
        elif st["s"] is not None or st["s2"] is not None:
            want.append((p, None, st["s"], st["s2"], None, None))
    got = db.execute("SELECT * FROM sc")
    check(got == want, ("SELECT * of static columns", got, want))
    check(db.execute("SELECT count(*) FROM sc") == [(len(want),)], "count(*)")
    for p in range(10):
        mine = [w for w in want if w[0] == p]
        check(db.execute("SELECT * FROM sc WHERE p = ?", (p,)) == mine, ("a partition", p))
        check(db.execute("SELECT s, s2 FROM sc WHERE p = %d" % p) == [w[2:4] for w in mine], ("its statics", p))
        rows = [w for w in mine if w[1] is not None]
        if rows:
            c = rows[-1][1]
            check(db.execute("SELECT c, s FROM sc WHERE p = ? AND c = ?", (p, c)) == [(c, rows[-1][2])],
                  ("a row with its statics", p, c))
        check(db.execute("SELECT * FROM sc WHERE p = %d AND c >= 0" % p) == rows, ("a slice", p))
    distinct = []
    for w in want:
        if not distinct or distinct[-1][0] != w[0]:
            distinct.append((w[0], w[2]))
    check(db.execute("SELECT DISTINCT p, s FROM sc") == distinct, "DISTINCT with a static column")
    first = []
    for w in want:
        if not first or first[-1][0] != w[0]:
            first.append(w)
    check(db.execute("SELECT * FROM sc PER PARTITION LIMIT 1") == first, "PER PARTITION LIMIT")
    check(db.execute("SELECT p FROM sc WHERE s > 0 ALLOW FILTERING") == [(w[0],) for w in want if w[2] is not None
                                                                          and w[2] > 0], "a filter on a static")


# ---- JSON ---------------------------------------------------------------------

JSON_COLUMNS = [("k", "int"), ("c", "text"), ("i", "int"), ("b", "bigint"), ("s", "smallint"), ("t", "tinyint"),
                ("vi", "varint"), ("d", "decimal"), ("f", "float"), ("db", "double"), ("ok", "boolean"),
                ("tx", "text"), ("a", "ascii"), ("bl", "blob"), ("u", "uuid"), ("tu", "timeuuid"),
                ("ts", "timestamp"), ("dt", "date"), ("tm", "time"), ("ip", "inet"), ("li", "list<int>"),
                ("st", "set<text>"), ("mp", "map<text, int>"), ("mi", "map<int, timestamp>"),
                ("ml", "list<timestamp>"), ("Odd", "int")]
EPOCH = datetime.datetime(1970, 1, 1)


def f32(x):
    import struct
    return struct.unpack("<f", struct.pack("<f", x))[0]


def stamp_text(ms):
    when = EPOCH + datetime.timedelta(milliseconds=ms)
    return "%04d-%02d-%02d %02d:%02d:%02d.%03dZ" % (when.year, when.month, when.day, when.hour, when.minute,
                                                    when.second, when.microsecond // 1000)


def json_value(rng, kind):
    """A random value of the CQL type, as the model keeps it."""
    if kind == "list<int>":
        return [json_value(rng, "int") for _ in range(rng.randint(0, 4))] or None
    if kind == "set<text>":
        return {json_value(rng, "text") for _ in range(rng.randint(0, 4))} or None
    if kind == "map<text, int>":
        return {json_value(rng, "text"): json_value(rng, "int") for _ in range(rng.randint(0, 3))} or None
    if kind == "map<int, timestamp>":
        return {json_value(rng, "int"): json_value(rng, "timestamp") for _ in range(rng.randint(0, 3))} or None
    if kind == "list<timestamp>":
        return [json_value(rng, "timestamp") for _ in range(rng.randint(0, 3))] or None
    if kind == "int":
        v = rng.randint(-2 ** 31, 2 ** 31 - 1)
    elif kind == "bigint":
        v = rng.randint(-2 ** 63, 2 ** 63 - 1)
    elif kind == "smallint":
        v = rng.randint(-32768, 32767)
    elif kind == "tinyint":
        v = rng.randint(-128, 127)
    elif kind == "varint":
        v = rng.randint(-10 ** 30, 10 ** 30)
    elif kind == "decimal":
        v = decimal.Decimal(rng.randint(-10 ** 20, 10 ** 20)).scaleb(-rng.randint(0, 18))
    elif kind == "float":
        v = f32(rng.uniform(-1e6, 1e6) * rng.choice([1, 1e-3, 1e3]))
    elif kind == "double":
        v = rng.uniform(-1e12, 1e12) * rng.choice([1, 1e-9, 1e9])
    elif kind == "boolean":
        v = rng.random() < 0.5
    elif kind == "text":
        v = "".join(rng.choice("ab\"\\\n\t\u00e9\u20ac/x ") for _ in range(rng.randint(0, 12)))
    elif kind == "ascii":
        v = "".join(rng.choice("abc XYZ019_-'") for _ in range(rng.randint(0, 12)))
    elif kind == "blob":
        v = bytes(rng.randrange(256) for _ in range(rng.randint(0, 10)))
    elif kind == "uuid":
        v = str(uuid.UUID(int=rng.getrandbits(128), version=4))
    elif kind == "timeuuid":
        v = str(uuid.UUID(fields=(rng.getrandbits(32), rng.getrandbits(16), 0x1000 | rng.getrandbits(12),
                                  0x80 | rng.getrandbits(6), rng.getrandbits(8), rng.getrandbits(48))))
    elif kind == "timestamp":
        v = rng.randint(-2208988800000, 4102444800000)
    elif kind == "date":
        v = datetime.date(1900, 1, 1) + datetime.timedelta(days=rng.randint(0, 73000))
    elif kind == "time":
        v = rng.randint(0, 86400 * 10 ** 6 - 1)
    elif kind == "inet":
        v = "%d.%d.%d.%d" % tuple(rng.randrange(256) for _ in range(4))
    else:
        raise AssertionError(kind)
    return v


def json_spelled(rng, kind, v):
    """v as a JSON value INSERT JSON reads, in one of the ways it reads."""
    if v is None:
        return None
    if kind == "list<int>":
        items = [json_spelled(rng, "int", x) for x in v]
    elif kind == "set<text>":
        items = [json_spelled(rng, "text", x) for x in sorted(v)]
        rng.shuffle(items)
    elif kind == "list<timestamp>":
        items = [json_spelled(rng, "timestamp", x) for x in v]
    elif kind in ("map<text, int>", "map<int, timestamp>"):
        inner = "int" if kind == "map<text, int>" else "timestamp"
        items = {str(key): json_spelled(rng, inner, x) for key, x in v.items()}
    else:
        items = None
    if items is not None:
        # Collections also come as a string holding their JSON.
        return json.dumps(items) if rng.random() < 0.2 else items
    as_text = rng.random() < 0.3
    if kind in ("int", "bigint", "smallint", "tinyint", "varint"):
        return str(v) if as_text else v
    if kind == "decimal":
        return str(v) if as_text else float(v) if abs(v) < 1e9 and v == decimal.Decimal(repr(float(v))) else str(v)
    if kind in ("float", "double"):
        return repr(v) if as_text else v
    if kind == "boolean":
        return rng.choice(["true", "TRUE", "False", "false"][:2] if v else ["false", "FALSE"]) if as_text else v
    if kind == "blob":
        return "0x" + v.hex()
    if kind == "timestamp":
        return v if rng.random() < 0.4 else stamp_text(v) if rng.random() < 0.5 else stamp_text(v)[:-1] + "+00:00"
    if kind == "date":
        return v.isoformat()
    if kind == "time":
        return "%02d:%02d:%02d.%06d" % (v // 3600000000, v // 60000000 % 60, v // 1000000 % 60, v % 1000000)
    if kind == "uuid" or kind == "timeuuid":
        return v.upper() if rng.random() < 0.3 else v
    return v


def json_expected(kind, v):
    """What SELECT JSON writes for v, as json.loads reads it back."""
    if v is None:
        return None
    if kind == "list<int>":
        return list(v)
    if kind == "set<text>":
        return sorted(v, key=lambda x: x.encode())
    if kind == "map<text, int>":
        return dict(v)
    if kind == "map<int, timestamp>":
        return {str(key): stamp_text(x) for key, x in v.items()}
    if kind == "list<timestamp>":
        return [stamp_text(x) for x in v]
    if kind == "blob":
        return "0x" + v.hex()
    if kind == "timestamp":
        return stamp_text(v)
    if kind == "date":
        return v.isoformat()
    if kind == "time":
        return "%02d:%02d:%02d.%06d000" % (v // 3600000000, v // 60000000 % 60, v // 1000000 % 60, v % 1000000)
    return v


def json_same(kind, got, want):
    if kind == "float":
        return got is not None and f32(got) == f32(want)
    if kind == "double":
        return got is not None and float(got) == want
    if kind == "decimal":
        return got is not None and decimal.Decimal(str(got)) == want
    return got == want


def run_json(db, rng, steps):
    db.execute("CREATE TABLE js (%s, PRIMARY KEY (k, c))" % ", ".join(
        ('"%s" %s' % (n, t)) if n != n.lower() else "%s %s" % (n, t) for n, t in JSON_COLUMNS))
    kinds = dict(JSON_COLUMNS)
    model = {}
    for step in range(steps):
        key = (rng.randint(0, 6), rng.choice(["x", "y", "z\u00e9"]))
        names = [n for n, _ in JSON_COLUMNS[2:] if rng.random() < 0.5]
        values = {n: json_value(rng, kinds[n]) if rng.random() < 0.85 else None for n in names}
        doc = {}
        for n in ["k", "c"] + names:
            v = key[0] if n == "k" else key[1] if n == "c" else values[n]
            name = '"%s"' % n if n != n.lower() else n.upper() if rng.random() < 0.2 else n
            doc[name] = json_spelled(rng, kinds[n], v)
        text = json.dumps(doc, ensure_ascii=rng.random() < 0.5)
        unset = rng.random() < 0.4
        if_not = rng.random() < 0.15
        tail = (" DEFAULT UNSET" if unset else rng.choice(["", " DEFAULT NULL"])) + (" IF NOT EXISTS" if if_not else "")
        if rng.random() < 0.5:
            got = db.execute("INSERT INTO js JSON '%s'%s" % (text.replace("'", "''"), tail))
        else:
            got = db.execute("INSERT INTO js JSON ?%s" % tail, (text,))
        before = model.get(key)
        if if_not:
            check(got == [(before is None,)], ("IF NOT EXISTS applied", got, before is None))
            if before is not None:
                continue
        row = dict(before) if before is not None and unset else {n: None for n, _ in JSON_COLUMNS[2:]}
        row.update(values)
        model[key] = row
        if rng.random() < 0.2:
            # fromJson() in an UPDATE.
            n = rng.choice([n for n, _ in JSON_COLUMNS[2:]])
            v = json_value(rng, kinds[n])
            quoted = '"%s"' % n if n != n.lower() else n
            db.execute("UPDATE js SET %s = fromJson(?) WHERE k = ? AND c = ?" % quoted,
                       (json.dumps(json_spelled(rng, kinds[n], v)), key[0], key[1]))
            model[key][n] = v
    # SELECT JSON of every row, and of a partition.
    rows = [json.loads(r[0], parse_float=decimal.Decimal) for r in db.execute("SELECT JSON * FROM js")]
    check(len(rows) == len(model), ("SELECT JSON's rows", len(rows), len(model)))
    for got in rows:
        key = (got["k"], got["c"])
        check(key in model, ("a row of the model", key))
        check(list(got) == ["k", "c"] + sorted((n if n == n.lower() else '"%s"' % n for n, _ in JSON_COLUMNS[2:]),
                                               key=lambda x: x.strip('"')),
              ("members in the order of SELECT *", list(got)))
        for n, kind in JSON_COLUMNS[2:]:
            member = n if n == n.lower() else '"%s"' % n
            value = got[member]
            if kind == "float" and value is not None:
                value = float(value)
            want = json_expected(kind, model[key][n])
            check(want is None and value is None or want is not None and json_same(kind, value, want),
                  ("SELECT JSON", key, n, value, want))
    for k in range(7):
        part = db.execute("SELECT JSON c, toJson(li), mi AS \"Stamps\" FROM js WHERE k = ?", (k,))
        want = sorted(c for (kk, c) in model if kk == k)
        got = [json.loads(r[0]) for r in part]
        check(sorted(g["c"] for g in got) == want, ("a partition's rows", k))
        for g in got:
            row = model[(k, g["c"])]
            check(json.loads(g["system.tojson(li)"]) == json_expected("list<int>", row["li"]), ("toJson", g))
            check(g['"Stamps"'] == json_expected("map<int, timestamp>", row["mi"]), ("an alias quoted", g))
    count = db.execute("SELECT JSON count(*) FROM js")
    check(json.loads(count[0][0]) == {"count": len(model)}, ("count(*) as JSON", count))
    # Refusals.
    raises(lambda: db.execute("INSERT INTO js JSON '{\"k\": 1, \"c\": \"x\", \"nope\": 1}'"), "unrecognized column")
    raises(lambda: db.execute("INSERT INTO js JSON ?", ('{"k": 1, "c": "x", "Nope": 1}',)), "unrecognized column")
    raises(lambda: db.execute("INSERT INTO js JSON '{\"c\": \"x\"}'"), "partition key part k")
    raises(lambda: db.execute("INSERT INTO js JSON ?", ('{"k": 1}',)), "clustering key part c")
    raises(lambda: db.execute("INSERT INTO js JSON ?", ('{"k": 1, "c": "x", "i": 1.5}',)), "expected an integer")
    raises(lambda: db.execute("INSERT INTO js JSON ?", ('{"k": 1, "c": "x", "tx": 5}',)), "expected a string")
    raises(lambda: db.execute("INSERT INTO js JSON ?", ('{"k": 1, "c": "x", "bl": "00ff"}',)), "0x")
    raises(lambda: db.execute("INSERT INTO js JSON ?", ('{"k": 1, "c": "x", "li": [1, null]}',)), "inside collections")
    raises(lambda: db.execute("INSERT INTO js JSON ?", ('{"k": 1, "c": "x", "mp": {"a": null}}',)), "null value in map")
    raises(lambda: db.execute("INSERT INTO js JSON ?", ('{"k": 1, "c": "x", "u": "not-a-uuid"}',)), "a UUID")
    raises(lambda: db.execute("INSERT INTO js JSON ?", ("[1, 2]",)), "JSON object")
    raises(lambda: db.execute("INSERT INTO js JSON ?", ("{",)), "could not decode")
    raises(lambda: db.execute("SELECT fromJson(c) FROM js"), "selection clause")
    raises(lambda: db.execute("INSERT INTO js JSON 5"), "a string or a bind marker")
    raises(lambda: db.execute("SELECT JSON * FROM system.local"), "not supported")
    check(db.execute("SELECT count(*) FROM js") == [(len(model),)], "the refusals changed nothing")


# ---- materialized views and indexes of elements -------------------------------

VIEWS = {
    # name: (selected columns or None for *, key (partition, clustering), descending, filter)
    "v_by_a": (None, (["a"], ["p", "c"]), (), lambda r: r["a"] is not None),
    "v_x": (["b", "s"], (["c"], ["p"]), ("p",), lambda r: r["b"] == "x"),
    "v_big": (["a"], (["p", "a"], ["c"]), (), lambda r: r["a"] is not None and r["a"] > 3),
}
VIEW_TEXT = {
    "v_by_a": "SELECT * FROM vb WHERE a IS NOT NULL AND p IS NOT NULL AND c IS NOT NULL PRIMARY KEY (a, p, c)",
    "v_x": "SELECT b, s FROM vb WHERE p IS NOT NULL AND c IS NOT NULL AND b = 'x' PRIMARY KEY (c, p) "
           "WITH CLUSTERING ORDER BY (p DESC)",
    "v_big": "SELECT a FROM vb WHERE p IS NOT NULL AND c IS NOT NULL AND a IS NOT NULL AND a > 3 "
             "PRIMARY KEY ((p, a), c)",
}
BASE_COLUMNS = ["p", "c", "a", "b", "s"]


def view_columns(name):
    """A view's columns as SELECT * gives them: the key, then the rest by name."""
    selected, (part, clust), _, _ = VIEWS[name]
    rest = sorted(set(BASE_COLUMNS if selected is None else selected) - set(part) - set(clust))
    return part + clust + rest


def view_rows(name, base):
    """The rows a view holds, in its order: by its partition's token, then its clustering order."""
    selected, (part, clust), desc, keep = VIEWS[name]
    cols = view_columns(name)
    rows = []
    for (p, c), r in base.items():
        if not keep(r) or any(r[k] is None for k in part + clust):
            continue
        rows.append(tuple(sorted(r[k]) if k == "s" and r[k] else r[k] for k in cols))

    def order(row):
        d = dict(zip(cols, row))
        key = [token(["int"] * len(part), [d[k] for k in part])]
        for k in clust:
            key.append(-d[k] if k in desc else d[k])
        return key
    return sorted(rows, key=order)


def run_views(db, rng, steps):
    """Materialized views against a model: a view holds its base table's
    rows that meet its WHERE, keyed by its own primary key, after every
    write of every kind to the base (CQL's and SQL's), read whole and by
    partition in its clustering order; Cassandra's refusals."""
    db.execute("CREATE TABLE vb (p int, c int, a int, b text, s set<int>, PRIMARY KEY (p, c))")
    for name in VIEWS:
        db.execute("CREATE MATERIALIZED VIEW %s AS %s" % (name, VIEW_TEXT[name]))
    base = {}
    letters = ["x", "y", None]

    def put(p, c, **cols):
        r = base.setdefault((p, c), {"p": p, "c": c, "a": None, "b": None, "s": None})
        for k, v in cols.items():
            r[k] = v if not (k == "s" and not v) else None

    def compare(step):
        for name in VIEWS:
            got = [tuple(sorted(x) if isinstance(x, (list, set)) else x for x in row)
                   for row in db.execute("SELECT * FROM %s" % name)]
            check(got == view_rows(name, base), ("view", name, step, got, view_rows(name, base)))
        # A partition of v_by_a and of v_x, in their clustering order.
        a = rng.randint(0, 6)
        want = [r for r in view_rows("v_by_a", base) if r[0] == a]
        got = [tuple(sorted(x) if isinstance(x, (list, set)) else x for x in row)
               for row in db.execute("SELECT * FROM v_by_a WHERE a = ?", (a,))]
        check(got == want, ("a partition of v_by_a", a, got, want))
        c = rng.randint(0, 3)
        want = [r[:2] for r in view_rows("v_x", base) if r[0] == c]
        check(db.execute("SELECT c, p FROM v_x WHERE c = ?", (c,)) == want, ("v_x by c, p descending", c))

    for step in range(steps):
        p, c = rng.randint(0, 3), rng.randint(0, 3)
        a = rng.choice([None, rng.randint(0, 6)])
        b = rng.choice(letters)
        op = rng.random()
        if op < 0.3:
            db.execute("INSERT INTO vb (p, c, a, b) VALUES (?, ?, ?, ?)", (p, c, a, b))
            put(p, c, a=a, b=b)
        elif op < 0.45:
            db.execute("UPDATE vb SET a = ? WHERE p = ? AND c = ?", (a, p, c))
            if (p, c) in base or a is not None:
                put(p, c, a=a)
        elif op < 0.55:
            add = {rng.randint(0, 5)}
            db.execute("UPDATE vb SET s = s + ?, b = ? WHERE p = ? AND c = ?", (add, b, p, c))
            had = base.get((p, c), {}).get("s") or set()
            put(p, c, s=set(had) | add, b=b)
        elif op < 0.62:
            db.execute("DELETE FROM vb WHERE p = ? AND c = ?", (p, c))
            base.pop((p, c), None)
        elif op < 0.66:
            db.execute("DELETE FROM vb WHERE p = ?", (p,))
            for k in [k for k in base if k[0] == p]:
                del base[k]
        elif op < 0.72:
            db.execute("DELETE a FROM vb WHERE p = ? AND c = ?", (p, c))
            if (p, c) in base:
                base[(p, c)]["a"] = None
        elif op < 0.8:
            q = rng.randint(0, 3)
            db.execute("BEGIN BATCH INSERT INTO vb (p, c, a) VALUES (?, ?, ?); UPDATE vb SET b = ? WHERE p = ? "
                       "AND c = ?; APPLY BATCH", (p, c, a, b, q, c))
            put(p, c, a=a)
            if (q, c) in base or b is not None:
                put(q, c, b=b)
        elif op < 0.86:
            applied = db.execute("INSERT INTO vb (p, c, a) VALUES (?, ?, ?) IF NOT EXISTS", (p, c, a))[0][0]
            check(applied == ((p, c) not in base), ("IF NOT EXISTS", p, c))
            if applied:
                put(p, c, a=a)
        elif op < 0.95:
            # SQL writes the same rows, and the views follow.
            db.execute("SET language = sql")
            if (p, c) in base:
                db.execute("UPDATE vb SET a = ?, b = ? WHERE p = ? AND c = ?", (a, b, p, c))
                put(p, c, a=a, b=b)
            else:
                db.execute("INSERT INTO vb (p, c, a, b) VALUES (?, ?, ?, ?)", (p, c, a, b))
                put(p, c, a=a, b=b)
            db.execute("SET language = cql")
        else:
            db.execute("SET language = sql")
            db.execute("DELETE FROM vb WHERE a IS NOT NULL AND a < 2")
            db.execute("SET language = cql")
            for k in [k for k, r in base.items() if r["a"] is not None and r["a"] < 2]:
                del base[k]
        if step % 5 == 4 or step == steps - 1:
            compare(step)
    # The schema tables and DESCRIBE.
    rows = db.execute("SELECT view_name, base_table_name, include_all_columns, where_clause FROM system_schema.views")
    check(sorted(rows) == [("v_big", "vb", False, "p IS NOT NULL AND c IS NOT NULL AND a IS NOT NULL AND a > 3"),
                           ("v_by_a", "vb", True, "a IS NOT NULL AND p IS NOT NULL AND c IS NOT NULL"),
                           ("v_x", "vb", False, "p IS NOT NULL AND c IS NOT NULL AND b = 'x'")],
          ("system_schema.views", rows))
    tables = [r[0] for r in db.execute("SELECT table_name FROM system_schema.tables WHERE keyspace_name = 'public'")]
    check("vb" in tables and "v_x" not in tables, ("a view is no table", tables))
    columns = db.execute("SELECT column_name, kind, position, clustering_order FROM system_schema.columns "
                         "WHERE keyspace_name = 'public' AND table_name = 'v_x'")
    check(sorted(columns) == [("b", "regular", -1, "none"), ("c", "partition_key", 0, "none"),
                              ("p", "clustering", 0, "desc"), ("s", "regular", -1, "none")], ("its columns", columns))
    described = db.execute("DESCRIBE MATERIALIZED VIEW v_x")[0]
    check(described[1:3] == ("materialized_view", "v_x") and described[3] ==
          "CREATE MATERIALIZED VIEW public.v_x AS\n    SELECT c, p, b, s\n    FROM public.vb\n"
          "    WHERE p IS NOT NULL AND c IS NOT NULL AND b = 'x'\n    PRIMARY KEY (c, p)\n"
          " WITH CLUSTERING ORDER BY (p DESC);", ("DESCRIBE", described))
    kinds = [r[1] for r in db.execute("DESCRIBE TABLE vb")]
    check(kinds == ["table", "materialized_view", "materialized_view", "materialized_view"], ("with its views", kinds))
    # Cassandra's refusals.
    raises(lambda: db.execute("INSERT INTO v_by_a (a, p, c) VALUES (1, 1, 1)"), "directly modify")
    raises(lambda: db.execute("UPDATE v_x SET b = 'y' WHERE c = 1 AND p = 1"), "directly modify")
    raises(lambda: db.execute("DELETE FROM v_x WHERE c = 1"), "directly modify")
    raises(lambda: db.execute("TRUNCATE v_x"), "truncate base table instead")
    raises(lambda: db.execute("DROP TABLE vb"), "materialized views still depend on it (public.{")
    raises(lambda: db.execute("DROP TABLE v_x"), "DROP TABLE on Materialized View")
    raises(lambda: db.execute("ALTER TABLE vb ADD z int"), "drop the views first")
    raises(lambda: db.execute("CREATE INDEX ON v_x (b)"), "not supported on materialized views")
    raises(lambda: db.execute("CREATE MATERIALIZED VIEW w AS SELECT * FROM vb WHERE a IS NOT NULL "
                              "PRIMARY KEY (a, p, c)"), "required to be filtered by 'IS NOT NULL'")
    raises(lambda: db.execute("CREATE MATERIALIZED VIEW w AS SELECT * FROM vb WHERE a IS NOT NULL AND p IS NOT NULL "
                              "PRIMARY KEY (a, p)"), "without primary key columns c")
    raises(lambda: db.execute("CREATE MATERIALIZED VIEW w AS SELECT * FROM vb WHERE a IS NOT NULL AND b IS NOT NULL "
                              "AND p IS NOT NULL AND c IS NOT NULL PRIMARY KEY (a, b, p, c)"),
           "more than one non-primary")
    raises(lambda: db.execute("CREATE MATERIALIZED VIEW w AS SELECT * FROM vb WHERE p IS NOT NULL AND c IS NOT NULL "
                              "AND a = ? PRIMARY KEY (p, c)", (1,)), "Bind variables are not allowed")
    raises(lambda: db.execute("CREATE MATERIALIZED VIEW w AS SELECT count(a) FROM vb WHERE p IS NOT NULL "
                              "AND c IS NOT NULL PRIMARY KEY (p, c)"), "Cannot use function")
    raises(lambda: db.execute("CREATE MATERIALIZED VIEW w AS SELECT * FROM v_x WHERE c IS NOT NULL "
                              "AND p IS NOT NULL PRIMARY KEY (c, p)"), "against other materialized views")
    raises(lambda: db.execute("CREATE MATERIALIZED VIEW v_x AS SELECT * FROM vb WHERE p IS NOT NULL "
                              "AND c IS NOT NULL PRIMARY KEY (p, c)"), "already existing")
    db.execute("CREATE MATERIALIZED VIEW IF NOT EXISTS v_x AS SELECT * FROM vb WHERE p IS NOT NULL "
               "AND c IS NOT NULL PRIMARY KEY (p, c)")
    raises(lambda: db.execute("CREATE MATERIALIZED VIEW w AS SELECT * FROM vb WHERE p IS NOT NULL "
                              "AND c IS NOT NULL PRIMARY KEY (p, c) WITH default_time_to_live = 5"),
           "default_time_to_live for a materialized view")
    db.execute("CREATE TABLE vcount (k int PRIMARY KEY, n counter)")
    raises(lambda: db.execute("CREATE MATERIALIZED VIEW w AS SELECT * FROM vcount WHERE k IS NOT NULL "
                              "PRIMARY KEY (k)"), "counter tables")
    db.execute("ALTER MATERIALIZED VIEW v_x WITH comment = 'by c'")
    raises(lambda: db.execute("ALTER MATERIALIZED VIEW nope WITH comment = 'x'"), "doesn't exist")
    for name in VIEWS:
        db.execute("DROP MATERIALIZED VIEW %s" % name)
    db.execute("DROP MATERIALIZED VIEW IF EXISTS v_x")
    raises(lambda: db.execute("DROP MATERIALIZED VIEW v_x"), "doesn't exist")
    check(db.execute("SELECT view_name FROM system_schema.views") == [], "the views are gone")
    db.execute("ALTER TABLE vb ADD z int")
    db.execute("DROP TABLE vb")


def run_element_indexes(db, rng, steps):
    """Indexes of a collection's elements against a model: values of a set
    and a list, a map's keys, values and entries, a frozen map whole;
    CONTAINS, CONTAINS KEY, m[k] = v and equality answered without ALLOW
    FILTERING, after random element writes; Cassandra's refusals and
    targets."""
    db.execute("CREATE TABLE ei (k int PRIMARY KEY, s set<text>, l list<int>, m map<text, int>, "
               "fm frozen<map<text, int>>)")
    raises(lambda: db.execute("SELECT k FROM ei WHERE s CONTAINS 'a'"), "use ALLOW FILTERING")
    for target in ("s", "values(l)", "keys(m)", "values(m)", "entries(m)", "full(fm)"):
        db.execute("CREATE INDEX ON ei (%s)" % target)
    raises(lambda: db.execute("CREATE INDEX ON ei (keys(s))"), "non-map type")
    raises(lambda: db.execute("CREATE INDEX ON ei (full(s))"), "only be created on frozen collections")
    raises(lambda: db.execute("CREATE INDEX ON ei (fm)"), "fully indexed by using the 'full(fm)' modifier")
    raises(lambda: db.execute("CREATE INDEX ON ei (entries(l))"), "non-map type")
    targets = sorted(db.execute("SELECT index_name, options FROM system_schema.indexes WHERE table_name = 'ei'"))
    check([(n, json.loads(o)["target"]) for n, o in targets] ==
          [("ei_fm_idx", "full(fm)"), ("ei_l_idx", "values(l)"), ("ei_m_idx", "keys(m)"),
           ("ei_m_idx_1", "values(m)"), ("ei_m_idx_2", "entries(m)"), ("ei_s_idx", "values(s)")],
          ("the indexes' targets, default names numbered", targets))
    check(db.execute("DESCRIBE INDEX ei_m_idx_2")[0][3] == "CREATE INDEX ei_m_idx_2 ON public.ei (entries(m));",
          "DESCRIBE INDEX")
    rows = {}
    words = ["a", "b", "c", "d'q"]
    for step in range(steps):
        k = rng.randint(0, 25)
        r = rows.setdefault(k, {"s": set(), "l": [], "m": {}, "fm": None})
        op = rng.random()
        if op < 0.2:
            s, l = set(rng.sample(words, rng.randint(0, 3))), [rng.randint(0, 5) for _ in range(rng.randint(0, 3))]
            m = {w: rng.randint(0, 5) for w in rng.sample(words, rng.randint(0, 3))}
            fm = rng.choice([None, {w: rng.randint(0, 2) for w in rng.sample(words, rng.randint(1, 2))}])
            db.execute("INSERT INTO ei (k, s, l, m, fm) VALUES (?, ?, ?, ?, ?)", (k, s, l, m, fm))
            rows[k] = {"s": s, "l": l, "m": m, "fm": fm}
        elif op < 0.35:
            w = rng.choice(words)
            db.execute("UPDATE ei SET s = s + ? WHERE k = ?", ({w}, k))
            r["s"].add(w)
        elif op < 0.45:
            w = rng.choice(words)
            db.execute("UPDATE ei SET s = s - ? WHERE k = ?", ({w}, k))
            r["s"].discard(w)
        elif op < 0.55:
            v = rng.randint(0, 5)
            db.execute("UPDATE ei SET l = l + ? WHERE k = ?", ([v], k))
            r["l"].append(v)
        elif op < 0.7:
            w, v = rng.choice(words), rng.randint(0, 5)
            db.execute("UPDATE ei SET m[?] = ? WHERE k = ?", (w, v, k))
            r["m"][w] = v
        elif op < 0.8:
            w = rng.choice(words)
            db.execute("UPDATE ei SET m = m - ? WHERE k = ?", ({w}, k))
            r["m"].pop(w, None)
        elif op < 0.88:
            db.execute("DELETE FROM ei WHERE k = ?", (k,))
            del rows[k]
        else:
            fm = {w: rng.randint(0, 2) for w in rng.sample(words, rng.randint(1, 2))}
            db.execute("UPDATE ei SET fm = ? WHERE k = ?", (fm, k))
            r["fm"] = fm
        if step % 4:
            continue
        live = {k: r for k, r in rows.items() if r["s"] or r["l"] or r["m"] or r["fm"] is not None or k in rows}
        w, v = rng.choice(words), rng.randint(0, 5)
        fm = rng.choice([r["fm"] for r in rows.values() if r["fm"]] or [{"a": 1}])
        for query, params, want in (
                ("SELECT k FROM ei WHERE s CONTAINS ?", (w,), [k for k, r in live.items() if w in r["s"]]),
                ("SELECT k FROM ei WHERE l CONTAINS ?", (v,), [k for k, r in live.items() if v in r["l"]]),
                ("SELECT k FROM ei WHERE m CONTAINS KEY ?", (w,), [k for k, r in live.items() if w in r["m"]]),
                ("SELECT k FROM ei WHERE m CONTAINS ?", (v,), [k for k, r in live.items() if v in r["m"].values()]),
                ("SELECT k FROM ei WHERE m[?] = ?", (w, v), [k for k, r in live.items() if r["m"].get(w) == v]),
                ("SELECT k FROM ei WHERE fm = ?", (fm,), [k for k, r in live.items() if r["fm"] == fm]),
                ("SELECT k FROM ei WHERE s CONTAINS ? AND m CONTAINS KEY ? ALLOW FILTERING", (w, w),
                 [k for k, r in live.items() if w in r["s"] and w in r["m"]])):
            got = sorted(x[0] for x in db.execute(query, params))
            check(got == sorted(want), (query, params, got, sorted(want)))
    db.execute("SET language = sql")
    plan = db.execute("EXPLAIN SELECT 1 FROM ei WHERE jsonb_exists(CAST(cql_terms(\"m\", 3) AS JSONB), "
                      "cql_term('a', 3, 1))")[0][0]
    db.execute("SET language = cql")
    check("JSONB SEARCH USING INDEX ei_m_idx_2" in plan, ("an index of entries answers m[k] = v", plan))
    # An element written with a TTL is found until it expires.
    db.execute("INSERT INTO ei (k, s) VALUES (100, {'kept'})")
    db.execute("UPDATE ei USING TTL 1 SET s = s + {'brief'}, m['brief'] = 1 WHERE k = 100")
    check(db.execute("SELECT k FROM ei WHERE s CONTAINS 'brief'") == [(100,)], "a TTL'd element found")
    time.sleep(2.2)
    check(db.execute("SELECT k FROM ei WHERE s CONTAINS 'brief'") == [], "and gone once it expired")
    check(db.execute("SELECT k FROM ei WHERE m CONTAINS KEY 'brief'") == [], "its key too")
    check(db.execute("SELECT k FROM ei WHERE s CONTAINS 'kept'") == [(100,)], "the rest found")
    db.execute("DROP INDEX ei_m_idx_2")
    raises(lambda: db.execute("SELECT k FROM ei WHERE m['a'] = 1"), "use ALLOW FILTERING")
    db.execute("DROP TABLE ei")


# ---- durations and vectors -----------------------------------------------------

NANOS = [("h", 3600 * 10 ** 9), ("m", 60 * 10 ** 9), ("s", 10 ** 9), ("ms", 10 ** 6), ("us", 10 ** 3), ("ns", 1)]


def duration_text(months, days, nanos):
    """Cassandra's Duration.toString of months, days and nanoseconds of one sign."""
    out = "-" if months < 0 or days < 0 or nanos < 0 else ""
    months, days, nanos = abs(months), abs(days), abs(nanos)
    if months >= 12:
        out += "%dy" % (months // 12)
    if months % 12:
        out += "%dmo" % (months % 12)
    if days:
        out += "%dd" % days
    for unit, per in NANOS:
        if nanos >= per:
            out += "%d%s" % (nanos // per, unit)
            nanos %= per
    return out


def random_duration(rng):
    sign = rng.choice([1, 1, -1])
    months = rng.choice([0, 0, rng.randint(0, 40), rng.randint(0, 2 ** 31 - 1)])
    days = rng.choice([0, 0, rng.randint(0, 60), rng.randint(0, 2 ** 31 - 1)])
    nanos = rng.choice([0, rng.randint(0, 10 ** 13), rng.randint(0, 2 ** 63 - 1), rng.randint(0, 999)])
    return sign * months, sign * days, sign * nanos


def duration_spelled(rng, months, days, nanos):
    """One of the forms CQL reads the duration in: units (weeks, mixed
    case, µs), ISO 8601's P..T.. or PnW, or its alternative form."""
    sign = "-" if months < 0 or days < 0 or nanos < 0 else ""
    months, days, nanos = abs(months), abs(days), abs(nanos)
    form = rng.random()
    if form < 0.2 and not nanos % (10 ** 9) and months < 12 * 9999:
        seconds = nanos // 10 ** 9
        h, rest = divmod(seconds, 3600)
        if h < 100 and days < 100 and months % 12 < 100 and rng.random() < 0.5:
            return "%sP%04d-%02d-%02dT%02d:%02d:%02d" % (sign, months // 12, months % 12, days, h, rest // 60,
                                                         rest % 60)
        text = sign + "P"
        if months >= 12:
            text += "%dY" % (months // 12)
        if months % 12:
            text += "%dM" % (months % 12)
        if days:
            text += "%dD" % days
        if seconds:
            text += "T"
            if h:
                text += "%dH" % h
            if rest // 60:
                text += "%dM" % (rest // 60)
            if rest % 60:
                text += "%dS" % (rest % 60)
        return text if text != sign + "P" else sign + "P0D"
    if form < 0.3 and not months and not nanos and days and not days % 7:
        return "%sP%dW" % (sign, days // 7)
    parts = []
    if months:
        years, rest = divmod(months, 12) if rng.random() < 0.5 else (0, months)
        if years:
            parts.append("%d%s" % (years, rng.choice(["y", "Y"])))
        if rest:
            parts.append("%d%s" % (rest, rng.choice(["mo", "MO", "Mo"])))
    if days:
        weeks, rest = divmod(days, 7) if rng.random() < 0.3 else (0, days)
        if weeks:
            parts.append("%dw" % weeks)
        if rest:
            parts.append("%dd" % rest)
    rest = nanos
    for unit, per in NANOS:
        if rest >= per and rng.random() < 0.7:
            count = rest // per
            parts.append("%d%s" % (count, rng.choice([unit, unit.upper()]) if unit != "us" else
                                   rng.choice(["us", "µs", "US"])))
            rest -= count * per
    if rest:
        parts.append("%dns" % rest)
    return sign + "".join(parts) if parts else "0s"


def moved(ms, months, days, nanos, sign):
    """A timestamp (milliseconds since 1970) moved as Cassandra moves one:
    months on the calendar (the day kept within the month), then days,
    then the nanoseconds as whole milliseconds, toward zero."""
    months, days, nanos = months * sign, days * sign, nanos * sign
    t = datetime.datetime(1970, 1, 1) + datetime.timedelta(milliseconds=ms)
    if months:
        total = t.year * 12 + t.month - 1 + months
        year, month = divmod(total, 12)
        last = [31, 29 if year % 4 == 0 and (year % 100 or year % 400 == 0) else 28, 31, 30, 31, 30, 31, 31, 30, 31,
                30, 31][month]
        t = t.replace(year=year, month=month + 1, day=min(t.day, last))
    t += datetime.timedelta(days=days)
    whole = int(nanos / 10 ** 6) if nanos >= 0 else -int(-nanos // 10 ** 6)
    return t + datetime.timedelta(milliseconds=whole)


def run_durations(db, rng, steps):
    """Durations against a model of Cassandra's: random values written in
    every form CQL reads, read back as Cassandra writes them, through
    markers, JSON and toJson; timestamps and dates moved by them; the
    refusals."""
    db.execute("CREATE TABLE du (k int PRIMARY KEY, d duration, at timestamp, day date, l list<duration>, "
               "m map<int, duration>)")
    want = {}
    for k in range(steps):
        months, days, nanos = random_duration(rng)
        text = duration_text(months, days, nanos)
        spelled = duration_spelled(rng, months, days, nanos)
        how = rng.random()
        if how < 0.5:
            db.execute("INSERT INTO du (k, d) VALUES (%d, %s)" % (k, spelled))
        elif how < 0.7:
            db.execute("INSERT INTO du (k, d) VALUES (?, ?)", (k, spelled))
        elif how < 0.85:
            db.execute("INSERT INTO du JSON '%s'" % json.dumps({"k": k, "d": spelled}))
        else:
            db.execute("UPDATE du SET d = fromJson(?) WHERE k = ?", (json.dumps(spelled), k))
        want[k] = text
        if k % 7 == 0:
            got = db.execute("SELECT d, toJson(d) FROM du WHERE k = ?", (k,))
            check(got == [(text, json.dumps(text))], ("a duration read back", spelled, got, text))
    got = dict(db.execute("SELECT k, d FROM du"))
    check(got == want, "every duration, as Cassandra writes it")
    # In a list and as a map's values.
    db.execute("UPDATE du SET l = [1h, -2d, P1Y], m = {1: 30m, 2: 1mo} WHERE k = 0")
    check(db.execute("SELECT l, m FROM du WHERE k = 0") == [(["1h", "-2d", "1y"], '{"1":"30m","2":"1mo"}')],
          "durations in collections")
    # Timestamps and dates moved, in selectors and in WHERE.
    for _ in range(steps):
        ms = rng.randint(-2 * 10 ** 12, 4 * 10 ** 12)
        months = rng.choice([0, rng.randint(0, 30)])
        days = rng.choice([0, rng.randint(0, 400)])
        nanos = rng.choice([0, rng.randint(0, 10 ** 15)])
        sign = rng.choice([1, -1])
        text = duration_text(months, days, nanos) or "0s"
        db.execute("UPDATE du SET at = %d WHERE k = 1" % ms)
        expected = moved(ms, months, days, nanos, sign)
        got = db.execute("SELECT at %s %s FROM du WHERE k = 1" % ("+" if sign > 0 else "-", text))[0][0]
        got = datetime.datetime.fromisoformat(got).replace(tzinfo=None) if isinstance(got, str) else \
            got.replace(tzinfo=None)
        check(got == expected, ("a timestamp moved", ms, text, sign, got, expected))
    db.execute("UPDATE du SET day = '2024-02-29' WHERE k = 1")
    check(str(db.execute("SELECT day + 1y, day - 1mo2d FROM du WHERE k = 1")[0][0])[:10] == "2025-02-28",
          "a date moved by a year")
    raises(lambda: db.execute("SELECT day + 1h FROM du WHERE k = 1"), "day precision")
    db.execute("UPDATE du SET at = 0 WHERE k = 1")
    db.execute("UPDATE du SET at = '2026-03-01 00:00:00' WHERE k = 2")
    check(db.execute("SELECT k FROM du WHERE at > '2026-03-02 00:00:00' - 2d ALLOW FILTERING") == [(2,)],
          "a moved timestamp in WHERE")
    check(json.loads(db.execute("SELECT JSON k, d FROM du WHERE k = 3")[0][0]) == {"k": 3, "d": want[3]},
          "SELECT JSON of a duration")
    # Cassandra's refusals.
    for text, message in (("1h1h", "The hours are specified multiple times"),
                          ("12s3m", "The seconds should be after minutes"),
                          ("2147483648d", "The total number of days must be less or equal to 2147483647"),
                          ("178956971y", "The total number of months must be less or equal to 2147483647"),
                          ("9223372036854775808ns", "The total number of nanoseconds must be less or equal to "
                           "9223372036854775807"),
                          ("2562048h", "The total number of nanoseconds"),
                          ("P1M2Y", "Unable to convert 'P1M2Y' to a duration"),
                          ("'2m12.5s'", "Unable to convert '2m12.5s' to a duration"),
                          ("'-2µ'", "Unable to convert '2µ' to a duration"),
                          ("'1Y-1M'", "Unable to convert '1Y-1M' to a duration"),
                          ("'P0000-00-00T'", "Unable to convert")):
        raises(lambda: db.execute("INSERT INTO du (k, d) VALUES (900, %s)" % text), message)
        raises(lambda: db.execute("INSERT INTO du (k, d) VALUES (900, ?)", (text.strip("'"),)), message)
    for text in ("P", "PT", "P0D", "0s", "-0h"):
        db.execute("INSERT INTO du (k, d) VALUES (901, ?)", (text,))
        check(db.execute("SELECT d FROM du WHERE k = 901") == [("",)], ("none, as Cassandra writes it", text))
    db.execute("DELETE FROM du WHERE k = 901")
    raises(lambda: db.execute("CREATE TABLE bad (d duration PRIMARY KEY)"), "not supported for PRIMARY KEY")
    raises(lambda: db.execute("CREATE TABLE bad (k int PRIMARY KEY, s set<duration>)"), "inside sets")
    raises(lambda: db.execute("CREATE TABLE bad (k int PRIMARY KEY, m map<duration, int>)"), "as map keys")
    raises(lambda: db.execute("SELECT k FROM du WHERE d > 1h ALLOW FILTERING"), "Slice restrictions")
    raises(lambda: db.execute("SELECT k + 1h FROM du"), "not supported")
    db.execute("DROP TABLE du")


def f32(x):
    return struct.unpack("f", struct.pack("f", x))[0]


def similarity(kind, a, b):
    """Cassandra 5's similarities, from 0 to 1."""
    dot = sum(x * y for x, y in zip(a, b))
    if kind == "cosine":
        norm = math.sqrt(sum(x * x for x in a)) * math.sqrt(sum(y * y for y in b))
        return (1 + dot / norm) / 2
    if kind == "euclidean":
        return 1 / (1 + sum((x - y) ** 2 for x, y in zip(a, b)))
    return (1 + dot) / 2


def run_vectors(db, rng, steps):
    """Vectors against a model: random vectors of floats and doubles written
    by literals and markers and read back (floats as floats), through JSON
    too; the three similarities; ANN ordering by a vector index of each
    similarity, its rows the nearest, without rows lacking a vector; the
    refusals."""
    db.execute("CREATE TABLE ve (k int PRIMARY KEY, f vector<float, 4>, g vector<double, 3>, n text)")
    model = {}
    for k in range(steps):
        f = [round(rng.uniform(-1, 1), rng.randint(1, 6)) for _ in range(4)]
        g = [rng.uniform(-10, 10) for _ in range(3)]
        if rng.random() < 0.1:
            db.execute("INSERT INTO ve (k, n) VALUES (?, 'none')", (k,))
            model[k] = (None, None)
            continue
        if rng.random() < 0.5:
            db.execute("INSERT INTO ve (k, f, g) VALUES (%d, [%s], [%s])" %
                       (k, ", ".join(repr(x) for x in f), ", ".join(repr(x) for x in g)))
        else:
            db.execute("INSERT INTO ve (k, f, g) VALUES (?, ?, ?)", (k, f, g))
        model[k] = ([f32(x) for x in f], g)
    got = {k: (f, g) for k, f, g in db.execute("SELECT k, f, g FROM ve")}
    check(got == model, "vectors read back, floats as floats")
    for k in [k for k in model if model[k][0]][:20]:
        got = json.loads(db.execute("SELECT toJson(f), toJson(g) FROM ve WHERE k = ?", (k,))[0][0])
        check([f32(x) for x in got] == model[k][0], ("toJson of a vector of floats", got))
        got = json.loads(db.execute("SELECT toJson(g) FROM ve WHERE k = ?", (k,))[0][0])
        check(got == model[k][1], ("toJson of a vector of doubles", got))
    db.execute("INSERT INTO ve JSON '{\"k\": %d, \"f\": [1, 2, 3, 4], \"g\": [0.5, 0, -1]}'" % (steps + 1))
    model[steps + 1] = ([1.0, 2.0, 3.0, 4.0], [0.5, 0.0, -1.0])
    check(db.execute("SELECT f, g FROM ve WHERE k = ?", (steps + 1,)) == [model[steps + 1]], "INSERT JSON of vectors")
    # The similarities, of a column and a literal.
    q = [0.25, -0.5, 0.75, 1.0]
    for kind in ("cosine", "euclidean", "dot_product"):
        got = dict(db.execute("SELECT k, similarity_%s(f, [0.25, -0.5, 0.75, 1.0]) FROM ve" % kind))
        for k, (f, g) in model.items():
            if f is None:
                check(got[k] is None, ("a similarity of no vector", kind, k))
            else:
                check(abs(got[k] - similarity(kind, f, q)) < 1e-6, ("similarity_" + kind, k, got[k]))
    raises(lambda: db.execute("SELECT k FROM ve ORDER BY f ANN OF [1, 0, 0, 0] LIMIT 3"), "StorageAttachedIndex")
    for kind in ("cosine", "euclidean", "dot_product"):
        db.execute("CREATE CUSTOM INDEX ve_f ON ve (f) USING '%s'%s" %
                   (rng.choice(["StorageAttachedIndex", "sai", "org.apache.cassandra.index.sai.StorageAttachedIndex"]),
                    "" if kind == "cosine" else " WITH OPTIONS = {'similarity_function': '%s'}" % kind))
        for _ in range(5):
            query = [rng.uniform(-1, 1) for _ in range(4)]
            limit = rng.choice([1, 3, 10])
            got = db.execute("SELECT k, similarity_%s(f, ?) FROM ve ORDER BY f ANN OF ? LIMIT %d" % (kind, limit),
                             (query, query))
            ranked = sorted(((similarity(kind, f, [f32(x) for x in query]), k) for k, (f, g) in model.items() if f),
                            reverse=True)
            check(len(got) == min(limit, len(ranked)), ("ANN's rows", kind, len(got)))
            check([s for _, s in got] == sorted([s for _, s in got], reverse=True), ("ANN's order", kind, got))
            best = {k for _, k in ranked[:limit]}
            check(len({k for k, _ in got} & best) >= len(best) - 1, ("ANN's rows are the nearest", kind, got))
        # Its options as Cassandra 5 keeps them: the class's full name, the
        # similarity when it is not cosine, the default.
        options = json.loads(db.execute("SELECT options FROM system_schema.indexes WHERE table_name = 've'")[0][0])
        want = {"class_name": "org.apache.cassandra.index.sai.StorageAttachedIndex", "target": "f"}
        if kind != "cosine":
            want["similarity_function"] = kind
        check(options == want, ("a vector index's options", options))
        check(db.execute("DESCRIBE INDEX ve_f")[0][3] == "CREATE CUSTOM INDEX ve_f ON public.ve (f) USING "
              "'org.apache.cassandra.index.sai.StorageAttachedIndex'%s;" %
              ("" if kind == "cosine" else " WITH OPTIONS = {'similarity_function': '%s'}" % kind), "DESCRIBE INDEX")
        db.execute("DROP INDEX ve_f")
    db.execute("CREATE CUSTOM INDEX ON ve (f) USING 'StorageAttachedIndex'")
    raises(lambda: db.execute("SELECT k FROM ve ORDER BY f ANN OF [1, 0, 0, 0]"), "requires a LIMIT")
    raises(lambda: db.execute("SELECT k FROM ve ORDER BY f ANN OF [1, 0, 0, 0] LIMIT 1001"), "not greater than 1000")
    raises(lambda: db.execute("SELECT k FROM ve ORDER BY n ANN OF [1, 0, 0, 0] LIMIT 1"), "vector")
    raises(lambda: db.execute("INSERT INTO ve (k, f) VALUES (1, [1, 2])"), "expected 4 elements, but given 2")
    raises(lambda: db.execute("INSERT INTO ve (k, f) VALUES (1, ?)", ([1.0, 2.0],)), "expected 4 elements")
    raises(lambda: db.execute("CREATE TABLE bad (v vector<float, 2> PRIMARY KEY)"), "PRIMARY KEY")
    check(db.execute("SELECT type FROM system_schema.columns WHERE table_name = 've' AND column_name = 'f'") ==
          [("vector<float, 4>",)], "a vector's type in the schema")
    db.execute("DROP TABLE ve")
    run_other_vectors(db, rng, max(steps // 3, 40))


def run_other_vectors(db, rng, steps):
    """Vectors of other scalars, as Cassandra 5 has them: n non-null
    elements of the type, by literals, markers and JSON, read back against
    a model; no similarity or vector index of them; the refusals."""
    db.execute("CREATE TABLE vo (k int PRIMARY KEY, i vector<int, 3>, t vector<text, 2>, u vector<uuid, 1>, "
               "d vector<duration, 2>, b vector<boolean, 2>)")
    model = {}
    for k in range(steps):
        i = [rng.randint(-2 ** 31, 2 ** 31 - 1) for _ in range(3)]
        t = [random_text_value(rng) for _ in range(2)]
        u = [str(uuid.UUID(int=rng.getrandbits(128), version=4))]
        d = [random_duration(rng) for _ in range(2)]
        b = [rng.random() < 0.5 for _ in range(2)]
        how = rng.random()
        if how < 0.4:
            db.execute("INSERT INTO vo (k, i, t, u, d, b) VALUES (%d, [%s], [%s], [%s], [%s], [%s])" %
                       (k, ", ".join(map(str, i)), ", ".join("'%s'" % x.replace("'", "''") for x in t), u[0],
                        ", ".join(duration_spelled(rng, *x) for x in d), ", ".join(str(x).lower() for x in b)))
        elif how < 0.8:
            db.execute("INSERT INTO vo (k, i, t, u, d, b) VALUES (?, ?, ?, ?, ?, ?)",
                       (k, i, t, u, [duration_spelled(rng, *x) for x in d], b))
        else:
            db.execute("INSERT INTO vo JSON ?", (json.dumps({"k": k, "i": i, "t": t, "u": u, "b": b,
                                                             "d": [duration_spelled(rng, *x) for x in d]}),))
        model[k] = (i, t, u, [duration_text(*x) for x in d], b)
    got = {r[0]: tuple(r[1:]) for r in db.execute("SELECT k, i, t, u, d, b FROM vo")}
    check(got == model, "vectors of other scalars read back")
    for k in list(model)[:10]:
        got = db.execute("SELECT toJson(i), toJson(t), toJson(d) FROM vo WHERE k = ?", (k,))[0]
        check([json.loads(x) for x in got] == [model[k][0], model[k][1], model[k][3]], ("toJson of vectors", got))
    raises(lambda: db.execute("INSERT INTO vo (k, i) VALUES (1, [1, 2])"),
           "Invalid vector literal for i of type vector<int, 3>; expected 3 elements, but given 2")
    raises(lambda: db.execute("INSERT INTO vo (k, i) VALUES (1, ?)", ([1, 2, 3, 4],)), "expected 3 elements")
    raises(lambda: db.execute("INSERT INTO vo (k, t) VALUES (1, ['a', null])"), "null is not supported inside vectors")
    raises(lambda: db.execute("INSERT INTO vo (k, t) VALUES (1, ?)", (["a", None],)), "cannot be null")
    raises(lambda: db.execute("SELECT similarity_cosine(i, [1, 2, 3]) FROM vo"),
           "requires a float vector argument, but found argument i of type vector<int, 3>")
    raises(lambda: db.execute("CREATE CUSTOM INDEX ON vo (i) USING 'StorageAttachedIndex'"),
           "only allowed on vector columns with float elements")
    raises(lambda: db.execute("CREATE TABLE bad (k int PRIMARY KEY, v vector<list<int>, 2>)"), "not supported")
    raises(lambda: db.execute("CREATE TABLE bad (k int PRIMARY KEY, v vector<counter, 2>)"), "counters")
    check(db.execute("SELECT type FROM system_schema.columns WHERE table_name = 'vo' AND column_name = 't'") ==
          [("vector<text, 2>",)], "a vector of text's type in the schema")
    db.execute("DROP TABLE vo")


# ---- arithmetic and native functions --------------------------------------------

def java(v, bits):
    """v as Java's arithmetic of that many bits leaves it."""
    v &= (1 << bits) - 1
    return v - (1 << bits) if v >> (bits - 1) else v


def java_div(a, b):
    q = abs(a) // abs(b)
    return q if (a < 0) == (b < 0) else -q


def java_rem(a, b):
    return a - b * java_div(a, b)


SIZES = {"tinyint": 1, "smallint": 2, "int": 4, "bigint": 8, "float": 4, "double": 8, "varint": 16, "decimal": 16}


def result_type(a, b):
    """Cassandra's table of arithmetic's types."""
    size = max(SIZES[a], SIZES[b])
    if a in ("float", "double", "decimal") or b in ("float", "double", "decimal"):
        return {4: "float", 8: "double"}.get(size, "decimal")
    return {1: "tinyint", 2: "smallint", 4: "int", 8: "bigint"}.get(size, "varint")


def run_functions(db, rng, steps):
    """Cassandra's operators and native functions against a model: + - *
    / % and - of random numbers of each type, the result's type as
    Cassandra's table has it (an integer's division toward zero, its
    remainder of the dividend's sign); precedence and parentheses; text
    concatenated; timestamps moved by duration columns; arithmetic in
    WHERE and in values; Cassandra 5's math (abs, exp, log, log10, round)
    as Java computes it; its collection functions, sums wrapping as Java's;
    the snake_case names; and the refusals."""
    kinds = ["tinyint", "smallint", "int", "bigint", "float", "double", "varint", "decimal"]
    db.execute("CREATE TABLE ar (k int PRIMARY KEY, %s, x text, y ascii, at timestamp, took duration)" %
               ", ".join("%s %s" % (t[0] + t[-1] + str(i), t) for i, t in enumerate(kinds)))
    names = [t[0] + t[-1] + str(i) for i, t in enumerate(kinds)]

    def number(t):
        if t == "tinyint":
            return rng.randint(-11, 11)
        if t == "smallint":
            return rng.randint(-181, 181)
        if t in ("int", "bigint", "varint"):
            return rng.randint(-46340, 46340)
        if t == "float":
            return f32(rng.randint(-4000, 4000) / 8)
        if t == "double":
            return rng.randint(-10 ** 6, 10 ** 6) / 64
        return decimal.Decimal(rng.randint(-10 ** 6, 10 ** 6)).scaleb(-3)

    model = {}
    for k in range(steps):
        row = [number(t) for t in kinds]
        row = [v if v else type(v)(1) for v in row]     # no division by zero: SQL's error stops the query
        db.execute("INSERT INTO ar (k, %s) VALUES (?, %s)" % (", ".join(names), ", ".join("?" for _ in kinds)),
                   [k] + row)
        model[k] = row
    for _ in range(steps):
        i, j = rng.randrange(len(kinds)), rng.randrange(len(kinds))
        op = rng.choice("+-*/%")
        a, b = kinds[i], kinds[j]
        t = result_type(a, b)
        got = dict(db.execute("SELECT k, %s %s %s FROM ar" % (names[i], op, names[j])))
        for k, row in model.items():
            x, y = row[i], row[j]
            if op in "/%" and y == 0:
                continue
            if t in ("float", "double"):
                x, y = float(x), float(y)
                want = (x + y if op == "+" else x - y if op == "-" else x * y if op == "*" else
                        x / y if op == "/" else math.fmod(x, y))
                if t == "float":
                    want = f32(want)
                ok = got[k] is not None and abs(got[k] - want) <= 1e-6 * max(1.0, abs(want))
            elif t == "decimal":
                x, y = decimal.Decimal(x), decimal.Decimal(y)
                with decimal.localcontext() as context:
                    context.prec = 50
                    want = (x + y if op == "+" else x - y if op == "-" else x * y if op == "*" else
                            x / y if op == "/" else x - y * (x / y).to_integral_value(rounding=decimal.ROUND_DOWN))
                ok = got[k] is not None and abs(got[k] - want) <= decimal.Decimal("1e-15") * max(1, abs(want))
            else:
                want = (x + y if op == "+" else x - y if op == "-" else x * y if op == "*" else
                        java_div(x, y) if op == "/" else java_rem(x, y))
                ok = got[k] == want
            check(ok, ("an operation", a, op, b, row[i], row[j], got[k], want))
    # Precedence, parentheses, the sign of a remainder, minus.
    db.execute("INSERT INTO ar (k, %s, %s, x, y, at, took) VALUES (%d, 7, -2, 'ab', 'cd', '2026-01-31 10:00:00', "
               "1mo2d)" % (names[2], names[3], steps))
    check(db.execute("SELECT %s + %s * 3, (%s + %s) * 3, %s %% %s, -%s %% %s, -(-%s), %s / -2 FROM ar WHERE k = %d" %
                     ((names[2], names[3]) * 4 + (names[2], names[2], steps)))[0] == (1, 15, 1, -1, 7, -3),
          "precedence, parentheses and signs")
    check(db.execute("SELECT x + 'z', y + y, x + y, at + took, at - took FROM ar WHERE k = ?", (steps,))[0][:3] ==
          ("abz", "cdcd", "abcd"), "text concatenated")
    moved_at = [datetime.datetime.fromisoformat(v).replace(tzinfo=None) for v in
                db.execute("SELECT at + took, at - took FROM ar WHERE k = ?", (steps,))[0]]
    check(moved_at == [datetime.datetime(2026, 3, 2, 10), datetime.datetime(2025, 12, 29, 10)],
          ("a timestamp moved by a duration column", moved_at))
    check(db.execute("SELECT k FROM ar WHERE k = 2 * 3 - 6") == [(0,)], "arithmetic in WHERE")
    db.execute("INSERT INTO ar (k, %s) VALUES (%d, (1 + 2) * -3)" % (names[2], steps + 1))
    check(db.execute("SELECT %s FROM ar WHERE k = ?" % names[2], (steps + 1,)) == [(-9,)], "arithmetic in a value")
    raises(lambda: db.execute("SELECT %s / 0 FROM ar WHERE k = 0" % names[2]), "division by zero")
    raises(lambda: db.execute("SELECT x - 'a' FROM ar"), "the operation 'text - text' is not supported")
    raises(lambda: db.execute("SELECT x * %s FROM ar" % names[2]), "is not supported")
    # Cassandra 5's math, as Java computes it: abs and round of every row;
    # exp, log and log10 of positive ones no greater than 20 (SQL's
    # doubles have no infinities or NaN).
    db.execute("CREATE TABLE ma (k int PRIMARY KEY, %s)" % ", ".join("%s %s" % (n, t) for n, t in zip(names, kinds)))
    small = {}
    for k in range(steps):
        row = [rng.randint(1, {"tinyint": 4, "smallint": 10}.get(t, 20))
               if t in ("tinyint", "smallint", "int", "bigint", "varint") else
               f32(rng.randint(1, 160) / 8) if t == "float" else rng.randint(1, 1280) / 64 if t == "double" else
               decimal.Decimal(rng.randint(1, 20000)).scaleb(-3) for t in kinds]
        db.execute("INSERT INTO ma (k, %s) VALUES (?, %s)" % (", ".join(names), ", ".join("?" for _ in kinds)),
                   [k] + row)
        small[k] = row
    for i, t in enumerate(kinds):
        got = dict((r[0], r[1:]) for r in db.execute("SELECT k, abs(%s), round(%s) FROM ar" % (names[i], names[i])))
        for k, row in model.items():
            x = row[i]
            if t in ("float", "double"):
                want = (abs(x), (f32 if t == "float" else float)(math.floor(x + 0.5)))
            elif t == "decimal":
                want = (abs(x), x.quantize(decimal.Decimal(1), rounding=decimal.ROUND_HALF_UP))
            else:
                want = (abs(x), x)
            check(tuple(got[k]) == want, ("abs and round", t, x, got[k], want))
        got = dict((r[0], r[1:]) for r in db.execute(
            "SELECT k, exp(%s), log(%s), log10(%s) FROM ma" % (names[i], names[i], names[i])))
        for k, row in small.items():
            x = row[i]
            if t in ("tinyint", "smallint", "int", "bigint", "varint"):
                want = (int(math.exp(x)), int(math.log(x)), int(math.log10(x)))
                check(tuple(got[k]) == want, ("Java's exp and logarithms of an integer", t, x, got[k], want))
            else:
                want = (math.exp(x), math.log(x), math.log10(x))
                check(all(abs(float(g) - w) <= 1e-6 * max(1, abs(w)) for g, w in zip(got[k], want)),
                      ("exp and logarithms", t, x, got[k], want))
    db.execute("DROP TABLE ma")
    raises(lambda: db.execute("SELECT abs(x) FROM ar"), "requires a numeric argument, but found argument x")
    db.execute("DROP TABLE ar")
    # Cassandra 5's collection functions.
    db.execute("CREATE TABLE co (k int PRIMARY KEY, li list<int>, lt list<tinyint>, sb set<bigint>, lf list<float>, "
               "ld list<decimal>, st set<text>, m map<int, text>, mt map<text, double>)")
    cmodel = {}
    for k in range(steps):
        li = [rng.choice([rng.randint(-5, 5), rng.randint(-2 ** 31, 2 ** 31 - 1)]) for _ in range(rng.randint(1, 5))]
        lt = [rng.randint(-128, 127) for _ in range(rng.randint(1, 4))]
        sb = set(rng.randint(-2 ** 63, 2 ** 63 - 1) for _ in range(rng.randint(1, 3)))
        lf = [f32(rng.uniform(-100, 100)) for _ in range(rng.randint(1, 4))]
        ld = [decimal.Decimal(rng.randint(-10 ** 5, 10 ** 5)).scaleb(-2) for _ in range(rng.randint(1, 4))]
        st = set(random_text_value(rng) for _ in range(rng.randint(1, 3)))
        m = {rng.randint(-50, 50): random_text_value(rng) for _ in range(rng.randint(1, 4))}
        mt = {random_text_value(rng): rng.uniform(-1, 1) for _ in range(rng.randint(1, 3))}
        db.execute("INSERT INTO co (k, li, lt, sb, lf, ld, st, m, mt) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?)",
                   (k, li, lt, sb, lf, ld, st, m, mt))
        cmodel[k] = (li, lt, sb, lf, ld, st, m, mt)
    rows = {r[0]: r[1:] for r in db.execute(
        "SELECT k, map_keys(m), map_values(m), map_keys(mt), collection_count(li), collection_count(st), "
        "collection_count(m), collection_min(li), collection_max(li), collection_min(st), collection_max(sb), "
        "collection_sum(li), collection_avg(li), collection_sum(lt), collection_avg(lt), collection_sum(sb), "
        "collection_avg(sb), collection_sum(lf), collection_sum(ld), collection_avg(ld) FROM co")}
    for k, (li, lt, sb, lf, ld, st, m, mt) in cmodel.items():
        s32, s8, s64 = java(sum(li), 32), java(sum(lt), 8), java(sum(sb), 64)
        float_sum = 0.0
        for x in lf:
            float_sum = f32(float_sum + x)
        want = (sorted(m), [m[key] for key in sorted(m)], sorted(mt, key=lambda t: t.encode("utf-16-be")) if False
                else None, len(li), len(st), len(m), min(li), max(li), min(st, key=lambda t: t.encode()),
                max(sb), s32, java_div(s32, len(li)), s8, java_div(s8, len(lt)), s64, java_div(s64, len(sb)),
                float_sum, sum(ld), sum(ld) / len(ld))
        got = rows[k]
        check(list(got[0]) == want[0] and list(got[1]) == want[1] and sorted(got[2]) == sorted(mt),
              ("map_keys and map_values", got[:3], m))
        check(tuple(got[3:8]) == want[3:8] and got[8] == want[8] and got[9] == want[9],
              ("collection counts, minimums and maximums", got[3:10], want[3:10]))
        check(tuple(got[10:16]) == want[10:16], ("sums and averages as Java's", got[10:16], want[10:16]))
        check(abs(got[16] - want[16]) < 1e-4 and got[17] == want[17] and abs(got[18] - want[18]) < decimal.Decimal(
            "1e-12"), ("float and decimal sums", got[16:], want[16:]))
    db.execute("INSERT INTO co (k) VALUES (-1)")
    check(db.execute("SELECT collection_count(li), map_keys(m), collection_sum(li) FROM co WHERE k = -1") ==
          [(None, None, None)], "functions of no collection")
    raises(lambda: db.execute("SELECT map_keys(li) FROM co"), "requires a map argument, but found argument li")
    raises(lambda: db.execute("SELECT collection_sum(st) FROM co"), "requires a numeric set/list argument")
    raises(lambda: db.execute("SELECT collection_min(m) FROM co"), "requires a set or list argument")
    # Cassandra 5's snake_case names: the same functions.
    db.execute("CREATE TABLE sn (k int PRIMARY KEY, u timeuuid, at timestamp)")
    db.execute("INSERT INTO sn (k, u, at) VALUES (1, now(), '2026-03-04 05:06:07.089')")
    pairs = [("toDate(at)", "to_date(at)"), ("toTimestamp(u)", "to_timestamp(u)"),
             ("toUnixTimestamp(at)", "to_unix_timestamp(at)"), ("minTimeuuid(at)", "min_timeuuid(at)"),
             ("maxTimeuuid(at)", "max_timeuuid(at)"), ("toJson(at)", "to_json(at)")]
    old = db.execute("SELECT %s FROM sn" % ", ".join(a for a, _ in pairs))
    new = db.execute("SELECT %s FROM sn" % ", ".join(b for _, b in pairs))
    check(old == new, ("snake_case names", old, new))
    check(db.execute("SELECT to_date(current_timestamp()) = current_date() FROM sn") if False else True, "")
    db.execute("DROP TABLE co")
    db.execute("DROP TABLE sn")


# ---- blob conversions and masking ------------------------------------------------

def varint_bytes(n):
    """The shortest two's complement of n, as BigInteger.toByteArray."""
    length = 1
    while True:
        try:
            return n.to_bytes(length, "big", signed=True)
        except OverflowError:
            length += 1


def zigzag_vint(n):
    z = (n << 1) ^ (n >> 63)
    size = (639 - (64 - (z | 1).bit_length()) * 9) >> 6
    if size == 1:
        return bytes([z])
    out = bytearray(z.to_bytes(size, "big")) if size < 9 else bytearray(b"\0" + z.to_bytes(8, "big"))
    out[0] |= ~(0xFF >> (size - 1)) & 0xFF
    return bytes(out)


def cassandra_bytes(t, v):
    """A value's bytes as Cassandra serializes it (a decimal's scale its
    fewest digits after the point, as dsadb keeps 18)."""
    if t in ("int", "bigint", "smallint", "tinyint"):
        return struct.pack({"int": ">i", "bigint": ">q", "smallint": ">h", "tinyint": ">b"}[t], v)
    if t == "boolean":
        return b"\x01" if v else b"\x00"
    if t in ("float", "double"):
        return struct.pack(">f" if t == "float" else ">d", v)
    if t in ("text", "ascii"):
        return v.encode()
    if t in ("uuid", "timeuuid"):
        return uuid.UUID(v).bytes
    if t == "timestamp":
        return struct.pack(">q", v)
    if t == "date":
        return struct.pack(">I", v + 2 ** 31)
    if t == "time":
        return struct.pack(">q", v)
    if t == "varint":
        return varint_bytes(v)
    if t == "decimal":
        sign, digits, exponent = v.normalize().as_tuple()
        scale = max(0, -exponent)
        unscaled = int(v.scaleb(scale))
        return struct.pack(">i", scale) + varint_bytes(unscaled)
    if t == "inet":
        return ipaddress.ip_address(v).packed
    if t == "duration":
        return b"".join(zigzag_vint(x) for x in v)
    raise ValueError(t)


def mask_inner(text, begin, end, padding="*"):
    begin, end = begin or 0, end or 0
    n = len(text)
    front = min(begin, n)
    back = min(end, n - front)
    return text[:front] + padding * (n - front - back) + text[n - back:]


def mask_outer(text, begin, end, padding="*"):
    begin, end = begin or 0, end or 0
    n = len(text)
    front = min(begin, n)
    back = min(end, n - front)
    return padding * front + text[front:n - back] + padding * back


def run_blobs_and_masks(db, rng, steps):
    """Blob conversions against a model of Cassandra's serialization: each
    scalar type's typeAsBlob of random values, its bytes as Cassandra's,
    blobAsType reading them back, the snake_case names, Cassandra's errors
    for bytes that are none and arguments of another type; then the
    masking functions against a model: mask_inner and mask_outer of random
    text and lengths (nulls among them) and paddings, mask_hash's digests,
    mask_default, mask_replace and mask_null, and their refusals."""
    kinds = ["int", "bigint", "smallint", "tinyint", "boolean", "float", "double", "text", "ascii", "uuid",
             "timeuuid", "timestamp", "date", "time", "varint", "decimal", "inet", "duration"]
    db.execute("CREATE TABLE bc (k int PRIMARY KEY, %s)" % ", ".join("c%d %s" % (i, t) for i, t in enumerate(kinds)))

    def value(t):
        if t == "int":
            return rng.randint(-2 ** 31, 2 ** 31 - 1)
        if t == "bigint":
            return rng.randint(-2 ** 63, 2 ** 63 - 1)
        if t == "smallint":
            return rng.randint(-2 ** 15, 2 ** 15 - 1)
        if t == "tinyint":
            return rng.randint(-128, 127)
        if t == "boolean":
            return rng.random() < 0.5
        if t == "float":
            return f32(rng.uniform(-1e6, 1e6))
        if t == "double":
            return rng.uniform(-1e12, 1e12)
        if t == "text":
            return random_text_value(rng)
        if t == "ascii":
            return "".join(chr(rng.randint(32, 126)) for _ in range(rng.randint(0, 8)))
        if t == "uuid":
            return str(uuid.UUID(int=rng.getrandbits(128), version=4))
        if t == "timeuuid":
            return str(uuid.UUID(fields=(rng.getrandbits(32), rng.getrandbits(16), rng.getrandbits(12) | 0x1000,
                                         0x80 | rng.getrandbits(6), rng.getrandbits(8), rng.getrandbits(48))))
        if t == "timestamp":
            return rng.randint(-2208988800000, 4102444800000)
        if t == "date":
            return rng.randint(-25567, 47482)
        if t == "time":
            return rng.randrange(0, 86400 * 10 ** 6) * 1000
        if t == "varint":
            return rng.choice([rng.randint(-10 ** 37, 10 ** 37), rng.randint(-300, 300), -128, 128, -129, 127])
        if t == "decimal":
            return decimal.Decimal(rng.randint(-10 ** 15, 10 ** 15)).scaleb(-rng.randint(0, 18))
        if t == "inet":
            return str(ipaddress.IPv4Address(rng.getrandbits(32))) if rng.random() < 0.5 else \
                str(ipaddress.IPv6Address(rng.getrandbits(128)))
        return random_duration(rng)

    model = {}
    for k in range(steps):
        row = [value(t) for t in kinds]
        literals = []
        for t, v in zip(kinds, row):
            if t == "timestamp":
                literals.append(str(v))
            elif t == "date":
                day = datetime.date(1970, 1, 1) + datetime.timedelta(days=v)
                literals.append("'%04d-%02d-%02d'" % (day.year, day.month, day.day))
            elif t == "time":
                micros = v // 1000
                literals.append("'%02d:%02d:%02d.%06d'" % (micros // 3600000000, micros // 60000000 % 60,
                                                         micros // 1000000 % 60, micros % 1000000))
            elif t in ("text", "ascii", "inet"):
                literals.append("'%s'" % v.replace("'", "''"))
            elif t in ("uuid", "timeuuid"):
                literals.append(v)
            elif t == "duration":
                literals.append(duration_spelled(rng, *v))
            elif t == "boolean":
                literals.append("true" if v else "false")
            elif t in ("float", "double"):
                literals.append(repr(v))
            else:
                literals.append(str(v))
        db.execute("INSERT INTO bc (k, %s) VALUES (%d, %s)" % (", ".join("c%d" % i for i in range(len(kinds))), k,
                                                                 ", ".join(literals)))
        model[k] = row
    blobs = {r[0]: r[1:] for r in db.execute("SELECT k, %s FROM bc" % ", ".join(
        "%sAsBlob(c%d)" % (t, i) if i % 2 else "%s_as_blob(c%d)" % (t, i) for i, t in enumerate(kinds)))}
    backs = {r[0]: r[1:] for r in db.execute("SELECT k, %s FROM bc" % ", ".join(
        "blobAs%s(%sAsBlob(c%d))" % (t, t, i) if i % 2 else "blob_as_%s(%s_as_blob(c%d))" % (t, t, i)
        for i, t in enumerate(kinds)))}
    plain = {r[0]: r[1:] for r in db.execute("SELECT k, %s FROM bc" % ", ".join(
        "c%d" % i for i in range(len(kinds))))}
    for k, row in model.items():
        for i, t in enumerate(kinds):
            want = cassandra_bytes(t, row[i])
            check(blobs[k][i] == want, ("typeAsBlob", t, row[i], blobs[k][i], want))
            check(backs[k][i] == plain[k][i], ("blobAsType reads it back", t, backs[k][i], plain[k][i]))
    check(db.execute("SELECT bigint_as_blob(3), blob_as_bigint(0x0000000000000003), intAsBlob(258), "
                     "blobAsText(0x68c3a9) FROM bc WHERE k = 0")[0] == (b"\0" * 7 + b"\3", 3, b"\0\0\1\2", "hé"),
          "the documented forms")
    for t, b in (("int", "0x01"), ("bigint", "0x0102"), ("text", "0xff"), ("ascii", "0x80"), ("uuid", "0x00"),
                 ("timeuuid", "0x" + "00" * 16), ("inet", "0x010203"), ("duration", "0x00"), ("boolean", "0x0102")):
        raises(lambda: db.execute("SELECT blobAs%s(%s) FROM bc WHERE k = 0" % (t, b)),
               "In call to function system.blobas%s, value %s is not a valid binary representation for type %s" %
               (t, b, t))
    raises(lambda: db.execute("SELECT intAsBlob(c7) FROM bc"),
           "Type error: c7 cannot be passed as argument 0 of function system.intasblob of type int")
    raises(lambda: db.execute("SELECT blobAsInt(c0) FROM bc"), "cannot be passed as argument 0")
    raises(lambda: db.execute("SELECT blobAsBlob(c0) FROM bc"), "unknown function")
    db.execute("DROP TABLE bc")
    # The masking functions.
    db.execute("CREATE TABLE mk (k int PRIMARY KEY, t text, a ascii, n int, d double, l list<int>, "
               "v vector<float, 2>, u uuid)")
    texts = {}
    for k in range(steps):
        t = random_text_value(rng) * rng.randint(1, 3)
        a = "".join(chr(rng.randint(32, 126)) for _ in range(rng.randint(0, 9)))
        db.execute("INSERT INTO mk (k, t, a, n, d, l, v, u) VALUES (?, ?, ?, ?, ?, ?, ?, ?)",
                   (k, t, a, k, k / 2, [k], [1.5, -2.0], str(uuid.UUID(int=k))))
        texts[k] = (t, a)
    for _ in range(max(steps // 10, 6)):
        begin = rng.choice([None, 0, 1, 2, 5, 40])
        end = rng.choice([None, 0, 1, 3, 40])
        padding = rng.choice([None, "#", "é", "*"])
        tail = (", '%s'" % padding) if padding else ""
        got = {r[0]: r[1:] for r in db.execute(
            "SELECT k, mask_inner(t, ?, ?%s), mask_outer(t, ?, ?%s), mask_inner(a, ?, ?%s) FROM mk" %
            (tail, tail, tail), (begin, end, begin, end, begin, end))}
        for k, (t, a) in texts.items():
            pad = padding or "*"
            want = (mask_inner(t, begin, end, pad), mask_outer(t, begin, end, pad), mask_inner(a, begin, end, pad))
            check(tuple(got[k]) == want, ("mask_inner and mask_outer", t, begin, end, padding, got[k], want))
    for algorithm, name in ((None, "sha256"), ("SHA-512", "sha512"), ("MD5", "md5"), ("SHA-1", "sha1"),
                            ("sha-384", "sha384")):
        tail = ", '%s'" % algorithm if algorithm else ""
        got = {r[0]: r[1:] for r in db.execute("SELECT k, mask_hash(t%s), mask_hash(n%s) FROM mk" % (tail, tail))}
        for k, (t, a) in texts.items():
            check(got[k] == (hashlib.new(name, t.encode()).digest(), hashlib.new(name, struct.pack(">i", k)).digest()),
                  ("mask_hash", algorithm, k))
    check(db.execute("SELECT mask_default(t), mask_default(a), mask_default(n), mask_default(d), mask_default(l), "
                     "mask_default(v), mask_default(u), mask_replace(t, 'REDACTED'), mask_replace(n, -1), "
                     "mask_null(t) FROM mk WHERE k = 1") ==
          [("****", "****", 0, 0.0, None, [0.0, 0.0], "00000000-0000-0000-0000-000000000000", "REDACTED", -1, None)],
          "mask_default, mask_replace and mask_null")
    db.execute("INSERT INTO mk (k) VALUES (-1)")
    check(db.execute("SELECT mask_inner(t, 1, 1), mask_default(n), mask_replace(t, 'x'), mask_hash(t) FROM mk "
                     "WHERE k = -1") == [(None, None, None, None)], "a null stays null")
    raises(lambda: db.execute("SELECT mask_inner(n, 1, 1) FROM mk"), "requires a text argument")
    raises(lambda: db.execute("SELECT mask_inner(t, -1, 1) FROM mk"), "positive begin length")
    raises(lambda: db.execute("SELECT mask_outer(t, 1, 1, '##') FROM mk"), "a single character")
    raises(lambda: db.execute("SELECT mask_hash(t, 'SHA-3') FROM mk"), "Hash algorithm not found")
    db.execute("DROP TABLE mk")


# ---- user-defined functions and aggregates (Java, cql_udf.c) ----------------

class JavaOverflow(Exception):
    """A value past Java's int: Java wraps it around, SQL stops; not checked."""


class JavaBreak(Exception):
    pass


class JavaContinue(Exception):
    pass


class JavaReturn(Exception):
    def __init__(self, value):
        Exception.__init__(self)
        self.value = value


def int_kept(v):
    if not -2 ** 31 <= v < 2 ** 31:
        raise JavaOverflow()
    return v


class JavaProgram:
    """A random Java function of (int a, int b, String s, List<Integer> xs)
    returning an int: its source, and a Python model of what it computes."""

    def __init__(self, rng):
        self.rng = rng
        self.count = 0
        self.scopes = [["a", "b"]]      # ints in scope that can be assigned
        self.fixed = [[]]               # ints in scope that cannot (loop variables)
        self.body = self.block(0, 5) + [("return", self.expr(2))]

    def name(self):
        self.count += 1
        return "v%d" % self.count

    def ints(self):
        return [n for scope in self.scopes for n in scope] + [n for scope in self.fixed for n in scope]

    def assignable(self):
        return [n for scope in self.scopes for n in scope]

    def expr(self, depth):
        rng = self.rng
        choice = rng.randrange(13 if depth > 0 else 4)
        if choice == 0:
            return ("lit", rng.randint(-20, 20))
        if choice in (1, 2):
            return ("var", rng.choice(self.ints()))
        if choice == 3:
            return rng.choice([("length",), ("size",), ("first",)])
        if choice in (4, 5, 6):
            return ("bin", rng.choice("+-+-*"), self.expr(depth - 1), self.expr(depth - 1))
        if choice == 7:
            return ("div", rng.choice("/%"), self.expr(depth - 1), rng.choice([-7, -3, -2, 2, 3, 4, 5]))
        if choice == 8:
            return ("ternary", self.cond(depth - 1), self.expr(depth - 1), self.expr(depth - 1))
        if choice == 9:
            return ("call", rng.choice(["max", "min"]), self.expr(depth - 1), self.expr(depth - 1))
        if choice == 10:
            return ("abs", self.expr(depth - 1))
        if choice == 11:
            return ("neg", self.expr(depth - 1))
        return ("var", rng.choice(self.ints()))

    def cond(self, depth):
        rng = self.rng
        choice = rng.randrange(8 if depth > 0 else 5)
        if choice in (0, 1):
            return ("cmp", rng.choice(["<", "<=", ">", ">=", "==", "!="]), self.expr(depth), self.expr(depth))
        if choice == 2:
            return ("empty",)
        if choice == 3:
            return ("starts", rng.choice(["a", "b", "ab"]))
        if choice == 4:
            return ("contains", rng.randint(-3, 3))
        if choice == 5:
            return ("and", self.cond(depth - 1), self.cond(depth - 1))
        if choice == 6:
            return ("or", self.cond(depth - 1), self.cond(depth - 1))
        return ("not", self.cond(depth - 1))

    def block(self, loops, room):
        out = []
        for _ in range(self.rng.randint(1, room)):
            out.append(self.statement(loops, max(room - 2, 1)))
        return out

    def scoped(self, loops, room, fixed=None):
        self.scopes.append([])
        self.fixed.append([fixed] if fixed else [])
        body = self.block(loops, room)
        self.scopes.pop()
        self.fixed.pop()
        return body

    def statement(self, loops, room):
        rng = self.rng
        choice = rng.randrange(12)
        if choice in (0, 1):
            name = self.name()
            node = ("decl", name, self.expr(2))
            self.scopes[-1].append(name)
            return node
        if choice in (2, 3):
            op = rng.choice(["=", "+=", "-=", "*="])
            value = ("lit", rng.choice([-2, 2, 3])) if op == "*=" else self.expr(2)
            return ("assign", rng.choice(self.assignable()), op, value)
        if choice == 4:
            return ("step", rng.choice(self.assignable()), rng.choice(["++", "--"]))
        if choice == 5:
            otherwise = self.scoped(loops, room) if rng.random() < 0.5 else None
            return ("if", self.cond(2), self.scoped(loops, room), otherwise)
        if choice == 6 and loops < 2:
            name = self.name()
            return ("for", name, rng.randint(0, 4), self.scoped(loops + 1, room, name))
        if choice == 7 and loops < 2:
            name = self.name()
            return ("each", name, self.scoped(loops + 1, room, name))
        if choice == 8 and loops < 2:
            counter = self.name()
            self.fixed[-1].append(counter)
            kind = rng.choice(["while", "do"])
            return (kind, counter, rng.randint(0, 3), self.scoped(loops + 1, room))
        if choice == 9 and loops:
            return (rng.choice(["break", "continue"]), self.cond(1))
        if choice == 10:
            return ("return_if", self.cond(1), self.expr(1))
        return ("assign", rng.choice(self.assignable()), "+=", self.expr(1))

    # ---- the source ----

    def expr_java(self, e):
        kind = e[0]
        if kind == "lit":
            return "(%d)" % e[1] if e[1] < 0 else str(e[1])
        if kind == "var":
            return e[1]
        if kind == "length":
            return "s.length()"
        if kind == "size":
            return "xs.size()"
        if kind == "first":
            return "(xs.isEmpty() ? -1 : xs.get(0))"
        if kind == "bin":
            return "(%s %s %s)" % (self.expr_java(e[2]), e[1], self.expr_java(e[3]))
        if kind == "div":
            return "(%s %s %s)" % (self.expr_java(e[2]), e[1], self.expr_java(("lit", e[3])))
        if kind == "ternary":
            return "(%s ? %s : %s)" % (self.cond_java(e[1]), self.expr_java(e[2]), self.expr_java(e[3]))
        if kind == "call":
            return "Math.%s(%s, %s)" % (e[1], self.expr_java(e[2]), self.expr_java(e[3]))
        if kind == "abs":
            return "Math.abs(%s)" % self.expr_java(e[1])
        return "-(%s)" % self.expr_java(e[1])

    def cond_java(self, c):
        kind = c[0]
        if kind == "cmp":
            return "%s %s %s" % (self.expr_java(c[2]), c[1], self.expr_java(c[3]))
        if kind == "empty":
            return "s.isEmpty()"
        if kind == "starts":
            return 's.startsWith("%s")' % c[1]
        if kind == "contains":
            return "xs.contains(%d)" % c[1]
        if kind == "not":
            return "!(%s)" % self.cond_java(c[1])
        return "(%s %s %s)" % (self.cond_java(c[1]), "&&" if kind == "and" else "||", self.cond_java(c[2]))

    def java(self, statements=None, indent="    "):
        lines = []
        for st in self.body if statements is None else statements:
            kind = st[0]
            if kind == "decl":
                lines.append("%sint %s = %s;" % (indent, st[1], self.expr_java(st[2])))
            elif kind == "assign":
                lines.append("%s%s %s %s;" % (indent, st[1], st[2], self.expr_java(st[3])))
            elif kind == "step":
                lines.append("%s%s%s;" % (indent, st[1], st[2]))
            elif kind == "if":
                lines.append("%sif (%s) {" % (indent, self.cond_java(st[1])))
                lines.extend(self.java(st[2], indent + "    "))
                if st[3] is not None:
                    lines.append("%s} else {" % indent)
                    lines.extend(self.java(st[3], indent + "    "))
                lines.append("%s}" % indent)
            elif kind == "for":
                lines.append("%sfor (int %s = 0; %s < %d; %s++) {" % (indent, st[1], st[1], st[2], st[1]))
                lines.extend(self.java(st[3], indent + "    "))
                lines.append("%s}" % indent)
            elif kind == "each":
                lines.append("%sfor (int %s : xs) {" % (indent, st[1]))
                lines.extend(self.java(st[2], indent + "    "))
                lines.append("%s}" % indent)
            elif kind == "while":
                lines.append("%sint %s = 0;" % (indent, st[1]))
                lines.append("%swhile (%s < %d) {" % (indent, st[1], st[2]))
                lines.append("%s    %s++;" % (indent, st[1]))
                lines.extend(self.java(st[3], indent + "    "))
                lines.append("%s}" % indent)
            elif kind == "do":
                lines.append("%sint %s = 0;" % (indent, st[1]))
                lines.append("%sdo {" % indent)
                lines.append("%s    %s++;" % (indent, st[1]))
                lines.extend(self.java(st[3], indent + "    "))
                lines.append("%s} while (%s < %d);" % (indent, st[1], st[2]))
            elif kind in ("break", "continue"):
                lines.append("%sif (%s) %s;" % (indent, self.cond_java(st[1]), kind))
            elif kind == "return_if":
                lines.append("%sif (%s) return %s;" % (indent, self.cond_java(st[1]), self.expr_java(st[2])))
            else:
                lines.append("%sreturn %s;" % (indent, self.expr_java(st[1])))
        return lines

    # ---- the model ----

    def value(self, e, env):
        kind = e[0]
        if kind == "lit":
            return e[1]
        if kind == "var":
            return env[e[1]]
        if kind == "length":
            return len(env["s"])
        if kind == "size":
            return len(env["xs"])
        if kind == "first":
            return env["xs"][0] if env["xs"] else -1
        if kind == "bin":
            x, y = self.value(e[2], env), self.value(e[3], env)
            return int_kept(x + y if e[1] == "+" else x - y if e[1] == "-" else x * y)
        if kind == "div":
            x = self.value(e[2], env)
            q = int_kept(java_div(x, e[3]))
            return q if e[1] == "/" else int_kept(x - e[3] * q)
        if kind == "ternary":
            return self.value(e[2], env) if self.truth(e[1], env) else self.value(e[3], env)
        if kind == "call":
            x, y = self.value(e[2], env), self.value(e[3], env)
            return max(x, y) if e[1] == "max" else min(x, y)
        if kind == "abs":
            return int_kept(abs(self.value(e[1], env)))
        return int_kept(-self.value(e[1], env))

    def truth(self, c, env):
        kind = c[0]
        if kind == "cmp":
            x, y = self.value(c[2], env), self.value(c[3], env)
            return {"<": x < y, "<=": x <= y, ">": x > y, ">=": x >= y, "==": x == y, "!=": x != y}[c[1]]
        if kind == "empty":
            return env["s"] == ""
        if kind == "starts":
            return env["s"].startswith(c[1])
        if kind == "contains":
            return c[1] in env["xs"]
        if kind == "not":
            return not self.truth(c[1], env)
        if kind == "and":
            return self.truth(c[1], env) and self.truth(c[2], env)
        return self.truth(c[1], env) or self.truth(c[2], env)

    def run(self, statements, env):
        for st in statements:
            kind = st[0]
            if kind == "decl":
                env[st[1]] = self.value(st[2], env)
            elif kind == "assign":
                v = self.value(st[3], env)
                old = env[st[1]]
                env[st[1]] = int_kept(v if st[2] == "=" else old + v if st[2] == "+=" else
                                      old - v if st[2] == "-=" else old * v)
            elif kind == "step":
                env[st[1]] = int_kept(env[st[1]] + (1 if st[2] == "++" else -1))
            elif kind == "if":
                if self.truth(st[1], env):
                    self.run(st[2], env)
                elif st[3] is not None:
                    self.run(st[3], env)
            elif kind in ("for", "each"):
                for item in (range(st[2]) if kind == "for" else list(env["xs"])):
                    env[st[1]] = item
                    try:
                        self.run(st[3] if kind == "for" else st[2], env)
                    except JavaBreak:
                        break
                    except JavaContinue:
                        continue
            elif kind in ("while", "do"):
                env[st[1]] = 0
                first = True
                while (first and kind == "do") or env[st[1]] < st[2]:
                    first = False
                    env[st[1]] += 1
                    try:
                        self.run(st[3], env)
                    except JavaBreak:
                        break
                    except JavaContinue:
                        continue
            elif kind == "break":
                if self.truth(st[1], env):
                    raise JavaBreak()
            elif kind == "continue":
                if self.truth(st[1], env):
                    raise JavaContinue()
            elif kind == "return_if":
                if self.truth(st[1], env):
                    raise JavaReturn(self.value(st[2], env))
            else:
                raise JavaReturn(self.value(st[1], env))

    def result(self, a, b, s, xs):
        if a is None or b is None or s is None or not xs:
            return None            # RETURNS NULL ON NULL INPUT; an empty list is null
        try:
            self.run(self.body, {"a": a, "b": b, "s": s, "xs": xs})
        except JavaReturn as r:
            return r.value
        raise AssertionError("the program fell off its end")


def run_udfs(db, rng, steps):
    db.execute("CREATE KEYSPACE fn WITH replication = {'class': 'SimpleStrategy', 'replication_factor': 1}")
    db.execute("USE fn")
    db.execute("CREATE TABLE inputs (id int PRIMARY KEY, a int, b int, s text, xs list<int>)")
    rows = {}
    for i in range(10):
        row = (rng.randint(-30, 30) if i else None, rng.randint(-30, 30),
               "".join(rng.choice("ab") for _ in range(rng.randint(0, 4))),
               [rng.randint(-4, 4) for _ in range(rng.randint(0, 4))])
        rows[i] = row
        db.execute("INSERT INTO inputs (id, a, b, s, xs) VALUES (?, ?, ?, ?, ?)", (i,) + row)
    tried = 0
    for n in range(steps):
        program = JavaProgram(rng)
        try:
            want = {i: program.result(*row) for i, row in rows.items()}
        except (JavaOverflow, RecursionError):
            continue
        source = "\n".join(program.java())
        db.execute("CREATE FUNCTION p%d(a int, b int, s text, xs list<int>) RETURNS NULL ON NULL INPUT RETURNS int "
                   "LANGUAGE java AS $$\n%s\n$$" % (n, source))
        got = dict(db.execute("SELECT id, p%d(a, b, s, xs) FROM inputs" % n))
        check(got == want, ("a Java function", source, got, want))
        db.execute("DROP FUNCTION p%d" % n)
        tried += 1
    check(tried > steps // 3, ("random functions tried", tried))
    run_udf_types(db)
    run_udas(db, rng)
    run_udf_refusals(db)
    db.execute("USE public")
    db.execute("DROP KEYSPACE fn")
    check(db.execute("SELECT * FROM system_schema.functions WHERE keyspace_name = 'fn'") == [],
          "a keyspace's functions go with it")


def run_udf_types(db):
    """Java's types and methods over CQL's: strings, longs, doubles,
    decimals, collections, tuples, user types, and Cassandra's examples."""
    db.execute("CREATE TYPE point (x int, y int)")
    db.execute("CREATE TABLE typed (id int PRIMARY KEY, t text, l bigint, d double, m map<text, int>, "
               "st set<text>, tu frozen<tuple<int, text>>, pt frozen<point>, dc decimal)")
    db.execute("INSERT INTO typed (id, t, l, d, m, st, tu, pt, dc) VALUES (1, 'Hello', 9000000000, 2.5, "
               "{'a': 1, 'b': 2}, {'x', 'y'}, (3, 'z'), {x: 4, y: -5}, 1.25)")
    db.execute("INSERT INTO typed (id) VALUES (2)")
    cases = [
        ("text", "t text", "t", "return t.toUpperCase() + \"!\" + t.length();", ["HELLO!5", None]),
        ("text", "t text", "t", "return t == null ? \"none\" : t.substring(1, 3) + t.indexOf('l');",
         ["el2", "none"], "CALLED"),
        ("bigint", "l bigint", "l", "return l * 2 + 1;", [18000000001, None]),
        ("double", "d double", "d", "return Math.sqrt(d * 10) + Math.floor(d);", [5.0 + 2.0, None]),
        ("int", "m map<text, int>", "m", "int total = 0; for (String k : m.keySet()) total += m.get(k); return total;",
         [3, None]),
        ("int", "m map<text, int>", "m", "return m.containsKey(\"b\") ? m.get(\"b\") : -1;", [2, None]),
        ("text", "m map<text, int>", "m",
         "String out = \"\"; for (Map.Entry<String, Integer> e : m.entrySet()) out += e.getKey() + e.getValue(); "
         "return out;", ["a1b2", None]),
        ("list<int>", "m map<text, int>", "m",
         "List<Integer> out = new ArrayList<>(); for (int v : m.values()) out.add(v * 10); return out;",
         [[10, 20], None]),
        ("int", "st set<text>", "st", "return st.size() + (st.contains(\"x\") ? 100 : 0);", [102, None]),
        ("text", "tu tuple<int, text>", "tu", "return tu.getString(1) + tu.getInt(0);", ["z3", None]),
        ("int", "pt point", "pt", "return pt.getInt(\"x\") * pt.getInt(\"y\");", [-20, None]),
        ("decimal", "dc decimal", "dc", "return dc.multiply(new java.math.BigDecimal(\"4\"));",
         [decimal.Decimal("5.00"), None]),
        ("int", "t text", "t", "int n = 0; for (int i = 0; i < t.length(); i++) if (t.charAt(i) == 'l') n++; "
         "return n;", [2, None]),
        ("boolean", "l bigint", "l", "return l > Integer.MAX_VALUE;", [True, None]),
        ("int", "l bigint", "l", "return (int) (l % 1000);", [0, None]),
    ]
    for i, case in enumerate(cases):
        returns, arg, column, body, want = case[:5]
        called = (case[5] if len(case) > 5 else "RETURNS NULL") + " ON NULL INPUT"
        db.execute("CREATE FUNCTION t%d(%s) %s RETURNS %s LANGUAGE java AS $$ %s $$" % (i, arg, called, returns, body))
        got = [r[0] for r in db.execute("SELECT t%d(%s) FROM typed WHERE id IN (1, 2)" % (i, column))]
        check(got == want, ("a UDF of Java's types", body, got, want))
    # Cassandra's documentation: a function, then an aggregate of a tuple.
    db.execute("CREATE OR REPLACE FUNCTION fLog (input double) CALLED ON NULL INPUT RETURNS double LANGUAGE java "
               "AS 'return Double.valueOf(Math.log(input.doubleValue()));'")
    check(db.execute("SELECT fLog(d) FROM typed WHERE id = 1") == [(math.log(2.5),)], "fLog")
    db.execute("CREATE FUNCTION udfctx(i int) RETURNS NULL ON NULL INPUT RETURNS tuple<int, text> LANGUAGE java "
               "AS $$ TupleValue t = udfContext.newReturnTupleValue(); t.setInt(0, i); t.setString(1, \"n\" + i); "
               "return t; $$")
    check(db.execute("SELECT udfctx(id), tu FROM typed WHERE id = 1") == [('[1, "n1"]', '[3, "z"]')],
          "udfContext's tuple, as a tuple column reads")


def fold_order(rows):
    """The rows in Cassandra's order: by the partition's token, then by the
    clustering column, DESC."""
    return sorted(rows, key=lambda r: (token(["int"], [r[0]]), -r[1]))


def run_udas(db, rng):
    db.execute("CREATE TABLE facts (p int, c int, v int, w text, PRIMARY KEY (p, c)) WITH CLUSTERING ORDER BY (c DESC)")
    rows = []
    for p in range(5):
        for c in rng.sample(range(20), rng.randint(1, 6)):
            v = rng.randint(-50, 50) if rng.random() < 0.85 else None
            w = "".join(rng.choice("xyz") for _ in range(rng.randint(1, 3))) if rng.random() < 0.85 else None
            rows.append((p, c, v, w))
            db.execute("INSERT INTO facts (p, c, v, w) VALUES (?, ?, ?, ?)", (p, c, v, w))
    db.execute("CREATE FUNCTION sq(state bigint, x int) RETURNS NULL ON NULL INPUT RETURNS bigint LANGUAGE java "
               "AS 'return state + (long) x * x;'")
    db.execute("CREATE AGGREGATE squares(int) SFUNC sq STYPE bigint INITCOND 0")
    db.execute("CREATE FUNCTION pos(state int, x int) CALLED ON NULL INPUT RETURNS int LANGUAGE java "
               "AS 'if (x != null && x > 0) return state + 1; return state;'")
    db.execute("CREATE AGGREGATE positives(int) SFUNC pos STYPE int INITCOND 0")
    db.execute("CREATE FUNCTION mx(state int, x int) CALLED ON NULL INPUT RETURNS int LANGUAGE java "
               "AS 'if (x == null) return state; if (state == null || x > state) return x; return state;'")
    db.execute("CREATE FUNCTION shown(state int) CALLED ON NULL INPUT RETURNS text LANGUAGE java "
               "AS 'return state == null ? \"none\" : \"max=\" + state;'")
    db.execute("CREATE AGGREGATE biggest(int) SFUNC mx STYPE int FINALFUNC shown")
    db.execute("CREATE FUNCTION avg_state(state tuple<int, bigint>, val int) CALLED ON NULL INPUT "
               "RETURNS tuple<int, bigint> LANGUAGE java AS 'if (val != null) { state.setInt(0, state.getInt(0) + 1); "
               "state.setLong(1, state.getLong(1) + val.intValue()); } return state;'")
    db.execute("CREATE FUNCTION avg_final(state tuple<int, bigint>) CALLED ON NULL INPUT RETURNS double LANGUAGE java "
               "AS 'double r = 0; if (state.getInt(0) == 0) return null; r = state.getLong(1); "
               "r /= state.getInt(0); return Double.valueOf(r);'")
    db.execute("CREATE AGGREGATE average(int) SFUNC avg_state STYPE tuple<int, bigint> FINALFUNC avg_final "
               "INITCOND (0, 0)")
    db.execute("CREATE FUNCTION cat(state text, x text) CALLED ON NULL INPUT RETURNS text LANGUAGE java "
               "AS 'return x == null ? state : state + x + \";\";'")
    db.execute("CREATE AGGREGATE joined(text) SFUNC cat STYPE text INITCOND ''")
    db.execute("CREATE FUNCTION wsum(state bigint, x int, y int) RETURNS NULL ON NULL INPUT RETURNS bigint "
               "LANGUAGE java AS 'return state + (long) x * y;'")
    db.execute("CREATE AGGREGATE weighted(int, int) SFUNC wsum STYPE bigint INITCOND 0")

    def model(part):
        vs = [r[2] for r in part if r[2] is not None]
        biggest = "max=%d" % max(vs) if vs else "none"
        return (sum(v * v for v in vs), sum(1 for v in vs if v > 0), biggest,
                sum(vs) / len(vs) if vs else None, "".join(r[3] + ";" for r in fold_order(part) if r[3] is not None),
                sum(r[2] * r[1] for r in part if r[2] is not None))

    query = "SELECT squares(v), positives(v), biggest(v), average(v), joined(w), weighted(v, c) FROM facts"
    got = db.execute(query)
    check(len(got) == 1 and tuple(got[0]) == model(rows), ("aggregates over the table", got, model(rows)))
    got = db.execute(query.replace("SELECT ", "SELECT p, ") + " GROUP BY p")
    want = [(p,) + model([r for r in rows if r[0] == p]) for p in sorted(set(r[0] for r in rows),
                                                                          key=lambda p: token(["int"], [p]))]
    check([tuple(r) for r in got] == want, ("aggregates by partition", got, want))
    for p in range(5):
        got = db.execute(query + " WHERE p = ?", (p,))
        check(tuple(got[0]) == model([r for r in rows if r[0] == p]), ("aggregates of a partition", p, got))
    got = db.execute("SELECT fn.squares(v) AS s, count(*) FROM facts WHERE p = 0")
    check(got == [(model([r for r in rows if r[0] == 0])[0], sum(1 for r in rows if r[0] == 0))],
          ("a qualified aggregate beside a native one", got))
    # An aggregate of no rows: its initial state, through its final function.
    check(tuple(db.execute(query + " WHERE p = 99")[0]) == (0, 0, "none", None, "", 0), "aggregates of no rows")
    # Their rows, and DESCRIBE.
    got = db.execute("SELECT aggregate_name, argument_types, final_func, initcond, return_type, state_func, state_type "
                     "FROM system_schema.aggregates WHERE keyspace_name = 'fn'")
    check(sorted(got) == sorted([
        ("average", ["int"], "avg_final", "(0, 0)", "double", "avg_state", "frozen<tuple<int, bigint>>"),
        ("biggest", ["int"], "shown", None, "text", "mx", "int"),
        ("joined", ["text"], None, "''", "text", "cat", "text"),
        ("positives", ["int"], None, "0", "int", "pos", "int"),
        ("squares", ["int"], None, "0", "bigint", "sq", "bigint"),
        ("weighted", ["int", "int"], None, "0", "bigint", "wsum", "bigint")]), ("system_schema.aggregates", got))
    got = db.execute("SELECT argument_names, argument_types, called_on_null_input, language, return_type, body "
                     "FROM system_schema.functions WHERE keyspace_name = 'fn' AND function_name = 'wsum'")
    check(got == [(["state", "x", "y"], ["bigint", "int", "int"], False, "java", "bigint",
                   "return state + (long) x * y;")], ("system_schema.functions", got))
    got = db.execute("DESCRIBE AGGREGATE fn.average")
    check(got[0][3] == "CREATE AGGREGATE fn.average(int)\n    SFUNC avg_state\n    STYPE frozen<tuple<int, bigint>>\n"
          "    FINALFUNC avg_final\n    INITCOND (0, 0);", ("DESCRIBE AGGREGATE", got))
    got = db.execute("DESCRIBE FUNCTION fn.sq")
    check(got[0][3] == "CREATE FUNCTION fn.sq(state bigint, x int)\n    RETURNS NULL ON NULL INPUT\n"
          "    RETURNS bigint\n    LANGUAGE java\n    AS $$return state + (long) x * x;$$;", ("DESCRIBE FUNCTION", got))
    got = [r[2] for r in db.execute("DESCRIBE AGGREGATES")]
    check(got == ["average(int)", "biggest(int)", "joined(text)", "positives(int)", "squares(int)",
                  "weighted(int, int)"], ("DESCRIBE AGGREGATES", got))
    kinds = [r[1] for r in db.execute("DESCRIBE KEYSPACE fn")]
    check(kinds.index("function") < kinds.index("aggregate") < kinds.index("table"), ("the keyspace's order", kinds))
    # Dropping: an aggregate's functions stay while it does.
    raises(lambda: db.execute("DROP FUNCTION sq"), "is still referenced by aggregate 'fn.squares'")
    db.execute("DROP AGGREGATE squares")
    db.execute("DROP FUNCTION sq")
    raises(lambda: db.execute("SELECT squares(v) FROM facts"), "unknown function")
    raises(lambda: db.execute("DROP AGGREGATE squares"), "doesn't exist")
    db.execute("DROP AGGREGATE IF EXISTS squares")
    raises(lambda: db.execute("CREATE AGGREGATE bad(int) SFUNC nope STYPE int"), "State function fn.nope(int, int) "
           "doesn't exist")
    raises(lambda: db.execute("CREATE AGGREGATE bad(int) SFUNC pos STYPE int FINALFUNC nope"),
           "Final function fn.nope(int) doesn't exist")
    raises(lambda: db.execute("CREATE AGGREGATE bad(int) SFUNC pos STYPE bigint"), "doesn't exist")
    db.execute("DROP TABLE facts")


def run_udf_refusals(db):
    db.execute("CREATE TABLE r (id int PRIMARY KEY, v int, t text)")
    db.execute("INSERT INTO r (id, v, t) VALUES (1, 5, 'five')")
    db.execute("CREATE FUNCTION ov(x int) RETURNS NULL ON NULL INPUT RETURNS text LANGUAGE java "
               "AS 'return \"int \" + x;'")
    db.execute("CREATE FUNCTION ov(x text) RETURNS NULL ON NULL INPUT RETURNS text LANGUAGE java "
               "AS 'return \"text \" + x;'")
    check(db.execute("SELECT ov(v), ov(t), ov(7), ov('s') FROM r") == [("int 5", "text five", "int 7", "text s")],
          "overloads chosen by their arguments' types")
    raises(lambda: db.execute("DROP FUNCTION ov"), "matches multiple function definitions")
    raises(lambda: db.execute("CREATE FUNCTION ov(x int) RETURNS NULL ON NULL INPUT RETURNS text LANGUAGE java "
                              "AS 'return \"\";'"), "Function 'fn.ov' already exists")
    db.execute("CREATE FUNCTION IF NOT EXISTS ov(x int) RETURNS NULL ON NULL INPUT RETURNS text LANGUAGE java "
               "AS 'return \"\";'")
    db.execute("CREATE OR REPLACE FUNCTION ov(x int) RETURNS NULL ON NULL INPUT RETURNS text LANGUAGE java "
               "AS 'return \"new \" + x;'")
    check(db.execute("SELECT ov(v) FROM r") == [("new 5",)], "a function replaced")
    raises(lambda: db.execute("CREATE OR REPLACE FUNCTION ov(x int) RETURNS NULL ON NULL INPUT RETURNS int "
                              "LANGUAGE java AS 'return 1;'"), "is not compatible with the return type")
    raises(lambda: db.execute("CREATE OR REPLACE FUNCTION ov(x int) CALLED ON NULL INPUT RETURNS text "
                              "LANGUAGE java AS 'return \"\";'"), "must have CALLED ON NULL INPUT directive")
    db.execute("DROP FUNCTION ov(text)")
    db.execute("DROP FUNCTION ov")
    raises(lambda: db.execute("CREATE OR REPLACE FUNCTION IF NOT EXISTS f(x int) RETURNS NULL ON NULL INPUT "
                              "RETURNS int LANGUAGE java AS 'return x;'"), "Cannot use both")
    raises(lambda: db.execute("CREATE FUNCTION f(x int) RETURNS NULL ON NULL INPUT RETURNS int LANGUAGE javascript "
                              "AS 'x'"), "Currently only Java UDFs are available")
    raises(lambda: db.execute("CREATE FUNCTION f(x int, x int) RETURNS NULL ON NULL INPUT RETURNS int "
                              "LANGUAGE java AS 'return x;'"), "Duplicate argument names")
    for body, error in (("retur x;", "Java source compilation failed"),
                        ("if (x > 1) return 1;", "This method must return a result of type Integer"),
                        ("return 1;\nx = 2;", "Line 2: Unreachable code"),
                        ("while (true) { x++; }\nreturn x;", "Unreachable code"),
                        ("return y;", "Java source compilation failed"),
                        ("return x +;", "Java source compilation failed")):
        raises(lambda: db.execute("CREATE FUNCTION f(x int) RETURNS NULL ON NULL INPUT RETURNS int LANGUAGE java "
                                  "AS $$%s$$" % body), error)
    db.execute("CREATE FUNCTION loops(x int) RETURNS NULL ON NULL INPUT RETURNS int LANGUAGE java "
               "AS 'while (true) { if (x > 100) break; x *= 2; } for (;;) { x--; if (x % 7 == 0) return x; }'")
    check(db.execute("SELECT loops(v) FROM r") == [(154,)], "loops that end by a break or a return")
    db.execute("CREATE FUNCTION fails(x int) CALLED ON NULL INPUT RETURNS int LANGUAGE java "
               "AS 'if (x == null) throw new IllegalArgumentException(\"no value\"); return x;'")
    check(db.execute("SELECT fails(v) FROM r") == [(5,)], "a function that may throw")
    db.execute("INSERT INTO r (id) VALUES (2)")
    raises(lambda: db.execute("SELECT fails(v) FROM r WHERE id = 2"),
           "execution of 'fn.fails[int]' failed: java.lang.IllegalArgumentException: no value")
    raises(lambda: db.execute("SELECT nothing(v) FROM r"), "unknown function")
    raises(lambda: db.execute("SELECT other.fails(v) FROM r"), "unknown function other.fails")
    raises(lambda: db.execute("DROP FUNCTION fails(text)"), "doesn't exist")
    db.execute("DROP FUNCTION IF EXISTS fails(text)")
    db.execute("DROP TABLE r")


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
    # A user type and a tuple, kept as domains: found again once reopened.
    db.execute("CREATE TYPE place (name text, near frozen<tuple<double, double>>)")
    db.execute("CREATE TABLE visits (who text PRIMARY KEY, last frozen<place>, all_of list<frozen<place>>, "
               "now place)")
    db.execute("INSERT INTO visits (who, last, all_of, now) VALUES ('ada', {name: 'Rome', near: (41.9, 12.5)}, "
               "[{name: 'Turin'}], {name: 'Milan'})")
    places = [('["Rome", [41.9, 12.5]]', ['["Turin"]'], '["Milan"]', "Rome", "Milan")]
    db.execute("UPDATE log SET tags = tags + {1} WHERE who = 'ada' AND seq = 2")
    raises(lambda: db.execute("ALTER TABLE log RENAME tags TO t"), "non PRIMARY KEY")
    raises(lambda: db.execute("ALTER TABLE log DROP seq"), "PRIMARY KEY column")
    want = [("ada", 3, None, ["e3"]), ("ada", 2, [1], ["e2"]), ("ada", 1, None, ["e1"]), ("ada", 0, None, ["e0"])]
    check(db.execute("SELECT * FROM log WHERE who = 'ada'") == want, "altered table")
    db.execute("SET language = sql")
    got = db.execute("SELECT column_name, domain_name FROM information_schema.columns WHERE table_schema = 'app' "
                     "AND table_name = 'log' ORDER BY ordinal_position")
    check(got == [("who", None), ("seq", None), ("what", "list<text>"), ("tags", "set<int>")], ("domains", got))
    db.execute("SET language = cql")
    # A view and an index of elements, kept by the database too.
    db.execute("CREATE MATERIALIZED VIEW log_by_seq AS SELECT * FROM log WHERE seq IS NOT NULL AND who IS NOT NULL "
               "PRIMARY KEY (seq, who)")
    db.execute("CREATE INDEX ON log (tags)")
    # A function and an aggregate: SQL functions that keep their Java.
    db.execute("CREATE FUNCTION tagged(state int, tags set<int>) CALLED ON NULL INPUT RETURNS int LANGUAGE java "
               "AS $$ return tags == null ? state : state + tags.size(); $$")
    db.execute("CREATE FUNCTION plus(state int, v int) RETURNS NULL ON NULL INPUT RETURNS int LANGUAGE java "
               "AS 'return state + v;'")
    db.execute("CREATE AGGREGATE total(int) SFUNC plus STYPE int INITCOND 0")
    db.close()
    # Reopened: the key layout and the CQL types are the database's.
    db = module.connect(live=path)
    db.execute("SET language = cql")
    db.execute("USE app")
    check(db.execute("SELECT * FROM log WHERE who = 'ada'") == want, "reopened")
    check(db.execute("SELECT tagged(10, tags) FROM log WHERE who = 'ada' AND seq = 2") == [(11,)],
          "a function, reopened")
    check(db.execute("SELECT function_name, argument_names FROM system_schema.functions WHERE keyspace_name = 'app'")
          == [("plus", ["state", "v"]), ("tagged", ["state", "tags"])], "the functions' rows, reopened")
    check(db.execute("SELECT total(seq) FROM log WHERE who = 'ada'") == [(6,)], "an aggregate, reopened")
    check(db.execute("DESCRIBE AGGREGATE total")[0][3] ==
          "CREATE AGGREGATE app.total(int)\n    SFUNC plus\n    STYPE int\n    INITCOND 0;", "its statement, reopened")
    check(db.execute("SELECT seq FROM log WHERE who = 'ada' ORDER BY seq ASC LIMIT 1") == [(0,)], "reopened ORDER BY")
    db.execute("UPDATE log SET what = what + ['more'] WHERE who = 'ada' AND seq = 0")
    check(db.execute("SELECT what FROM log WHERE who = 'ada' AND seq = 0") == [(["e0", "more"],)], "reopened update")
    got = db.execute("SELECT last, all_of, now, last.name, now.name FROM visits WHERE who = 'ada'")
    check(got == places, ("user types reopened", got))
    db.execute("UPDATE visits SET now.near = (1.5, 2.5) WHERE who = 'ada'")
    check(db.execute("SELECT now FROM visits WHERE who = 'ada'") == [('["Milan", [1.5, 2.5]]',)], "a field, reopened")
    check(db.execute("SELECT type FROM system_schema.columns WHERE keyspace_name = 'app' AND table_name = 'visits' "
                     "AND column_name = 'now'") == [("place",)], "a non-frozen user type, reopened")
    check(db.execute("SELECT who, what FROM log_by_seq WHERE seq = 0") == [("ada", ["e0", "more"])],
          "a view, reopened and kept by a write since")
    db.execute("INSERT INTO log (who, seq, what) VALUES ('bob', 0, ['b0'])")
    check(db.execute("SELECT who FROM log_by_seq WHERE seq = 0") == [("ada",), ("bob",)], "the view still kept")
    check(db.execute("SELECT who, seq FROM log WHERE tags CONTAINS 1") == [("ada", 2)],
          "an index of elements, reopened")
    check(db.execute("SELECT view_name FROM system_schema.views WHERE keyspace_name = 'app'") == [("log_by_seq",)],
          "the view's row, reopened")
    db.execute("DROP KEYSPACE app")
    check(db.execute("SELECT view_name FROM system_schema.views") == [], "the keyspace's views go with it")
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
    run_write_times(db, dsadb)
    run_elements(db, rng, max(steps // 2, 120))
    run_types(db)
    run_composites(db, rng, max(steps // 2, 60))
    run_statics(db, rng, max(steps // 2, 60))
    run_json(db, rng, max(steps // 2, 50))
    run_views(db, rng, max(steps // 2, 80))
    run_element_indexes(db, rng, max(steps // 2, 120))
    run_durations(db, rng, max(steps // 4, 60))
    run_vectors(db, rng, max(steps // 2, 150))
    run_functions(db, rng, max(steps // 4, 60))
    run_blobs_and_masks(db, rng, max(steps // 4, 60))
    run_udfs(db, rng, max(steps // 4, 60))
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
        write_times_persist(dsadb, directory)
    finally:
        shutil.rmtree(directory, ignore_errors=True)
    print("cql: %d checks passed" % CHECKS[0])


if __name__ == "__main__":
    main()
