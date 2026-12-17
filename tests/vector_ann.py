#!/usr/bin/env python3
"""Python vector projections: checked rankings, bounded input and C lifetime."""
import gc
import importlib.util
import math
from pathlib import Path
import random
import sys
import tempfile


def load(path):
    spec = importlib.util.spec_from_file_location("dsadb", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def fails(kind, fn, *args, sqlstate=None, **kwargs):
    try:
        fn(*args, **kwargs)
    except kind as exc:
        if sqlstate is not None:
            assert exc.sqlstate == sqlstate, (exc.status, exc.sqlstate, str(exc))
    else:
        raise AssertionError(f"{fn!r} did not raise {kind.__name__}")


def close_score(got, expected):
    assert math.isclose(got, expected, rel_tol=1e-12, abs_tol=1e-12), (got, expected)


def oracle(v, q):
    n, m = math.hypot(*v), math.hypot(*q)
    return max(0.0, min(2.0, 1.0 - math.fsum(x*y for x, y in zip(v, q))/(n*m)))


def ranked(dsadb):
    rng = random.Random(2023)
    dimensions, total, k = 8, 262, 11
    label = "can't'; DROP TABLE items; --"
    values = {}
    dataset = []
    for i in range(-131, 131):
        row_label = label if i % 4 else "public"
        embedding = [rng.uniform(-1, 1) for _ in range(dimensions)]
        if i % 13 == 0:
            embedding = None
        elif i % 11 == 0:
            embedding = [0.0] * dimensions
        if row_label == label and embedding and any(embedding):
            values[i] = embedding
        dataset.append((i, row_label, embedding))
    queries = [[rng.uniform(-1, 1) for _ in range(dimensions)] for _ in range(18)]
    with dsadb.connect() as db:
        db.execute(f"CREATE TABLE items (id INTEGER PRIMARY KEY, label VARCHAR(100), e VECTOR({dimensions}))")
        db.executemany("INSERT INTO items VALUES (?, ?, ?)", dataset)
        sql = "SELECT id, e <=> ? AS distance FROM items WHERE label = ? AND e IS NOT NULL AND VECTOR_NORM(e)>0 ORDER BY distance, id LIMIT ?"
        refs = [db.execute(sql, (q, label, k)) for q in queries]
        projection = "SELECT id,e FROM items WHERE label = ?"
        before = db.memory_stats["used"]
        with db.vector_index(projection, dimensions, total, params=[label], signature_bits=8) as index:
            assert isinstance(index, dsadb.VectorIndex)
            assert index.dimensions == dimensions and not index.closed
            assert db.memory_stats["used"] > before
            exact, by_mode = [], {(0, 1): [], (1, 30): [], (2, 60): []}
            for q, sql_rows in zip(queries, refs):
                scores = {i: oracle(v, q) for i, v in values.items()}
                truth = sorted(scores, key=lambda i: (scores[i], i))[:k]
                hits, stats = index.search(tuple(q), k=k)
                exact.append((hits, stats))
                assert [i for i, _ in hits] == [i for i, _ in sql_rows] == truth
                assert stats == {"mode": "exact", "indexed": len(values), "examined": len(values),
                                 "buckets_probed": 0}
                for (i, d), (_, sql_score) in zip(hits, sql_rows):
                    close_score(d, scores[i])
                    close_score(d, sql_score)
                for radius, cap in ((0, 1), (1, 30), (2, 60)):
                    hits, stats = index.search(q, k=k, radius=radius, max_candidates=cap)
                    by_mode[radius, cap].append((hits, stats))
                    assert stats["mode"] == "approximate" and stats["indexed"] == len(values)
                    assert len(hits) <= min(k, cap) and len({i for i, _ in hits}) == len(hits)
                    assert len(hits) <= stats["examined"] <= cap
                    assert 0 < stats["buckets_probed"] <= (1, 9, 37)[radius]
                    assert hits == sorted(hits, key=lambda r: (r[1], r[0]))
                    for i, distance in hits:
                        close_score(distance, scores[i])
            assert index.search(queries[0], k=k) == index.search(queries[0], k=k)
            assert index.search_many(tuple(queries), k=k) == exact
            assert index.search_many([queries[-1], queries[0], queries[-1]], k=k) == [exact[-1], exact[0], exact[-1]]
            for (radius, cap), expected in by_mode.items():
                assert index.search_many(queries, k=k, radius=radius, max_candidates=cap) == expected
        assert index.closed and db.memory_stats["used"] == before
        with db.vector_index(projection, dimensions, 1, params=["no rows"]) as empty:
            assert empty.search(queries[0]) == ([], {"mode": "exact", "indexed": 0,
                                                   "examined": 0, "buckets_probed": 0})
    return 18 * 8


def schema_and_lifetime(dsadb):
    db = dsadb.connect()
    db.execute("CREATE TABLE a(id INTEGER PRIMARY KEY, e VECTOR(2))")
    db.execute("INSERT INTO a VALUES (-2147483648,'[1,0]'),(1,'[1,0]'),(2,'[0,1]'),(3,NULL),(4,'[0,0]')")
    projection = "SELECT id,e FROM a"
    origin = db.memory_stats["used"]
    index = db.vector_index(projection, 2, 5)
    assert index.search([1, 0], k=4)[0] == [(-2147483648, 0.0), (1, 0.0), (2, 1.0)]
    db.execute("UPDATE a SET e='[-1,0]' WHERE id=1")
    fails(dsadb.Error, index.search, [1, 0], sqlstate="55000")
    second = db.vector_index(projection, 2, 5)
    assert second.search([1, 0], k=4)[0] == [(-2147483648, 0.0), (2, 1.0), (1, 2.0)]
    db.execute("BEGIN")
    fails(dsadb.Error, second.search, [1, 0], sqlstate="55000")
    fails(dsadb.Error, db.vector_index, projection, 2, 5, sqlstate="55000")
    db.execute("ROLLBACK")
    fails(dsadb.Error, second.search, [1, 0], sqlstate="55000")
    old_sql = "UPDATE a SET e = NULL RETURNING id,e"
    fails(dsadb.Error, db.vector_index, old_sql, 2, 5, sqlstate="55000")
    assert db.execute("SELECT COUNT(e) FROM a") == [(4,)]
    fails(dsadb.Error, db.vector_index, projection, 2, 1, sqlstate="54000")
    fails(dsadb.Error, db.vector_index, "SELECT 1,e FROM a", 2, 5, sqlstate="42710")
    assert db.memory_stats["used"] > origin
    # Close a middle and then the newest object. The connection closes any
    # stale or valid objects still in the non-owning list.
    third = db.vector_index(projection, 2, 5)
    second.close()
    assert second.closed
    falls_out = db.vector_index(projection, 2, 5)
    del falls_out
    gc.collect()
    db.close()
    assert index.closed and third.closed
    index.close()
    third.close()
    db.close()
    fails(dsadb.Error, index.search, [1, 0], sqlstate="55000")
    fails(dsadb.Error, db.vector_index, projection, 2, 5, sqlstate="08003")

    # An index keeps its owning connection alive, even when Python's last
    # application reference is dropped.
    with dsadb.connect() as scoped:
        scoped.execute("CREATE TABLE a(id INTEGER, e VECTOR(2))")
        scoped.execute("INSERT INTO a VALUES (1,'[1,0]')")
        scoped_index = scoped.vector_index(projection, 2, 1)
    assert scoped_index.closed
    db = dsadb.connect()
    db.execute("CREATE TABLE a(id INTEGER, e VECTOR(2))")
    db.execute("INSERT INTO a VALUES (1,'[1,0]')")
    keep = db.vector_index(projection, 2, 1)
    del db
    gc.collect()
    assert keep.search([1, 0])[0] == [(1, 0.0)]
    keep.close()
    assert keep.closed


def inputs_and_memory(dsadb):
    with dsadb.connect(memory_limit=64 * 1024) as db:
        expensive = "SELECT value,CAST(ARRAY[1,2] AS DOUBLE PRECISION ARRAY) FROM generate_series(1,10000)"
        before = db.memory_stats["used"]
        fails(dsadb.Error, db.vector_index, expensive, 2, 10000, sqlstate="53200")
        assert db.memory_stats["used"] == before and db.memory_stats["peak"] <= 64 * 1024
        db.execute("CREATE TABLE a(id INTEGER, e VECTOR(2))")
        db.execute("INSERT INTO a VALUES (1,'[3,4]')")
        query = "SELECT id,e FROM a"
        fails(TypeError, db.vector_index, query, True, 1)
        fails(ValueError, db.vector_index, query, 0, 1)
        fails(ValueError, db.vector_index, query, 2, 1 << 64)
        fails(ValueError, db.vector_index, query, 2, 1, signature_bits=17)
        fails(ValueError, db.vector_index, query + "\x00 SELECT 1", 2, 1)
        fails(ValueError, db.vector_index, query, 2, 1, params=[None]*1025)
        fails(ValueError, db.vector_index, query, 2, 1, params=["w"*(1024*1024+1)])
        fails(ValueError, db.vector_index, query, 2, 1, params=[1 << 63])
        fails(dsadb.Error, db.vector_index, query, 2, 1, params=[42], sqlstate="07001")
        fails(dsadb.Error, db.vector_index, query + " WHERE id=?", 2, 1, sqlstate="07001")

        class Reenter:
            triggered = False

            def act(self):
                self.triggered = True
                db.close()
                raise AssertionError("ran a Python callback during native vector operations")

            __iter__ = __float__ = __index__ = act

            @property
            def __class__(self):
                return self.act()

        bad = Reenter()
        fails(TypeError, db.vector_index, query, 2, 1, params=bad)
        fails(TypeError, db.vector_index, query, 2, 1, params=[bad])
        with db.vector_index(query, 2, 1) as index:
            fails(TypeError, index.search, bad)
            fails(TypeError, index.search, [1, bad])
            fails(TypeError, index.search, [1, True])
            assert not bad.triggered
            fails(ValueError, index.search, [1, 0], radius=1)
            fails(ValueError, index.search, [1, 0], max_candidates=1)
            fails(ValueError, index.search, [1, 0], radius=3, max_candidates=1)
            fails(ValueError, index.search, [1, 0], radius=1, max_candidates=0)
            fails(ValueError, index.search, [1, 0], k=10001)
            fails(ValueError, index.search, [1])
            fails(ValueError, index.search, [1, float("nan")])
            fails(ValueError, index.search, [1, float("inf")])
            fails(dsadb.Error, index.search, [0, 0], sqlstate="22003")
            hits, stats = index.search([3, 4], k=10_000)
            assert len(hits) == 1 and stats["examined"] == 1
            close_score(hits[0][1], 0)
        assert index.closed


def timeouts(dsadb):
    with dsadb.connect() as db:
        projection = "SELECT value,CAST(ARRAY[1,2] AS DOUBLE PRECISION ARRAY) FROM generate_series(1,512)"
        # The first SQL safe point lazily allocates buffer-pool frames in
        # eviction torture. Warm it before measuring projection cleanup.
        db.execute("SELECT 1")
        before = db.memory_stats["used"]
        db.timeout = 1e-12
        fails(dsadb.Error, db.vector_index, projection, 2, 512, sqlstate="57014")
        assert db.memory_stats["used"] == before
        db.timeout = None
        with db.vector_index(projection, 2, 512) as index:
            with_index = db.memory_stats["used"]
            db.timeout = 1e-12
            fails(dsadb.Error, index.search, [1, 2], sqlstate="57014")
            assert not index.closed and db.memory_stats["used"] == with_index
            db.timeout = None
            hits, stats = index.search([1, 2], k=1)
            assert hits[0][0] == 1 and stats["examined"] == 512
        assert db.memory_stats["used"] == before


def bounded_batches(dsadb):
    def batch_error(fn, expected, *args, **kwargs):
        try:
            fn(*args, **kwargs)
        except dsadb.Error as exc:
            assert (exc.sqlstate, exc.batch_index) == expected, (exc.sqlstate, exc.batch_index)
        else:
            raise AssertionError("a failed batch must not return any result")

    with dsadb.connect() as db:
        projection = "SELECT value,CAST(ARRAY[1,2] AS DOUBLE PRECISION ARRAY) FROM generate_series(1,80)"
        q = [1., 2.]
        db.execute("SELECT 1")  # Warm the heap on forced-eviction builds.
        original = db.memory_stats["used"]
        with db.vector_index(projection, 2, 65536) as index:
            baseline = db.memory_stats["used"]
            class Impure(list):
                def __iter__(self):
                    db.close()
                    raise AssertionError("input callback must not execute")

                def __getitem__(self, _):
                    db.close()
                    raise AssertionError("input callback must not execute")

            fails(TypeError, index.search_many, Impure([q]))
            fails(TypeError, index.search_many, [q, Impure(q)])
            fails(ValueError, index.search_many, [q, [1.]])
            fails(ValueError, index.search_many, [])
            fails(ValueError, index.search_many, [q]*65)
            fails(ValueError, index.search_many, [q]*8, k=10000)
            fails(ValueError, index.search_many, [q], radius=1)
            fails(ValueError, index.search_many, [q], max_candidates=0)
            batch_error(index.search_many, ("22003", 1), [q, [0., 0.], q])
            assert db.memory_stats["used"] == baseline
            # One deadline and 128 engine progress calls between checks.
            # One 80-vector exact query finishes before the first check;
            # the next one cancels with no prefix returned.
            db.timeout = 1e-12
            batch_error(index.search_many, ("57014", 1), [q, q, q])
            assert db.memory_stats["used"] == baseline
            db.timeout = None
            expected = index.search(q, k=2)
            assert index.search_many([q, q], k=2) == [expected, expected]
            db.execute("SELECT 1")  # Reuse the already-warmed statement.
            batch_error(index.search_many, ("55000", 0), [q, q])
        assert index.closed and db.memory_stats["used"] == original
        db.execute("CREATE TABLE wide(id INTEGER, e VECTOR(16000))")
        with db.vector_index("SELECT id,e FROM wide", 16000, 1) as wide:
            large = [0.] * 15999 + [1.]
            fails(ValueError, wide.search_many, [large]*17)
            assert wide.search_many([large])[0][0] == []


def authorization_and_snapshot(dsadb):
    with tempfile.TemporaryDirectory() as tmp:
        snapshot = str(Path(tmp) / "v.snap")
        with dsadb.connect() as db:
            db.execute("CREATE TABLE a(id INTEGER PRIMARY KEY, e VECTOR(2), mine BOOLEAN)")
            db.execute("INSERT INTO a VALUES (1,'[1,0]',TRUE),(2,'[0,1]',FALSE)")
            db.save_indexed(snapshot)
            db.execute("CREATE ROLE reader")
            db.execute("GRANT SELECT ON a TO reader")
            db.execute("SET SESSION AUTHORIZATION reader")
            sql = "SELECT id,e FROM a WHERE mine"
            with db.vector_index(sql, 2, 2) as old:
                assert old.search([1, 0])[0] == [(1, 0.0)]
                db.execute("SET SESSION AUTHORIZATION DEFAULT")
                db.execute("ALTER TABLE a ENABLE ROW LEVEL SECURITY")
                db.execute("CREATE POLICY mine ON a FOR SELECT TO reader USING (mine AND CURRENT_USER = 'reader')")
                db.execute("SET SESSION AUTHORIZATION reader")
                assert db.execute("SELECT id FROM a") == [(1,)]
                fails(dsadb.Error, db.vector_index, sql, 2, 2, sqlstate="42501")
                fails(dsadb.Error, old.search, [1, 0], sqlstate="42501")
        for mode in ("snapshot", "load"):
            with dsadb.connect(**{mode: snapshot}) as reopened:
                with reopened.vector_index("SELECT id,e FROM a", 2, 2) as index:
                    assert index.search([1, 0])[0] == [(1, 0.0), (2, 1.0)]


def main():
    dsadb = load(sys.argv[1])
    checks = ranked(dsadb)
    schema_and_lifetime(dsadb)
    inputs_and_memory(dsadb)
    timeouts(dsadb)
    bounded_batches(dsadb)
    authorization_and_snapshot(dsadb)
    print(f"Python vector ANN: {checks} oracle-checked queries plus memory, input and visibility cases")


if __name__ == "__main__":
    main()
