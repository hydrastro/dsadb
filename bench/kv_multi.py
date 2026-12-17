"""Matched one-commit comparison of cross-map TTL batches and legacy map calls."""
import argparse
import hashlib
import json
from pathlib import Path
import platform
import random
from statistics import median
import tempfile
from time import perf_counter_ns

from ranges import engine


NOW = "2040-01-01 00:00:00"
DEADLINE = "2040-01-01 00:00:20"
TABLES = ("a", "b", "p")


def commands(maps, rounds, width):
    for start in range(1, rounds * width + 1, width):
        keys = range(start, start + width)
        values = [k % 17 for k in keys]
        a, b, p = [maps[name] for name in TABLES]
        groups = [
            (a, [("put",k,v,10) for k,v in zip(keys,values)], [None] * width),
            (p, [("put",k,v) for k,v in zip(keys,values)], [None] * width),
            (b, [("put",k,v,10) for k,v in zip(keys,values)], [None] * width),
            (a, [("expire",k,20) for k in keys], [True] * width),
            (b, [("persist",k) for k in keys], [True] * width),
            (p, [("get",k) for k in keys], values),
        ]
        flat = [(m,op) for m,ops,_ in groups for op in ops]
        expected = [r for _,_,rs in groups for r in rs]
        yield groups, flat, expected


def run(dsadb, path, mode, strategy, rounds, width):
    paged = mode == "paged"
    with dsadb.connect(live=path) as init:
        for name in TABLES:
            expiry = ",e TIMESTAMP(6)" if name != "p" else ""
            init.execute(f"CREATE TABLE {name}(k INT PRIMARY KEY,v INT{expiry})")
        if paged:
            init.vacuum_indexed()
    total_ns = 0
    with dsadb.connect(live=path, paged_write=paged) as db:
        db.set_clock(NOW)
        maps = {name:db.kv(name,"k","v",expiry=None if name=="p" else "e") for name in TABLES}
        for groups, flat, expected in commands(maps, rounds, width):
            start = perf_counter_ns()
            if strategy == "cross-map":
                result = db.kv_apply(flat)
            else:
                db.execute("BEGIN")
                result = [value for m,ops,_ in groups for value in m.apply(ops)]
                db.execute("COMMIT")
            total_ns += perf_counter_ns() - start
            if result != expected:
                raise RuntimeError(f"batch result mismatch in {mode} {strategy}")
    rows = rounds * width
    with dsadb.connect(live=path, reader=True) as db:
        expected = [(k,k % 17) for k in range(1,rows+1)]
        for name in TABLES:
            if db.execute(f"SELECT k,v FROM {name} ORDER BY k") != expected:
                raise RuntimeError(f"reopen values mismatch in {mode} {strategy} {name}")
        if db.execute("SELECT COUNT(*) FROM a WHERE e=TIMESTAMP '"+DEADLINE+"'") != [(rows,)]:
            raise RuntimeError("reopen deadline mismatch")
        if db.execute("SELECT COUNT(*) FROM b WHERE e IS NULL") != [(rows,)]:
            raise RuntimeError("reopen persist mismatch")
    return dict(mode=mode, strategy=strategy, ns=total_ns, commits=rounds,
                operations=6*rounds*width, verified_rows=3*rows)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--module", type=Path)
    parser.add_argument("--output", type=Path)
    for name,value in (("rounds",20),("width",8),("repeat",5),("seed",2023)):
        parser.add_argument("--"+name, type=int, default=value)
    args = parser.parse_args()
    if min(args.rounds,args.width,args.repeat) < 1 or args.rounds*args.width > 10000:
        parser.error("use positive rounds, width and repeat, with up to 10000 rows per table")
    dsadb = engine(args.module)
    rng = random.Random(args.seed)
    samples = []
    with tempfile.TemporaryDirectory() as work:
        for repeat in range(1,args.repeat+1):
            pairs = [(m,s) for m in ("resident","paged") for s in ("cross-map","legacy")]
            rng.shuffle(pairs)
            for mode,strategy in pairs:
                sample = run(dsadb, str(Path(work)/f"{repeat}-{mode}-{strategy}"),
                             mode,strategy,args.rounds,args.width)
                samples.append(dict(repeat=repeat,**sample))
    medians = {}
    for mode in ("resident","paged"):
        medians[mode] = {}
        for strategy in ("cross-map","legacy"):
            values = [s["ns"]/1e6 for s in samples if s["mode"]==mode and s["strategy"]==strategy]
            medians[mode][strategy] = median(values)
    result = dict(options={k:v for k,v in vars(args).items() if k not in ("module","output")},
                  module_sha256=hashlib.sha256(Path(dsadb.__file__).read_bytes()).hexdigest(),
                  python=platform.python_version(), host=platform.platform(),
                  median_ms=medians, samples=samples)
    if args.output:
        with args.output.open("x", encoding="utf-8") as file:
            json.dump(result,file,indent=2)
            file.write("\n")
    print(json.dumps(medians,indent=2))


if __name__ == "__main__":
    main()
