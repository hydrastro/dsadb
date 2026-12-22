#!/usr/bin/env python3
"""Measure what the planner's cost units stand for on this machine.

The planner prices plans in cost_row's units (the read of one row in a
scan): an index probe (cost_probe), a row read through an index
(cost_index_row), a vector distance (cost_distance plus
cost_distance_value for each of its values) and the neighbours an HNSW
search weighs for each candidate it keeps (hnsw_cost_neighbours). This
times the same queries both ways and prints each unit as measured,
beside the setting's value, so the defaults can be checked or tuned:

- a scan against an index read of the same equality, at shares of 50%
  down to 0.1% of 200,000 rows (the index without statistics, the scan
  through c + 0 = v);
- exact vector top-10s of 8 to 768 dimensions against a scan with no
  distance, and an HNSW search of the same against its exact one.

Usage: python3 bench/cost_calibration.py MODULE.so [--quick]
"""
import importlib.util
import random
import statistics
import sys
import time

spec = importlib.util.spec_from_file_location("dsadb", sys.argv[1])
dsadb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dsadb)
QUICK = "--quick" in sys.argv


def timed(db, sql, args=(), repeat=9):
    """The fastest of repeat runs of a query, in microseconds, after one
    warm-up: the least disturbed by whatever else the machine does."""
    db.execute(sql, args)
    times = []
    for _ in range(repeat):
        start = time.perf_counter()
        db.execute(sql, args)
        times.append((time.perf_counter() - start) * 1e6)
    return min(times)


def line(points, relative=False):
    """Least squares: (intercept, slope) of y over x; relative weighs each
    point by 1 / y^2, so that small values count as much as large ones."""
    w = [1.0 / (y * y) if relative and y else 1.0 for _, y in points]
    n = sum(w)
    mx = sum(wi * x for wi, (x, _) in zip(w, points)) / n
    my = sum(wi * y for wi, (_, y) in zip(w, points)) / n
    sxx = sum(wi * (x - mx) ** 2 for wi, (x, _) in zip(w, points))
    slope = sum(wi * (x - mx) * (y - my) for wi, (x, y) in zip(w, points)) / sxx
    return my - slope * mx, slope


def setting(db, name):
    try:
        return float(db.execute("SHOW " + name)[0][0])
    except dsadb.Error:
        return float("nan")


def index_against_scan():
    rows = 50000 if QUICK else 200000
    db = dsadb.connect(memory_limit=1 << 31)
    shares = (2, 10, 100, 1000)
    db.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, %s, pad TEXT)" % ", ".join("c%d INTEGER" % d for d in shares))
    db.execute("INSERT INTO t SELECT g, %s, 'row ' || CAST(g AS TEXT) FROM generate_series(1, %d) AS s(g)"
               % (", ".join("g %% %d" % d for d in shares), rows))
    for d in shares:
        db.execute("CREATE INDEX t_c%d ON t (c%d)" % (d, d))
    fetched, scans = [], []
    unit = setting(db, "cost_row")
    for d in shares:
        # The index forced (a row through it priced as nothing), then the
        # scan (an expression no index answers).
        db.execute("SET cost_index_row = 1")
        sql = "SELECT count(pad) FROM t WHERE c%d = 1" % d
        shown = db.execute("EXPLAIN " + sql)[0][0]
        assert "t_c%d" % d in shown, shown
        indexed = timed(db, sql)
        db.execute("RESET cost_index_row")
        chosen = db.execute("EXPLAIN " + sql + " -- chosen")[0][0]
        scanned = timed(db, "SELECT count(pad) FROM t WHERE c%d + 0 = 1" % d)
        kept = rows / d
        fetched.append((kept, indexed))
        scans.append((kept, scanned))
        print("share 1/%-5d index %8.0f us, scan %8.0f us: the index %s; the planner %s" %
              (d, indexed, scanned, "wins" if indexed < scanned else "loses",
               "reads the index" if "t_c%d" % d in chosen else "scans"))
    # A scan: every row read, then the kept ones counted (scan = rows * a +
    # kept * b); an index read: a probe, then each kept row fetched and
    # counted (probe + kept * c). The planner weighs probe + kept *
    # cost_index_row against rows * cost_row, the counting being the same
    # both ways: cost_index_row / cost_row = (c - b) / a.
    base, b = line(scans)
    a = base / rows
    probe, c = line(fetched)
    print("a scan: %.4f us a row read, %.4f us a row kept; an index read: %.1f us a probe, %.4f us a row" %
          (a, b, max(probe, 0.0), c))
    print("cost_index_row as measured: %.0f (set: %.0f, cost_row %.0f): the index pays below %.0f%% of the rows" %
          ((c - b) / a * unit, setting(db, "cost_index_row"), unit, 100.0 * a / (c - b)))
    db.close()


def vectors():
    count = 4000 if QUICK else 20000
    rng = random.Random(5)
    print("vectors: %d rows" % count)
    measured, ratios = [], []
    for dims in (8, 64, 256, 768):
        db = dsadb.connect(memory_limit=1 << 31)
        db.execute("CREATE TABLE v (id INTEGER PRIMARY KEY, c INTEGER, e VECTOR(%d))" % dims)
        batch = [(i, i % 100, [rng.uniform(-1, 1) for _ in range(dims)]) for i in range(count)]
        db.executemany("INSERT INTO v VALUES (?, ?, ?)", batch)
        db.execute("CREATE INDEX v_e ON v USING hnsw (e vector_l2_ops)")
        q = [rng.uniform(-1, 1) for _ in range(dims)]
        plain = timed(db, "SELECT count(*) FROM v WHERE c + 0 = 1")
        db.execute("SET vector_index_scans = off")
        exact = timed(db, "SELECT id FROM v ORDER BY e <-> ? LIMIT 10", (q,))
        db.execute("SET vector_index_scans = on")
        graph = timed(db, "SELECT id FROM v ORDER BY e <-> ? LIMIT 10 -- graph", (q,))
        row = plain / count
        distance = (exact - plain) / count
        ef = setting(db, "hnsw_ef_search")
        neighbours = graph / (ef * distance)
        measured.append((dims, distance / row))
        ratios.append(neighbours)
        print("%4d dimensions: a row %.3f us, a distance %.3f us (%.1f rows), exact %.0f us, graph %.0f us: "
              "%.1f distances a candidate" % (dims, row, distance, distance / row, exact, graph, neighbours))
        db.close()
    fixed, value = line(measured, relative=True)
    db = dsadb.connect()
    unit = setting(db, "cost_row")
    print("a distance: %.2f rows and %.3f rows a value: cost_distance %.0f, cost_distance_value %.1f "
          "(set: %.0f and %.1f); an HNSW candidate weighs %.0f distances (the planner counts 16)" %
          (fixed, value, max(fixed, 0.0) * unit, value * unit, setting(db, "cost_distance"),
           setting(db, "cost_distance_value"), statistics.mean(ratios)))
    db.close()


index_against_scan()
vectors()
