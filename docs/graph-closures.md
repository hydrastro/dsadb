# Compare road and vertex closures

A closure changes the graph for one call. Closing a road removes one edge
in every travel direction. Closing a vertex removes it as a source, target
and transit point, along with every incident edge. To stop a depot from
serving customers while leaving its roads open, use the
[service outage model](graph-failover.md).

## Try a scenario

Run from the project root. Both demos work with standard Python and SQLite.

```sh
python3 examples/graph_coverage.py --demo-network --routes --backup \
  --close-vertex 202 --close-vertex 5002 --close-edge 1 --html > impact.html

python3 examples/graph_audit.py --demo --compare --close-edge 13 --require-dag
```

In the first demo, 74 of 77 requests initially have service. The closures
leave 62 served. Ten switch depots and their total cost increases by 61.
Of the 63 requests with two sources before the closures, 37 retain two,
21 keep one, and five lose both. Those five are part of the 12 newly
unserved requests. Three requests had no service to begin with.

The second demo removes a dependency from task 4 to task 3. That resolves
a cycle and lets tasks 3, 4 and 5 run. Edge 12 becomes a bridge. One pair
of surviving vertices loses strong connectivity, though all five vertices
remain connected when directions are ignored.

## Use an existing connection

The following example uses a small SQLite database. In an application,
pass the open DSADB connection directly. The graph helpers use the
[existing schema](graph-paths.md) and respect the caller's current read
view, transaction, permissions and row policies.

```python
from contextlib import closing
from examples.graph_closures import Closures
from examples.graph_coverage import demo
from examples.graph_impact import graph_impact
from examples.graph_queries import connected
from examples.graph_weighted import compare_paths, compare_sources

closed = Closures(edges=[102])
with closing(demo()) as db:
    sources, targets = [10, 20], [30, 40]
    customer, island = compare_sources(db, sources, targets, closures=closed)
    assert (customer.before.source, customer.after.source) == (20, 10)
    assert (customer.before.cost, customer.after.cost) == (3, 7)
    assert island.before is None and island.after is None

    routes, = compare_paths(db, sources, [30], closures=closed, backup=True,
                            max_rows=100, max_output_ids=9)
    assert routes.before.primary.ids == (20, 102, 30)
    assert routes.before.backup == routes.after.primary
    assert routes.after.backup is None

    report = graph_impact(db, sources, targets, closures=closed, backup=True)
    assert report["newly_exposed_targets"] == [30]
    assert report["unassigned_before"] == [40]
    assert connected(db, [(10, 30), (20, 30)], closures=closed) == [True, False]
```

Each nonempty comparison runs two searches on **one SQL projection**.
The second search cannot see a later commit. Separate helper calls can
observe different commits. Use a pinned view if multiple calls must agree.
No tables or indexes are created and nothing is cached between calls.
Native statement preparation can retry a stale schema or role. Permission
errors propagate. Empty source or target batches skip SQL.

| Question | Python call | Result for each explicit target |
| --- | --- | --- |
| Who serves it now and after closures? | `compare_sources(..., closures=closed)` | `Change(before, after)` with optional `Nearest(vertex, source, cost, hops)` |
| Which exact roads change? | `compare_paths(..., closures=closed)` | `PathChange` with optional `Route(cost, ids)`. IDs alternate vertices and edges. |
| Does it retain a backup? | Either call with `backup=True` | `BackupChange` or `BackupPathChange`. Each served side has `.primary` and optional `.backup`. |
| Which requests lose service or change source? | `graph_impact(..., closures=closed)` | Aggregate counts, target lists, transfer totals and a breakdown by original source. |

Targets keep their order and multiplicity. A closed, absent, hidden,
unreachable or over-budget target gives `None` for that scenario.
Repeated source IDs count once when choosing winners. A backup uses a
different source and may share roads or junctions with the primary.
Candidates rank by cost, hops, signed source ID, then signed edge sequence.
Use `direction="in"` for travel toward sources. Path IDs start at the
source in the chosen search direction.

The existing [weighted and component helpers](graph-api.md) also accept
`closures=closed` for **after only** queries, including costs, paths,
nearest sources, backup choices and connectivity. `connected` returns
`None` if either endpoint is absent. `graph_coverage`, `graph_audit`,
`dependency_plan`, `resilience` and the standalone component helpers
accept the same option. SQL walk generation and the core BFS API are
unchanged.

## Read the reports

`graph_impact` counts requests. The input can contain several requests
for the same target. `unassigned_before` and `lost_targets` are disjoint.
Among requests still served, `changed_labels` counts differences in
primary source, cost or hops. `routes=True` also detects a change in exact
primary route IDs even when the label stays the same. `changed_source`,
`higher_cost` and `changed_routes` may overlap. `extra_cost` sums cost
increases for requests still served, attributed to the original source.
`by_source` counts incoming and outgoing transfers separately.

With `backup=True`, `protected_before` and `protected_after` count requests
having two eligible sources. `newly_exposed_targets` had two and retain
only one. `lost_both_targets` had two and lose service completely.
`details=True` supplies ordered labels, plus route IDs when requested.
The HTML report omits individual target lists and paths. It includes
source IDs, totals and transfers.

Use `--compare` for JSON summary, `--details` to include assignments or
`--routes` for a comparison with exact paths. `--html` produces an offline
aggregate report. `--backup` includes both choices. With no comparison
flag, `--backup` models individual source outages on the remaining graph.
Use a trusted local owner's snapshot with `--snapshot`, one or more
`--source` arguments and repeated `--target` or `--target-file`. Use the
connection API when the application runs under a specific role.

`compare_audits(db, closures=closed, details=True)` in `examples.graph_audit`
returns `before`, `after` and `changes` from one unweighted read. The two
separation counts refer to unordered pairs of **surviving** vertices that
were connected in the same weak or strong component and no longer are.
The algorithm subtracts component pair counts after restricting both
partitions to survivors. It avoids enumerating all pairs and tolerates
deletion of a component's smallest ID. New bridges and articulation points
refer to the undirected graph. `newly_runnable` lists surviving tasks no
longer blocked by cycles.

`--require-all`, `--require-backup` and the audit's `--require-dag` check
the remaining graph. A failed requirement prints a valid report and exits
3. Runtime errors exit 1 without a partial report. Argument errors exit 2.

## Rank independent closures

Use the ranking tool to choose which road or junction to review first.
It measures each candidate **by itself**, against the same starting graph.
The first example checks every usable road on the demo network.
The second checks just three separate failures.

```sh
python3 examples/graph_risk.py --demo-network
python3 examples/graph_risk.py --demo-network --vertex 202 --vertex 5002 --edge 1
```

To build the optional native extension and write a standalone HTML report
to `build/graph-risk-demo.html` without running tests, use

```sh
nix develop -c make -j4 demo-graph-risk
```

With a configured DSA build, omit `nix develop -c`. The report shows service
loss and backup loss separately. Expand a row for its remaining coverage or
hide rows with no measured change. It includes candidate IDs and totals.
It omits per-request assignments and routes. A target that is itself a
candidate still appears by its candidate ID.

In the demo, road 26 causes the most losses among individual roads.
Closing depot 202 or junction 5002 independently costs five requests each.
The depot closure also leaves 21 other requests without a backup. The
junction closure cuts off five requests that originally had two sources.

```python
from contextlib import closing
import sqlite3
from examples.graph_closures import Closures
from examples.graph_coverage import demo_network
from examples.graph_risk import rank_closures

with closing(sqlite3.connect(":memory:")) as db:
    sources, targets = demo_network(db)
    candidates = Closures(vertices=[202, 5002], edges=[1])
    result = rank_closures(db, sources, targets, candidates=candidates)
    assert [row["id"] for row in result["ranking"]] == [202, 5002, 1]
```

Rows sort by most newly unserved requests, then most newly exposed, highest
extra cost and most transfers. Exact ties sort by kind and signed ID.
Requested IDs remain in the output even if absent or invisible. Omitting
`candidates` automatically selects only usable visible edges with both
endpoints present. An explicit empty `Closures()` ranks no candidates.
Repeated targets carry their full request counts. Use `--snapshot` with
repeated `--source` and `--target` or `--target-file` for a trusted snapshot.

The CLI prints a JSON report by default. Add `--html` for the offline view.
Both formats keep the full ranking when a requirement fails. Use either
requirement, or combine them. An unmet requirement exits with status 3.

| Option | Condition for success | Demo example that fails |
| --- | --- | --- |
| `--require-no-loss` | Every served request stays served. | Road 26 cuts off five requests previously served by one source. |
| `--preserve-backups` | Every request with two sources keeps two. | Road 6 leaves six requests with just one source. Road 10 removes both sources from one request. |

Use `backend="auto"` (default) to select the optional native method on
DSADB and portable Python on SQLite, the standard extension or an earlier
graph extension. Use `backend="native"` or `backend="python"` to require
one implementation. The CLI accepts the same names with `--backend`.
The demo uses SQLite unless `--backend native` is given. Native errors
propagate without a fallback read. Each implementation uses one weighted
projection on the caller's connection. No route matrix is built.

The default `max_candidates` is 256. The CLI also caps candidate inputs
before deduplication. The default `max_work` is 5,000,000. The estimate
multiplies one plus the number of candidates by the sum of
visible vertices, usable directed arcs, source inputs and target requests.
It counts both directions of a two-way road and the baseline search. It
limits the scale of repeated searches. Heap operations and Python memory
vary with graph structure. Use `--max-candidates` and `--max-work` to
change the limits. The tool rejects an excess before running the searches.

### Native independent closures

Each ranking call builds one adjacency and one DSA indexed heap. During the
baseline search, the algorithm records a predecessor for each winning
source slot. Starting at the requested targets, it walks these links back
to the primary and backup sources, visiting shared prefixes just once.
If a candidate lies on none of those routes, both original choices still
work. Removing a road or vertex cannot improve an alternative or bring an
unserved request into service. This proves zero impact without a rerun.
A candidate on a selected route can also have zero impact if an equally
good route survives. The work bound still charges every candidate.

For each remaining candidate the next search starts with a cleared heap.
It skips the closed vertex as a root and a destination, or skips the
closed edge ID in both directions. Baseline labels and aggregate rows
survive between searches. Intermediate paths and query results never
persist between calls. The additional space is linear in vertices, edges,
sources, requests and candidates. The database memory limit covers native
routing allocations. Python objects and report rendering require separate
memory.

For a custom five-column graph SELECT, the optional method
`db.graph_closure_impacts(sql, sources, targets, candidates=(vertices, edges), ...)`
accepts sorted distinct tuples. It returns
`(assigned_before, protected_before, work, rows)`. Each row contains
`(kind, id, lost, newly_exposed, lost_both, changed_source, higher_cost, extra_cost)`.
The rows are in candidate order, vertices first and then edges. The
`rank_closures` helper applies the public ranking order. Omit candidates
for all usable visible edges. Both source and target inputs must be
nonempty. A self-loop counts once for work even with two-way travel.

C callers pass the candidate arrays as `options.closures` to
`db_graph_closure_impacts` in [db.h](../include/db.h).
A NULL pointer selects visible edges. A non-NULL empty structure selects
none. Each output row indicates whether a search ran in `evaluated`.
Added cost equals `extra_high * 2^64 + extra_cost.high * 2^32 + extra_cost.low`.
Free the result with `db_graph_risk_free` on its owning database. Cancellation
and allocation failure leave the output empty.

### Checks and measurement

```sh
make test-graph
make test-graph-exhaustive
make bench-graph-risk BENCH_ARGS="--vertices 4096 --candidates 16 --repeat 6"
```

The focused checks are part of `graph-api-check`. The separate exhaustive
target compares all 729 three-vertex directed graphs without loops with
each edge absent, free or unit cost. It uses Floyd-Warshall on each
physically filtered network, seven nonempty source sets, three directions,
duplicate requests and signed ID extremes.

Open `build/graph-risk.html` to compare native ranking, portable ranking
and one native `graph_impact` call per candidate. The last approach builds
full service breakdowns. Every method runs on its own warmed connection
to the same indexed snapshot. The benchmark rotates timing order, checks
every answer and measures Python allocations separately. The raw samples
and checksums are in `build/graph-risk.json`.

## Bounds and implementation

* `Closures(vertices=(), edges=(), max_ids=100000)` accepts signed 32-bit
  integers. The shared input cap counts duplicates before normalization.
  Iteration stops at the first excess ID. Vertex and edge IDs are separate
  namespaces. Missing and invisible IDs have no effect. Reported closure
  counts describe distinct requested IDs, so they reveal no hidden matches.
* SQL applies `edge_tag` and `min_weight` first. `max_rows` counts all
  projected rows before closures, including dangling edges. Duplicate IDs
  within either kind fail even if closed. Weighted searches ignore NULL
  weights and edges without both endpoints. A negative usable weight fails
  the query. A comparison validates the full original graph as well.
* The CLI defaults to 100,000 rows, source inputs, target inputs, combined
  closure inputs and output IDs, each with a separate cap. Repeat
  `--close-vertex` and `--close-edge` as needed. Set `--max-closures` to
  change their shared cap. The lower-level helpers accept explicit limits.
  `max_cost` applies to each path. `max_output_ids` covers **all** route
  IDs for both sides, including backup paths and duplicates. Exceeding a
  limit returns no partial answer.
* Build the [optional extension](graph-api.md) for `backend="native"`.
  `auto` uses the Python implementation on SQLite or an older binding
  without closure support. Direct extension calls use
  `closures=(vertex_tuple, edge_tuple)` with strictly increasing distinct
  IDs. `graph_compare_sources`, `graph_compare_paths` and the corresponding
  `graph_compare_two_sources` and `graph_compare_two_paths` take a
  five-column graph SELECT, sources and explicit targets.
* In C, initialize
  `db_graph_route_options_t` with `db_graph_route_options_init`, set `paths=0`
  for labels and set `closures` to a borrowed `db_graph_closures_t`. Its two
  signed ID arrays must each be strictly increasing and remain valid
  through the call. `db_graph_compare_closures` returns one row per target
  on each side. `db_graph_compare_two` returns primary then backup for each
  target on each side. Missing rows use `DB_GRAPH_UNREACHABLE` for hops.
  Supply two distinct fresh outputs. Free both with `db_graph_nearest_free`
  before closing the owning database. `db_graph_partition_filtered` takes
  the same exclusions for a four-column projection.
* Native comparisons keep one set of raw records and release search
  workspace between passes. Vertex filtering uses an ordered merge.
  Edge filtering takes a binary search per edge when the exclusion list
  is nonempty. Both compact the existing arrays in place. The second pass
  retains the first answer, which can increase peak memory over separate
  calls. The engine budget covers native graph data. Python inputs,
  objects, portable algorithms and reports use additional memory.

## Build and measure

```sh
make -j4 python
make test-graph
make bench-graph-closures BENCH_ARGS="--repeat 12"
```

The benchmark compares shared native and portable reads with two separate
native calls against the same immutable indexed snapshot. It checks every
answer, rotates timing order and measures Python allocations separately.
`build/graph-closures.json` includes the raw timings and peak byte counts.
The Python and database peaks measure different allocations and may occur
at different times.
