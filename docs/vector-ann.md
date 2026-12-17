# Native cosine nearest neighbors

DSADB's C API can build a reusable, in-memory candidate index from a
prepared SELECT that returns a non-NULL INTEGER ID and a DOUBLE PRECISION
ARRAY, such as a `VECTOR(n)` column. The SELECT runs under the caller's
ordinary permissions and policies. Bind a filter before building to
restrict which rows can enter the index.

```c
db_stmt_t *projection;
db_vector_knn_t *index;
db_vector_neighbor_t hits[10];
db_vector_knn_stats_t stats;
db_vector_ann_options_t options;
size_t count;
double query[3] = {1.0, 0.1, 0.4};

/* Check every status in production. db is an open, idle handle. */
db_prepare(db, "SELECT id, embedding FROM items WHERE category_id = ?", &projection);
db_bind_integer(projection, 1, 7);
db_vector_knn_build(projection, 3, 10, 50000, &index);
db_finalize(projection);

/* NULL options perform exhaustive search of the projection. */
db_vector_knn_search(index, query, 3, 10, NULL, hits, &count, &stats);

/* Explicit opt-in: probe buckets within one Hamming bit and score <=256. */
options.hamming_radius = 1;
options.max_candidates = 256;
db_vector_knn_search(index, query, 3, 10, &options, hits, &count, &stats);
db_vector_knn_free(index);
```

Build counts all projected rows toward the caller's bound, including
NULL and zero vectors, which have no cosine direction and are omitted.
Wrong dimensions, NULL elements and duplicate retained IDs are errors.
The build charges copied vectors, fingerprint data and working memory to
the database's ordinary memory budget. Sizes are bounded by the
configured allocator and by a required `max_rows`. A malformed input,
out-of-budget build or cancellation does not publish an index.

The index normalizes finite input vectors, then uses DSA's weighted
SimHash to form a signature of 1–16 bits. Matching signatures are stored
together. Approximate queries probe distinct buckets in increasing Hamming
radius, up to 2, and score each visited vector with full-precision
binary64 cosine arithmetic. Only those candidates are reranked. Tied
distances are returned in ascending ID order. The deterministic probe
order can favor some buckets when a cap is tight. The search may return
fewer than k rows or even none; it never silently switches to exhaustive
search. Use NULL options when exhaustive ranking is required.
Exhaustive search streams the projected vectors in their stored
projection order, with an aligned copy of each ID next to its
coordinates. This uses one extra ID-sized header per retained vector
and remains charged to the database's memory budget. Fingerprint
buckets still use signature and ID order. Changing the traversal order
does not change distance arithmetic or the final distance/ID tie order.

## Lifetime and visibility

The index is a copy of the SELECT results, not a catalog object. Build
requires autocommit. The originating prepared statement can be finalized
immediately after build, but `db_close` returns `DB_BUSY` until the index
is freed. Reuse an index only on its originating handle and session.
The search refuses an index after intervening SQL, a visibility change
or a detectable authorization change; build a new index to continue.
This conservative rule means even a SELECT on the same handle can make
the index stale. Auth and session changes are rejected as denied, while
intervening SQL and data generations are stale-state failures. Once a
caller has read a result, later grants and revocations do not erase IDs
that the caller already received. The index represents permissions and
the visible rows **when the original projection executed**, not a
continuous policy evaluation against new time or external state.
Since dynamic row-level policies can change without executing SQL,
non-owners cannot build a retained index on a database with row
security configured. Use an ordinary SQL query under those roles.

This is not a persistent index, a SQL operator, a remote API, or an HNSW
or IVFFlat implementation. Existing index declarations work as before.
Ordinary SQL nearest-neighbor queries still rank exhaustively over their
eligible candidates. All C calls require the same external serialization
as the rest of the database API.

## Python

Use the same native projection through the CPython extension:

```python
import dsadb

with dsadb.connect() as db:
    db.execute("CREATE TABLE items (id INTEGER PRIMARY KEY, category INTEGER, e VECTOR(2))")
    db.executemany("INSERT INTO items VALUES (?, ?, ?)",
                   [(1, 7, [1.0, 0.0]), (2, 7, [0.0, 1.0]), (3, 8, [1.0, 0.0])])
    with db.vector_index("SELECT id,e FROM items WHERE category=?",
                         dimensions=2, max_rows=1000, params=(7,), signature_bits=8) as index:
        hits, stats = index.search([1.0, 0.0], k=2)
        assert hits == [(1, 0.0), (2, 1.0)] and stats["examined"] == 2

        hits, stats = index.search([1.0, 0.0], k=2, radius=0, max_candidates=1)
        assert hits == [(1, 0.0)] and stats["mode"] == "approximate"
```

Search returns `(hits, stats)`. Hits are `(id, cosine_distance)` pairs with
the lowest scores first and smaller IDs breaking ties. Stats include
`mode`, `indexed`, `examined`, and `buckets_probed`. Omit **both**
`radius` and `max_candidates` for exhaustive search. Supply both to opt
into approximation. Even if `k` is larger, approximate search only
returns candidates it found; it does not switch to a full scan.

Bind parameters as a list or tuple of built-in `int`, `float`, `bool`,
`str`, `bytes` or `None` rather than interpolating SQL. This interface
caps SQL text and total text/binary parameter bytes separately at 1 MiB
and accepts at most 1,024 parameters; the engine's own SQL and memory
limits still apply. The query vector must be a list or tuple of finite
built-in integers or floats, and `k` must be between 1 and 10,000.
These boundaries keep arbitrary Python callbacks out of the native
operation.

Use the index as a context manager or call `index.close()`. Closing the
connection also closes all of its indexes. Like the C API, the Python
binding does not consult retained vectors after an intervening SQL
statement or role change. Perform all SQL before building and close or
rebuild the index before searching after further SQL. The same
non-owner row-security guard applies. This does not change ordinary
SQL ranking or add a server-side ANN route.

### Bounded repeat queries

```python
results = index.search_many([[1.0, 0.0], [0.0, 1.0]], k=2)
approximate = index.search_many([[1.0, 0.0], [0.0, 1.0]],
                                k=2, radius=0, max_candidates=1)
```

`search_many` returns the same `(hits, stats)` per query as calling
`search` in order, preserving duplicates. Options apply to each query;
the candidate cap is per query, not for the whole call. The outer batch
and each query must be built-in lists or tuples. A batch accepts 1–64
queries, up to 262,144 coordinates and 65,536 requested result slots
total (after capping `k` at the index's build row limit). Python allocates
bounded input/result scratch separately from the native engine budget.

The binding validates all coordinate types/shapes before running the
batch, processes queries sequentially on the same connection and shares
one `Connection.timeout` deadline. If a native query fails, its
`dsadb.Error.batch_index` identifies the zero-based query and no partial
list is returned. A timeout does not close the index. The index's
session, role and invalidation rules are the same as for `search`.
Batching saves repeated Python call setup. It does not share distance
computations across queries or change the search algorithm.

## Verify and measure

```sh
make test-vector-ann
make test-vector-ann-python
make test-vector-roundtrip
make
python3 bench/vector_ann.py --rows 3000 --dimensions 16 --queries 32
python3 bench/vector_ann.py --distribution uniform --radius 0 1 2 --candidates 64 256
```

The benchmark uses a full Python cosine ranking to check the native
exhaustive route and every returned candidate's distance. It reports
recall@k, missing slots, candidate counts, and p50/p95/p99 latency for each
radius/cap combination. The denominator is the exact result size, so
missing results reduce recall. Setup and index build are not included in
query timing. Use the same dimensions, distribution, seed and k for
comparisons; clustered vectors are easier than uniform ones.

The round-trip gate opens the same seeded vectors through resident and
paged live handles, resident and paged snapshots, and a fresh logical
dump import. It checks full-precision values (including an extreme
finite vector), the declared cardinality bound, policies and the newest
WAL changes. Both the public C API and the Python binding must match an
independent exhaustive cosine ranking. It also checks candidate bounds,
cancellation followed by reuse, and memory cleanup. An index is built
while each export is taken, but it is never part of the export. Reopened
databases build new native projections, and a live index does not change
the logical dump. Use `DSADB_EVICT_TORTURE=1 make test-vector-roundtrip`
to run the same gate under forced eviction. There is no elapsed-time
pass/fail threshold.

For Python call overhead rather than ANN candidate tuning, run
`python3 bench/vector_batch.py` after `make python`. It alternates scalar
and batch sweeps over the same retained index and checks their results
and work statistics against the same oracle. The output also records the
SQL projection, EXPLAIN, build time, database memory delta and a result
digest. The memory delta can include lazily built SQL indexes, not just
the vector projection.

```sh
python3 bench/vector_batch.py --rows 6000 --dimensions 48 --queries 24 --batch-size 8 --filter hybrid
python3 bench/vector_batch.py --rows 6000 --dimensions 48 --queries 24 --batch-size 8 --filter hybrid --indexes
python3 bench/vector_batch.py --rows 40000 --dimensions 64 --queries 12 --batch-size 6 --module PATH_TO_MODULE.so
```

The hybrid fixture applies a bound tenant, price range, full-text term
and point containment as **SQL filters at build time**. The resulting
native projection contains only that slice. It is not a new server-side
hybrid ANN operator. Use identical seeds and parameters when comparing
result digests; compare timings across repeated runs rather than treating
one timing as a release threshold.

See [the layout and filtering measurements](vector-layout.md)
for the paired checks and reproduction commands.
