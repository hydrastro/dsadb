"""Check and time paged UNIQUE validation with three independent constraints:
through the columns' postings (candidate), by one scan (scan, with
paged_unique_probes off) and optionally a baseline executable."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import statistics
import tempfile

from indexed import invoke


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", default=os.environ.get("DSADB_BIN", "build/dsadb"))
    parser.add_argument("--baseline", help="optional executable from before grouped UNIQUE checks")
    parser.add_argument("--rows", type=int, default=100000)
    parser.add_argument("--repeat", type=int, default=7)
    a = parser.parse_args()
    if not 4 <= a.rows <= 1000000000 or a.repeat < 1:
        parser.error("require 4 to 1000000000 rows and positive repeat")
    n = a.rows
    # Rows each engine reads: the candidate, the scan and the baseline.
    cases = {
        "unrelated": ("UPDATE t SET b=99 WHERE k=1", [1], 1, 1, 3*n+1),
        "swap": ("UPDATE t SET u=3-u,v=-3-v,z=7-z WHERE k IN (1,2)", [1, 2], 2, 2, 3*n+2),
        "new_values": (f"UPDATE t SET u={n+10},v=10,z={n+10} WHERE k=1", [1], 1, n+1, 3*n+1),
        "insert": (f"INSERT INTO t VALUES({n+10},99,{n+10},10,{n+10})", [n+10], 0, n, 3*n),
    }
    engines = {"candidate": (a.binary, ()), "scan": (a.binary, ("--set", "paged_unique_probes=off"))}
    if a.baseline:
        engines["baseline"] = (a.baseline, ())
    samples = []
    report = dict(rows=n, repeat=a.repeat, samples=samples, medians_ms={},
                  dsadb=os.getenv("DSADB_REVISION"), dsa=os.getenv("DSADB_DSA_REVISION"),
                  baseline_tree=os.getenv("DSADB_BASELINE"),
                  binary_hashes={k: hashlib.sha256(Path(p).read_bytes()).hexdigest() for k, (p, _) in engines.items()})
    with tempfile.TemporaryDirectory() as work:
        options = ("--database", Path(work) / "live", "--set", "paged_secondary=on",
                   "--memory-limit", str(256 << 20))
        invoke(a.binary, *options, "--vacuum-indexed", "-e",
               "CREATE TABLE t(k INT PRIMARY KEY,b INT,u INT UNIQUE,v INT UNIQUE NULLS NOT DISTINCT,z INT UNIQUE);"
               "CREATE INDEX bucket ON t(b);"
               f"INSERT INTO t SELECT value,value%10,value,-value,value+2 FROM generate_series(1,{n})")
        for r in range(a.repeat+1):
            order = list(engines)
            if r % 2:
                order.reverse()
            for case, (sql, ids, probed, scanned, before) in cases.items():
                for engine in order:
                    binary, settings = engines[engine]
                    rows, ms, stats = invoke(binary, *options, *settings, "--paged-write", "--scan-stats",
                                             "--memory-stats", "-e", f"BEGIN; {sql} RETURNING k; ROLLBACK")
                    if rows != ["OK 0", "k", *map(str, ids), "OK 0"]:
                        raise RuntimeError(f"wrong returned rows for {case}: {rows}")
                    want = {"candidate": probed, "scan": scanned, "baseline": before}[engine]
                    if stats["base_rows"] != want:
                        raise RuntimeError(f"wrong scan count for {engine} {case}: {stats}")
                    if r:
                        samples.append(dict(round=r, engine=engine, case=case, elapsed_ms=ms, **stats))
        invoke(a.binary, *options, "--paged", "--integrity-check")
    for engine in engines:
        report["medians_ms"][engine] = {
            case: statistics.median(s["elapsed_ms"] for s in samples if s["engine"] == engine and s["case"] == case)
            for case in cases}
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
