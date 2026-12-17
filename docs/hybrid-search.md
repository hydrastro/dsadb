# Exact hybrid search

The first post-SQL:2023 search path combines a scalar range, text postings,
a two-dimensional point search and exact vector ordering on one relation.
It uses the same SQL in the embedded engine and the server.

The new candidate paths are opt-in. Run `SET hybrid_search = on` for the
session, or `SET LOCAL hybrid_search = on` inside a transaction. The default
is off. The switch is read at execution, so it also affects cached statements.
It governs the new range/text intersection and point search. Existing
single-index plans and exact vector arithmetic work in either mode.

## Try it

Run from the root of this source tree.

```sh
nix run .#benchmark-hybrid -- --quick
nix run .#benchmark-hybrid -- --rows 10000 --dimensions 128 --queries 12 --repeat 3 --profiles control all
nix run .#benchmark-hybrid -- --quick --write-every 3
```

With a local Make build, run `make deps` once, then `make test-hybrid` and
`make bench-hybrid BENCH_ARGS="--quick"`. The runner creates a new directory
under `bench/results`. Choose a fresh directory with `--output`. The benchmark
sets an engine memory budget of 256 MiB. Use `--memory-mib` for larger data
or set it to 0 for the engine default. Python's input data is separate.

| Profile | Secondary indexes installed |
| --- | --- |
| scan | None |
| range | Price |
| text | Text expression |
| spatial | Point expression |
| both | Price and text |
| control | Price, text and point, with hybrid search switched off |
| all | Price, text and point, with hybrid search switched on |

The runner enables hybrid search on builds supporting the switch, except
for the control profile. The original 1.17.0 engine lacks the switch and
counters. Its existing planner runs in every profile.

Each repetition creates the same seeded data for each profile and shuffles
the profile order. An independent Python loop checks every ordered ID and L2
distance, including warmups and reads following writes. The first mismatch
stops the run and records the parameters, plan, expected and actual results.
The runner times the embedded Python call and fetch. Reference calculation,
JSON output, EXPLAIN and index DDL run outside that timer. The first query can
pay for lazy index construction. A timed read may include refresh after a write.

* `manifest.json` records build information, the workload, hashes and a
  completion flag. The Nix wrapper supplies source and dsa revisions. A
  source archive can lack Git metadata. The module hash identifies its build.
* `samples.jsonl` records timings in nanoseconds, selected IDs, correctness,
  eligible row counts, effective paths and statement counters. Negative sample
  numbers denote warmups. For older engines the path reads `unavailable`.
* `summary.jsonl` includes the plan, setup time, first read, median, p95,
  p99 and read throughput per repetition and price ceiling.
* `latency.svg` shows medians across timed reads. Price percentages refer
  to the domain of allowed prices, not the share of rows passing every filter.

These are single-client, in-memory DSADB comparisons. For the existing
cross-engine suite, run `nix run .#benchmark-complete -- --quick`. It
records unavailable engines as skips. Use `nix run .#benchmark-release -- --quick`
to require private PostgreSQL and MariaDB servers and fail on errors, result
mismatches or timeouts. Neither Nix command needs server credentials.
For direct use of `bench/complete.py`, use dedicated disposable databases.
The benchmark creates and drops tables.

## Example

```sql
SET hybrid_search = on;
CREATE TABLE products (
    id INTEGER PRIMARY KEY, tenant INTEGER, cents INTEGER, body TEXT,
    site TEXT, embedding VECTOR(3)
);
CREATE INDEX price ON products (cents);
CREATE INDEX terms ON products USING gin (to_tsvector('simple', body));
CREATE INDEX locations ON products USING rtree (ST_GeomFromText(site,4326));

INSERT INTO products VALUES
  (1,1,1250,'red bike','POINT(11 42)','[1,2,0]'),
  (2,1,1400,'blue bike','POINT(10 42)','[0,0,0]'),
  (3,1,1750,'bike rack','POINT(12 45)','[0,1,0]');

SELECT id, embedding <-> '[0,0,0]' AS dist
FROM products
WHERE tenant=1 AND cents<=2000
  AND to_tsvector('simple',body) @@ to_tsquery('simple','bike')
  AND ST_Within(ST_GeomFromText(site,4326), ST_MakeEnvelope(10,40,20,50,4326))
ORDER BY dist, id LIMIT 2;
```

The result is 3 followed by 1. Product 2 has zero distance but is on the
window boundary. The R-tree returns boundary candidates and the exact
predicate excludes them. The second sort key breaks equal distances by ID.

## How to read a plan

`EXPLAIN` describes available paths. The label `IF hybrid_search` marks a conditional path. Bound values, data and memory at
execution determine which ones run. Inspect catalog state separately.

```sql
SELECT indexname, declared_method, physical_index, inverted_built, rtree_built
FROM dsadb_indexes WHERE tablename='products';
```

The physical index column describes the base structure. Inverted postings
and the R-tree are optional, lazy views. A declared HNSW or IVFFlat method
still uses ordinary secondary chains. No approximate vector search runs.

For the last Python `execute`, inspect `db.search_stats` before issuing the
next statement. In C call `db_search_stats(stmt, &stats)` after consuming the
cursor and before its reset. Only work on the outer statement is counted.

| Counter | Meaning |
| --- | --- |
| range_used, text_used, spatial_used | Candidate sources retained for this execution |
| range_candidates, text_candidates, spatial_candidates | Counts at the respective probes. An examined source can be discarded. |
| candidates | Slots left for rechecking on a candidate path. Check the flags to distinguish a scan from an empty probe. |
| spatial_builds, spatial_delta | Trees constructed during execution and distinct changed slots in the spatial view |
| distance_calls, score_reuses | Non-NULL distance evaluations and first-key scores reused when projecting a top-N row |
| heap_bytes | Allocated fixed top-N tuple pool, heap indexes and sequence array, excluding variable-length payloads |
| redacted | Counter values are suppressed for non-owner users when row security is present |

## Regional totals before a limit

With `hybrid_search=on`, the planner can also intersect a scalar range
with text postings and use a point index below whole-partition windows.
For example, consider a search for the nearest 20 products with the total
number and price of **all** matching products in each returned region.

```sql
SELECT id, COUNT(*) OVER (PARTITION BY region) AS region_count,
       SUM(price) OVER (PARTITION BY region) AS region_total
FROM items
WHERE price <= 249
  AND to_tsvector('simple',body) @@ to_tsquery('simple','bike')
  AND ST_Intersects(site,ST_MakeEnvelope(0,0,10,10))
ORDER BY v <-> '[0,0]', id
LIMIT 20;
```

All surviving candidates go through the WHERE predicate before the window
receives them. The final limit applies after computing the totals. A product
outside the top 20 still contributes to its region. No graph index is
required for an additional supplier existence test over edge tables.

The optional paths cover a single base relation with simple conjuncts and
whole-partition COUNT or SUM calls over direct columns, including COUNT(*).
The planner checks every window in the query. A window ORDER BY, partial
frame, exclusion, aggregate FILTER, expression input, ranking function,
QUALIFY, DISTINCT or grouped query keeps the existing access rules. The
ordinary single-index choices remain available. EXPLAIN shows conditional
probes. Read db_search_stats after execution for the actual choices. The
existing heuristic skips text intersection at 16 or fewer range hits.

`make test-window-hybrid` checks two-session snapshots, rollback, bound
parameters, fallback and candidate counts with and without forced eviction.
`make test-hybrid-reference` compares the seven-scenario SQL fixture and an
independent C89 enumeration to reviewed rows. Both run in `make test-hybrid`.

Run `make bench-window-hybrid` or `nix run .#benchmark-window-hybrid` for a
checked embedded microbenchmark. It loads 30,000 synthetic rows, creates
price, text and point indexes and reuses a prepared query. It warms each
setting and alternates their order for seven pairs. Each result is checked
against independent counts, sums and ranked IDs. The TSV reports process CPU
time in microseconds including fetch and checks. It excludes data load,
index creation and the switch change. Compare candidate counts first.
The timing describes this one warm, single-client input distribution.

## Correctness boundaries

* The planner considers positive conjuncts on one base table and fixed
  bounds or parameters. It can select a tiny range directly, retain text
  candidates for a broad range, or intersect two complete sorted slot
  lists. This is a cardinality heuristic. It has no calibrated cost model.
  The spatial probe can further narrow a complete list. Candidate lists
  are never cut to the requested top-k before exact predicates run.
* A single-column `USING rtree` index accepts points, including a stored
  expression with a fixed SRID. ST_Intersects, ST_Within, ST_Contains,
  ST_Covers and ST_CoveredBy may use a closed envelope. The scalar function
  still checks the actual geometry. Unsupported shapes, mixed SRIDs,
  unbounded coordinates and unavailable indexes use existing execution
  paths. The index reads evicted points through a transient holder.
* The in-memory R-tree belongs to the current view of the table. Index
  link and unlink record up to 64 distinct changed slots. On the next
  search the engine reads changed points from that view, excludes their
  old entries and adds their current hits. The 65th distinct slot drops
  the tree for a lazy rebuild. Slot moves, truncation and index teardown
  discard it. Snapshot switches and undo use the same maintenance hooks.
* The vector heap reuses a computed distance only for simple leaf operands.
  The packed DOUBLE loop preserves summation order. LIMIT, OFFSET, ties and
  NULL semantics remain in the SQL executor.
* A persistent page-level spatial index, ANN, joins across independent
  search relations and a calibrated cost model remain future work.
