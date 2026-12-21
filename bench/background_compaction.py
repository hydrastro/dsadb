"""Commit latency while a store compacts itself (compact_ratio): with
compaction_background off, the commit that starts a compaction waits for
all of it; on, the writer forks and goes on.

Each run seeds a store with --rows rows (a third deleted), sets
compact_ratio = 1, and runs random single-row updates for --seconds,
timing each one. With --paged the store is a paged writer's (a live
index, the rows on pages), and the compaction is a VACUUM (BACKGROUND)
or a VACUUM after a third of the time, timed as a statement too.

Usage: python3 bench/background_compaction.py MODULE [--rows N] [--seconds S] [--paged]
"""

import argparse
import importlib.util
import os
import random
import tempfile
import time

parser = argparse.ArgumentParser()
parser.add_argument("module")
parser.add_argument("--rows", type=int, default=300000)
parser.add_argument("--seconds", type=float, default=30.0)
parser.add_argument("--paged", action="store_true")
args = parser.parse_args()

spec = importlib.util.spec_from_file_location("dsadb", args.module)
dsadb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dsadb)


def seed(path, rows, paged):
    with dsadb.connect(live=path, memory_limit=1 << 32) as db:
        db.execute("CREATE TABLE t(k INT PRIMARY KEY, v INT, s TEXT)")
        db.execute("INSERT INTO t SELECT value, value, 'row ' || CAST(value AS TEXT) FROM generate_series(0, %d)"
                   % (rows - 1))
        db.execute("DELETE FROM t WHERE k % 3 = 0")
        if paged:
            db.vacuum_indexed()


def connect(path, paged):
    if paged:
        return dsadb.connect(live=path, paged_write=True, memory_limit=1 << 28)
    return dsadb.connect(live=path, memory_limit=1 << 32)


def percentile(sorted_values, p):
    return sorted_values[min(len(sorted_values) - 1, int(len(sorted_values) * p))]


def run(mode, rows, seconds, paged):
    with tempfile.TemporaryDirectory(dir=os.environ.get("TMPDIR")) as work:
        path = os.path.join(work, "db")
        seed(path, rows, paged)
        rng = random.Random(5)
        times = []
        with connect(path, paged) as db:
            db.execute("SET compaction_background = %s" % mode)
            db.execute("SET compact_ratio = %d" % (0 if paged else 1))
            keys = [k for k in range(rows) if k % 3]
            vacuum = "VACUUM (BACKGROUND)" if mode == "on" else "VACUUM"
            start = time.perf_counter()
            while time.perf_counter() - start < seconds:
                t0 = time.perf_counter()
                if vacuum and paged and t0 - start > seconds / 3:
                    db.execute(vacuum)
                    vacuum = None
                else:
                    k = keys[rng.randrange(len(keys))]
                    db.execute("UPDATE t SET v = v + 1 WHERE k = ?", (k,))
                times.append(time.perf_counter() - t0)
            elapsed = time.perf_counter() - start
            stats = db.compaction_stats
        times.sort()
        slow = sum(1 for x in times if x > 0.05)
        print("compaction_background=%-3s  %8.0f updates/s  p50 %.3f ms  p99 %.3f ms  p99.9 %.3f ms  "
              "max %.1f ms  over 50 ms: %d  background: %d finished, start %.1f ms, switch %.1f ms, "
              "%d segments copied"
              % (mode, len(times) / elapsed, percentile(times, 0.5) * 1e3, percentile(times, 0.99) * 1e3,
                 percentile(times, 0.999) * 1e3, times[-1] * 1e3, slow, stats["finished"], stats["start_ms"],
                 stats["stall_ms"], stats["segments"]), flush=True)


for mode in ("off", "on"):
    run(mode, args.rows, args.seconds, args.paged)
