"""The buffer pool: rows past memory leave for a heap file and come back.

A database with a small memory_limit and a buffer pool runs a random
workload beside a reference database that keeps every row in memory; every
query must agree. Then tables several times larger than the memory limit
are loaded, read, changed and (live) reopened, and the settings and views
are checked.

usage: python3 tests/buffer.py path/to/dsadb.cpython-*.so path/to/dsadb
"""
import importlib.util
import os
import random
import shutil
import subprocess
import sys
import tempfile

MB = 1024 * 1024
checks = 0


def load(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def check(got, want, context):
    global checks
    assert got == want, (context, got, want)
    checks += 1


def pool_stats(db):
    names = ("evicted_rows", "rows_evicted", "rows_restored", "rows_read_evicted", "reads", "writes",
             "memory_used", "memory_limit", "replacement")
    row = db.execute("SELECT " + ", ".join(names) + " FROM dsadb_buffer_pool")[0]
    return dict(zip(names, row))


def normalized(rows):
    return sorted(rows, key=repr)


def differential(dsadb, rounds):
    """The same statements against a pooled database and a resident one."""
    rng = random.Random(20261214)
    pooled = dsadb.connect(memory_limit=16 * MB, buffer_pool=1 * MB)
    resident = dsadb.connect(memory_limit=512 * MB)
    both = (pooled, resident)

    def run(sql, params=(), ordered=False):
        results = []
        errors = []
        for db in both:
            try:
                results.append(db.execute(sql, params))
                errors.append(None)
            except dsadb.Error as error:
                results.append(None)
                errors.append(getattr(error, "sqlstate", str(error)))
        check(errors[0], errors[1], ("error", sql, params))
        if results[0] is not None:
            got, want = results
            if not ordered:
                got, want = normalized(got), normalized(want)
            check(got, want, (sql, params))
        return results[1]

    run("CREATE TABLE customers(id INT PRIMARY KEY, email TEXT UNIQUE, region TEXT, credit INT)")
    run("CREATE TABLE orders(id INT PRIMARY KEY, customer INT REFERENCES customers ON DELETE CASCADE, "
        "amount INT, note TEXT, status TEXT)")
    run("CREATE INDEX orders_status ON orders(status)")
    run("CREATE TABLE events(id BIGINT PRIMARY KEY, kind TEXT, payload TEXT, score DOUBLE PRECISION)")
    regions = ["north", "south", "east", "west", "caf\u00e9", "", None]
    statuses = ["new", "paid", "shipped", "returned"]
    region_case = "CASE value % 7 " + " ".join(
        "WHEN %d THEN %s" % (i, "NULL" if r is None else "'%s'" % r) for i, r in enumerate(regions)) + " END"
    status_case = "CASE value % 4 " + " ".join("WHEN %d THEN '%s'" % (i, v) for i, v in enumerate(statuses)) + " END"
    customers, orders, events = 10000, 15000, 10000
    for lo in range(1, customers + 1, 1000):
        run("INSERT INTO customers SELECT value, 'c' || value || '@x.org', " + region_case +
            ", (value * 7919) % 5500 - 500 FROM generate_series(?, ?)", (lo, lo + 999))
    for lo in range(1, orders + 1, 1000):
        run("INSERT INTO orders SELECT value, 1 + (value * 31) % ?, (value * 7919) % 10000, "
            "repeat('x', (value * 13) % 300), " + status_case + " FROM generate_series(?, ?)",
            (customers, lo, lo + 999))
    for lo in range(1, events + 1, 1000):
        run("INSERT INTO events SELECT value, CASE value % 3 WHEN 0 THEN 'click' WHEN 1 THEN 'view' "
            "ELSE 'buy' END, repeat('p', 50 + (value * 17) % 350), ((value * 7919) % 10000) / 100.0 "
            "FROM generate_series(?, ?)", (lo, lo + 999))
    next_customer, next_order, next_event = customers + 1, orders + 1, events + 1
    stats = pool_stats(pooled)
    check(stats["rows_evicted"] > 0, True, "rows left memory while loading")
    check(stats["memory_used"] <= stats["memory_limit"], True, "under the limit")

    queries = [
        ("SELECT count(*), sum(credit), min(email), max(email) FROM customers", ()),
        ("SELECT region, count(*), sum(credit) FROM customers GROUP BY region", ()),
        ("SELECT region, count(DISTINCT credit % 7) FROM customers WHERE id < ? GROUP BY region", "id"),
        ("SELECT email, credit FROM customers WHERE id = ?", "id"),
        ("SELECT id, credit FROM customers WHERE email = ?", "email"),
        ("SELECT id, region FROM customers WHERE id BETWEEN ? AND ? + 40", "id2"),
        ("SELECT status, count(*), sum(amount) FROM orders GROUP BY status", ()),
        ("SELECT id, amount FROM orders WHERE status = ? AND amount > ?", "status"),
        ("SELECT c.region, count(*), sum(o.amount) FROM orders o JOIN customers c ON c.id = o.customer "
         "WHERE o.amount > ? GROUP BY c.region", "amount"),
        ("SELECT o.id, c.email FROM orders o JOIN customers c ON c.id = o.customer WHERE o.id BETWEEN ? AND ? + 30",
         "order2"),
        ("SELECT kind, count(*), round(avg(score)) FROM events GROUP BY kind", ()),
        ("SELECT id, length(payload) FROM events ORDER BY score DESC, id LIMIT 5", "ordered"),
        ("SELECT count(*) FROM orders WHERE note LIKE '%xxxxxxxxxxxx%'", ()),
        ("SELECT DISTINCT region FROM customers WHERE credit > ?", "credit"),
        ("SELECT customer, count(*) FROM orders GROUP BY customer HAVING count(*) > 4 ORDER BY 2 DESC, 1 LIMIT 10",
         "ordered"),
    ]
    changes = [
        ("UPDATE customers SET credit = credit + 1 WHERE id BETWEEN ? AND ? + 200", "id2"),
        ("UPDATE customers SET email = email || '.moved' WHERE id = ?", "id"),
        ("UPDATE orders SET status = 'paid', note = note || 'p' WHERE id BETWEEN ? AND ? + 100", "order2"),
        ("DELETE FROM orders WHERE id BETWEEN ? AND ? + 20", "order2"),
        ("DELETE FROM customers WHERE id = ?", "id"),
        ("INSERT INTO events SELECT value + 1000000, 'late', repeat('q', 100), value FROM generate_series(?, ? + 50)",
         "event2"),
        ("UPDATE events SET payload = payload || 'z' WHERE kind = 'view' AND id % 97 = ?", "small"),
    ]

    def params(kind):
        if kind == "id":
            return (rng.randrange(1, next_customer),)
        if kind == "id2":
            n = rng.randrange(1, next_customer)
            return (n, n)
        if kind == "email":
            return ("c%d@x.org" % rng.randrange(1, next_customer),)
        if kind == "status":
            return (rng.choice(statuses), rng.randrange(0, 10000))
        if kind == "amount":
            return (rng.randrange(0, 10000),)
        if kind == "order2":
            n = rng.randrange(1, next_order)
            return (n, n)
        if kind == "credit":
            return (rng.randrange(-500, 5000),)
        if kind == "event2":
            n = rng.randrange(1, 10 ** 6)
            return (n * 100, n * 100)
        if kind == "small":
            return (rng.randrange(0, 97),)
        return ()

    for round_ in range(rounds):
        sql, kind = rng.choice(queries)
        run(sql, params(kind) if kind not in ("ordered",) else (), ordered=kind == "ordered")
        if round_ % 3 == 0:
            sql, kind = rng.choice(changes)
            run(sql, params(kind))
        if round_ % 50 == 0:
            # A transaction: its rows stay while it is open, then roll back.
            run("BEGIN")
            n = rng.randrange(1, next_customer)
            run("UPDATE customers SET credit = -1 WHERE id BETWEEN ? AND ? + 300", (n, n))
            run("SELECT count(*), sum(credit) FROM customers")
            run("SELECT region, count(*) FROM customers GROUP BY region")
            run("ROLLBACK" if round_ % 100 == 0 else "COMMIT")
    stats = pool_stats(pooled)
    check(stats["rows_restored"] > 0 and stats["rows_read_evicted"] > 0, True, "rows came back and were read")
    check(stats["memory_used"] <= stats["memory_limit"], True, "still under the limit")
    for db in both:
        db.execute("SELECT 1")
    # The integrity check reads every row, evicted ones included.
    check(pooled.execute("SELECT count(*) FROM customers")[0][0] > 0, True, "rows remain")
    return stats


def larger_than_memory(dsadb):
    """A table about four times the memory limit, read and changed."""
    db = dsadb.connect(memory_limit=40 * MB, buffer_pool=4 * MB)
    db.execute("CREATE TABLE wide(id INT PRIMARY KEY, a INT, b TEXT, c TEXT)")
    total = 0
    n = 0
    for lo in range(1, 400001, 5000):
        db.execute("INSERT INTO wide SELECT value, value % 1000, repeat('b', 200), repeat('c', 180) "
                   "FROM generate_series(?, ?)", (lo, lo + 4999))
        n += 5000
    total = sum(i % 1000 for i in range(1, n + 1))
    stats = pool_stats(db)
    check(stats["evicted_rows"] > 300000, True, "most rows evicted")
    check(stats["memory_used"] <= stats["memory_limit"], True, "loaded under the limit")
    check(db.execute("SELECT count(*), sum(a) FROM wide"), [(n, total)], "a scan of every row")
    check(db.execute("SELECT a, length(b), length(c) FROM wide WHERE id = 123457"), [(457, 200, 180)], "by key")
    check(db.execute("SELECT count(*) FROM wide WHERE a = 7"), [(400,)], "a filter")
    db.execute("UPDATE wide SET a = a + 1 WHERE id BETWEEN 1000 AND 1999")
    db.execute("DELETE FROM wide WHERE id BETWEEN 5000 AND 5999")
    check(db.execute("SELECT count(*), sum(a) FROM wide"),
          [(n - 1000, total + 1000 - sum(i % 1000 for i in range(5000, 6000)))], "after the writes")
    model = {i: i % 1000 for i in range(1, n + 1)}
    for i in range(1000, 2000):
        model[i] += 1
    for i in range(5000, 6000):
        del model[i]
    groups = {}
    for a in model.values():
        groups[a] = groups.get(a, 0) + 1
    check(sorted(db.execute("SELECT a, count(*) FROM wide GROUP BY a")), sorted(groups.items()), "grouping")
    stats = pool_stats(db)
    check(stats["reads"] > 0, True, "pages read back from the heap file")
    check(stats["memory_used"] <= stats["memory_limit"], True, "read under the limit")
    return stats


def live_store(dsadb, binary):
    """A live store larger than memory: opened again under the same limit."""
    directory = tempfile.mkdtemp(prefix="dsadb-buffer-")
    path = os.path.join(directory, "db")
    try:
        db = dsadb.connect(live=path, memory_limit=32 * MB, buffer_pool=2 * MB)
        db.execute("CREATE TABLE logs(id INT PRIMARY KEY, host TEXT, line TEXT)")
        for lo in range(1, 200001, 10000):
            db.execute("INSERT INTO logs SELECT value, 'host' || (value % 50), repeat('l', 250) "
                       "FROM generate_series(?, ?)", (lo, lo + 9999))
        check(pool_stats(db)["rows_evicted"] > 0, True, "live rows left memory")
        db.execute("UPDATE logs SET line = 'edited' WHERE id % 1000 = 0")
        del db
        # The heap file is unlinked: nothing new beside the store.
        check(sorted(n for n in os.listdir(path) if "heap" in n), [], "no heap file left")
        db = dsadb.connect(live=path, memory_limit=32 * MB, buffer_pool=2 * MB)
        stats = pool_stats(db)
        check(stats["rows_evicted"] > 0, True, "rows left memory while the store opened")
        check(stats["memory_used"] <= stats["memory_limit"], True, "opened under the limit")
        check(db.execute("SELECT count(*), count(DISTINCT host), sum(length(line)) FROM logs"),
              [(200000, 50, 199800 * 250 + 200 * 6)], "every row after reopening")
        check(db.execute("SELECT host, line FROM logs WHERE id = 77000"), [("host0", "edited")], "an edited row")
        del db
        # The command line takes the pool too.
        out = subprocess.run([binary, "--memory-limit", "32MB", "--buffer-pool", "2MB", "--database", path,
                              "-e", "SELECT count(*) FROM logs WHERE host = 'host7'; SHOW buffer_pool_size;"],
                             capture_output=True, text=True, timeout=600)
        check(out.returncode, 0, "the command line opens it")
        check("4000" in out.stdout and "2MB" in out.stdout, True, out.stdout)
    finally:
        shutil.rmtree(directory, ignore_errors=True)


def settings(dsadb):
    db = dsadb.connect(memory_limit=16 * MB, buffer_pool=2 * MB)
    check(db.execute("SHOW buffer_pool_size"), [("2MB",)], "SHOW buffer_pool_size")
    check(db.execute("SHOW shared_buffers"), [("2MB",)], "SHOW shared_buffers")
    check(db.execute("SHOW buffer_replacement"), [("clock",)], "the default policy")
    check(db.execute("SHOW row_eviction_threshold"), [("80",)], "the threshold")
    try:
        db.execute("SET buffer_pool_size = '64MB'")
        raise AssertionError("SET buffer_pool_size succeeded")
    except dsadb.Error as error:
        check(error.sqlstate, "55P02", "set at start only")
    db.execute("SET buffer_replacement = 'sieve'")
    db.execute("SET row_eviction_target = 40")
    db.execute("CREATE TABLE t(id INT PRIMARY KEY, s TEXT)")
    # Batches of 10,000 rows each add about a fifth of the limit, more than
    # the room above the threshold: the pool keeps room for the next one.
    for lo in range(1, 100001, 10000):
        db.execute("INSERT INTO t SELECT value, repeat('s', 300) FROM generate_series(?, ?)", (lo, lo + 9999))
    stats = pool_stats(db)
    check(stats["replacement"], "sieve", "the policy set")
    check(stats["rows_evicted"] > 0, True, "rows left under sieve")
    check(db.execute("SELECT count(*), sum(length(s)) FROM t"), [(100000, 30000000)], "read under sieve")
    for policy in ("lru", "fifo", "clock"):
        db.execute("SET buffer_replacement = '%s'" % policy)
        db.execute("SELECT 1")
        check(pool_stats(db)["replacement"], policy, "policy " + policy)
        check(db.execute("SELECT count(*) FROM t WHERE id % 1000 = 1"), [(100,)], "read under " + policy)
    check(db.execute("SELECT name, setting FROM pg_settings WHERE name LIKE 'row_eviction%' ORDER BY 1"),
          [("row_eviction_target", "40"), ("row_eviction_threshold", "80")], "pg_settings")
    check(db.execute("SELECT heap_blks_read + heap_blks_hit > 0 FROM pg_statio_user_tables WHERE relname = 't'"),
          [(True,)], "pg_statio_user_tables counts the pool")
    # Without a pool every row stays (torture gives every database one).
    if not os.environ.get("DSADB_EVICT_TORTURE"):
        plain = dsadb.connect(memory_limit=16 * MB)
        check(plain.execute("SHOW buffer_pool_size"), [("0",)], "no pool")
        check(plain.execute("SELECT buffer_pool_size, evicted_rows FROM dsadb_buffer_pool"), [(0, 0)], "view without")


def main():
    if len(sys.argv) != 3:
        print(__doc__)
        sys.exit(2)
    dsadb = load(sys.argv[1])
    binary = sys.argv[2]
    stats = differential(dsadb, int(os.environ.get("BUFFER_ROUNDS", "600")))
    large = larger_than_memory(dsadb)
    live_store(dsadb, binary)
    settings(dsadb)
    print("buffer pool: %d checks passed (%d rows evicted and %d restored in the differential run; "
          "%d evicted, %d pages read in the large one)" % (
              checks, stats["rows_evicted"], stats["rows_restored"], large["rows_evicted"], large["reads"]))


if __name__ == "__main__":
    main()
