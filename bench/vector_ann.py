#!/usr/bin/env python3
"""Measure opt-in native cosine candidates against an exact Python oracle."""
import argparse
import ctypes as C
import hashlib
import json
import math
from pathlib import Path
import platform
import random
import statistics
import time


class Hit(C.Structure):
    _fields_ = [("id", C.c_long), ("distance", C.c_double)]


class Options(C.Structure):
    _fields_ = [("hamming_radius", C.c_uint), ("max_candidates", C.c_size_t)]


class Stats(C.Structure):
    _fields_ = [("indexed", C.c_size_t), ("buckets_probed", C.c_size_t), ("examined", C.c_size_t)]


class Memory(C.Structure):
    _fields_ = [("used", C.c_size_t), ("peak", C.c_size_t), ("limit", C.c_size_t)]


def library(path):
    lib = C.CDLL(str(path.resolve()))
    ptr, sz, txt, P = C.c_void_p, C.c_size_t, C.c_char_p, C.POINTER
    signatures = {
        "open": (C.c_int, ptr, P(ptr)), "close": (C.c_int, ptr),
        "prepare": (C.c_int, ptr, txt, P(ptr)), "execute": (C.c_int, ptr),
        "finalize": (None, ptr), "reset": (None, ptr),
        "bind_integer": (C.c_int, ptr, sz, C.c_long),
        "bind_text": (C.c_int, ptr, sz, txt, sz),
        "memory_stats": (None, ptr, P(Memory)),
        "vector_knn_build": (C.c_int, ptr, sz, C.c_uint, sz, P(ptr)),
        "vector_knn_search": (C.c_int, ptr, P(C.c_double), sz, sz, P(Options), P(Hit), P(sz), P(Stats)),
        "vector_knn_free": (None, ptr),
        "status_name": (txt, C.c_int),
    }
    for name, (returns, *takes) in signatures.items():
        fn = getattr(lib, "db_" + name)
        fn.restype, fn.argtypes = returns, takes
    return lib


def check(lib, operation, status):
    if status != 0:
        raise RuntimeError(f"{operation}: {lib.db_status_name(status).decode()}")


def prepare(lib, db, sql):
    stmt = C.c_void_p()
    check(lib, sql, lib.db_prepare(db, sql.encode(), C.byref(stmt)))
    return stmt


def execute(lib, db, sql):
    stmt = prepare(lib, db, sql)
    try:
        check(lib, sql, lib.db_execute(stmt))
    finally:
        lib.db_finalize(stmt)


def argument_parser():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--library", type=Path, default=Path("build/libdsadb.so"))
    p.add_argument("--rows", type=int, default=3000)
    p.add_argument("--dimensions", type=int, default=16)
    p.add_argument("--queries", type=int, default=32)
    p.add_argument("--k", type=int, default=10)
    p.add_argument("--bits", type=int, default=10)
    p.add_argument("--radius", type=int, nargs="+", choices=(0, 1, 2), default=[0, 1, 2])
    p.add_argument("--candidates", type=int, nargs="+", default=[64, 256])
    p.add_argument("--seed", type=int, default=2023)
    p.add_argument("--distribution", choices=("clustered", "uniform"), default="clustered")
    a = p.parse_args()
    if not 1 <= a.dimensions <= 16000 or not 1 <= a.bits <= 16 or not 1 <= a.k <= a.rows <= 2147483647:
        p.error("expected 1 <= dimensions <= 16000, 1 <= bits <= 16 and 1 <= k <= rows <= INTEGER_MAX")
    if min(a.candidates) <= 0 or a.queries <= 0:
        p.error("expected positive candidate caps and query count")
    return a


def cosine(a, b, na, nb):
    return min(2.0, max(0.0, 1.0 - math.fsum(x*y for x, y in zip(a, b)) / (na*nb)))


def nearby(lhs, rhs):
    return math.isclose(lhs, rhs, rel_tol=1e-12, abs_tol=1e-12)


def run(a, lib, db, index, data, queries, retained_bytes, build_ns):
    profiles = [None] + [Options(r, cap) for r in a.radius for cap in a.candidates]
    results = [{"times": [], "recall": [], "examined": [], "missing": 0} for _ in profiles]
    unit_data = [(i, v, math.hypot(*v)) for i, v in data]
    unit_data = [(i, v, n) for i, v, n in unit_data if n != 0]
    hits = (Hit * a.k)()
    # Cycle profile order across queries so exact isn't always measured first.
    for qnum, q in enumerate(queries):
        qn = math.hypot(*q)
        scores = {i: cosine(v, q, n, qn) for i, v, n in unit_data}
        truth = sorted(scores, key=lambda i: (scores[i], i))[:a.k]
        q_buf = (C.c_double * len(q))(*q)
        for turn in range(len(profiles)):
            pidx = (turn + qnum) % len(profiles)
            option = profiles[pidx]
            opts = C.byref(option) if option is not None else None
            count, stats = C.c_size_t(), Stats()
            started = time.perf_counter_ns()
            status = lib.db_vector_knn_search(index, q_buf, len(q), a.k, opts, hits,
                                             C.byref(count), C.byref(stats))
            elapsed = time.perf_counter_ns() - started
            check(lib, "nearest vectors", status)
            ids = {hits[i].id for i in range(count.value)}
            assert len(ids) == count.value <= len(truth)
            assert stats.indexed == len(scores)
            for i in range(count.value):
                got = hits[i]
                assert got.id in scores and nearby(got.distance, scores[got.id]), (got.id, got.distance)
                if i:
                    previous = hits[i-1]
                    assert (previous.distance, previous.id) <= (got.distance, got.id)
                if option is None:
                    assert nearby(got.distance, scores[truth[i]]), (got.id, truth[i])
            if option is None:
                assert count.value == len(truth) and stats.examined == len(scores)
            else:
                assert stats.examined <= option.max_candidates
            r = results[pidx]
            r["times"].append(elapsed)
            r["recall"].append(len(ids.intersection(truth)) / len(truth) if truth else 1.0)
            r["examined"].append(stats.examined)
            r["missing"] += len(truth) - count.value
    report = []
    for option, r in zip(profiles, results):
        samples = sorted(r["times"])
        report.append(dict(
            mode="exhaustive" if option is None else "SimHash candidates",
            radius=None if option is None else option.hamming_radius,
            cap=None if option is None else option.max_candidates,
            checked_queries=len(samples), p50_ns=samples[math.ceil(.50*len(samples))-1],
            p95_ns=samples[math.ceil(.95*len(samples))-1], p99_ns=samples[math.ceil(.99*len(samples))-1],
            mean_recall_at_k=statistics.fmean(r["recall"]), min_recall_at_k=min(r["recall"]),
            median_examined=statistics.median(r["examined"]), missing_slots=r["missing"]))
    params = vars(a).copy()
    params["library"] = str(params["library"])
    return dict(parameters=params, build_ns=build_ns, retained_bytes=retained_bytes,
                library_sha256=hashlib.sha256(a.library.read_bytes()).hexdigest(),
                script_sha256=hashlib.sha256(Path(__file__).read_bytes()).hexdigest(),
                machine=platform.machine(), platform=platform.platform(), python=platform.python_version(),
                recall="Oracle ID overlap divided by the exact result size, including unfilled slots. "
                       "Exact tie-boundary IDs can differ due to rounding.",
                timing="In-memory C API through ctypes; includes the call, excludes data load and oracle.",
                metric="cosine", results=report)


def main():
    a = argument_parser()
    rng = random.Random(a.seed)
    centers = [[rng.uniform(-1, 1) for _ in range(a.dimensions)] for _ in range(8)]

    def vector():
        if a.distribution == "clustered":
            return [x + rng.uniform(-.18, .18) for x in rng.choice(centers)]
        return [rng.uniform(-1, 1) for _ in range(a.dimensions)]

    data = [(i, [0.0]*a.dimensions if i % 97 == 0 else vector()) for i in range(1, a.rows + 1)]
    queries = [vector() for _ in range(a.queries)]
    lib = library(a.library)
    db, index = C.c_void_p(), C.c_void_p()
    check(lib, "open", lib.db_open(None, C.byref(db)))
    try:
        execute(lib, db, f"CREATE TABLE vectors (id INTEGER PRIMARY KEY, vec VECTOR({a.dimensions}))")
        execute(lib, db, "BEGIN")
        insert = prepare(lib, db, "INSERT INTO vectors VALUES (?,?)")
        try:
            for i, v in data:
                raw = json.dumps(v, separators=(",", ":")).encode()
                check(lib, "bind id", lib.db_bind_integer(insert, 1, i))
                check(lib, "bind vector", lib.db_bind_text(insert, 2, raw, len(raw)))
                check(lib, "insert", lib.db_execute(insert))
                lib.db_reset(insert)
        finally:
            lib.db_finalize(insert)
        execute(lib, db, "COMMIT")
        before, after = Memory(), Memory()
        lib.db_memory_stats(db, C.byref(before))
        projection = prepare(lib, db, "SELECT id,vec FROM vectors")
        try:
            started = time.perf_counter_ns()
            check(lib, "build", lib.db_vector_knn_build(projection, a.dimensions, a.bits, a.rows, C.byref(index)))
            build_ns = time.perf_counter_ns() - started
        finally:
            lib.db_finalize(projection)
        lib.db_memory_stats(db, C.byref(after))
        report = run(a, lib, db, index, data, queries, after.used-before.used, build_ns)
        print(json.dumps(report, indent=2, allow_nan=False))
    finally:
        lib.db_vector_knn_free(index)
        check(lib, "close", lib.db_close(db))


if __name__ == "__main__":
    main()
