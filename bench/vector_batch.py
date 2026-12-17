#!/usr/bin/env python3
"""Pair scalar and batched Python calls over the same retained vector index."""
import argparse
import hashlib
import json
import math
from pathlib import Path
import platform
import random
import statistics
import time

from vector_metrics import load_module


def arguments():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--module", type=Path, help="DSADB CPython module (default: build/python)")
    p.add_argument("--rows", type=int, default=128)
    p.add_argument("--dimensions", type=int, default=16)
    p.add_argument("--queries", type=int, default=64)
    p.add_argument("--batch-size", type=int, default=32)
    p.add_argument("--k", type=int, default=8)
    p.add_argument("--repeat", type=int, default=11)
    p.add_argument("--radius", type=int, choices=(0, 1, 2), default=1)
    p.add_argument("--max-candidates", type=int, default=32)
    p.add_argument("--seed", type=int, default=2023)
    p.add_argument("--distribution", choices=("clustered", "uniform"), default="uniform")
    p.add_argument("--filter", choices=("all", "tenant", "hybrid"), default="all",
                   help="build from all rows, a bound tenant, or a bound tenant + range + text + point filter")
    p.add_argument("--tenant", type=int, default=1)
    p.add_argument("--price-ceiling", type=int, default=7500)
    p.add_argument("--indexes", action="store_true", help="declare scalar, text and point indexes before filtering")
    a = p.parse_args()
    if not 1 <= a.dimensions <= 16000 or not 1 <= a.batch_size <= 64 or not 1 <= a.k <= 10000:
        p.error("expected 1..16000 dimensions, batch size 1..64 and k in 1..10000")
    if min(a.rows, a.queries, a.repeat, a.max_candidates) < 1:
        p.error("rows, queries, repeat and max-candidates must be positive")
    if not 0 <= a.tenant <= 3 or not 0 <= a.price_ceiling <= 9999:
        p.error("tenant must be 0..3 and price-ceiling 0..9999")
    if min(a.batch_size, a.queries) * a.dimensions > 262144 or (
        min(a.batch_size, a.queries) * min(a.rows, a.k) > 65536
    ):
        p.error("batch exceeds the Python coordinate or result limit")
    if a.module is None:
        modules = sorted((Path(__file__).resolve().parents[1] / "build/python").glob("dsadb*.so"))
        if len(modules) != 1:
            p.error("run make python or specify --module")
        a.module = modules[0]
    return a


def fixture(a):
    rng = random.Random(a.seed)
    centers = [[rng.uniform(-1., 1.) for _ in range(a.dimensions)] for _ in range(8)]

    def vector():
        if a.distribution == "clustered":
            return [x + rng.uniform(-.18, .18) for x in rng.choice(centers)]
        return [rng.uniform(-1., 1.) for _ in range(a.dimensions)]

    rows = [(i, [0.]*a.dimensions if i % 31 == 0 else vector()) for i in range(1, a.rows + 1)]
    queries = [vector() for _ in range(a.queries)]
    return rows, queries


def metadata(row_id):
    tenant = row_id % 4
    cents = (row_id * 997) % 10000
    body = ("city bike", "rural bus", "train fare")[row_id // 4 % 3]
    x = 5 + row_id * 7 % 21
    y = 35 + row_id * 13 % 21
    return tenant, cents, body, x, y


def visible(row_id, a):
    if a.filter == "all":
        return True
    tenant, cents, body, x, y = metadata(row_id)
    if a.filter == "tenant":
        return tenant == a.tenant
    return (tenant == a.tenant and cents <= a.price_ceiling and
            body == "city bike" and 10 < x < 20 and 40 < y < 50)


def projection(a, id_only=False):
    sql = "SELECT id FROM vectors" if id_only else "SELECT id,vec FROM vectors"
    if a.filter == "all":
        return sql, ()
    sql += " WHERE tenant=?"
    if a.filter == "tenant":
        return sql, (a.tenant,)
    sql += """ AND cents<=?
    AND to_tsvector('simple',body) @@ to_tsquery('simple',?)
    AND ST_Within(ST_GeomFromText(site,4326),ST_MakeEnvelope(10,40,20,50,4326))"""
    return sql, (a.tenant, a.price_ceiling, "bike")


def truth(rows, queries, k):
    units = []
    for i, vector in rows:
        norm = math.hypot(*vector)
        if norm:
            units.append((i, [x/norm for x in vector]))
    expected = []
    for query in queries:
        norm = math.hypot(*query)
        q = [x/norm for x in query]
        distances = {i: min(2., max(0., 1. - math.fsum(x*y for x, y in zip(q, v)))) for i, v in units}
        exact = sorted(distances, key=lambda i: (distances[i], i))[:k]
        expected.append((distances, exact))
    return expected


def validate(output, expected, cap):
    assert len(output) == len(expected)
    overlap, work, returned = [], 0, 0
    for (hits, stats), (distances, exact) in zip(output, expected):
        ids = {i for i, _ in hits}
        assert len(ids) == len(hits) <= len(exact)
        assert stats["indexed"] == len(distances)
        assert hits == sorted(hits, key=lambda hit: (hit[1], hit[0]))
        for pos, (i, score) in enumerate(hits):
            assert math.isclose(score, distances[i], rel_tol=1e-12, abs_tol=1e-12)
            if cap is None:
                assert math.isclose(score, distances[exact[pos]], rel_tol=1e-12, abs_tol=1e-12)
        if cap is None:
            assert stats["examined"] == len(distances) and len(hits) == len(exact)
        else:
            assert stats["examined"] <= cap
        overlap.append(len(ids.intersection(exact))/len(exact) if exact else 1.0)
        work += stats["examined"]
        returned += len(hits)
    return dict(mean_id_recall_at_k=statistics.fmean(overlap), total_examined_per_sweep=work,
                total_hits_per_sweep=returned)


def sample(fn):
    start = time.perf_counter_ns()
    rows = fn()
    return rows, time.perf_counter_ns() - start


def percentile(samples, ratio):
    return sorted(samples)[math.ceil(len(samples)*ratio)-1]


def paired(a, index, queries, expected, opts):
    batches = [queries[i:i+a.batch_size] for i in range(0, len(queries), a.batch_size)]

    def scalar():
        return [index.search(q, k=a.k, **opts) for q in queries]

    def batched():
        return [result for group in batches for result in index.search_many(group, k=a.k, **opts)]

    reference = scalar()
    assert reference == batched()
    stats = validate(reference, expected, opts.get("max_candidates"))
    times = {"scalar": [], "batch": []}
    for r in range(a.repeat):
        methods = [("scalar", scalar), ("batch", batched)]
        if r % 2:
            methods.reverse()
        for name, run in methods:
            actual, ns = sample(run)
            assert actual == reference
            times[name].append(ns)
    digest = hashlib.sha256(json.dumps(reference, sort_keys=True, separators=(",", ":"), allow_nan=False).encode())
    return dict(mode="approximate" if opts else "exact", **stats, options=opts, result_sha256=digest.hexdigest(),
                scalar_calls_per_sweep=len(queries), batch_calls_per_sweep=len(batches),
                scalar_sweep_p50_ns=percentile(times["scalar"], .50),
                scalar_sweep_p95_ns=percentile(times["scalar"], .95),
                batch_sweep_p50_ns=percentile(times["batch"], .50),
                batch_sweep_p95_ns=percentile(times["batch"], .95))


def main():
    a = arguments()
    dsadb = load_module(a.module)
    rows, queries = fixture(a)
    eligible = [(i, vector) for i, vector in rows if visible(i, a)]
    expected = truth(eligible, queries, a.k)
    sql, binds = projection(a)
    with dsadb.connect(memory_limit=256 << 20) as db:
        db.execute(f"CREATE TABLE vectors(id INTEGER PRIMARY KEY, vec VECTOR({a.dimensions}), "
                   "tenant INTEGER, cents INTEGER, body TEXT, site TEXT)")
        db.execute("BEGIN")
        db.executemany("INSERT INTO vectors VALUES (?,?,?,?,?,?)",
                       [(i, vector, tenant, cents, body, f"POINT({x} {y})")
                        for i, vector in rows for tenant, cents, body, x, y in (metadata(i),)])
        db.execute("COMMIT")
        if a.indexes:
            db.execute("CREATE INDEX vector_price ON vectors(cents)")
            db.execute("CREATE INDEX vector_terms ON vectors USING gin(to_tsvector('simple',body))")
            db.execute("CREATE INDEX vector_site ON vectors USING rtree(ST_GeomFromText(site,4326))")
            db.execute("SET hybrid_search=on")
        plan = db.execute("EXPLAIN " + sql, binds)
        before = db.memory_stats["used"]
        started = time.perf_counter_ns()
        with db.vector_index(sql, a.dimensions, a.rows, params=binds) as index:
            build_ns = time.perf_counter_ns() - started
            db_bytes_delta_after_build = db.memory_stats["used"] - before
            results = [paired(a, index, queries, expected, opts) for opts in (
                {}, dict(radius=a.radius, max_candidates=a.max_candidates))]
        # Check the whole SQL slice, not just rows that happened to be in
        # a returned top-k. Run it after timing so it cannot warm indexes.
        ids_sql, ids_binds = projection(a, id_only=True)
        assert sorted(db.execute(ids_sql, ids_binds)) == [(i,) for i, _ in eligible]
    params = vars(a).copy()
    params["module"] = str(a.module)
    print(json.dumps(dict(options=params, python=platform.python_version(), platform=platform.platform(),
                          module_sha256=hashlib.sha256(a.module.read_bytes()).hexdigest(),
                          script_sha256=hashlib.sha256(Path(__file__).read_bytes()).hexdigest(),
                          projection=dict(sql=sql, bindings=binds, explain=plan, sql_rows=len(eligible), membership_checked=True),
                          build_ns=build_ns, db_bytes_delta_after_build=db_bytes_delta_after_build,
                          note="Single-process paired sweeps, same ephemeral index and queries; "
                               "setup and oracle excluded. ID recall can differ at ties. "
                               "Batching changes calls, not native candidate or distance work. "
                               "Filters apply when building the projection, not during ANN search.",
                          results=results), indent=2, allow_nan=False))


if __name__ == "__main__":
    main()
