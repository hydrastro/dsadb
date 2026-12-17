# Exact vector layout and filtered projection: measurements

This is a controlled, single-process check, not a latency gate or a
general DBMS ranking. The library used strict C89 with `-O2` and the
repository-pinned DSA, on Linux x86_64 with Python 3.12.16. For the
layout comparison the Python extension and other engine objects were
the same. Only `vector.o` was changed, from the public-base implementation
to the projection-order scan.

## Exhaustive layout

Seed 2023, 40,000 source rows, 64 dimensions, 12 queries per sweep,
batch size 6, k=8 and 11 paired samples. The four processes were run
old, new, new, old. Exact batch p50 times, in process order:

| Build | p50 per 12-query sweep | Tracked database bytes added by build |
|---|---:|---:|
| Signature-order scan, run 1 | 36.77 ms | 35,128,064 |
| Projection-order scan, run 1 | 13.63 ms | 35,652,368 |
| Projection-order scan, run 2 | 9.24 ms | 35,652,368 |
| Signature-order scan, run 2 | 29.96 ms | 35,128,064 |

All four runs scored 464,520 distances per exact sweep with 100% strict
ID overlap against the independent Python oracle. Exact hit, score and
counter payloads had the same SHA-256 digest
`1b3bc62ce247f27ca86dbc1057a30889bc1b62f5a148b21a26a439ed3dc8cac9`;
approximate payloads also matched each other. The extra 524,304 bytes
in this run reflect aligned row headers and allocation capacity. The
new exhaustive traversal uses more tracked bytes, not less work.

## Filtered projection

Seed 2023, 6,000 source rows, 48 dimensions, 24 queries, batch size 8.
A bound tenant, price range, full-text term and point envelope admitted
162 rows, of which 157 had nonzero vectors. Both indexed and unindexed
SQL projections passed a whole-membership ID check. They gave the same
exact and approximate result digests. Each exhaustive sweep scored
3,768 distances and matched the oracle's top-k. The deliberately tight
ANN defaults averaged only 2.6% strict recall on this filtered fixture;
the exhaustive result is the useful baseline here. The SQL filters run
before the index is built, not during subsequent native ANN search.

## Candidate-cap exit

With 16 signature bits, radius 2 and a cap of one, the deterministic
regression uses an immediately matching bucket. It checks exactly three
progress calls: entry, the first bucket, and its one candidate. Previously
the remaining 136 masks reached the progress hook despite not visiting
a bucket. Cancellation during a real candidate still publishes no
result and leaves the index reusable. The small timing samples were
mixed, so there is no latency claim for this change.

## Reproduce

Build the Python extension at both revisions with the same compiler,
flags and DSA pin. Run the same script and seed for each module:

```sh
python3 bench/vector_batch.py --module PATH_TO_MODULE.so --rows 40000 --dimensions 64 \
  --queries 12 --batch-size 6 --k 8 --repeat 11 --seed 2023
python3 bench/vector_batch.py --rows 6000 --dimensions 48 --queries 24 --batch-size 8 \
  --filter hybrid
python3 bench/vector_batch.py --rows 6000 --dimensions 48 --queries 24 --batch-size 8 \
  --filter hybrid --indexes
make test-vector-ann test-vector-ann-python test-vector-roundtrip
DSADB_EVICT_TORTURE=1 make test-vector-ann test-vector-ann-python test-vector-roundtrip
```

The test gates check hard memory/candidate limits, numerical ties,
timeouts and reuse, authorization, and stored vectors across five
snapshot, live and logical restore paths. They do not assert wall time.
