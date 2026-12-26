"""HNSW indexes (CREATE INDEX ... USING hnsw (column opclass)): ORDER BY a
vector distance LIMIT n takes its rows from the graph and ranks them by
the exact distance. Each answer is checked against a Python model: the
rows are real ones in exact distance order, meet the WHERE, and number
min(n, the rows that qualify); recall against the exact answer stays
high through inserts, updates, deletes, rollbacks, VACUUM and TRUNCATE;
NULL vectors, vectors the graph cannot hold and a row policy keep the
full read's answer; the operator class survives dumps and snapshots, and
snapshots and compactions keep the graph itself (hnsw_keep_graphs), rows
written since its last search included, answering as before; and graphs
whose nodes keep their vectors in eight bits (hnsw_quantization = int8)
answer the same way, through changes and a snapshot. Under a filter the
statistics price the graph against reading the rows: a filter that keeps
1% reads them (exactly), one that keeps 95% takes the graph over an
index on its column, and the answers are the model's."""
import importlib.util
import math
import os
import random
import sys
import tempfile

spec = importlib.util.spec_from_file_location('dsadb', sys.argv[1])
dsadb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dsadb)
checks = 0
D = 8


def check(got, want, label):
    global checks
    if got != want:
        raise AssertionError((label, got, want))
    checks += 1


def l2(a, b):
    return math.sqrt(sum((x - y) ** 2 for x, y in zip(a, b)))


def cosine(a, b):
    na = math.sqrt(sum(x * x for x in a))
    nb = math.sqrt(sum(x * x for x in b))
    if not na or not nb:
        return None
    return 1.0 - sum(x * y for x, y in zip(a, b)) / (na * nb)


def neg_ip(a, b):
    return -sum(x * y for x, y in zip(a, b))


def l1(a, b):
    return sum(abs(x - y) for x, y in zip(a, b))


METRICS = {'l2': ('<->', l2), 'cosine': ('<=>', cosine), 'ip': ('<#>', neg_ip), 'l1': ('<+>', l1)}


def vec(rng):
    return [round(rng.uniform(-10, 10), 3) for _ in range(D)]


class Model:
    def __init__(self):
        self.rows = {}

    def answer(self, metric, q, k, where=lambda r: True):
        f = METRICS[metric][1]
        ranked = sorted((f(r['v'], q), i) for i, r in self.rows.items() if r['v'] is not None and where(r))
        return ranked[:k]


def query(db, metric, q, k, where='', nulls=''):
    op = METRICS[metric][0]
    sql = "SELECT id, embedding %s ? AS d FROM items %s ORDER BY embedding %s ? %s LIMIT %d" % (
        op, ('WHERE ' + where) if where else '', op, nulls, k)
    return db.execute(sql, (q, q))


def verify(db, model, metric, q, k, where='', pred=lambda r: True, label=''):
    """Real rows, exact distances in order, the WHERE met, the count full;
    the share of the exact answer found."""
    got = query(db, metric, q, k, where, 'NULLS LAST')
    f = METRICS[metric][1]
    want = model.answer(metric, q, k, pred)
    check(len(got), len(want), ('count', label, metric, where))
    last = None
    for rid, d in got:
        r = model.rows.get(rid)
        check(r is not None and pred(r), True, ('real row meeting WHERE', label, rid))
        exact = f(r['v'], q)
        check(abs(d - exact) <= 1e-9 * max(1.0, abs(exact)), True, ('exact distance', label, rid, d, exact))
        if last is not None:
            check(d >= last - 1e-12, True, ('ordered', label))
        last = d
    found = set(rid for rid, _ in got)
    # Ties at the cut may differ: count a row found when its distance is
    # within the exact answer's.
    cut = want[-1][0] if want else None
    hits = sum(1 for rid in found if cut is not None and f(model.rows[rid]['v'], q) <= cut + 1e-12)
    return hits, len(want)


def plan(db, metric, where=''):
    op = METRICS[metric][0]
    return db.execute("EXPLAIN SELECT id FROM items %s ORDER BY embedding %s ? LIMIT 5" % (
        ('WHERE ' + where) if where else '', op), ([0.0] * D,))[0][0]


def load(db, model, rng, n, metric, nulls=0):
    db.execute("CREATE TABLE items (id INTEGER PRIMARY KEY, cat INTEGER, note TEXT, embedding VECTOR(%d))" % D)
    db.execute("BEGIN")
    for i in range(1, n + 1):
        v = None if i <= nulls else vec(rng)
        db.execute("INSERT INTO items VALUES (?, ?, ?, ?)", (i, i % 7, 'n%d' % i, v))
        model.rows[i] = {'id': i, 'cat': i % 7, 'v': v}
    db.execute("COMMIT")
    db.execute("CREATE INDEX items_v ON items USING hnsw (embedding vector_%s_ops)" % metric)


def recall_round(db, model, rng, metric, label, rounds=40, k=10, floor=0.9):
    hits = total = 0
    for _ in range(rounds):
        q = vec(rng)
        h, t = verify(db, model, metric, q, k, label=label)
        hits += h
        total += t
    check(total == 0 or hits / float(total) >= floor, True, ('recall', label, metric, hits, total))


def basics(metric, seed):
    rng = random.Random(seed)
    model = Model()
    with dsadb.connect(memory_limit=1 << 28) as db:
        load(db, model, rng, 1500, metric)
        check('HNSW CANDIDATES USING INDEX items_v' in plan(db, metric), True, ('plan', metric))
        other = [m for m in METRICS if m != metric][0]
        check('HNSW' in plan(db, other), False, ('another distance reads every row', metric))
        db.execute("SET hnsw_ef_search = 100")
        recall_round(db, model, rng, metric, 'loaded')
        # Filters: the search widens until n rows meet the WHERE.
        for where in ("cat = 3", "cat IN (1, 2) AND id > 400", "id < 30", "note LIKE 'n1%'", "id = 7"):
            allowed = set(r[0] for r in db.execute("SELECT id FROM items WHERE %s" % where))
            for _ in range(8):
                verify(db, model, metric, vec(rng), 10, where, lambda r, a=allowed: r['id'] in a,
                       label='filtered')
        # Changes: inserts, updates of the vector and of other columns,
        # deletes, in transactions, some rolled back.
        next_id = 1501
        for step in range(6):
            db.execute("BEGIN")
            changes = []
            for _ in range(60):
                kind = rng.random()
                ids = list(model.rows)
                if kind < 0.35:
                    v = vec(rng)
                    db.execute("INSERT INTO items VALUES (?, ?, ?, ?)", (next_id, next_id % 7, 'x', v))
                    changes.append(('ins', next_id, {'id': next_id, 'cat': next_id % 7, 'v': v}))
                    next_id += 1
                elif kind < 0.6:
                    rid = rng.choice(ids)
                    v = vec(rng)
                    db.execute("UPDATE items SET embedding = ? WHERE id = ?", (v, rid))
                    changes.append(('upd', rid, v))
                elif kind < 0.75:
                    rid = rng.choice(ids)
                    db.execute("UPDATE items SET note = 'touched' WHERE id = ?", (rid,))
                else:
                    rid = rng.choice(ids)
                    db.execute("DELETE FROM items WHERE id = ?", (rid,))
                    changes.append(('del', rid, None))
                applied = Model()
                applied.rows = dict((i, dict(r)) for i, r in model.rows.items())
                for c in changes:
                    if c[0] == 'ins':
                        applied.rows[c[1]] = dict(c[2])
                    elif c[0] == 'upd' and c[1] in applied.rows:
                        applied.rows[c[1]]['v'] = c[2]
                    elif c[0] == 'del':
                        applied.rows.pop(c[1], None)
                if rng.random() < 0.1:
                    verify(db, applied, metric, vec(rng), 10, label='in transaction')
                model_now = applied
            if step % 3 == 2:
                db.execute("ROLLBACK")
            else:
                db.execute("COMMIT")
                model.rows = model_now.rows
            recall_round(db, model, rng, metric, 'after step %d' % step, rounds=15)
        db.execute("VACUUM")
        recall_round(db, model, rng, metric, 'after vacuum', rounds=15)
        # Exact without the index.
        db.execute("SET vector_index_scans = off")
        q = vec(rng)
        got = query(db, metric, q, 10, '', 'NULLS LAST')
        want = model.answer(metric, q, 10)
        check([r[0] for r in got], [i for _, i in want], ('exact when off', metric))
        db.execute("SET vector_index_scans = on")
        db.execute("TRUNCATE items")
        model.rows.clear()
        check(query(db, metric, vec(rng), 5), [], ('empty after truncate', metric))
        for i in range(1, 200):
            v = vec(rng)
            db.execute("INSERT INTO items VALUES (?, ?, ?, ?)", (i, i % 7, 'y', v))
            model.rows[i] = {'id': i, 'cat': i % 7, 'v': v}
        recall_round(db, model, rng, metric, 'refilled', rounds=10)


def nulls_and_odd_vectors():
    rng = random.Random(11)
    model = Model()
    with dsadb.connect() as db:
        load(db, model, rng, 400, 'l2', nulls=5)
        q = vec(rng)
        # NULLs first, the ascending default: the NULL vectors lead, as a
        # full read gives.
        got = db.execute("SELECT id FROM items ORDER BY embedding <-> ? LIMIT 8", (q,))
        db.execute("SET vector_index_scans = off")
        want = db.execute("SELECT id FROM items ORDER BY embedding <-> ? LIMIT 8", (q,))
        db.execute("SET vector_index_scans = on")
        check(got, want, 'NULL vectors first')
        check(sorted(r[0] for r in got[:5]), [1, 2, 3, 4, 5], 'the NULL ones')
        verify(db, model, 'l2', q, 8, label='NULLS LAST')
        # A vector of another dimension: the full read reports it.
        db.execute("ALTER TABLE items ADD COLUMN other DOUBLE PRECISION ARRAY")
        db.execute("CREATE TABLE loose (id INTEGER PRIMARY KEY, embedding DOUBLE PRECISION ARRAY)")
        db.execute("CREATE INDEX loose_v ON loose USING hnsw (embedding)")
        db.execute("INSERT INTO loose VALUES (1, ARRAY[1.0, 2.0]), (2, ARRAY[2.0, 2.0]), (3, ARRAY[0.0, 1.0])")
        check(db.execute("SELECT id FROM loose ORDER BY embedding <-> ARRAY[1.0, 1.0], id LIMIT 2"),
              [(1,), (3,)], 'small table')
        db.execute("INSERT INTO loose VALUES (4, ARRAY[1.0, 1.0, 1.0])")
        try:
            db.execute("SELECT id FROM loose ORDER BY embedding <-> ARRAY[1.0, 1.0] LIMIT 2")
        except dsadb.Error:
            checks_ok = True
        else:
            checks_ok = False
        check(checks_ok, True, 'another dimension still reported')
        try:
            db.execute("SELECT id FROM items ORDER BY embedding <-> ARRAY[1.0, 2.0] LIMIT 2")
        except dsadb.Error:
            checks_ok = True
        else:
            checks_ok = False
        check(checks_ok, True, 'a query of another dimension reported')
        # Cosine: a zero vector has no direction; the full read ranks it.
        db.execute("CREATE TABLE dirs (id INTEGER PRIMARY KEY, embedding VECTOR(3))")
        db.execute("CREATE INDEX dirs_v ON dirs USING hnsw (embedding vector_cosine_ops)")
        db.execute("INSERT INTO dirs SELECT x, ARRAY[CAST(x AS DOUBLE PRECISION), 1.0, 2.0] "
                   "FROM generate_series(1, 300) AS g(x)")
        db.execute("INSERT INTO dirs VALUES (1000, '[0, 0, 0]')")
        a = db.execute("SELECT id FROM dirs ORDER BY embedding <=> '[1, 1, 1]' NULLS LAST LIMIT 3")
        db.execute("SET vector_index_scans = off")
        b = db.execute("SELECT id FROM dirs ORDER BY embedding <=> '[1, 1, 1]' NULLS LAST LIMIT 3")
        db.execute("SET vector_index_scans = on")
        check(a, b, 'cosine with a zero vector')


def policy():
    rng = random.Random(3)
    with dsadb.connect() as db:
        db.execute("CREATE TABLE items (id INTEGER PRIMARY KEY, owner TEXT, embedding VECTOR(%d))" % D)
        rows = []
        for i in range(1, 1201):
            v = vec(rng)
            rows.append((i, 'bob' if i % 3 == 0 else 'ann', v))
        db.execute("BEGIN")
        db.executemany("INSERT INTO items VALUES (?, ?, ?)", rows)
        db.execute("COMMIT")
        db.execute("CREATE INDEX items_v ON items USING hnsw (embedding)")
        for sql in ("CREATE ROLE reader", "GRANT SELECT ON items TO reader",
                    "ALTER TABLE items ENABLE ROW LEVEL SECURITY",
                    "CREATE POLICY mine ON items USING (owner <> 'bob')"):
            db.execute(sql)
        db.execute("SET SESSION AUTHORIZATION reader")
        for _ in range(20):
            q = vec(rng)
            got = db.execute("SELECT id, owner FROM items ORDER BY embedding <-> ? NULLS LAST LIMIT 10", (q,))
            check(len(got), 10, 'policy count')
            check(all(o != 'bob' for _, o in got), True, 'no row the policy hides')


def persistence():
    rng = random.Random(9)
    with tempfile.TemporaryDirectory() as folder:
        path = os.path.join(folder, 'live')
        with dsadb.connect(live=path) as db:
            db.execute("CREATE TABLE items (id INTEGER PRIMARY KEY, embedding VECTOR(%d))" % D)
            db.execute("CREATE INDEX items_cos ON items USING hnsw (embedding vector_cosine_ops)")
            db.execute("CREATE INDEX items_ip ON items USING hnsw (embedding vector_ip_ops)")
            db.execute("BEGIN")
            db.executemany("INSERT INTO items VALUES (?, ?)", [(i, vec(rng)) for i in range(1, 300)])
            db.execute("COMMIT")
            text = db.dump()
            check('USING hnsw ("embedding" vector_cosine_ops)' in text, True, ('dump', text[-400:]))
        with dsadb.connect(live=path) as db:
            check('items_cos' in db.execute("EXPLAIN SELECT id FROM items ORDER BY embedding <=> ? LIMIT 3",
                                            ([1.0] * D,))[0][0], True, 'cosine after reopen')
            check('items_ip' in db.execute("EXPLAIN SELECT id FROM items ORDER BY embedding <#> ? LIMIT 3",
                                           ([1.0] * D,))[0][0], True, 'inner product after reopen')
            check('HNSW' in db.execute("EXPLAIN SELECT id FROM items ORDER BY embedding <-> ? LIMIT 3",
                                       ([1.0] * D,))[0][0], False, 'L2 has no index after reopen')
            ddl = db.execute("SELECT indexdef FROM pg_indexes WHERE indexname = 'items_cos'")
            check(len(ddl) == 1 and 'vector_cosine_ops' in ddl[0][0], True, ('indexdef', ddl))
        snap = os.path.join(folder, 'items.snap')
        with dsadb.connect() as db:
            db.execute("CREATE TABLE items (id INTEGER PRIMARY KEY, embedding VECTOR(%d))" % D)
            db.execute("CREATE INDEX items_l1 ON items USING hnsw (embedding vector_l1_ops)")
            db.execute("INSERT INTO items VALUES (1, ?)", (vec(rng),))
            db.save(snap)
        with dsadb.connect(load=snap) as db:
            check('items_l1' in db.execute("EXPLAIN SELECT id FROM items ORDER BY embedding <+> ? LIMIT 3",
                                           ([1.0] * D,))[0][0], True, 'L1 after a snapshot')


GRAPH = ("SELECT graph_nodes, graph_live, graph_dead, graph_pending FROM dsadb_indexes "
         "WHERE indexname = 'items_v'")


def answers(db, queries):
    return [query(db, 'l2', q, 10, nulls='NULLS LAST') for q in queries]


def kept_graphs():
    """A snapshot or a compaction keeps the graph: opened, it answers as
    before without being made again, the rows noted since its last
    search folded in (a changed row's old node dead), and with
    hnsw_keep_graphs off it is made at the first search instead."""
    rng = random.Random(17)
    queries = [vec(rng) for _ in range(12)]
    with tempfile.TemporaryDirectory() as folder:
        snap = os.path.join(folder, 'items.snap')
        model = Model()
        with dsadb.connect() as db:
            load(db, model, rng, 900, 'l2', nulls=5)
            db.execute("DELETE FROM items WHERE id % 9 = 0")
            for i in [i for i in model.rows if i % 9 == 0]:
                del model.rows[i]
            before = answers(db, queries)
            nodes, live, dead, pending = db.execute(GRAPH)[0]
            check((pending, live), (0, len([r for r in model.rows.values() if r['v'] is not None])), 'caught up')
            # Rows written after the last search: a new one, a changed one.
            db.execute("INSERT INTO items VALUES (2000, 1, 'new', ?)", (queries[0],))
            db.execute("UPDATE items SET embedding = ? WHERE id = 10", (queries[1],))
            check(db.execute(GRAPH)[0][3] >= 2, True, 'the rows noted')
            db.save(snap)
        with dsadb.connect(load=snap) as db:
            got = db.execute(GRAPH)[0]
            check(got[1], live + 1, ('the new row folded in at load', got))
            check(got[2] >= dead + 1 and got[3] == 0, True, ('the changed row has a new node', got))
            after = answers(db, queries)
            check(after[0][0][0], 2000, 'the new row is found')
            check(after[1][0][0], 10, 'the changed row is found where it went')
            same = sum(1 for a, b in zip(before[2:], after[2:]) if a == b)
            check(same >= len(queries) - 4, True, ('answers as before', same))
        # A live store keeps it through a compaction, not through the log.
        path = os.path.join(folder, 'live')
        with dsadb.connect(live=path) as db:
            load(db, Model(), random.Random(3), 600, 'l2')
            live_before = answers(db, queries)
            check(db.execute(GRAPH)[0][1], 600, 'graph made')
        with dsadb.connect(live=path) as db:
            check(db.execute(GRAPH), [(None,) * 4], 'replayed from the log: no graph until a search')
            check(answers(db, queries), live_before, 'made again from the log')
            db.execute("VACUUM")
        with dsadb.connect(live=path) as db:
            check(db.execute(GRAPH), [(600, 600, 0, 0)], 'a compaction kept it')
            check(answers(db, queries), live_before, 'the kept graph answers as before')
            db.execute("INSERT INTO items VALUES (5000, 0, 'late', ?)", (queries[3],))
        with dsadb.connect(live=path) as db:
            check(db.execute(GRAPH), [(600, 600, 0, 1)], 'a row from the log after it is noted')
            check(answers(db, queries)[3][0][0], 5000, 'and found')
        # Off: no graph written.
        with dsadb.connect() as db:
            load(db, Model(), random.Random(4), 300, 'l2')
            answers(db, queries[:1])
            db.execute("SET hnsw_keep_graphs = off")
            db.save(snap)
        with dsadb.connect(load=snap) as db:
            check(db.execute(GRAPH), [(None,) * 4], 'off keeps none')
            check(len(answers(db, queries[:1])[0]), 10, 'made at the first search')
            check(db.execute(GRAPH)[0][1], 300, 'made')


def quantized():
    """Nodes in eight bits: a different graph, the same exactness, the
    same recall floor."""
    for metric, seed in (('l2', 21), ('cosine', 22), ('ip', 23), ('l1', 24)):
        rng = random.Random(seed)
        model = Model()
        with tempfile.TemporaryDirectory() as folder:
            snap = os.path.join(folder, 'q.snap')
            with dsadb.connect() as db:
                db.execute("SET hnsw_quantization = int8")
                load(db, model, rng, 1200, metric)
                check(db.execute("SELECT graph_quantization FROM dsadb_indexes WHERE indexname = 'items_v'"),
                      [('int8',)], ('quantized', metric))
                db.execute("SET hnsw_ef_search = 80")
                recall_round(db, model, rng, metric, 'int8', rounds=20)
                for i in rng.sample(sorted(model.rows), 200):
                    v = vec(rng)
                    db.execute("UPDATE items SET embedding = ? WHERE id = ?", (v, i))
                    model.rows[i]['v'] = v
                db.execute("DELETE FROM items WHERE id % 5 = 0")
                for i in [i for i in model.rows if i % 5 == 0]:
                    del model.rows[i]
                recall_round(db, model, rng, metric, 'int8 after changes', rounds=20)
                db.save(snap)
                probe = vec(random.Random(seed + 100))
                before = query(db, metric, probe, 10, nulls='NULLS LAST')
            with dsadb.connect(load=snap) as db:
                check(db.execute("SELECT graph_quantization FROM dsadb_indexes WHERE indexname = 'items_v'"),
                      [('int8',)], ('kept quantized', metric))
                db.execute("SET hnsw_ef_search = 80")
                check(query(db, metric, probe, 10, nulls='NULLS LAST'), before,
                      ('a kept int8 graph answers as before', metric))


def budget():
    """A graph that does not fit memory_limit: the full read answers, and
    later queries do not make it again."""
    rng = random.Random(2)
    dims = 256
    with dsadb.connect(memory_limit=9 << 20) as db:
        db.execute("CREATE TABLE items (id INTEGER PRIMARY KEY, embedding VECTOR(%d))" % dims)
        db.execute("CREATE INDEX items_v ON items USING hnsw (embedding)")
        for i in range(1, 3001):
            db.execute("INSERT INTO items VALUES (?, ?)", (i, [rng.uniform(-1, 1) for _ in range(dims)]))
        for _ in range(3):
            q = [rng.uniform(-1, 1) for _ in range(dims)]
            got = db.execute("SELECT id FROM items ORDER BY embedding <-> ? LIMIT 5", (q,))
            db.execute("SET vector_index_scans = off")
            want = db.execute("SELECT id FROM items ORDER BY embedding <-> ? LIMIT 5", (q,))
            db.execute("SET vector_index_scans = on")
            check(got, want, 'over the budget, the full read')


def ivfflat():
    """USING ivfflat gets the same graph: its queries are approximate too."""
    rng = random.Random(6)
    model = Model()
    with dsadb.connect() as db:
        db.execute("CREATE TABLE items (id INTEGER PRIMARY KEY, cat INTEGER, note TEXT, embedding VECTOR(%d))" % D)
        db.execute("CREATE INDEX items_v ON items USING ivfflat (embedding vector_l2_ops) WITH (lists = 10)")
        for i in range(1, 800):
            v = vec(rng)
            db.execute("INSERT INTO items VALUES (?, ?, ?, ?)", (i, i % 7, 'x', v))
            model.rows[i] = {'id': i, 'cat': i % 7, 'v': v}
        check('HNSW CANDIDATES USING INDEX items_v' in plan(db, 'l2'), True, 'ivfflat plan')
        db.execute("SET hnsw_ef_search = 100")
        recall_round(db, model, rng, 'l2', 'ivfflat', rounds=15)


def rebound_filters():
    """EXPLAIN ANALYZE executes the same cached statement for each bind."""
    rng = random.Random(135)
    rows = [(i, i % 100, int(i % 100 == 1), vec(rng)) for i in range(4000)]
    with dsadb.connect(memory_limit=1 << 28) as db:
        db.execute("CREATE TABLE b (id INTEGER PRIMARY KEY, bucket INTEGER, rare INTEGER, v VECTOR(%d))" % D)
        db.executemany("INSERT INTO b VALUES (?,?,?,?)", rows)
        db.execute("CREATE INDEX b_graph ON b USING hnsw (v)")
        db.execute("ANALYZE b")
        q = vec(rng)
        rank = sorted(rows, key=lambda row: l2(q, row[3]))

        def run(where, args, accepts, want_graph, count=10, offset=0):
            sql = "SELECT id FROM b WHERE " + where + " ORDER BY v <-> ? LIMIT ? OFFSET ?"
            params = args + (q, count, offset)
            stats = db.execute("EXPLAIN ANALYZE " + sql, params)[0]
            check(stats[13] == "hnsw index", want_graph, ("bound filter", where, args, stats))
            result = db.execute(sql, params)
            expected = [(row[0],) for row in rank if accepts(row)]
            if not want_graph:
                check(result, expected[offset:offset+count], ("rebound exact", where, args))
            else:
                ids = {key for key, in result}
                check(len(ids), count, "distinct neighbours")
                check([item for item in expected if item[0] in ids], result, "eligible and ranked")

        for indexed in (False, True):
            if indexed:
                db.execute("CREATE INDEX b_rare ON b(rare)")
                db.execute("CREATE INDEX b_bucket ON b(bucket)")
                db.execute("ANALYZE b")
            for value in (1, 0, None, 1, 0):
                run("rare = ?", (value,), lambda r: r[2] == value, value == 0)
            for k, off, graph in ((10, 0, True), (10, 400, False), (400, 0, False), (10, 0, True)):
                run("rare = ?", (0,), lambda r: r[2] == 0, graph, k, off)
        # With an ordered index, switch between dense and gapped lists
        # without retaining either decision or the previous query's keys.
        where = "bucket IN (" + ",".join(["?"] * 96) + ")"
        dense = list(range(95)) + [None]
        holes = list(range(94)) + [97, 97]
        for values, graph in ((dense, False), (holes, True), (dense[::-1], False), ([None] * 96, False)):
            run(where, tuple(values), lambda r: r[1] in values, graph)
        db.execute("SET vector_index_scans = off")
        run("rare = ?", (0,), lambda r: r[2] == 0, False)


def deleted_candidates():
    """Deleted nodes may route searches but must not consume ef_search."""
    for mode in ("none", "int8"):
        rng = random.Random(810)
        with dsadb.connect(memory_limit=1 << 28) as db:
            db.execute("SET hnsw_quantization = " + mode)
            db.execute("CREATE TABLE d (id INT PRIMARY KEY, v VECTOR(%d))" % D)
            rows = [(i, vec(rng)) for i in range(1800)]
            db.executemany("INSERT INTO d VALUES (?,?)", rows)
            db.execute("CREATE INDEX dg ON d USING hnsw(v)")
            sql = "SELECT id FROM d ORDER BY v <-> ? LIMIT 10"
            db.execute(sql, (vec(rng),))
            db.execute("DELETE FROM d WHERE id%3=0")
            for _ in range(30):
                q = vec(rng)
                stats = db.execute("EXPLAIN ANALYZE " + sql, (q,))[0]
                check(stats[13:15], ("hnsw index", 40), ("live candidates", mode, stats))
                result = [key for key, in db.execute(sql, (q,))]
                check(len(set(result)), 10, "full neighbourhood")
                check(all(i % 3 for i in result), True, "only live ids")
                check(sorted(result, key=lambda i: l2(rows[i][1], q)), result, "live ids ordered")


def settings():
    with dsadb.connect() as db:
        check(db.execute("SHOW hnsw_ef_search"), [('40',)], 'ef_search default')
        check(db.execute("SHOW hnsw_m"), [('16',)], 'm default')
        check(db.execute("SHOW hnsw_ef_construction"), [('64',)], 'ef_construction default')
        check(db.execute("SHOW vector_index_scans"), [('on',)], 'scans default')
        check(db.execute("SHOW hnsw_keep_graphs"), [('on',)], 'keep graphs default')
        check(db.execute("SHOW hnsw_quantization"), [('none',)], 'quantization default')
        for bad in ("SET hnsw_ef_search = 0", "SET hnsw_m = 1", "SET hnsw_ef_construction = 1001"):
            try:
                db.execute(bad)
            except dsadb.Error:
                ok = True
            else:
                ok = False
            check(ok, True, ('refused', bad))


for metric, seed in (('l2', 1), ('cosine', 2), ('ip', 4), ('l1', 5)):
    basics(metric, seed)
nulls_and_odd_vectors()
policy()
persistence()
kept_graphs()
quantized()
ivfflat()
budget()
settings()
rebound_filters()
deleted_candidates()


def filtered():
    """The graph under a filter, by the statistics' share of the rows."""
    rng = random.Random(11)
    db = dsadb.connect(memory_limit=1 << 28)
    db.execute("CREATE TABLE f (id INTEGER PRIMARY KEY, c100 INTEGER, c20 INTEGER, v VECTOR(%d), rare INTEGER)" % D)
    rows = [(i, i % 100, i % 20, vec(rng), int(i % 100 == 7)) for i in range(4000)]
    db.executemany("INSERT INTO f VALUES (?, ?, ?, ?, ?)", rows)
    db.execute("CREATE INDEX f_v ON f USING hnsw (v vector_l2_ops)")
    db.execute("ANALYZE f")
    q = vec(rng)
    wide = ",".join(str(i) for i in range(19))
    for where, graph, keep in (("", True, lambda r: True), ("WHERE c100 = 7", False, lambda r: r[1] == 7),
                               ("WHERE c100 < 1", False, lambda r: r[1] == 0),
                               ("WHERE 99 <= c100", False, lambda r: r[1] == 99),
                               ("WHERE c100 BETWEEN 7 AND 7", False, lambda r: r[1] == 7),
                               ("WHERE c100 IN (7, NULL)", False, lambda r: r[1] == 7),
                               ("WHERE rare = 1", False, lambda r: r[4] == 1),
                               ("WHERE rare = 0", True, lambda r: r[4] == 0),
                               ("WHERE c100 < 95", True, lambda r: r[1] < 95),
                               ("WHERE c20 IN (%s)" % wide, True, lambda r: r[2] < 19)):
        sql = "SELECT id FROM f %s ORDER BY v <-> ? LIMIT 10" % where
        shown = db.execute("EXPLAIN " + sql, (q,))[0][0]
        check("HNSW CANDIDATES" in shown, graph, ("the graph under", where, shown))
        if not graph:
            want = [i for _, i in sorted((l2(r[3], q), r[0]) for r in rows if keep(r))[:10]]
            check([r[0] for r in db.execute(sql, (q,))], want, ("the rows read exactly", where))
    db.execute("CREATE INDEX f_c20 ON f (c20)")
    db.execute("CREATE INDEX f_c100 ON f (c100)")
    db.execute("ANALYZE f")
    for where, graph in (("WHERE c100 = 7", False), ("WHERE c100 IN (7, NULL)", False),
                         ("WHERE c100 < 1", False), ("WHERE rare = 1", False),
                         ("WHERE c20 IN (%s)" % wide, False),
                         ("WHERE c20 IN (%s,19)" % ",".join(str(i) for i in range(18)), True)):
        shown = db.execute("EXPLAIN SELECT id FROM f %s ORDER BY v <-> ? LIMIT 10 -- indexed" % where, (q,))[0][0]
        check("HNSW CANDIDATES" in shown, graph, ("the graph over the filter's index", where, shown))
    # These forms of one indexed interval must give the same ordered
    # neighbours, including with a shuffled list, a duplicate or NULL.
    ordered = list(range(95))
    shuffled = ordered + [0, 94, 24, None]
    rng.shuffle(shuffled)
    def sql(values):
        args = ",".join("NULL" if v is None else str(v) for v in values)
        return "SELECT id FROM f WHERE c100 IN (" + args + ") ORDER BY v <-> ? LIMIT 10"
    exact = "SELECT id FROM f WHERE c100 BETWEEN 0 AND 94 ORDER BY v <-> ? LIMIT 10"
    for ids in (ordered, ordered[::-1], shuffled):
        shown = db.execute("EXPLAIN " + sql(ids), (q,))[0][0]
        check("RANGE USING INDEX f_c100" in shown and "HNSW" not in shown, True, ("dense list", shown))
        for _ in range(5):
            q = vec(rng)
            want = sorted((l2(r[3], q), r[0]) for r in rows if r[1] < 95)[:10]
            goal = [(i,) for _, i in want]
            check(db.execute(exact, (q,)), goal, "indexed range exact ids")
            check(db.execute(sql(ids), (q,)), goal, "indexed list exact ids")
            check(db.search_stats["range_used"], True, "interval served by the filter index")
            check(db.search_stats["range_candidates"], 3800, "exact interval candidate count")
    # Duplicates must not conceal a gap. Check rebound parameters too.
    db.execute("SET vector_index_scans = off")
    for args in ((1, 1, 3), (2, 4, 3), (None, 5, 6)):
        want = sorted((l2(r[3], q), r[0]) for r in rows if r[1] in args)[:10]
        goal = [(i,) for _, i in want]
        check(db.execute(sql(args), (q,)), goal, ("literal list", args))
        check(db.execute("SELECT id FROM f WHERE c100 IN (?,?,?) ORDER BY v <-> ? LIMIT 10",
                         args + (q,)), goal, ("bound list", args))
    db.close()


filtered()


def bound_filters():
    """A filter on parameters, weighed by its bound values on each run of
    one prepared statement: the graph for a value most rows pass, the exact
    rank for a rare one, the filter's index for an indexed column's. A
    query vector bound as text gives the neighbours bound numbers give,
    and a TEXT column's vectors, which change from row to row, rank as
    Python ranks them."""
    rng = random.Random(12)
    db = dsadb.connect(memory_limit=1 << 28)
    db.execute("CREATE TABLE b (id INTEGER PRIMARY KEY, c100 INTEGER, rare INTEGER, k INTEGER, v VECTOR(%d), "
               "t TEXT)" % D)

    def text(v):
        return "[" + ",".join(repr(x) for x in v) + "]"

    rows = [(i, i % 100, int(i % 100 == 7), i % 50, vec(rng)) for i in range(4000)]
    db.executemany("INSERT INTO b VALUES (?, ?, ?, ?, ?, ?)", [r + (text(r[4]),) for r in rows])
    db.execute("CREATE INDEX b_v ON b USING hnsw (v vector_l2_ops)")
    db.execute("CREATE INDEX b_k ON b (k)")
    db.execute("ANALYZE b")

    def exact(keep, q, distance=lambda r, q: l2(r[4], q)):
        return [i for _, i in sorted((distance(r, q), r[0]) for r in rows if keep(r))[:10]]

    def ranked(ids, keep, q, context):
        """Ten eligible rows, each once, nearest first."""
        by_id = dict((r[0], r) for r in rows)
        check(len(ids), 10, (context, "ten rows"))
        check(len(set(ids)), 10, (context, "each once"))
        check(all(keep(by_id[i]) for i in ids), True, (context, "every one passes the filter"))
        d = [l2(by_id[i][4], q) for i in ids]
        check(d, sorted(d), (context, "nearest first"))

    cases = (("c100 < ?", lambda x: lambda r: r[1] < x, (1, 95, 10, 1, 95, 1), {1: False, 95: True}),
             ("rare = ?", lambda x: lambda r: r[2] == x, (1, 0, 1, 0), {1: False, 0: True}),
             ("k = ?", lambda x: lambda r: r[3] == x, (7, 21, 7), {7: False, 21: False}))
    for where, keep_of, values, graph_for in cases:
        sql = "SELECT id FROM b WHERE %s ORDER BY v <-> ? LIMIT 10" % where
        shown = db.execute("EXPLAIN " + sql, (values[0], vec(rng)))[0][0]
        check("IF vector_index_scans AND CHEAPER FOR THE BOUND VALUES HNSW CANDIDATES USING INDEX b_v" in shown,
              True, ("chosen for the bound values", where, shown))
        for x in values:
            keep = keep_of(x)
            for _ in range(3):
                q = vec(rng)
                got = [r[0] for r in db.execute(sql, (x, q))]
                access = db.execute("EXPLAIN ANALYZE " + sql, (x, q))[0][13]
                check(access == "hnsw index", graph_for.get(x, access == "hnsw index"), (where, x, access))
                if access == "hnsw index":
                    ranked(got, keep, q, (where, x))
                else:
                    check(got, exact(keep, q), ("the rows ranked exactly", where, x))
                    check([r[0] for r in db.execute(sql, (x, text(q)))], got, ("a text query vector", where, x))
    # A TEXT column's vectors, the query's bound as numbers and as text.
    for q in (vec(rng), vec(rng)):
        keep = lambda r: r[1] < 3
        want = exact(keep, q)
        for bound in (q, text(q)):
            got = [r[0] for r in db.execute("SELECT id FROM b WHERE c100 < 3 ORDER BY l2_distance(t, ?), id "
                                            "LIMIT 10", (bound,))]
            check(got, want, ("a TEXT column's vectors", type(bound).__name__))
    db.close()


bound_filters()
print("HNSW indexes: %d checks passed" % checks)
