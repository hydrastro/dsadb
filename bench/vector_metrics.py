#!/usr/bin/env python3
"""Measure exact vector top-k against an independently ranked Python scan."""
import argparse
import hashlib
import importlib.util
import json
import math
import platform
import random
import statistics
import time
from pathlib import Path


OPERATORS = {"l2": "<->", "l1": "<+>", "cosine": "<=>", "inner": "<#>"}
PROFILES = ("plain", "hnsw-declaration", "ivfflat-declaration")


def arguments():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--module", type=Path, help="DSADB CPython module (default: build/python)")
    parser.add_argument("--rows", type=int, default=4000)
    parser.add_argument("--dimensions", type=int, default=32)
    parser.add_argument("--queries", type=int, default=12)
    parser.add_argument("--repeat", type=int, default=3)
    parser.add_argument("--warmup", type=int, default=3)
    parser.add_argument("--k", type=int, default=10)
    parser.add_argument("--memory-mib", type=int, default=256)
    parser.add_argument("--seed", type=int, default=2023)
    parser.add_argument("--distribution", choices=("clustered", "uniform"), default="clustered")
    parser.add_argument("--profiles", nargs="+", choices=PROFILES, default=list(PROFILES))
    parser.add_argument("--metrics", nargs="+", choices=list(OPERATORS), default=list(OPERATORS))
    parser.add_argument("--samples", action="store_true", help="include all timings in JSON")
    a = parser.parse_args()
    if not 1 <= a.dimensions <= 16000:
        parser.error("--dimensions must be between 1 and 16000")
    if min(a.rows, a.queries, a.repeat, a.k, a.memory_mib) < 1 or a.warmup < 0:
        parser.error("rows, queries, repeat, k and memory must be positive; warmup may be zero")
    if len(set(a.profiles)) != len(a.profiles) or len(set(a.metrics)) != len(a.metrics):
        parser.error("supply unique profiles and metrics")
    if a.module is None:
        modules = sorted((Path(__file__).resolve().parents[1] / "build/python").glob("dsadb*.so"))
        if len(modules) != 1:
            parser.error("run make python or specify --module")
        a.module = modules[0]
    return a


def load_module(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"not a DSADB extension: {path}")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def fixture(a):
    rng = random.Random(a.seed)
    centers = [[rng.randrange(-64, 65) for _ in range(a.dimensions)] for _ in range(8)]

    def vector():
        if a.distribution == "clustered":
            return [float(x + rng.randrange(-8, 9)) for x in rng.choice(centers)]
        return [float(rng.randrange(-72, 73)) for _ in range(a.dimensions)]

    zero = [0.0] * a.dimensions
    data = [(i, None if i % 127 == 0 else zero if i % 113 == 0 else vector())
            for i in range(1, a.rows + 1)]
    queries = [vector() for _ in range(a.warmup + a.queries)]
    return data, queries


def exact_score(metric, x, y, nx=None, ny=None):
    if metric == "l2":
        return math.dist(x, y)
    if metric == "l1":
        return math.fsum(abs(a - b) for a, b in zip(x, y))
    dot = math.fsum(a * b for a, b in zip(x, y))
    if metric == "inner":
        return -dot
    if not nx or not ny:
        return None
    return min(2.0, max(0.0, 1.0 - dot / (nx * ny)))


def reference(data, query, metric, k):
    query_norm = math.hypot(*query) if metric == "cosine" else None
    scores = {i: exact_score(metric, v, query, norm, query_norm) for i, v, norm in data}
    order = sorted(scores, key=lambda i: (scores[i] is None, scores[i], i))[:k]
    return scores, order


def equivalent(got, want):
    if got is None or want is None:
        return got is want
    return math.isclose(got, want, rel_tol=1e-12, abs_tol=1e-12)


def check(got, expected):
    scores, order = expected
    ids = {i for i, _ in got}
    if len(got) != len(order) or len(ids) != len(got):
        raise AssertionError((got, order))
    for (i, result), want in zip(got, order):
        # Validate both the item's actual distance and the kth score
        # frontier. A near-tie is not penalized for a different ID.
        if i not in scores or not equivalent(result, scores[i]) or not equivalent(scores[i], scores[want]):
            raise AssertionError((i, result, want, scores.get(i), scores[want]))
    return len(ids.intersection(order)) / len(order)


def setup(a, module, data, profile, metric):
    db = module.connect(memory_limit=a.memory_mib << 20)
    try:
        db.execute(f"CREATE TABLE vectors (id INTEGER PRIMARY KEY, vec VECTOR({a.dimensions}))")
        start = time.perf_counter_ns()
        db.execute("BEGIN")
        db.executemany("INSERT INTO vectors VALUES (?,?)", data)
        db.execute("COMMIT")
        loaded = time.perf_counter_ns()
        # A declaration is not an ANN engine. No advertised L1 opclass
        # here: use the L2 declaration as an exact compatibility control.
        if profile != "plain":
            method = "hnsw" if profile == "hnsw-declaration" else "ivfflat"
            opclass = {"cosine": "vector_cosine_ops", "inner": "vector_ip_ops"}.get(metric, "vector_l2_ops")
            db.execute(f"CREATE INDEX vd ON vectors USING {method} (vec {opclass})")
        return db, loaded - start, time.perf_counter_ns() - loaded
    except BaseException:
        db.close()
        raise


def percentile(samples, p):
    return sorted(samples)[math.ceil(len(samples) * p) - 1]


def measure(a, module, data, queries, truth, profile, metric):
    db, load_ns, ddl_ns = setup(a, module, data, profile, metric)
    samples, overlap, calls = [], [], []
    sql = (f"SELECT id, vec {OPERATORS[metric]} ? AS distance FROM vectors "
           "WHERE vec IS NOT NULL ORDER BY distance NULLS LAST, id LIMIT ?")
    try:
        for index, (query, expected) in enumerate(zip(queries, truth)):
            for _ in range(1 if index < a.warmup else a.repeat):
                start = time.perf_counter_ns()
                got = db.execute(sql, (query, a.k))
                elapsed = time.perf_counter_ns() - start
                try:
                    score = check(got, expected)
                except AssertionError as error:
                    raise AssertionError(f"{metric}/{profile}: query {index}: {error}") from error
                if index >= a.warmup:
                    samples.append(elapsed)
                    overlap.append(score)
                    stat = getattr(db, "search_stats", None)
                    if stat and not stat.get("redacted") and "distance_calls" in stat:
                        calls.append(stat["distance_calls"])
    finally:
        db.close()
    result = dict(metric=metric, profile=profile, k=a.k,
                  load_ns=load_ns, declaration_ns=ddl_ns,
                  oracle_rank_checks_passed=len(samples), exact_id_overlap_at_k=statistics.fmean(overlap),
                  median_distance_calls=statistics.median(calls) if calls else None,
                  p50_ns=percentile(samples, .50),
                  p95_ns=percentile(samples, .95),
                  p99_ns=percentile(samples, .99), sql=sql)
    if a.samples:
        result["samples_ns"] = samples
    return result


def main():
    a = arguments()
    module = load_module(a.module)
    data, queries = fixture(a)
    results = []
    for metric in a.metrics:
        having_vector = [(i, v, math.hypot(*v) if metric == "cosine" else None)
                         for i, v in data if v is not None]
        truth = [reference(having_vector, query, metric, a.k) for query in queries]
        for profile in a.profiles:
            results.append(measure(a, module, data, queries, truth, profile, metric))
    options = vars(a).copy()
    options["module"] = str(a.module)
    print(json.dumps(dict(
        mode="embedded Python, cached statements, single client, in memory, exact",
        warning="HNSW and IVFFlat profiles are declarations only. This is not an ANN benchmark.",
        notes="Exact ID overlap can be below one at near-ties; item distances and rank scores "
              "must match the oracle within tolerance or the run fails. Timings include binding "
              "and result conversion, but not setup or Python oracle verification.",
        module_sha256=hashlib.sha256(a.module.read_bytes()).hexdigest(),
        script_sha256=hashlib.sha256(Path(__file__).read_bytes()).hexdigest(),
        machine=platform.machine(), platform=platform.platform(), python=platform.python_version(),
        options=options, results=results), indent=2, allow_nan=False))


if __name__ == "__main__":
    main()
