"""Parallel scans (src/parallel.c): a large resident table's WHERE decided
by worker threads gives the same rows, in the same order, and the same
aggregates as one thread, for random predicates (comparisons, ranges, NULL
tests, LIKE shapes, IN lists, INTEGER arithmetic, AND, OR, NOT), with
parameters re-bound between runs, ORDER BY and LIMIT, GROUP BY, DISTINCT,
and predicates the workers must leave to the statement's thread
(subqueries, correlated ones, functions). Then the settings: SHOW, the
bounds, 0 for none."""
import importlib.util
import random
import sys

CHECKS = [0]


def check(got, want, what):
    CHECKS[0] += 1
    if got != want:
        raise AssertionError((what, got, want))


def load(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def predicate(rng, depth=0):
    column = rng.choice(["a", "b", "c"])
    kind = rng.randrange(9 if depth < 2 else 7)
    n = rng.randrange(-50, 1050)
    if kind == 0:
        return "%s %s %d" % (column, rng.choice(["=", "<>", "<", "<=", ">", ">="]), n)
    if kind == 1:
        return "%s BETWEEN %d AND %d" % (column, n, n + rng.randrange(400))
    if kind == 2:
        return "%s IS %sNULL" % (column, rng.choice(["", "NOT "]))
    if kind == 3:
        return "t %sLIKE '%s'" % (rng.choice(["", "NOT "]), rng.choice(["%1%", "w2%", "%9", "w1_3", "%", "w%0"]))
    if kind == 4:
        return "%s IN (%s)" % (column, ", ".join(str(rng.randrange(1000)) for _ in range(rng.randrange(1, 6))))
    if kind == 5:
        return "a + b %s %d" % (rng.choice(["<", ">", "="]), rng.randrange(2000))
    if kind == 6:
        return "t %s 'w%d'" % (rng.choice(["=", "<", ">="]), rng.randrange(1000))
    left, right = predicate(rng, depth + 1), predicate(rng, depth + 1)
    if kind == 7:
        return "(%s %s %s)" % (left, rng.choice(["AND", "OR"]), right)
    return "NOT (%s)" % left


def main():
    dsadb = load(sys.argv[1])
    db = dsadb.connect()
    db.execute("CREATE TABLE p (id INTEGER PRIMARY KEY, a INTEGER, b INTEGER, c INTEGER, t TEXT)")
    db.execute("INSERT INTO p SELECT x, (x * 37) % 1000, CASE WHEN x % 7 = 0 THEN NULL ELSE (x * 11) % 1000 END, "
               "x % 13, 'w' || ((x * 53) % 1000) FROM generate_series(1, 6000) AS g(x)")
    db.execute("DELETE FROM p WHERE id % 97 = 0")
    db.execute("CREATE TABLE q (k INTEGER PRIMARY KEY, z INTEGER)")
    db.execute("INSERT INTO q SELECT x, x % 3 FROM generate_series(1, 1000) AS g(x)")
    rng = random.Random(1516)
    shapes = ["SELECT id FROM p WHERE %s", "SELECT * FROM p WHERE %s ORDER BY a, id LIMIT 7",
              "SELECT count(*) FROM p WHERE %s", "SELECT count(*), sum(a), min(b), max(c) FROM p WHERE %s",
              "SELECT c, count(*), sum(b) FROM p WHERE %s GROUP BY c ORDER BY c",
              "SELECT DISTINCT c FROM p WHERE %s ORDER BY c", "SELECT sum(a) FROM p WHERE %s"]
    def run(sql, *args):
        try:
            return ("rows", db.execute(sql, args) if args else db.execute(sql))
        except dsadb.Error as e:
            return ("error", type(e).__name__)
    for workers in ("1", "3"):
        for _ in range(250):
            sql = rng.choice(shapes) % predicate(rng)
            db.execute("SET max_parallel_workers_per_gather = 0")
            alone = run(sql)
            db.execute("SET min_parallel_rows = 1000")
            db.execute("SET max_parallel_workers_per_gather = %s" % workers)
            check(run(sql), alone, (workers, sql))
    # Parameters bound anew between runs of one statement.
    db.execute("SET max_parallel_workers_per_gather = 2")
    for n in (10, 500, 990, 10, -5):
        got = db.execute("SELECT count(*), sum(a) FROM p WHERE a < ? AND t LIKE '%1%'", (n,))
        db.execute("SET max_parallel_workers_per_gather = 0")
        want = db.execute("SELECT count(*), sum(a) FROM p WHERE a < ? AND t LIKE '%1%'", (n,))
        db.execute("SET max_parallel_workers_per_gather = 2")
        check(got, want, ("parameter", n))
    # What the workers leave to the statement's thread.
    for sql in ("SELECT count(*) FROM p WHERE a IN (SELECT k FROM q WHERE z = 1)",
                "SELECT count(*) FROM p WHERE EXISTS (SELECT 1 FROM q WHERE q.k = p.a AND q.z = 2)",
                "SELECT k, (SELECT count(*) FROM p WHERE p.c = q.z AND p.a > q.k) FROM q WHERE k < 20 ORDER BY k",
                "SELECT count(*) FROM p WHERE length(t) = 3 AND upper(t) LIKE 'W1%'",
                "SELECT count(*) FROM p WHERE a / (c - 3) > 10"):
        db.execute("SET max_parallel_workers_per_gather = 0")
        want = run(sql)
        db.execute("SET max_parallel_workers_per_gather = 2")
        check(run(sql), want, sql)
    # A write between two runs of one prepared query.
    db.execute("SET max_parallel_workers_per_gather = 2")
    before = db.execute("SELECT count(*) FROM p WHERE a > 500 AND c <> 4")
    db.execute("UPDATE p SET a = 0 WHERE id < 100")
    after = db.execute("SELECT count(*) FROM p WHERE a > 500 AND c <> 4")
    db.execute("SET max_parallel_workers_per_gather = 0")
    check(db.execute("SELECT count(*) FROM p WHERE a > 500 AND c <> 4"), after, "after an UPDATE")
    check(before != after, True, "the UPDATE changed the count")
    check(db.execute("SHOW max_parallel_workers_per_gather"), [("0",)], "SHOW")
    db.execute("RESET max_parallel_workers_per_gather")
    check(db.execute("SHOW max_parallel_workers_per_gather"), [("2",)], "the default")
    check(db.execute("SHOW min_parallel_rows"), [("1000",)], "min_parallel_rows as set")
    for bad in ("SET max_parallel_workers_per_gather = 65", "SET max_parallel_workers_per_gather = -1",
                "SET min_parallel_rows = 1"):
        check(run(bad)[0], "error", bad)
    print("parallel scans: %d checks passed" % CHECKS[0])


if __name__ == "__main__":
    main()
