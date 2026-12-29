"""Text search on paged tables through lexeme postings (paged-secondary.md).

A text index's tsvectors are posted once for each lexeme in an indexed
snapshot and in a live store's base; a search reads the rows of a cover of
its query (lexemes one of which every match holds) merged with the live
tail's changes, and the WHERE decides. Random documents and queries
(single lexemes, AND, OR, phrases, negation, prefixes, empty and NULL
queries, parameters and literals) are compared with a resident copy; the
plan, and the rows and pages a selective search reads, against a scan's;
inserts, updates and deletes in the tail, reopening, compaction and the
integrity check; a snapshot without lexeme postings, and a reader with
paged_secondary off, which scan. A COUNT of one lexeme's rows counts its
postings when the column's keys are exact, reading one row: checked with
two lexemes of one hash (mpmbhjf and wiyrptm), stored together (the keys
are not exact: the rows are read) and one stored alone (the other counts
none), past the writer's budget, and with changes in a live tail.
"""
import importlib.util
import os
import random
import subprocess
import sys
import tempfile

EXE, MODULE = sys.argv[1:3]
spec = importlib.util.spec_from_file_location("dsadb", MODULE)
dsadb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dsadb)

ON = ("--set", "paged_secondary=on", "--set", "paged_secondary_types=on")
PLAN = "PAGED B+ TREE USING TEXT POSTINGS"
WORDS = ["w%d" % k for k in range(300)]
WEIGHTS = [1.0 / (k + 1) for k in range(300)]
TABLE = ["CREATE TABLE docs (id INTEGER PRIMARY KEY, body TEXT, n INTEGER)",
         "CREATE INDEX docs_fts ON docs USING GIN (to_tsvector('simple', body))"]
SEARCH = "SELECT id FROM docs WHERE to_tsvector('simple', body) @@ to_tsquery('simple', ?)"
checks = 0


def check(got, want, context):
    global checks
    if got != want:
        raise AssertionError((context, got if not isinstance(got, list) else got[:8],
                              want if not isinstance(want, list) else want[:8]))
    checks += 1


def doc(rng):
    words = rng.choices(WORDS, WEIGHTS, k=rng.randint(3, 20))
    if rng.random() < 0.02:
        words.append("rare%d" % rng.randrange(5))
    return " ".join(words)


def query(rng):
    """A tsquery: rare and common lexemes under AND, OR, phrases, NOT and
    prefixes."""
    def word():
        return rng.choice(["rare%d" % rng.randrange(6), WORDS[rng.randrange(300)], WORDS[rng.randrange(8)]])
    shape = rng.randrange(9)
    a, b, c = word(), word(), word()
    return [a, "%s & %s" % (a, b), "%s | %s" % (a, b), "%s <-> %s" % (a, b), "!%s" % a,
            "%s & !%s" % (a, b), "%s:*" % a[:2], "(%s | %s) & %s" % (a, b, c), "%s & (%s | !%s)" % (a, b, c)][shape]


def rows(db, q):
    return sorted(db.execute(SEARCH, (q,)))


def profile(db, q, note=""):
    """The plan, rows decoded and pages read of one search (a note makes
    it a statement of its own, planned anew)."""
    p = db.execute("EXPLAIN ANALYZE " + SEARCH + note, (q,))[0]
    return p[0], int(p[5]), int(p[4])


def snapshot(folder, rng):
    data = [(i, doc(rng), i % 7) for i in range(1, 6001)]
    resident = dsadb.connect(memory_limit=1 << 28)
    resident.execute("SET paged_secondary = on")
    resident.execute("SET paged_secondary_types = on")
    for sql in TABLE:
        resident.execute(sql)
    resident.executemany("INSERT INTO docs VALUES (?, ?, ?)", data)
    path = os.path.join(folder, "docs.dsix")
    resident.save_indexed(path)
    resident.execute("SET paged_text_postings = off")
    keyed = os.path.join(folder, "keyed.dsix")
    resident.save_indexed(keyed)
    resident.execute("SET paged_text_postings = on")
    resident.execute("SET paged_secondary = entries")
    entries = os.path.join(folder, "entries.dsix")
    resident.save_indexed(entries)
    resident.execute("SET paged_secondary = on")
    resident.execute("SET paged_secondary_types = off")
    plain = os.path.join(folder, "untyped.dsix")
    resident.save_indexed(plain)
    reader = dsadb.connect(snapshot=path, memory_limit=1 << 28)
    reader.execute("SET paged_secondary = on")
    check(PLAN in reader.execute("EXPLAIN " + SEARCH, ("rare1",))[0][0], True, "the plan")
    for _ in range(150):
        q = query(rng)
        check(rows(reader, q), rows(resident, q), ("the snapshot", q))
    # The query in the statement, a plain one, an empty one and NULL.
    for sql in ("SELECT id FROM docs WHERE to_tsvector('simple', body) @@ to_tsquery('simple', 'rare2 & w1')",
                "SELECT id FROM docs WHERE to_tsvector('simple', body) @@ plainto_tsquery('simple', 'w3 rare3')",
                "SELECT id FROM docs WHERE to_tsvector('simple', body) @@ to_tsquery('simple', '')",
                "SELECT id FROM docs WHERE to_tsvector('simple', body) @@ to_tsquery('simple', NULL)",
                "SELECT id, n FROM docs WHERE n = 3 AND to_tsvector('simple', body) @@ to_tsquery('simple', 'w7')",
                "SELECT count(*) FROM docs WHERE to_tsvector('simple', body) @@ to_tsquery('simple', 'rare0 | rare4')"):
        check(sorted(reader.execute(sql)), sorted(resident.execute(sql)), sql)
    # A selective search reads its rows, not the table's.
    plan, decoded, pages = profile(reader, "rare1")
    reader.execute("SET paged_secondary = off")
    scan, all_rows, all_pages = profile(reader, "rare1", " -- scanned")
    reader.execute("SET paged_secondary = on")
    check(PLAN in plan and "PAGE SCAN" in scan, True, ("the plans", plan, scan))
    check(decoded <= len(rows(resident, "rare1")) and all_rows >= len(data), True, ("rows decoded", decoded, all_rows))
    check(pages * 10 < all_pages, True, ("pages read", pages, all_pages))
    # A common lexeme's cover is most rows: the pages are read instead.
    check(rows(reader, "w0"), rows(resident, "w0"), "a common lexeme")
    check(profile(reader, "w0")[1] >= len(data), True, "a common lexeme scans")
    reader.integrity_check()
    reader.close()
    # A key's postings in a stripe are a list: under half the room of an
    # entry each (paged_secondary = entries, version 22), which reads the
    # same rows.
    check(os.path.getsize(path) * 2 < os.path.getsize(entries), True,
          ("lists take less room", os.path.getsize(path), os.path.getsize(entries)))
    with open(path, "rb") as f:
        head = f.read(8)
    if head[:4] == b"DSIX":  # not sealed (make test-encrypted)
        check(head[4:8], (54).to_bytes(4, "little"), "the image of lexeme posting lists")
    with open(entries, "rb") as f:
        head = f.read(8)
    if head[:4] == b"DSIX":
        check(head[4:8], (22).to_bytes(4, "little"), "the image of lexeme posting entries")
    listed = dsadb.connect(snapshot=entries, memory_limit=1 << 28)
    listed.execute("SET paged_secondary = on")
    for _ in range(40):
        q = query(rng)
        check(rows(listed, q), rows(resident, q), ("the entries' image", q))
    listed.integrity_check()
    listed.close()
    # With paged_text_postings off, or without typed postings, there are
    # no lexeme postings: a scan (version 38 with lists, typed postings).
    with open(keyed, "rb") as f:
        head = f.read(8)
    if head[:4] == b"DSIX":  # not sealed (make test-encrypted)
        check(head[4:8], (38).to_bytes(4, "little"), "the image without lexeme postings")
    for image in (keyed, plain):
        untyped = dsadb.connect(snapshot=image, memory_limit=1 << 28)
        untyped.execute("SET paged_secondary = on")
        check(PLAN in untyped.execute("EXPLAIN " + SEARCH, ("rare1",))[0][0], False, ("no lexeme postings", image))
        check(rows(untyped, "rare1 | w9"), rows(resident, "rare1 | w9"), ("without lexeme postings", image))
        untyped.integrity_check()
        untyped.close()
    resident.close()


COUNT = "SELECT count(*) FROM docs WHERE to_tsvector('simple', body) @@ to_tsquery('simple', ?)"


def counted(db, q):
    """A count and the rows it read."""
    p = db.execute("EXPLAIN ANALYZE " + COUNT, (q,))[0]
    return db.execute(COUNT, (q,))[0][0], int(p[5])


def counts(folder, rng):
    data = [(i, doc(rng), i % 7) for i in range(1, 4001)]
    cases = (("together", lambda i: " mpmbhjf" if i % 50 == 0 else " wiyrptm" if i % 70 == 0 else ""),
             ("alone", lambda i: " mpmbhjf" if i % 50 == 0 else ""))
    for name, extra in cases:
        resident = dsadb.connect(memory_limit=1 << 28)
        resident.execute("SET paged_secondary = on")
        for sql in TABLE:
            resident.execute(sql)
        resident.executemany("INSERT INTO docs VALUES (?, ?, ?)", [(i, b + extra(i), n) for i, b, n in data])
        path = os.path.join(folder, name + ".dsix")
        resident.save_indexed(path)
        reader = dsadb.connect(snapshot=path, memory_limit=1 << 28)
        reader.execute("SET paged_secondary = on")
        for q in ("w0", "w1", "w299", "rare3", "nosuch", "mpmbhjf", "wiyrptm", "w2 & w3", "w4:*", "", "!w5"):
            want = resident.execute(COUNT, (q,))[0][0]
            got, read = counted(reader, q)
            check(got, want, (name, q))
            if name == "alone" and q and q.isalnum():
                # Exact keys: the postings counted, one row read at most.
                check(read <= 1, True, (name, q, "rows read for a count", read))
            elif name == "together" and q in ("mpmbhjf", "wiyrptm"):
                # Two lexemes of one key: no key of the column is exact.
                check(read >= want, True, (name, q, "the rows read, the keys shared", read))
        # The statement's other shapes read rows as before.
        for sql in (COUNT.replace("count(*)", "count(*), max(n)"), COUNT + " AND n = 3",
                    COUNT.replace("count(*)", "count(n)")):
            check(reader.execute(sql, ("w7",)), resident.execute(sql, ("w7",)), (name, sql))
        reader.integrity_check()
        reader.close()
        resident.close()
    # Past the writer's budget for the values it keeps, the keys are not
    # exact: the counts read their rows.
    resident = dsadb.connect(memory_limit=1 << 24)
    resident.execute("SET paged_secondary = on")
    for sql in TABLE:
        resident.execute(sql)
    resident.executemany("INSERT INTO docs VALUES (?, ?, ?)",
                         [(i, " ".join("u%dx%d" % (i, k) for k in range(10)) + " w%d" % (i % 9), 0)
                          for i in range(1, 6001)])
    path = os.path.join(folder, "budget.dsix")
    resident.save_indexed(path)
    reader = dsadb.connect(snapshot=path, memory_limit=1 << 28)
    reader.execute("SET paged_secondary = on")
    got, read = counted(reader, "w3")
    check(got, resident.execute(COUNT, ("w3",))[0][0], "past the budget")
    check(read >= got, True, ("past the budget, the rows read", read))
    reader.close()
    resident.close()
    # A live store's tail: counted by reading rows, the changes merged.
    store = os.path.join(folder, "counted")
    with dsadb.connect(live=store) as db:
        db.execute("SET paged_secondary = on")
        for sql in TABLE:
            db.execute(sql)
        db.executemany("INSERT INTO docs VALUES (?, ?, ?)", data[:2000])
        db.vacuum_indexed()
    with dsadb.connect(live=store) as db:
        db.execute("UPDATE docs SET body = 'w0 w1 tail' WHERE id <= 30")
        db.execute("DELETE FROM docs WHERE id BETWEEN 31 AND 60")
        want = [db.execute(COUNT, (q,))[0][0] for q in ("w0", "tail", "w5")]
    with dsadb.connect(live=store, reader=True) as db:
        db.execute("SELECT set_config('paged_secondary', 'on', false)")
        check([db.execute(COUNT, (q,))[0][0] for q in ("w0", "tail", "w5")], want, "counts over a tail")


def cli(*args, sql="SELECT 1"):
    p = subprocess.run([EXE, *args, "-e", sql], capture_output=True, text=True, stdin=subprocess.DEVNULL)
    assert p.returncode == 0, (args, p.stderr[-500:])
    return p


def live(folder, rng):
    store = os.path.join(folder, "live")
    data = [(i, doc(rng), i % 7) for i in range(1, 3001)]
    with dsadb.connect(live=store) as db:
        db.execute("SET paged_secondary = on")
        db.execute("SET paged_secondary_types = on")
        for sql in TABLE:
            db.execute(sql)
        db.executemany("INSERT INTO docs VALUES (?, ?, ?)", data)
        db.execute("VACUUM (INDEXED)")
    model = dsadb.connect()
    for sql in TABLE:
        model.execute(sql)
    model.executemany("INSERT INTO docs VALUES (?, ?, ?)", data)

    def compare(context):
        with dsadb.connect(live=store, reader=True) as reader:
            reader.execute("SELECT set_config('paged_secondary', 'on', false)")
            check(PLAN in reader.execute("EXPLAIN " + SEARCH, ("rare1",))[0][0], True, (context, "the plan"))
            for q in ["tailword", "tailword & w1", "rare1 | tailword", "edited", "edited <-> w2", "!edited"] + \
                     [query(rng) for _ in range(25)]:
                check(rows(reader, q), rows(model, q), (context, q))

    for batch in range(5):
        # Changes in the log after the base: the reader's tail.
        with dsadb.connect(live=store) as db:
            for step in range(25):
                k = rng.randint(1, 3300)
                kind = step % 3
                if kind == 0:
                    sql, args = ("INSERT INTO docs VALUES (?, ?, ?) ON CONFLICT DO NOTHING",
                                 (3000 + batch * 25 + step, doc(rng) + " tailword", step))
                elif kind == 1:
                    sql, args = "UPDATE docs SET body = ? WHERE id = ?", ("edited " + doc(rng), k)
                else:
                    sql, args = "DELETE FROM docs WHERE id = ?", (k,)
                db.execute(sql, args)
                model.execute(sql, args)
        compare(("batch", batch))
    cli("--database", store, "--paged", "--set", "paged_secondary=on", "--integrity-check")
    # Compaction makes a new base with the changes posted in it.
    cli("--database", store, *ON, "--vacuum-indexed")
    compare("compacted")
    cli("--database", store, "--paged", "--set", "paged_secondary=on", "--integrity-check")
    model.close()


with tempfile.TemporaryDirectory() as work:
    rng = random.Random(int(sys.argv[3]) if len(sys.argv) > 3 else 11)
    snapshot(work, rng)
    counts(work, rng)
    live(work, rng)
print("paged text search: %d checks passed" % checks)
