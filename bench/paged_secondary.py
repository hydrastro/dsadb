"""Measure build cost, file size and verified cold-process secondary equality."""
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
    parser.add_argument("--rows", type=int, default=100000)
    parser.add_argument("--repeat", type=int, default=5)
    parser.add_argument("--buckets", type=int, default=997)
    parser.add_argument("--memory-mib", type=int, default=256)
    parser.add_argument("--live-edits", type=int, default=0,
                        help="also move the first N rows into a new bucket through a paged writer")
    args = parser.parse_args()
    if not 0 <= args.live_edits <= args.rows:
        parser.error("require 0 <= live-edits <= rows")
    if not (1 <= args.buckets <= args.rows <= 2147483647 and args.repeat > 0 and args.memory_mib > 0):
        parser.error("require 1 <= buckets <= rows <= 2147483647 and positive repeat and memory")
    memory = ("--memory-limit", str(args.memory_mib * 2**20), "--memory-stats")
    report = dict(rows=args.rows, buckets=args.buckets, repeat=args.repeat,
                  binary_sha256=hashlib.sha256(Path(args.binary).read_bytes()).hexdigest(),
                  dsadb=os.getenv("DSADB_REVISION"), dsa=os.getenv("DSADB_DSA_REVISION"),
                  builds={}, samples=[], medians_ms={})
    setup = ("CREATE TABLE t(k INT PRIMARY KEY, bucket INT); CREATE INDEX by_bucket ON t(bucket); "
             f"INSERT INTO t SELECT value,value%{args.buckets} FROM generate_series(1,{args.rows})")
    with tempfile.TemporaryDirectory() as work:
        paths = {v: Path(work) / f"v{v}.dsix" for v in (1, 2)}
        for v, path in paths.items():
            _, ms, stats = invoke(args.binary, *memory, "--save-indexed", path,
                                  "--set", f"paged_secondary={int(v == 2)}", "-e", setup)
            with path.open("rb") as f:
                if f.read(8) != b"DSIX" + v.to_bytes(4, "little"):
                    raise RuntimeError(f"unexpected DSIX version for v{v}")
            invoke(args.binary, *memory, "--load", path, "--paged", "--integrity-check")
            report["builds"][v] = dict(create_and_save_ms=ms, file_bytes=path.stat().st_size, **stats)
        # Compare the same v2 file with the switch off and on. A full
        # scan is expected to decode every row, including on a miss.
        for r in range(args.repeat + 1):
            for hit in (True, False):
                bucket = (r * 31 + 1) % args.buckets if hit else args.buckets
                first = bucket or args.buckets
                expected = ([str(i) for i in range(first, args.rows + 1, args.buckets)] if hit else [])
                sql = f"SELECT k FROM t WHERE bucket={bucket} ORDER BY ROW_ID()"
                for enabled in ((1, 0) if r % 2 else (0, 1)):
                    result, ms, stats = invoke(args.binary, *memory, "--load", paths[2], "--paged",
                                               "--set", f"paged_secondary={enabled}", "--scan-stats", "-e", sql)
                    if result != ["k", *expected] or stats["base_rows"] != (len(expected) if enabled else args.rows):
                        raise RuntimeError(f"wrong answer or access path for {sql}, enabled={enabled}, {stats}")
                    if r:
                        report["samples"].append(dict(round=r, probe=bool(enabled), hit=hit, key=bucket,
                                                      elapsed_ms=ms, **stats))
        for probe in (True, False):
            for hit in (True, False):
                label = ("probe" if probe else "scan") + ("_hit" if hit else "_miss")
                report["medians_ms"][label] = statistics.median(
                    s["elapsed_ms"] for s in report["samples"] if s["hit"] == hit and s["probe"] == probe)
        if args.live_edits:
            # One entirely new key, one old key and one miss. Compare
            # identical persisted data, including open and log replay.
            store = Path(work) / "live"
            live = (*memory, "--database", store)
            on = ("--set", "paged_secondary=on")
            invoke(args.binary, *live, *on, "--vacuum-indexed", "-e", setup)
            n = args.live_edits
            _, write_ms, costs = invoke(args.binary, *live, *on, "--paged-write", "-e",
                                        f"UPDATE t SET bucket=-1 WHERE k<={n}")
            invoke(args.binary, *live, "--paged", "--integrity-check")
            sparse = n <= 4096 and (n <= 32 or n <= args.rows // 4)
            measured = []
            report["live"] = dict(edited=n, sparse=sparse, edit_ms=write_ms, edit_stats=costs,
                                  samples=measured, medians_ms={})
            first = (n // args.buckets + 1) * args.buckets
            for case, key, expected in (("moved", -1, range(1, n + 1)),
                                        ("old", 0, range(first, args.rows + 1, args.buckets)),
                                        ("miss", -2, ())):
                sql = f"SELECT k FROM t WHERE bucket={key} ORDER BY ROW_ID()"
                wanted = ["k", *map(str, expected)]
                for r in range(args.repeat + 1):
                    for enabled in ((1, 0) if r % 2 else (0, 1)):
                        result, ms, stats = invoke(args.binary, *live, "--paged", "--set",
                                                   f"paged_secondary={enabled}", "--scan-stats", "-e", sql)
                        rows = len(expected) if sparse and enabled and case == "old" else 0
                        if not enabled or not sparse:
                            rows = args.rows
                        if result != wanted or stats["base_rows"] != rows or stats["replacements"] != n:
                            raise RuntimeError(f"wrong live answer or counters for {sql}, {enabled=}, {stats}")
                        if r:
                            measured.append(dict(round=r, enabled=bool(enabled), case=case, elapsed_ms=ms, **stats))
                for enabled in (True, False):
                    label = ("on_" if enabled else "off_") + case
                    report["live"]["medians_ms"][label] = statistics.median(
                        s["elapsed_ms"] for s in measured if s["case"] == case and s["enabled"] == enabled)
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
