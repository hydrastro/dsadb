# Exact hybrid search

The first post-SQL:2023 search path combines a scalar range, text postings,
a two-dimensional point search and exact vector ordering on one relation.
It uses the same SQL in the embedded engine and the server.

The candidate paths are on by default (`SET hybrid_search = off` for the
session, `SET LOCAL hybrid_search = off` inside a transaction, or a build
with `-DDSADB_DEFAULT_HYBRID_SEARCH=0` goes back to single-index plans).
The switch is read at execution, so it also affects cached statements.
On the benchmark below, with price, text and point indexes, switching it
on made every price ceiling 3 to 35 times faster (10,000 rows: 39.6 ms to
1.1 ms at the widest ceiling, 429 µs to 96 µs at the narrowest), and the
same with a write between reads; every ordered answer agreed.
It governs the new range/text intersection and point search. Existing
single-index plans and exact vector arithmetic work in either mode.

When range or text already supplies a short, complete list of candidates,
`SET hybrid_spatial_recheck_rows = 16` lets the executor evaluate the full
WHERE directly on that list instead of building or probing an R-tree. Zero
(the default) keeps the former plan, and the maximum is 64. The setting is
read at execution and applies only with hybrid search on. The limit refers
to candidates **before** exact filtering, never to the requested top-k.

## Try it

Run from the root of this source tree.

```sh
nix run .#benchmark-hybrid -- --quick
nix run .#benchmark-hybrid -- --rows 10000 --dimensions 128 --queries 12 --repeat 3 --profiles control all
nix run .#benchmark-hybrid -- --quick --write-every 3
nix run .#benchmark-hybrid -- --rows 4096 --dimensions 32 --queries 24 --repeat 3 \
  --profiles all recheck --spatial-recheck-rows 64 --write-every 2 --write-spatial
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
| all | Price, text and point, with hybrid search switched on and the spatial recheck threshold disabled |
| recheck (request explicitly) | Same indexes and settings as all, with a nonzero spatial recheck threshold |

The runner enables hybrid search on builds supporting the switch, except
for the control profile. An engine from before the switch lacks it and its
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
  eligible row counts, effective paths and statement counters. Memory fields
  are engine-accounted lifetime bytes, not RSS or query-only peak. Negative
  sample numbers denote warmups. For older engines the path reads `unavailable`.
* `summary.jsonl` includes the plan, setup time, first read, median, p95,
  p99 and read throughput per repetition and price ceiling. It also counts
  spatial builds including warmups. `--write-spatial` moves the point on
  each scheduled write; both modes use the same seeded edits and oracle.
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
| distance_calls, score_reuses | Non-NULL distance evaluations and scores reused in top-N projection or identical window inputs |
| heap_bytes | Allocated fixed top-N tuple pool, heap indexes and sequence array, excluding variable-length payloads |
| redacted | Counter values are suppressed for non-owner users when row security is present |
| budget_source, budget_rows | The first source `candidate_budget` turned away (`range`, `in`, `text`, `point`; None when none was) and its row count |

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

The planner checks every window on a single base relation with simple
conjuncts. It accepts whole-partition `COUNT(*)`, `COUNT(column)`, `SUM`,
`MIN`, `MAX`, `AVG` and `COUNT_IF`. Partition keys and inputs must be direct
columns. An aggregate may filter on a Boolean column. For example, on a
table with a Boolean `active` column, add these expressions to the select
list above.

```sql
AVG(price) FILTER (WHERE active) OVER (PARTITION BY region) AS active_average,
COUNT_IF(active) OVER (PARTITION BY region) AS active_count,
MIN(price) OVER () AS lowest_matching_price
```

A false or NULL flag leaves that row out of the filtered average. It still
counts toward the unfiltered regional total.

## Nearest matches per region

Use `QUALIFY` to return at most two products from each region and keep the
count of **all** matching products in that region.

```sql
SET hybrid_search = on;
SELECT id, region, COUNT(*) OVER (PARTITION BY region) AS n,
       ROW_NUMBER() OVER (
           PARTITION BY region ORDER BY v <-> '[0,0]', id
       ) AS pos
FROM items
WHERE price <= 24
  AND to_tsvector('simple',body) @@ to_tsquery('simple','bike')
  AND ST_Intersects(site,ST_MakeEnvelope(0,0,10,10))
QUALIFY pos <= 2
ORDER BY region, pos, id;
```

The ID breaks distance ties. To keep all products tied for the two best
distinct distances, use `DENSE_RANK()` and remove the ID from the window
order. `RANK()` leaves gaps after ties. These choices do not affect `n`.
Row policies and the exact predicate run before the window functions.
Only after computing the complete partitions does DSADB apply `QUALIFY`,
the final order and any `LIMIT` or `OFFSET`.

Ordered windows can use the same candidates with or without a rank
cutoff. The planner accepts comparisons in either direction, BETWEEN and
AND over ranks or direct aliases with numeric literals or parameters.
Ranking includes NTILE, CUME_DIST and PERCENT_RANK. Ordered aggregates
can use moving frames and exclusions. LAG, LEAD, FIRST_VALUE, LAST_VALUE
and NTH_VALUE also work with simple inputs. Use direct columns for
partitions and measures, literal or bound offsets and defaults, and
columns or simple vector distances for ordering. Identical vector
scores can be reused within one row. Joins, grouping, DISTINCT and
expression filters keep their usual access rules.

## Nearby matches and running totals

```sql
SELECT id,region,COUNT(*) OVER (PARTITION BY region) AS n,
 SUM(price) OVER (PARTITION BY region ORDER BY v <-> '[0,0]',id ROWS UNBOUNDED PRECEDING) AS subtotal,
 ROW_NUMBER() OVER (PARTITION BY region ORDER BY v <-> '[0,0]',id) AS pos
FROM items WHERE price<=24 AND to_tsvector('simple',body) @@ to_tsquery('simple','bike')
 AND ST_DWithin(site,ST_Point(0,0),6)
QUALIFY pos BETWEEN 2 AND 3 ORDER BY region,pos,id;
```

With hybrid search enabled, ST_DWithin and upper or equality bounds on
planar ST_Distance can probe a point R-tree. The closed box expands by the
radius in coordinate units. The exact predicate checks boundary points
and rejects false positives. Spherical distances use existing execution
paths. Untyped prepared coordinates and radii infer DOUBLE, SRIDs infer
INTEGER and geometry arguments infer TEXT. For plain text queries of up to
eight terms joined with AND, DSADB can start with the shortest posting
and seek the other lists to each document.

## Seeing the candidate plan

`EXPLAIN` names the sources a query may use. `EXPLAIN ANALYZE` runs it and
adds, after its usual counters, what the candidates did:

| Column | Meaning |
| --- | --- |
| candidate_sources | The sources whose lists were used: `range`, `text`, `point`, joined by `+`, or `none` |
| range_candidates, text_candidates, point_candidates | Rows each source supplied (a source read and then turned away still counts) |
| candidate_rows | Rows in the list the statement read, before the WHERE recheck; `actual_rows` is what survived |
| distance_calls | Vector distances computed |
| budget_source, budget_rows | The first source `candidate_budget` turned away, and its rows, or `none` and 0 |

They follow `db_search_stats`, so for a non-owner under row security they
read zero, as the statistics do.

## A budget for candidate lists

`SET candidate_budget = n` caps how many rows any one index source may
supply: a range or IN list on an index, text postings, or the point index.
A source with more rows is turned away and the statement reads the table,
or uses another source that fits. The default, 0, sets no limit; it works
with or without `hybrid_search`, and SET LOCAL and RESET work as usual.

```sql
SET candidate_budget = 10000;
SELECT id FROM docs
WHERE to_tsvector('simple', body) @@ to_tsquery('simple', 'bike & !red');
```

Turning a source away never changes an answer: every candidate list is
rechecked by the full WHERE, and a scan reads every row. `budget_source`
and `budget_rows` in the search statistics name the first source turned
away and how many rows it had. Text postings are counted after they are
read, so the budget bounds the rows carried into rechecks and the memory
they hold, not the postings read. `make test-python` runs
`tests/candidates.py`, which compares text queries with AND, OR, NOT,
phrases and prefixes, ranges, IN lists and boxes with an unindexed copy at
several budgets, before and after writes and inside a transaction.

## Choosing a candidate list

For eligible windows combining a point index with a range or text search,
the executor chooses again on every bind. When the text search is terms
joined by `&`, the index's term counts give its posting's length without
reading it, and the range's length comes from the ordered index. The
executor then reads the list that costs least, counted in index entries:

- the range alone, the posting alone, or both intersected, each read
  entry costing one;
- then every candidate left rechecked against the whole WHERE, at
  `hybrid_recheck_cost` entries a row (default 32, build option
  `DSADB_DEFAULT_HYBRID_RECHECK_COST`). The two lists' overlap is taken
  between independent lists and one inside the other (their geometric
  mean), since terms and prices often go together;
- a list past the size a point step may follow it at (16 rows for a
  window query over 1,024 rows or more) meets the point window only when
  that costs less than rechecking all of it (`hybrid_point_step`, `cost`
  by default, build option `DSADB_DEFAULT_HYBRID_POINT_STEP`): the step
  reads the window's share of the points (an eighth at least, since
  points cluster) and leaves that share of the rows, after reading every
  point once when the tree must be built first. That build is priced
  less what the steps it kept from being taken would have saved since
  the tree was last there: a query met often enough builds it, as one
  rents until the rent paid reaches the price and then buys, which
  costs at most twice what knowing the future would. The share comes from the
  point tree's extent, or from the extent it had when changes dropped
  it, or is taken as an eighth when no tree was ever built; a window that
  holds every point never steps. The planner prices each list the same
  way. `SET hybrid_point_step = always` steps whenever a list is past
  that size, pricing an unknown share as every point, as before.

A rare term with a narrow range reads both lists (a handful of entries
each) instead of rechecking the range's rows; a common term with the same
range reads the range alone. `make bench-hybrid-calibrate` checks the
choice against each list forced (below). A table under 1,024 rows, or a
posting whose length is not known (an OR, a phrase, a prefix), keeps the
rules that follow.

`SET hybrid_candidates = range` (or `text`, `intersect`, `scan`) forces
one list, as PostgreSQL's `enable_*` settings force a plan: to measure
each, or to overrule a choice. A forced list skips the point trial
below; `scan` reads every row. The default is `auto`.

Without the posting's length, on tables with at least 1,024
live rows, a complete list of at most `min(16, floor(live_rows / 256))`
slots can go straight to exact rechecks. This can leave a cold R-tree
unbuilt or defer refreshing its changed points.

If the range is wider, DSADB can try a warm tree first. Set
`hybrid_probe_limit` from 0 to 128 to cap this trial (default 16, build
option `DSADB_DEFAULT_HYBRID_PROBE_LIMIT`). Zero disables the trial while
keeping the extent check and direct rechecks. SET LOCAL and RESET work
as usual. The trial also caps hits at floor(live rows / 256) and one per
32 range entries rounded down with a minimum of one. Without an ordered
range it uses the live row count for this estimate. The trial requires a current tree,
the requested change capacity, no pending refresh and at most 64 changed
slots. One excess hit discards the entire trial. The normal plan then uses
complete lists or a scan. The extra traversal can cost time near the cutoff.
Neither the page size nor the requested rank limits a candidate list.

A warm tree with no replacements can also establish that the closed
search box covers every live point. The SRIDs must match, every row must
have a point and the box must contain the stored extent. DSADB can skip
the tree walk and, for ranges of at most 128 entries and at most 1/128 of
the table, skip fetching text postings. Exact rechecks still distinguish
boundary points and handle nonrectangular shapes. The ordinary range
heuristic skips text intersection at 16 or fewer range hits.

Use `db_search_stats` to see which sources contributed. A range width
can appear in `range_candidates` with `range_used` false when the point
trial wins. A coverage check used with a retained list can report
`spatial_used` and the full live count in `spatial_candidates` without
visiting each point. A discarded prefix never counts as a complete probe.

`make test-window-hybrid` checks two-session snapshots, rollback, bound
parameters, fallback and candidate counts with and without forced eviction.
It also interrupts warmed probes, injects allocation failures and checks
the next execution of the same statement. `make test-hybrid-reference`
compares a seven-scenario SQL fixture and an independent C89 enumeration
to reviewed rows. `make test-two-hop` draws the same search at random
(`SEEDS=400 FIRST=1` to change how many and which): parallel routes and
self-loops, permissions on routes and vertices, tenants, budgets, k,
hidden offers and system-time versions. Each seed's ranked rows must be
equal five ways: a Python enumeration, the relational query of joins,
and GRAPH_TABLE's `MATCH ANY` within two hops under a role whose row
policies hide what it may not use, with `native_graph_search` off, on
(its plan naming the native search) and as built. A mismatch prints its
seed and the smallest instance that still disagrees, as SQL. `make test-hybrid` runs both targets and compares window
results with SQLite over the same token, plain coordinates and squared
distances. Additional checks compare L1, cosine and inner-product ranks
with scalar arithmetic. The tests cover NULLs, ties, updates, rollback,
row policies, pagination, sparse slots and different session limits on
a shared table.

## Subqueries and graph matches as candidates

A key filter of the form `id IN (SELECT ...)` already turns the subquery's
answer into a sorted list of rows. With `hybrid_search` on, a text search
on an indexed column of the same table narrows that list too: the two
sorted lists are intersected before any row is read. The subquery may be a
`GRAPH_TABLE` match, so the rows a few hops from a node meet the rows that
mention a word:

```sql
SET hybrid_search = on;
SELECT p.id FROM node p
WHERE p.id IN (SELECT t FROM GRAPH_TABLE (supply
        MATCH ANY (s IS n WHERE s.id = 7)-[l IS ships]->{1,2}(t IS n)
        COLUMNS (t.id AS t)) g)
  AND to_tsvector('simple', p.body) @@ to_tsquery('simple', 'rare');
```

`EXPLAIN ANALYZE` shows `row slots` as the subquery access and `text`
among the candidate sources. The text postings are used only when they are
at most about four times the subquery's list, and the candidate budget
applies as usual. Each row left is still checked against the full
predicate, so the answer never changes.

## Point updates

The setting `spatial_delta_limit` controls how many distinct changed row
slots a point index can remember before the next change discards its tree.
The default is 64. Use 0 to discard on the first change, or up to 4096
to keep more changes. A build may set `DSADB_DEFAULT_SPATIAL_DELTA_LIMIT`.

```sql
SET hybrid_search = on;
SET spatial_delta_limit = 512;
SHOW spatial_delta_limit;
```

Run an eligible search after changing the setting to establish the new
capacity before a write batch. The next point probe reserves the space
against the engine memory limit. If pending changes fit, resizing keeps
them. If the count exceeds the new limit, the probe rebuilds the tree
from the current view. An unsuccessful reservation leaves the exact
predicate and any earlier complete candidate list available. Writes,
snapshot switches and undo never have to allocate this space.

Only distinct slots count. Reading a changed point refreshes its current
coordinates and keeps its replacement in the list. Repeated changes to
the same slot reuse that entry. Until the next probe, a shared tree uses
the last successful reservation, even when another session writes to it.
Each session applies its own setting when it next probes. `SET LOCAL`
lasts until transaction end and `RESET spatial_delta_limit` restores the
build default.

A larger capacity reserves more memory per tree and can increase the
cost of updating and checking its sorted change list. Compare
`spatial_delta` and `spatial_builds` for the expected mix of reads and
writes before choosing a value.

## Measuring reads and updates

Run `make bench-window-hybrid` or `nix run .#benchmark-window-hybrid` for a
checked embedded microbenchmark. It loads 30,000 synthetic rows, creates
price, text and point indexes and reuses a prepared query. It warms each
setting and alternates their order for seven pairs. Each result is checked
against independent counts, sums and ranked IDs. The TSV reports process CPU
time in microseconds including fetch and checks. It excludes data load,
index creation and the switch change. Compare candidate counts first.
The timing describes this one warm, single-client input distribution.

To compare different filter sizes and writes, run the same benchmark with
`--matrix`. Its optional argument sets the point change capacity.

```sh
make -s bench-window-hybrid BENCH_ARGS="--matrix"
make -s bench-window-hybrid BENCH_ARGS="--matrix 512"
nix run .#benchmark-window-hybrid -- --matrix 512
```

This mode keeps hybrid search on. The first nine cases combine three
price ceilings with envelopes matching no points, about one in seven
points or all points. After one warmup per case it records seven reads.
Each of seven update rounds then flips the locations of the first 1,
32, 64, 65, 512 and 513 rows in sequence. It checks the first read after
each batch. These are overlapping prefixes, so the count of distinct
changed slots depends on the last rebuild. The TSV separates write CPU
time from the read, which includes any refresh.

| Column | Meaning |
| --- | --- |
| `edge` | Both upper coordinates of the envelope, with lower corner (0,0) |
| `spatial_hits`, `candidates`, `matches` | Complete point hits, slots to recheck and independently computed rows before LIMIT |
| `delta`, `builds` | Distinct changed slots and new trees in this read |
| `start_bytes` | Live allocation bytes just before execution |
| `probe_peak_extra_bytes` | Peak increase above the start through `db_execute` |
| `query_peak_extra_bytes` | Peak increase above the same start through the final fetch |
| `write_us`, `probe_us`, `cpu_us` | Update including preparation, execution before fetch, and total read including execution and checked fetch |

The matrix uses a counting allocator. Figures include requested engine
allocation headers and exclude the counter's own bookkeeping. This
disables the default small-block cache. The numbers describe live bytes
requested by DSADB. Process memory and the size of the warmed indexes
are different measurements. A smaller peak during the probes may leave
the total query peak unchanged when the windows need more space.

### Measuring selectivity

```sh
make -s bench-window-hybrid BENCH_ARGS=--selectivity
nix run .#benchmark-window-hybrid -- --selectivity
```

This mode keeps hybrid search on. It tests points in ID order
(`clustered`) and a fixed permutation (`scattered`). Both layouts use
the ID as the price. The `totals` query takes the nearest 20 products.
The `ranked` query first keeps at most three per region with `QUALIFY`.
Both check IDs and full regional counts and sums against an independent
enumeration.

Each layout contributes one first read (`cold=1`) and seven measured
reads after a warmup for each of ten filter pairs and two queries,
giving 282 TSV rows. The narrow first read may leave lazy indexes
unbuilt. The `spatial` flag records whether the point view contributed.
`box_rows` counts all points in the box independently, even if the
engine skipped the spatial probe. Compare the 16- and 17-point boxes
at price 7500 to see when the bounded trial gives way to intersection.

### Calibrating the choice

```sh
make -s bench-hybrid-calibrate
make -s bench-hybrid-calibrate BENCH_ARGS="--background 2 --repeat 9"
```

The query of [Regional totals](#regional-totals-before-a-limit) runs over
30,000 rows whose terms are skewed: one in every row, then in half, a
tenth, a hundredth and a thousandth of them, and one in a tenth packed
among the cheapest prices (so it is not independent of the range). For
each term, eight price ceilings and two radii (one holding about 5% of
the points, one holding all), it runs each list once, so that what one
builds (a point tree a long list steps on) is there for all, then runs
with the default and with each list forced, checks that all give the
same rows, and prints the times
and the default's regret: its time over the fastest forced one, and the
forced time of the list it chose over the fastest (the same plan timed
twice differs by noise, which other clients make larger). `--background
N` runs N other processes with the same queries meanwhile, and `--set
hybrid_recheck_cost=64` tries another cost.

Here, on two cores, the choice's regret over the 96 cases (seven runs,
the median kept):

| Load | Median | Mean | Worst | Over 1.25x |
| --- | ---: | ---: | ---: | ---: |
| none | 1.00x | 1.07x | 2.37x | 8 |
| two processes querying | 1.00x | 1.09x | 2.33x | 10 |
| 64 rows changed before each case | 1.00x | 1.04x | 1.87x | 6 |

Before the posting's length was known, a rare term with a narrow range
rechecked the range's rows: up to 45 times slower than intersecting the
two lists. Before the point step was priced, 64 changes before each
case gave a mean of 1.66x and a worst of 17.06x: the changes drop the
point tree, the planner then priced a step as reading every point, chose
the lists that leave the fewest rows to avoid it, and the tree was never
built again (`hybrid_point_step = always` still does: 1.28x and 11.84x
in the same run as 1.08x and 4.20x by cost). The worst cases with
changes after that (6.61x) came from the order the lists ran in: a
forced long list built the point tree the default had declined to build
for its short one, and the lists timed after it stepped on that tree.
With every list run once first, and a cold tree's build priced less the
steps it kept from being taken, the worst is 1.87x. With
`hybrid_recheck_cost` at 16 the default's worst regret was 4.11x; at 64
it did better without changes (1.52x) and worse with them (3.31x).

### Radius, skew and concurrent clients

```sh
make -s bench-window-hybrid BENCH_ARGS="--radius 64"
make -s bench-window-skew BENCH_ARGS="--rows 8192 --repeat 3"
make -s bench-window-clients BENCH_ARGS="--readers 8 --rounds 40"
make test-hybrid-loopback
```

Both `--radius` and `--selectivity` take an optional probe limit. The skew
benchmark compares DSADB and SQLite FTS5 with R-tree against a Python
model before and after updates and rollback. The client benchmark needs
libpq and starts a temporary server on loopback. Readers check complete
snapshots during writes and the committed state afterward. Nix provides
`benchmark-window-skew` and `benchmark-window-clients` as well.

## Correctness boundaries

* The planner considers positive conjuncts on one base table and fixed
  bounds or parameters. It can select a tiny range directly, retain text
  candidates for a broad range, or intersect complete candidate sets.
  The spatial probe can further narrow the list. Candidate lists are
  never cut to the requested top-k before exact predicates run.
* With prior sorted slots, a probe can mark hits using one bit per slot
  between their extremes. For a range, the words must fit the byte cost
  of the second slot list. For points the budget is the larger of 4096
  bytes and the prior list's byte size. The allocator enforces the engine
  budget. Sparse spans or allocation failures can use sorted lists.
  Compaction waits for a complete probe. Point hits outside the span
  still count toward `spatial_candidates`.
* The opt-in `hybrid_spatial_recheck_rows` threshold can keep a complete
  initial list instead of probing the point index. In that case the
  spatial-used and spatial-build counters stay zero, the range/text
  counters still describe the list, and the scalar spatial predicate
  still runs.
* A single-column `USING rtree` index accepts points, including a stored
  expression with a fixed SRID. ST_Intersects, ST_Within, ST_Contains,
  ST_Covers and ST_CoveredBy may use a closed envelope. The scalar function
  still checks the actual geometry. Unsupported shapes, mixed SRIDs,
  unbounded coordinates and unavailable indexes use existing execution
  paths. The index reads evicted points through a transient holder.
* The in-memory R-tree belongs to the current view of the table. Index
  link and unlink record up to the reserved number of changed slots.
  The next search reads changed points from that view, excludes their
  old entries and adds their current hits. With the default capacity,
  the 65th distinct slot drops the tree for a lazy rebuild.
  Slot moves, truncation and index teardown
  discard it. Snapshot switches and undo use the same maintenance hooks.
* The vector heap reuses a computed distance only for simple leaf operands.
  The packed DOUBLE loop preserves summation order. LIMIT, OFFSET, ties and
  NULL semantics remain in the SQL executor.
* A persistent page-level spatial index, ANN, joins across independent
  search relations and a calibrated cost model remain future work.
