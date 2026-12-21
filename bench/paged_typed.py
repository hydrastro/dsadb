"""Typed paged secondary keys against scans of the same paged table.

A live table of --rows events (a TIMESTAMP a second apart, a TEXT user
of 5,000, a DOUBLE amount, a BIGINT reference past 32 bits) with an index
on each is compacted with paged_secondary on; a paged reader answers a
range of one hour, one user, a DOUBLE range and a BIGINT IN list with
the setting off (scans) and on (postings). Both answers must agree; the
table reports the best of --repeat times and the speedup.
"""
import argparse
import importlib.util
import json
from pathlib import Path
import tempfile
import time

QUERIES = [
    ("one hour of a TIMESTAMP", "SELECT COUNT(*), SUM(amount) FROM ev WHERE ts >= TIMESTAMP '2024-01-02 00:00:00' "
                                "AND ts < TIMESTAMP '2024-01-02 01:00:00'"),
    ("one user (TEXT =)", "SELECT COUNT(*) FROM ev WHERE who = 'user42'"),
    ("a DOUBLE range", "SELECT COUNT(*) FROM ev WHERE amount BETWEEN 1000 AND 1100"),
    ("a BIGINT IN list", "SELECT COUNT(*) FROM ev WHERE ref IN (7000000049, 70000000490, 700000004900)"),
]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--module", default="build/python/dsadb.so", help="the dsadb Python module")
    parser.add_argument("--rows", type=int, default=1000000)
    parser.add_argument("--repeat", type=int, default=5)
    parser.add_argument("--json", action="store_true", help="print JSON instead of a table")
    args = parser.parse_args()
    spec = importlib.util.spec_from_file_location("dsadb", args.module)
    dsadb = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(dsadb)
    report = {"rows": args.rows, "repeat": args.repeat, "queries": []}
    with tempfile.TemporaryDirectory() as work:
        path = Path(work) / "events"
        with dsadb.connect(live=str(path), memory_limit=8 << 30) as db:
            db.execute("SET paged_secondary = on")
            db.execute("CREATE TABLE ev(id INT PRIMARY KEY, ts TIMESTAMP, who TEXT, amount DOUBLE PRECISION, "
                       "ref BIGINT)")
            for column in ("ts", "who", "amount", "ref"):
                db.execute("CREATE INDEX ev_%s ON ev(%s)" % (column, column))
            for low in range(1, args.rows + 1, 50000):
                db.execute("INSERT INTO ev SELECT value, TIMESTAMP '2024-01-01 00:00:00' + value * INTERVAL '1' "
                           "SECOND, 'user' || CAST(value %% 5000 AS TEXT), value * 0.37, CAST(value AS BIGINT) * "
                           "1000000007 FROM generate_series(%d, %d)" % (low, min(args.rows, low + 49999)))
            db.vacuum_indexed()
        times = {}
        answers = {}
        for mode in ("off", "on"):
            with dsadb.connect(live=str(path), reader=True) as db:
                db.execute("SELECT set_config('paged_secondary', '%s', false)" % mode)
                for name, sql in QUERIES:
                    answers[mode, name] = db.execute(sql)
                    best = float("inf")
                    for _ in range(args.repeat):
                        start = time.perf_counter()
                        db.execute(sql)
                        best = min(best, time.perf_counter() - start)
                    times[mode, name] = best * 1000
                    plan = " ".join(row[0] for row in db.execute("EXPLAIN " + sql))
                    assert ("SECONDARY KEY" in plan) == (mode == "on"), (mode, name, plan)
        for name, _ in QUERIES:
            if answers["off", name] != answers["on", name]:
                raise SystemExit("answers differ for %s: %r %r" % (name, answers["off", name], answers["on", name]))
            report["queries"].append({"query": name, "scan_ms": round(times["off", name], 3),
                                      "postings_ms": round(times["on", name], 3),
                                      "speedup": round(times["off", name] / times["on", name], 1)})
    if args.json:
        print(json.dumps(report, indent=2))
        return
    print("| query (%d rows) | scan ms | postings ms | speedup |" % args.rows)
    print("|---|---:|---:|---:|")
    for q in report["queries"]:
        print("| %s | %.1f | %.2f | %.0fx |" % (q["query"], q["scan_ms"], q["postings_ms"], q["speedup"]))


if __name__ == "__main__":
    main()
