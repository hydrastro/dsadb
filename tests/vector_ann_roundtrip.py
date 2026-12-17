#!/usr/bin/env python3
"""Check that vector rows survive storage and logical restore; ANN handles do not.

The expected rankings are computed from the original Python fixture, never
from copies that passed through persistence. The two routes under test are
dsadb.VectorIndex and the public C API called through ctypes.
"""
import ctypes as C
import importlib.util
import math
from pathlib import Path
import random
import subprocess
import sys
import tempfile

from vector_ann import fails, load


DIM = 6
LIMIT = 9
PARTITION = 7
PROJECTION = "SELECT id,embedding FROM vector_items WHERE partition_id=?"
QUERIES = ([1., 0., 0., 0., 0., 0.], [0., 1., -1., 0., 0., 0.], [1., 1., 1., 1., 1., 1.])
# radius, cap; None means the exact route, never an approximate fallback.
MODES = (None, (0, 3), (2, 31))


def fixture():
    rng = random.Random(2023)
    records = {-12: (PARTITION, [1.75e308, 1e-300, 0., 0., 0., 0.], True)}
    for i in range(-10, 182):
        partition = PARTITION if i % 4 else 8
        visible = i % 3 != 0
        if i % 17 == 0:
            vector = None
        elif i % 19 == 0:
            vector = [0.] * DIM
        elif i % 2:
            vector = [rng.uniform(-1., 1.) for _ in range(DIM)]
        else:
            vector = [i % 5 + rng.uniform(-.08, .08) for _ in range(DIM)]
        records[i] = (partition, vector, visible)
    return records


def oracle(records):
    out = []
    for query in QUERIES:
        nq = math.hypot(*query)
        scores = {}
        for i, (part, vector, _) in records.items():
            if part != PARTITION or vector is None:
                continue
            nv = math.hypot(*vector)
            if nv:
                dot = math.fsum((x/nv)*(y/nq) for x, y in zip(vector, query))
                scores[i] = min(2., max(0., 1. - dot))
        out.append((scores, sorted(scores.values())[:LIMIT]))
    return out


def close_score(got, expected):
    return math.isclose(got, expected, rel_tol=1e-12, abs_tol=1e-12)


def check_result(hits, stats, mode, truth):
    scores, ranked = truth
    ids = [row for row, _ in hits]
    assert len(set(ids)) == len(ids) <= LIMIT
    assert hits == sorted(hits, key=lambda row: (row[1], row[0]))
    assert stats["indexed"] == len(scores)
    for i, distance in hits:
        assert i in scores and close_score(distance, scores[i]), (i, distance, scores.get(i))
    if mode is None:
        assert len(hits) == len(ranked)
        assert [close_score(row[1], rank) for row, rank in zip(hits, ranked)] == [True] * len(ranked)
        assert stats["examined"] == len(scores) and stats["buckets_probed"] == 0
    else:
        radius, cap = mode
        assert len(hits) <= stats["examined"] <= cap
        # With 8 signature bits, a two-bit neighborhood has at most 37 buckets.
        assert 0 < stats["buckets_probed"] <= (1 if radius == 0 else 37)
    return tuple(ids)


def make_sources(dsadb, cli, tmp):
    live, snapshot, restored = (tmp / name for name in ("live", "vectors.snap", "restored.snap"))
    old = fixture()
    new = old.copy()
    new[-12] = (PARTITION, [-1., 0., 0., 0., 0., 0.], True)
    new[201] = (PARTITION, [1., 0., 0., 0., 0., 0.], True)
    with dsadb.connect(live=str(live)) as db:
        db.execute(f"CREATE TABLE vector_items(id INTEGER PRIMARY KEY, partition_id INTEGER NOT NULL,"
                   f" embedding VECTOR({DIM}), visible BOOLEAN NOT NULL)")
        db.execute("BEGIN")
        db.executemany("INSERT INTO vector_items VALUES (?,?,?,?)", [(i, *row) for i, row in old.items()])
        db.execute("COMMIT")
        db.execute("CREATE ROLE vector_reader")
        db.execute("GRANT SELECT ON vector_items TO vector_reader")
        db.execute("ALTER TABLE vector_items ENABLE ROW LEVEL SECURITY")
        db.execute("CREATE POLICY only_visible ON vector_items FOR SELECT TO vector_reader "
                   "USING (visible AND CURRENT_USER='vector_reader')")
        db.execute("CHECKPOINT")
        with db.vector_index(PROJECTION, DIM, len(old), params=(PARTITION,), signature_bits=5) as index:
            hits, stats = index.search(QUERIES[0], k=LIMIT)
            check_result(hits, stats, None, oracle(old)[0])
            assert hits[0][0] == -12
            db.save_indexed(str(snapshot))
        # The live reopen and logical restore must see edits not in the snapshot.
        db.execute("UPDATE vector_items SET embedding=? WHERE id=-12", (new[-12][1],))
        db.execute("INSERT INTO vector_items VALUES (201,?,?,?)", new[201])
        before = db.dump()
        with db.vector_index(PROJECTION, DIM, len(new), params=(PARTITION,), signature_bits=8) as index:
            hits, stats = index.search(QUERIES[0], k=LIMIT)
            check_result(hits, stats, None, oracle(new)[0])
            assert hits[0][0] == 201
            # A native index affects neither SQL schema nor the logical export.
            assert db.dump() == before
        logical = before.encode("utf-8", errors="surrogateescape")
        assert "CREATE POLICY" in before and "GRANT SELECT" in before
    imported = subprocess.run([cli, "--save", str(restored)], input=logical, capture_output=True, timeout=30)
    assert imported.returncode == 0, imported.stderr.decode(errors="replace")
    return live, snapshot, restored, old, new


def python_checks(dsadb, args, data):
    expected = oracle(data)
    paths = []
    with dsadb.connect(**args) as db:
        observed = db.execute("SELECT id,partition_id,embedding,visible FROM vector_items ORDER BY id")
        assert observed == [(i, *data[i]) for i in sorted(data)]
        if "snapshot" not in args and not args.get("reader"):
            # Writable reopens must keep VECTOR's declared cardinality bound.
            fails(dsadb.Error, db.execute, "INSERT INTO vector_items VALUES(300,7,'[1,2,3,4,5,6,7]',TRUE)",
                  sqlstate="2202F")
        fails(dsadb.Error, db.vector_index, PROJECTION, DIM, 1, params=(PARTITION,), sqlstate="54000")
        with db.vector_index(PROJECTION, DIM, len(data), params=(PARTITION,), signature_bits=8) as index:
            assert not index.closed
            for q, truth in zip(QUERIES, expected):
                for mode in MODES:
                    options = {} if mode is None else dict(radius=mode[0], max_candidates=mode[1])
                    hits, stats = index.search(q, k=LIMIT, **options)
                    assert stats["mode"] == ("exact" if mode is None else "approximate")
                    paths.append(check_result(hits, stats, mode, truth))
            for i, mode in enumerate(MODES):
                options = {} if mode is None else dict(radius=mode[0], max_candidates=mode[1])
                batches = index.search_many(QUERIES, k=LIMIT, **options)
                assert len(batches) == len(expected)
                assert [check_result(hits, stats, mode, truth)
                        for (hits, stats), truth in zip(batches, expected)] == paths[i::len(MODES)]
            db.execute("SET SESSION AUTHORIZATION vector_reader")
            fails(dsadb.Error, index.search, QUERIES[0], sqlstate="42501")
            fails(dsadb.Error, index.search_many, QUERIES, sqlstate="42501")
            visible = db.execute("SELECT id FROM vector_items ORDER BY id")
            assert visible == [(i,) for i in sorted(data) if data[i][2]]
            fails(dsadb.Error, db.vector_index, PROJECTION, DIM, len(data), params=(PARTITION,), sqlstate="42501")
        db.execute("SET SESSION AUTHORIZATION DEFAULT")
        with db.vector_index(PROJECTION, DIM, len(data), params=(PARTITION,), signature_bits=4) as rebuilt:
            hits, stats = rebuilt.search(QUERIES[0], k=LIMIT)
            assert check_result(hits, stats, None, expected[0]) == paths[0]
            hits, stats = rebuilt.search(QUERIES[0], k=LIMIT, radius=2, max_candidates=len(data))
            assert stats["buckets_probed"] == 11  # The old 8-bit setting did not persist.
            # Fewer bits can widen candidate membership; distances still match the oracle.
            assert all(close_score(distance, expected[0][0][i]) for i, distance in hits)
            kept = rebuilt
        assert kept.closed
    return paths


def ctypes_bench_helpers():
    # Keep one definition of the public C structs used by the existing ANN benchmark.
    path = Path(__file__).resolve().parents[1] / "bench" / "vector_ann.py"
    spec = importlib.util.spec_from_file_location("vector_ann_bench", path)
    helper = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(helper)
    return helper


def c_api(shared):
    helper = ctypes_bench_helpers()
    lib = helper.library(shared)
    p, sz = C.c_void_p, C.c_size_t
    for name in ("db_open_live", "db_open_live_reader", "db_open_snapshot", "db_open_snapshot_reader"):
        fn = getattr(lib, name)
        fn.argtypes = [p, C.c_char_p, C.POINTER(p)]
        fn.restype = C.c_int
    callback_type = C.CFUNCTYPE(C.c_int, p)
    lib.db_set_progress_handler.argtypes = [p, sz, callback_type, p]
    lib.db_set_progress_handler.restype = None
    return lib, helper, callback_type


def c_checks(api, open_name, path, data):
    lib, helper, callback_type = api
    expected = oracle(data)
    db, index = C.c_void_p(), C.c_void_p()
    helper.check(lib, open_name, getattr(lib, open_name)(None, str(path).encode(), C.byref(db)))
    paths = []
    try:
        stmt = helper.prepare(lib, db, PROJECTION)
        try:
            helper.check(lib, "bind partition", lib.db_bind_integer(stmt, 1, PARTITION))
            # First read after the open; auth fence must not require warming SQL.
            helper.check(lib, "build", lib.db_vector_knn_build(stmt, DIM, 8, len(data), C.byref(index)))
        finally:
            lib.db_finalize(stmt)
        assert lib.db_status_name(lib.db_close(db)) == b"BUSY"
        before, after = helper.Memory(), helper.Memory()
        lib.db_memory_stats(db, C.byref(before))
        for q, truth in zip(QUERIES, expected):
            query = (C.c_double * DIM)(*q)
            for mode in MODES:
                options = None if mode is None else helper.Options(*mode)
                opts = None if options is None else C.byref(options)
                hits, count, stats = (helper.Hit * LIMIT)(), C.c_size_t(), helper.Stats()
                helper.check(lib, "search", lib.db_vector_knn_search(
                    index, query, DIM, LIMIT, opts, hits, C.byref(count), C.byref(stats)))
                paths.append(check_result([(h.id, h.distance) for h in hits[:count.value]],
                                          dict(indexed=stats.indexed, examined=stats.examined,
                                               buckets_probed=stats.buckets_probed), mode, truth))
        # Cancel after entering the native search, not in Python. Its scratch
        # must be released without making the same handle unusable.
        cancel = callback_type(lambda _: 1)
        lib.db_set_progress_handler(db, 4, cancel, None)
        query = (C.c_double * DIM)(*QUERIES[0])
        assert lib.db_status_name(lib.db_vector_knn_search(
            index, query, DIM, LIMIT, None, hits, C.byref(count), C.byref(stats))) == b"CANCELLED"
        assert count.value == 0 and stats.examined == 0
        lib.db_set_progress_handler(db, 0, callback_type(), None)
        helper.check(lib, "retry", lib.db_vector_knn_search(
            index, query, DIM, LIMIT, None, hits, C.byref(count), C.byref(stats)))
        assert tuple(h.id for h in hits[:count.value]) == paths[0]
        lib.db_memory_stats(db, C.byref(after))
        assert after.used == before.used and after.peak <= after.limit
        helper.execute(lib, db, "SET SESSION AUTHORIZATION vector_reader")
        assert lib.db_status_name(lib.db_vector_knn_search(
            index, query, DIM, LIMIT, None, hits, C.byref(count), C.byref(stats))) == b"DENIED"
        assert count.value == 0
    finally:
        lib.db_vector_knn_free(index)
        helper.check(lib, "close", lib.db_close(db))
    return paths


def main():
    dsadb = load(sys.argv[1])
    api = c_api(Path(sys.argv[2]))
    cli = sys.argv[3]
    with tempfile.TemporaryDirectory(prefix="dsadb-vector-roundtrip-") as work:
        live, snapshot, restored, old, new = make_sources(dsadb, cli, Path(work))
        configs = [
            ("resident live", dict(live=str(live)), "db_open_live", live, new),
            ("paged live", dict(live=str(live), reader=True), "db_open_live_reader", live, new),
            ("resident snapshot", dict(load=str(snapshot)), "db_open_snapshot", snapshot, old),
            ("paged snapshot", dict(snapshot=str(snapshot)), "db_open_snapshot_reader", snapshot, old),
            ("logical restore", dict(load=str(restored)), "db_open_snapshot", restored, new),
        ]
        ref = {}
        for label, args, open_name, path, data in configs:
            py_paths = python_checks(dsadb, args, data)
            c_paths = c_checks(api, open_name, path, data)
            assert py_paths == c_paths, label
            key = len(data)
            if key in ref:
                assert py_paths == ref[key], label
            ref[key] = py_paths
            print(f"{label}: {2 * len(py_paths) + len(c_paths)} oracle checks, fresh handles and policy fence")
        assert ref[len(old)][0][0] == -12 and ref[len(new)][0][0] == 201
    print("vector round-trip: 135 oracle checks across 5 storage/restore modes")


if __name__ == "__main__":
    main()
