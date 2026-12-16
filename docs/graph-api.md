# Graph analytics in Python

The `dsadb` module's connections have the graph methods below; the C
functions behind them are in the library and declared in
[db.h](../include/db.h). From the repository root, with the pinned DSA and
the Python development headers:

```sh
make -j4 python
make test-graph
export PYTHONPATH="$PWD/build/python:$PWD"
```

With Nix, prefix the make commands with `nix develop -c`. `make test-graph`
runs every graph test and the smoke example. The second path entry lets the
examples import their helpers. While a graph method runs, closing its
connection, or a parameter conversion that would, fails with SQLSTATE 55000
instead of freeing memory the call still uses.

## Components

Use the tables from [graph_paths.py](../examples/graph_paths.py). For a
connection named `db` with those tables already populated, try

```python
from examples.graph_queries import components, component_sizes, component_count, connected

print(components(db, mode="strong", max_rows=100000))
print(component_sizes(db, edge_tag="rail"))
print(component_count(db, min_weight=1))
print(connected(db, [(1, 3), (2, 1)], backend="native"))
```

Each call reads the current view with one SQL statement. Weak connectivity
ignores direction. Strong connectivity requires mutual reachability.
Isolates count. Labels are the minimum signed vertex IDs. Component rows are
sorted by vertex and sizes by label. The pair query returns booleans in input
order, retaining duplicates. An absent or hidden endpoint gives `None`, even
for a self-pair. Two visible vertices in different components give `False`.
An empty batch needs no SQL.

All four helpers accept `mode="weak"` or `"strong"`, bound `edge_tag` and
`min_weight` filters, `max_rows` and `backend`. The default `"auto"` uses
the extension when present. Use `"python"` for the portable implementation
or `"native"` to require C. No execution failure triggers an alternate read.
SQL privilege and memory errors propagate. The row cap includes dangling
edges before endpoint filtering. Exceeding it raises `ValueError`.

For a custom trusted four-column [projection](graph-partition.md), the methods
are `db.graph_components(sql, ...)`, `graph_component_sizes`,
`graph_component_count`, and `graph_connected(sql, pairs, ...)`. The optional
arguments are `mode`, `params` and `max_rows`. C callers can use
`db_graph_partition_bounded`, `db_graph_partition_find` and `db_graph_partition_sizes`
with the existing partition functions. Counting and pair queries still compute
the internal partition but avoid returning all Python label tuples. Size
aggregation and pair lookup use sorted labels, with constant-time lookup for
contiguous IDs and logarithmic worst-case lookup otherwise. Pair conversion
and Python outputs are outside the database budget. There is no graph cache.

## Independent closures

Use [rank_closures](graph-closures.md#rank-independent-closures) to rank
single-road and vertex closures on the current connection. The optional
`graph_closure_impacts` method shares one read, adjacency and indexed heap
across candidates. Run `make demo-graph-risk`
to build and generate a sample report without invoking tests.

## Weighted routes

The existing [weighted helpers](graph-weighted.md) use the same backend
selection. The public route is still a `Route(cost, ids)`. Its IDs alternate
vertices and edges. For example, on a populated connection

```python
from examples.graph_weighted import cheapest_paths, costs_from, minimum_costs

pairs = [(1, 3), (2, 3), (3, 1)]
print(minimum_costs(db, pairs, max_cost=50))
print(cheapest_paths(db, pairs, max_rows=100000, max_pairs=500, max_output_ids=5000))
print(costs_from(db, 3, direction="in", max_cost=50, backend="native"))
```

The last call finds all visible vertices that can reach 3 for a total cost
of at most 50. It returns sorted `(vertex, cost)` rows, including `(3, 0)`
if 3 is visible. A missing or hidden start gives an empty list. A single
search visits the bounded frontier and requires no destination list or
separate SQL query to enumerate vertices.

For custom projections supply a trusted SELECT returning five INTEGER
columns in the order `kind, id, src, dst, weight`. The built-in projection
generator is in [the input helper](../examples/_graph_input.py). The
extension methods `graph_weighted_paths(sql, pairs, ...)`,
`graph_weighted_costs(sql, pairs, ...)` and `graph_costs_from(sql, start, ...)`
take `direction`, `params`, `max_cost` and `max_rows`. Only the first accepts
`max_output_ids`. Its low-level result entries are ordinary
`(cost, ids_tuple)` pairs or `None`. Use the example helpers for named tuples
and automatic backend selection. Errors from SQL preparation, privileges and
execution always propagate.

## Nearest sources

Use [nearest_sources and nearest_paths](graph-nearest.md) to start one
search from many vertices. For example, find the cheapest depot a customer
can reach along directed roads, with a total travel budget of 50.

```python
from examples.graph_weighted import nearest_sources

print(nearest_sources(db, [10, 20], [30, 40], direction="in", max_cost=50))
```

Omit the target list for all reachable vertices. With a target list the
result keeps its order and duplicates. Each entry is a
`Nearest(vertex, source, cost, hops)` or `None`. Use `nearest_paths` with
explicit targets to get routes in search order.

For [two distinct sources](graph-failover.md), use `nearest_two_sources`
or `nearest_two_paths`. A pair exposes `.primary` and `.backup`. A target
without any source gives `None`. Both choices share a single traversal and
the aggregate ID limit. The coverage command can also report the impact
of losing one source at a time.

Use [`Closures`](graph-closures.md) with the weighted and component helpers
to exclude vertices or edges for a single call. `compare_sources` and
`compare_paths` return before and after results from the same SQL read.
Pass `backup=True` to compare both the primary and a second distinct source.

## Limit work and output independently

| Option | Scope | What counts |
| --- | --- | --- |
| `max_rows` | All high-level queries and extension methods | Projected vertices plus selected edges, including dangling edges and NULL weights. Positive, up to 2,147,483,646. |
| `max_pairs` | High-level `connected`, `cheapest_paths`, `minimum_costs` | Requests including duplicates. The helper stops after consuming the first excess pair, before SQL. |
| `max_sources` | Nearest queries | Source inputs including duplicates and hidden or missing IDs. |
| `max_targets` | Nearest queries | Explicit inputs including duplicates, or reachable output rows when targets are omitted. |
| `max_cost` | Weighted queries | Inclusive total cost. More expensive destinations are unreachable within this budget. |
| `max_output_ids` | Weighted path queries | Total vertex and edge IDs in the answer. Count duplicates separately. A self path uses one ID, an unreachable pair uses none. |

The default for each option is `None`. Pair and ID caps can be zero.
Exceeding a size cap raises `ValueError` without partial results. The native
database memory budget is independent. A memory failure propagates as a
DSADB error. Limit the pair iterator before calling the low-level extension
directly. The output cap applies to route IDs and does not limit the input.
SQL can still do substantial work in the underlying views. The native
progress handler checks projection, search and result construction. In-place
sorts and Python result conversion can delay cancellation.

## Native routes

The route functions are part of `libdsadb`; see [db.h](../include/db.h)
for their options and ownership.
Total cost is represented by two unsigned base-2³² digits. Python conversion
uses integer arithmetic. A minimum path uses at most 2³² − 1 edges of cost
at most 2³¹ − 1 each, so all possible simple path totals fit.

A batch groups nontrivial visible requests by the smaller set of distinct
starts or targets. The latter case reverses adjacency. The DSA indexed
heap holds one entry per queued vertex, ordered by cost and hop count.
After the requested goals settle, a forward path search follows optimal
edges in breadth-first order. It sorts each needed neighborhood by signed
edge ID at most once per batch. A reverse search instead chooses the least
first edge among equal distance and hop candidates. Neither cost-only query
builds predecessor paths. The working state belongs to one invocation.

For V vertices, E projected edges, K distinct search roots, P pairs and L
returned path IDs, working storage including results is O(V + E + P + L).
With expected constant-time ID lookup, the worst case including sorting is
O(V log(V+1) + E log(E+1) + K (V + E) log(V+1) + P + L).
A low memory budget can select binary search for sparse IDs, adding
O((E + P) log(V+1)) lookup time. The search can discard the temporary
map when mandatory arrays need the space. Pair queries release raw input
edges before allocating result rows. The portable backend uses Python memory.

## Reproduce checks and measurements

```sh
make -j4 test-graph
DSADB_EVICT_TORTURE=1 make test-graph
make bench-graph-api BENCH_ARGS="--vertices 10000 --repeat 9"
```

The full graph check includes the original analytics suites, the optional
extension and its binding regression tests, an exhaustive small-graph
oracle, allocation and cancellation tests, and native BFS regressions.
The report command creates `build/graph-api.json` and `build/graph-api.html`.
The two backends read the same snapshots through the same Python helpers.
Each case uses a dedicated reader per backend, one warm-up, alternating
timed runs, result checks and an untimed Python allocation sample. Regenerate
the local HTML from existing data with

```sh
python3 bench/graph_api_report.py build/graph-api.json > build/graph-api.html
```
