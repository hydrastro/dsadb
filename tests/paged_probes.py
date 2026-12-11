#!/usr/bin/env python3
"""Paged snapshot readers of 0.90.0 against resident copies of the same data.

* Correlated subqueries over a paged table use an automatic index over a
  resident copy of the columns they read; when the copy does not fit the
  memory limit they scan pages as before.
* Primary-key join probes and IN lists read decoded blocks from the block
  cache; ORDER BY the key under a row limit stops early on tables whose
  keys ascend.

Random queries run on a paged reader (generous and tight memory limits)
and on the same snapshot loaded into memory; results must be equal.

Usage: paged_probes.py DSADB_MODULE.so
"""
import importlib.util
import os
import random
import sys
import tempfile

QUERIES = 300


def load_module(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def build(dsadb, path, rng, layout):
    """layout: keys ascending, shuffled within each 256-row block (blocks
    stay ordered but are unsorted inside), or shuffled throughout."""
    db = dsadb.connect(memory_limit=64 << 20)
    db.execute("CREATE TABLE a (id INTEGER PRIMARY KEY, g INTEGER, v INTEGER, s VARCHAR(8))")
    db.execute("CREATE TABLE b (id INTEGER PRIMARY KEY, aid INTEGER, w INTEGER, t VARCHAR(8))")
    db.execute("CREATE TABLE c (k INTEGER PRIMARY KEY, label VARCHAR(8))")
    # Odd keys are missing, so probes also miss inside blocks.
    ids = list(range(2, 4002, 2))
    if layout == "blocks":
        ids = [k for chunk in range(0, len(ids), 256)
               for k in rng.sample(ids[chunk:chunk + 256], len(ids[chunk:chunk + 256]))]
    elif layout == "shuffled":
        rng.shuffle(ids)
    db.executemany("INSERT INTO a VALUES (?, ?, ?, ?)",
                   [(i, rng.choice([None] + list(range(40))), rng.randrange(1000), "s%d" % (i % 37)) for i in ids])
    bids = list(range(1, 2501))
    if layout == "shuffled":
        rng.shuffle(bids)
    db.executemany("INSERT INTO b VALUES (?, ?, ?, ?)",
                   [(i, rng.choice([None] + list(range(-5, 4200))), rng.randrange(50), "t%d" % (i % 11))
                    for i in bids])
    db.executemany("INSERT INTO c VALUES (?, ?)", [(k, "l%d" % k) for k in range(0, 60, 2)])
    db.save(path)
    db.close()


def query(rng):
    n = rng.randrange(0, 4100)
    g = rng.randrange(40)
    # Shapes that scan b once per outer row when b's copy does not fit
    # the tight limit carry True: the tight reader skips them.
    shapes = [
        ("SELECT COUNT(*) FROM a WHERE g = ? AND NOT EXISTS (SELECT 1 FROM b WHERE b.aid = a.id)", (g,), True),
        ("SELECT COUNT(*) FROM a WHERE g = ? AND id < ? AND NOT EXISTS (SELECT 1 FROM b WHERE b.aid = a.id)",
         (g, rng.randrange(50, 400)), False),
        ("SELECT COUNT(*) FROM a WHERE EXISTS (SELECT 1 FROM b WHERE b.aid = a.id AND b.w < ?)",
         (rng.randrange(50),), True),
        ("SELECT a.id, (SELECT COUNT(*) FROM b WHERE b.aid = a.id) FROM a WHERE a.id BETWEEN ? AND ? ORDER BY 1",
         (n, n + rng.randrange(40)), False),
        ("SELECT a.id, (SELECT MAX(w) FROM b WHERE b.aid = a.id AND b.t <> 't3') FROM a WHERE a.g = ? ORDER BY 1",
         (g,), True),
        ("SELECT COUNT(*) FROM b WHERE b.w > (SELECT COUNT(*) FROM a WHERE a.g = b.w)", (), True),
        ("SELECT COUNT(*) FROM a WHERE a.v IN (SELECT b.w FROM b WHERE b.aid = a.id)", (), True),
        ("SELECT a.id, c.label FROM a JOIN c ON c.k = a.g WHERE a.id < ? ORDER BY 1", (n // 10,), False),
        ("SELECT SUM(a.v) FROM a WHERE a.id IN (?, ?, ?, ?, ?, ?, ?, ?)",
         tuple(rng.randrange(-5, 4100) for _ in range(8)), False),
        ("SELECT b.id, a.v FROM b JOIN a ON a.id = b.aid WHERE b.id BETWEEN ? AND ? ORDER BY 1",
         (n, n + rng.randrange(60)), False),
        ("SELECT id, v FROM a WHERE id > ? ORDER BY id LIMIT ?", (n, rng.randrange(0, 30)), False),
        ("SELECT id FROM a WHERE id < ? AND v %% 2 = 0 ORDER BY id DESC LIMIT ?", (n, rng.randrange(1, 20)), False),
        ("SELECT id, s FROM a ORDER BY id LIMIT ? OFFSET ?", (rng.randrange(0, 15), rng.randrange(0, 40)), False),
        ("SELECT COUNT(*) FROM b x WHERE NOT EXISTS (SELECT 1 FROM b y WHERE y.aid = x.w * 60)", (), True),
    ]
    sql, params, heavy = rng.choice(shapes)
    return sql.replace("%%", "%"), params, heavy


def main():
    dsadb = load_module(sys.argv[1])
    rng = random.Random(9000)
    compared = 0
    with tempfile.TemporaryDirectory() as folder:
        for layout in ("ascending", "blocks", "shuffled"):
            path = os.path.join(folder, "%s.snap" % layout)
            build(dsadb, path, rng, layout)
            resident = dsadb.connect(load=path, memory_limit=64 << 20)
            paged = dsadb.connect(snapshot=path, memory_limit=64 << 20)
            tight = dsadb.connect(snapshot=path, memory_limit=300_000)
            for i in range(QUERIES):
                sql, params, heavy = query(rng)
                want = resident.execute(sql, params)
                for db, name in ((paged, "paged"), (tight, "tight")):
                    if heavy and name == "tight":
                        continue
                    try:
                        got = db.execute(sql, params)
                    except dsadb.Error as error:
                        if name == "tight" and error.status == "LIMIT":
                            continue
                        raise
                    if got != want:
                        raise AssertionError("%s differs: %s %r\n  got  %s\n  want %s" % (
                            name, sql, params, got[:8], want[:8]))
                    compared += 1
            plan = paged.execute("EXPLAIN SELECT COUNT(*) FROM a WHERE NOT EXISTS "
                                 "(SELECT 1 FROM b WHERE b.aid = a.id)")[0][0]
            if "SEARCH USING AUTOMATIC INDEX" not in plan:
                raise AssertionError(plan)
            for db in (resident, paged, tight):
                db.close()
    print("paged readers: %d queries compared with resident copies" % compared)


if __name__ == "__main__":
    main()
