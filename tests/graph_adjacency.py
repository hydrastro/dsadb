"""MATCH ANY following an index on the edges (graph_adjacency = index, and
auto, the default, which builds for many starts or once a search has read
a quarter of the edges): the same rows as reading every edge and building
the CSR (graph_adjacency = build) and as a model, after random inserts, deletes
and updates of edges and vertices; inside transactions, after they
commit, roll back or roll back to a savepoint; after the database is
opened again; and, through the server, beside another session's
uncommitted changes and under a REPEATABLE READ snapshot that later
commits must not reach. EXPLAIN names the indexes followed; without an
index on the source column (and on the destination, for edges read both
ways), or under row security that limits the session, the search reads
every edge as before.

Usage: graph_adjacency.py DSADB_PYTHON_MODULE DSADB_CLI
"""
import collections
import importlib.util
import os
import random
import shutil
import socket
import subprocess
import sys
import tempfile
import time

spec = importlib.util.spec_from_file_location('dsadb', sys.argv[1])
dsadb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dsadb)
CLI = sys.argv[2] if len(sys.argv) > 2 else None
CHECKS = [0]


def check(got, want, context):
    CHECKS[0] += 1
    if got != want:
        raise AssertionError((context, got if not isinstance(got, list) else got[:12],
                              want if not isinstance(want, list) else want[:12]))


def reachable(vertices, edges, lo, hi):
    """(s, t) once when some walk of lo..hi edges (hi None: lo or more)
    joins them, every vertex on it a vertex of the table."""
    by_source = collections.defaultdict(set)
    for a, b in edges:
        if a in vertices and b in vertices:
            by_source[a].add(b)
    cap = lo if hi is None else hi
    out = set()
    for s in vertices:
        seen = set()
        frontier = {(s, 0)}
        while frontier:
            nxt = set()
            for v, d in frontier:
                for w in by_source.get(v, ()):
                    state = (w, min(d + 1, cap) if hi is None else d + 1)
                    if hi is not None and state[1] > hi:
                        continue
                    if state not in seen:
                        seen.add(state)
                        nxt.add(state)
            frontier = nxt
        out.update((s, w) for w, d in seen if d >= lo)
    return out


class Model:
    def __init__(self):
        self.vertices = {}   # id -> kind
        self.edges = {}      # id -> (a, b), either None

    def copy(self):
        m = Model()
        m.vertices = dict(self.vertices)
        m.edges = dict(self.edges)
        return m

    def vertex_sql(self, v):
        return "INSERT INTO spot VALUES (%d, %d)" % (v, v % 3)

    def pairs(self, arrow, lo, hi):
        edges = [(a, b) for a, b in self.edges.values() if a is not None and b is not None]
        if arrow == '<-':
            edges = [(b, a) for a, b in edges]
        elif arrow == '-':
            edges = edges + [(b, a) for a, b in edges]
        return reachable(set(self.vertices), edges, lo, hi)


SHAPES = ((1, 1), (1, 3), (2, 4), (1, None), (2, None), (3, None))


def pattern(arrow, lo, hi, start=None, end=None):
    q = '{%d,%s}' % (lo, '' if hi is None else hi)
    x = "(x IS spot%s)" % ('' if start is None else ' WHERE x.id = %d' % start)
    y = "(y IS spot%s)" % ('' if end is None else ' WHERE y.id = %d' % end)
    edge = {'->': "-[e IS hop]->", '<-': "<-[e IS hop]-", '-': "-[e IS hop]-"}[arrow]
    return ("SELECT s, t FROM GRAPH_TABLE (mesh MATCH ANY %s%s%s%s COLUMNS (x.id AS s, y.id AS t)) g"
            % (x, edge, q, y))


def compare(run, model, context, rng, shapes=SHAPES, both_indexed=True, out_indexed=True):
    """Every shape and direction, whole and from or to one vertex, in both
    modes, against the model."""
    keys = sorted(model.vertices) or [1]
    for lo, hi in shapes:
        for arrow in ('->', '<-', '-'):
            want = model.pairs(arrow, lo, hi)
            start = rng.choice(keys)
            end = rng.choice(keys)
            for mode in ('auto', 'index', 'build'):
                run("SET graph_adjacency = %s" % mode)
                got = set(map(tuple, run(pattern(arrow, lo, hi))))
                check(got, want, (context, mode, arrow, lo, hi))
                got = set(map(tuple, run(pattern(arrow, lo, hi, start=start))))
                check(got, {p for p in want if p[0] == start}, (context, mode, arrow, lo, hi, 'start', start))
                got = set(map(tuple, run(pattern(arrow, lo, hi, end=end))))
                check(got, {p for p in want if p[1] == end}, (context, mode, arrow, lo, hi, 'end', end))
                # EXPLAIN's words are the prepared statement's: a text of
                # its own for each context and mode prepares it now.
                plan = run("EXPLAIN %s /* %r %s */" % (pattern(arrow, lo, hi), context, mode))[0][0]
                follows = mode != 'build' and (both_indexed if arrow == '-' else out_indexed)
                check('NATIVE BREADTH FIRST SEARCH OVER INDEX' in plan, follows, (context, mode, arrow, 'plan'))
                check(plan.endswith('OR CSR') or ' OR CSR |' in plan, follows and mode == 'auto',
                      (context, mode, arrow, 'auto plan'))
    run("RESET graph_adjacency")


def edit(run, model, rng, next_id):
    """One random change, made in the database and the model."""
    top = max(list(model.vertices) + [4]) + 2
    end = lambda: None if rng.random() < 0.05 else rng.randint(1, top)
    kind = rng.random()
    if kind < 0.35 or not model.edges:
        e, a, b = next_id[0], end(), end()
        next_id[0] += 1
        run("INSERT INTO hop VALUES (%d, %s, %s)" % (e, 'NULL' if a is None else a, 'NULL' if b is None else b))
        model.edges[e] = (a, b)
    elif kind < 0.55:
        e = rng.choice(sorted(model.edges))
        run("DELETE FROM hop WHERE id = %d" % e)
        del model.edges[e]
    elif kind < 0.75:
        e = rng.choice(sorted(model.edges))
        a, b = model.edges[e]
        if rng.random() < 0.5:
            a = end()
            run("UPDATE hop SET a = %s WHERE id = %d" % ('NULL' if a is None else a, e))
        else:
            b = end()
            run("UPDATE hop SET b = %s WHERE id = %d" % ('NULL' if b is None else b, e))
        model.edges[e] = (a, b)
    elif kind < 0.88:
        v = rng.randint(1, top)
        if v not in model.vertices:
            run(model.vertex_sql(v))
            model.vertices[v] = v % 3
    elif model.vertices:
        v = rng.choice(sorted(model.vertices))
        run("DELETE FROM spot WHERE id = %d" % v)
        del model.vertices[v]


GRAPH = ("CREATE PROPERTY GRAPH mesh VERTEX TABLES (spot KEY (id) LABEL spot PROPERTIES (kind)) "
         "EDGE TABLES (hop KEY (id) SOURCE KEY (a) REFERENCES spot (id) "
         "DESTINATION KEY (b) REFERENCES spot (id) LABEL hop)")


def schema(run):
    run("CREATE TABLE spot (id INTEGER PRIMARY KEY, kind INTEGER)")
    run("CREATE TABLE hop (id INTEGER PRIMARY KEY, a INTEGER, b INTEGER)")
    run(GRAPH)


def fill(run, model, rng, next_id):
    for v in range(1, rng.randint(5, 14)):
        run(model.vertex_sql(v))
        model.vertices[v] = v % 3
    for _ in range(rng.randint(3, 30)):
        edit(run, model, rng, next_id)


def embedded():
    """Random edits, transactions, savepoints and reopening, embedded."""
    rng = random.Random(907)
    root = tempfile.mkdtemp(prefix="dsadb-adjacency-")
    try:
        for trial in range(6):
            path = os.path.join(root, "g%d.db" % trial)
            model = Model()
            next_id = [100]
            db = dsadb.connect(live=path)
            run = write = db.execute
            schema(run)
            fill(run, model, rng, next_id)
            # Without indexes the search builds; with one on the source
            # column it follows it, except both ways; with both, always.
            compare(run, model, ('none', trial), rng, shapes=((1, 3), (2, None)), out_indexed=False,
                    both_indexed=False)
            run("CREATE INDEX hop_a ON hop (a)")
            compare(run, model, ('source', trial), rng, shapes=((1, 3), (2, None)), both_indexed=False)
            run("CREATE INDEX hop_b ON hop (b)")
            compare(run, model, ('both', trial), rng)
            for round_ in range(5):
                kind = rng.random()
                if kind < 0.3:
                    for _ in range(rng.randint(1, 6)):
                        edit(write, model, rng, next_id)
                    compare(run, model, ('autocommit', trial, round_), rng)
                elif kind < 0.6:
                    run("BEGIN")
                    saved = model.copy()
                    for _ in range(rng.randint(1, 6)):
                        edit(write, model, rng, next_id)
                    compare(run, model, ('inside', trial, round_), rng, shapes=((1, 2), (1, None)))
                    if rng.random() < 0.5:
                        run("ROLLBACK")
                        model = saved
                    else:
                        run("COMMIT")
                    compare(run, model, ('ended', trial, round_), rng)
                else:
                    run("BEGIN")
                    for _ in range(rng.randint(0, 3)):
                        edit(write, model, rng, next_id)
                    run("SAVEPOINT s")
                    saved = model.copy()
                    for _ in range(rng.randint(1, 5)):
                        edit(write, model, rng, next_id)
                    run("ROLLBACK TO SAVEPOINT s")
                    model = saved
                    compare(run, model, ('savepoint', trial, round_), rng, shapes=((1, 3), (3, None)))
                    run("COMMIT")
            db.close()
            db = dsadb.connect(live=path)
            run = db.execute
            compare(run, model, ('reopened', trial), rng)
            # A policy that limits the session: the queries, not the index.
            for sql in ("CREATE ROLE walker", "GRANT SELECT ON spot TO walker", "GRANT SELECT ON hop TO walker",
                        "ALTER TABLE spot ENABLE ROW LEVEL SECURITY", "CREATE POLICY some ON spot USING (kind <> 1)",
                        "SET SESSION AUTHORIZATION walker"):
                run(sql)
            seen = model.copy()
            seen.vertices = {v: k for v, k in model.vertices.items() if k != 1}
            compare(run, seen, ('policy', trial), rng, shapes=((1, 2), (1, None)), out_indexed=False,
                    both_indexed=False)
            run("RESET SESSION AUTHORIZATION")
            compare(run, model, ('owner again', trial), rng, shapes=((1, None),))
            db.close()
    finally:
        shutil.rmtree(root, ignore_errors=True)


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


def served():
    """Beside another session's uncommitted changes, and under a snapshot."""
    try:
        import psycopg
    except ImportError:
        # Sessions side by side need the server and a driver; without
        # psycopg (a Nix build's check phase) there is nothing to drive.
        print("graph adjacency: the sessions skipped (psycopg missing)")
        return
    root = tempfile.mkdtemp(prefix="dsadb-adjacency-server-")
    port = free_port()
    log = tempfile.TemporaryFile(mode="w+t")
    process = subprocess.Popen([CLI, "--database", os.path.join(root, "db"), "--serve", "--host", "127.0.0.1",
                                "--port", str(port), "--no-socket"], stdout=log, stderr=log)
    try:
        deadline = time.time() + 60
        while True:
            try:
                socket.create_connection(("127.0.0.1", port), timeout=0.2).close()
                break
            except OSError:
                if time.time() > deadline or process.poll() is not None:
                    log.seek(0)
                    raise RuntimeError("the server did not start: " + log.read())
                time.sleep(0.05)
        dsn = "host=127.0.0.1 port=%d user=dsadb dbname=db" % port
        a = psycopg.connect(dsn, autocommit=True)
        b = psycopg.connect(dsn, autocommit=True)
        rng = random.Random(4471)

        def run_on(conn):
            def run(sql):
                cur = conn.execute(sql)
                return cur.fetchall() if cur.description else []
            return run

        run_a, run_b = run_on(a), run_on(b)
        model = Model()
        next_id = [100]
        schema(run_a)
        run_a("CREATE INDEX hop_a ON hop (a)")
        run_a("CREATE INDEX hop_b ON hop (b)")
        fill(run_a, model, rng, next_id)
        compare(run_b, model, 'committed', rng, shapes=((1, 3), (1, None)))
        for round_ in range(8):
            # Another session's uncommitted changes are parked while b runs.
            run_a("BEGIN")
            changed = model.copy()
            for _ in range(rng.randint(1, 6)):
                edit(run_a, changed, rng, next_id)
            compare(run_b, model, ('beside', round_), rng, shapes=((1, 2), (2, None)))
            compare(run_a, changed, ('own', round_), rng, shapes=((1, None),))
            if rng.random() < 0.5:
                run_a("COMMIT")
                model = changed
            else:
                run_a("ROLLBACK")
            compare(run_b, model, ('after', round_), rng, shapes=((1, 3),))
            # A snapshot: later commits leave the tables, and the indexes,
            # while it reads.
            run_b("BEGIN ISOLATION LEVEL REPEATABLE READ")
            run_b("SELECT count(*) FROM hop")
            before = model.copy()
            for _ in range(rng.randint(1, 5)):
                edit(run_a, model, rng, next_id)
            compare(run_b, before, ('snapshot', round_), rng, shapes=((1, 2), (1, None)))
            run_b("COMMIT")
            compare(run_b, model, ('snapshot over', round_), rng, shapes=((1, None),))
        a.close()
        b.close()
    finally:
        process.terminate()
        process.wait(timeout=30)
        shutil.rmtree(root, ignore_errors=True)


embedded()
if CLI:
    served()
print("graph adjacency: %d checks passed" % CHECKS[0])
