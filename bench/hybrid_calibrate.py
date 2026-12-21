"""Where the hybrid planner's candidate choice crosses over, checked.

A window query with a price range, a text search and a point distance
(the shape of docs/hybrid-search.md) runs over a table whose terms are
skewed: one in every row, then 1/2, 1/10, 1/100 and 1/1000 of the rows,
and one in a tenth of the rows packed among the cheapest prices. For
each term, price ceiling and radius it runs with hybrid_candidates auto
and forced to each list (range, text, intersect, scan), checks that all
return the same rows, and reports auto's regret: its time over the
fastest forced one, and its choice's regret: the forced run of the
list it chose over the fastest (the same plan timed twice differs by
noise, which load makes larger). --background N runs N other processes
with the same queries meanwhile, as other clients would on the same
cores; --writes N changes N rows' terms, prices and points before each
case, so the indexes read their writes as they would among writers.
Before any list is timed each runs once, so that what one builds (a
point tree a long list steps on, say) is there for every list, auto
included: a cold tree's build is priced less the steps it kept from
being taken, so a query met often enough builds it too.

    python3 bench/hybrid_calibrate.py --module build/python/dsadb*.so
    python3 bench/hybrid_calibrate.py --module ... --rows 30000 --repeat 9 --background 2
"""
import argparse
import importlib.util
import multiprocessing
import random
import statistics
import sys
import time

QUERY = """SELECT id, region, COUNT(*) OVER (PARTITION BY region) AS n,
 SUM(price) OVER (PARTITION BY region ORDER BY v <-> '[0,0]', id ROWS UNBOUNDED PRECEDING),
 ROW_NUMBER() OVER (PARTITION BY region ORDER BY v <-> '[0,0]', id) AS pos
 FROM offers WHERE price <= ? AND to_tsvector('simple', body) @@ to_tsquery('simple', ?)
 AND ST_DWithin(site, ST_Point(0, 0), ?)
 QUALIFY pos BETWEEN 2 AND 4 ORDER BY region, pos, id"""
MODES = ["auto", "range", "text", "intersect", "scan"]
# Term, and the share of rows it is in (packed: among the cheapest prices).
TERMS = [("every", 1.0), ("half", 0.5), ("tenth", 0.1), ("hundredth", 0.01), ("thousandth", 0.001),
         ("cheap", 0.1)]


def load(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def build(dsadb, rows, seed):
    rng = random.Random(seed)
    prices = list(range(1, rows + 1))
    rng.shuffle(prices)
    db = dsadb.connect(memory_limit=512 << 20)
    db.execute("CREATE TABLE offers(id INTEGER PRIMARY KEY, region INTEGER, price INTEGER, body TEXT, "
               "site TEXT, v VECTOR(2))")
    batch = []
    for i in range(1, rows + 1):
        price = prices[i - 1]
        words = ["every"]
        for term, share in TERMS[1:5]:
            if rng.random() < share:
                words.append(term)
        if price <= rows // 10:
            words.append("cheap")
        x, y = rng.randint(-200, 200), rng.randint(-200, 200)
        batch.append((i, i % 5, price, " ".join(words), "POINT(%d %d)" % (x, y), "[%d,0]" % (i % 29)))
    db.executemany("INSERT INTO offers VALUES(?,?,?,?,?,?)", batch)
    db.execute("CREATE INDEX prices ON offers(price)")
    db.execute("CREATE INDEX words ON offers USING gin(to_tsvector('simple', body))")
    db.execute("CREATE INDEX points ON offers USING rtree(site)")
    return db


def ceilings(rows):
    out, c = [], 4
    while c < rows:
        out.append(c)
        c *= 4
    return out + [rows]


def background(path, rows, seed, stop):
    dsadb = load(path)
    db = build(dsadb, rows, seed)
    rng = random.Random(seed)
    while not stop.is_set():
        db.execute(QUERY, (rng.choice(ceilings(rows)), rng.choice(TERMS)[0], rng.choice([50, 1000])))


def churn(db, rng, rows, count):
    """count rows given other terms, prices and points, as writers would."""
    for _ in range(count):
        i = rng.randrange(1, rows + 1)
        words = ["every"] + [term for term, share in TERMS[1:5] if rng.random() < share]
        price = rng.randrange(1, rows + 1)
        if price <= rows // 10:
            words.append("cheap")
        db.execute("UPDATE offers SET price = ?, body = ?, site = ? WHERE id = ?",
                   (price, " ".join(words), "POINT(%d %d)" % (rng.randint(-200, 200), rng.randint(-200, 200)), i))


def timed(db, args, repeat):
    times = []
    rows = None
    for _ in range(repeat):
        start = time.perf_counter_ns()
        rows = db.execute(QUERY, args)
        times.append((time.perf_counter_ns() - start) / 1000)
    return statistics.median(times), rows


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--module", required=True, help="the built dsadb Python module")
    parser.add_argument("--rows", type=int, default=30000)
    parser.add_argument("--repeat", type=int, default=7, help="runs a measurement, the median kept")
    parser.add_argument("--background", type=int, default=0, help="other processes querying meanwhile")
    parser.add_argument("--seed", type=int, default=5)
    parser.add_argument("--writes", type=int, default=0, help="rows changed before each case")
    parser.add_argument("--quiet", action="store_true", help="the summary only")
    parser.add_argument("--set", action="append", default=[], metavar="NAME=VALUE",
                        help="a setting for the measured connection (hybrid_recheck_cost=64, say)")
    args = parser.parse_args()
    dsadb = load(args.module)
    db = build(dsadb, args.rows, args.seed)
    for item in args.set:
        name, value = item.split("=", 1)
        db.execute("SET %s = %s" % (name, value))
    stop = multiprocessing.Event()
    others = [multiprocessing.Process(target=background, args=(args.module, args.rows, args.seed + 1 + k, stop))
              for k in range(args.background)]
    for p in others:
        p.start()
    if others:
        time.sleep(2.0)
    regrets, choices, worst = [], [], []
    rng = random.Random(args.seed + 100)
    try:
        if not args.quiet:
            print("%-10s %7s %6s %8s %-5s" % ("term", "ceiling", "radius", "matches", "auto") +
                  "".join("%11s" % m for m in MODES) + "   regret")
        for term, _ in TERMS:
            for ceiling in ceilings(args.rows):
                for radius in (50, 1000):
                    if args.writes:
                        churn(db, rng, args.rows, args.writes)
                    a = (ceiling, term, radius)
                    results = {}
                    answer = None
                    for mode in MODES[:-1]:
                        db.execute("SET hybrid_candidates = " + mode)
                        db.execute(QUERY, a)
                    for mode in MODES:
                        db.execute("SET hybrid_candidates = " + mode)
                        db.execute(QUERY, a)
                        if mode == "auto":
                            stats = db.search_stats
                            chose = "".join(k[0] for k in ("range", "text", "spatial") if stats.get(k + "_used"))
                        us, got = timed(db, a, args.repeat)
                        if answer is None:
                            answer = got
                        elif got != answer:
                            raise AssertionError(("forced %s changed the answer" % mode, a))
                        results[mode] = us
                    best = min(results[m] for m in MODES[1:])
                    regret = results["auto"] / best
                    regrets.append(regret)
                    # A plan that read no list (an ordered walk, a scan) has
                    # no forced twin: its own time counts.
                    plan = {"r": "range", "t": "text", "rt": "intersect"}.get(chose.replace("s", ""))
                    choices.append(results[plan] / best if plan else regret)
                    fastest = min(MODES[1:], key=lambda m: results[m])
                    worst.append((regret, term, ceiling, radius, chose or "scan", fastest))
                    if not args.quiet:
                        print("%-10s %7d %6d %8d %-5s" % (term, ceiling, radius, len(answer), chose or "scan") +
                              "".join("%11.0f" % results[m] for m in MODES) + "   %5.2fx %s" % (regret, fastest))
    finally:
        stop.set()
        for p in others:
            p.join()
    db.execute("SET hybrid_candidates = auto")
    worst.sort(reverse=True)
    print("\n%d cases, %d background processes, %d writes a case: auto's regret median %.2fx, mean %.2fx, "
          "worst %.2fx" % (len(regrets), args.background, args.writes, statistics.median(regrets),
                           statistics.mean(regrets), max(regrets)))
    print("its choice's regret: median %.2fx, mean %.2fx, worst %.2fx, over 1.25x: %d"
          % (statistics.median(choices), statistics.mean(choices), max(choices), sum(c > 1.25 for c in choices)))
    print("auto over 1.25x: %d; the worst five:" % sum(r > 1.25 for r in regrets))
    for regret, term, ceiling, radius, chose, fastest in worst[:5]:
        print("  %5.2fx  term %-10s ceiling %6d radius %4d: auto read %-4s, %s was fastest"
              % (regret, term, ceiling, radius, chose, fastest))


if __name__ == "__main__":
    main()
