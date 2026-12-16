# Exact integer route costs

[graph_weighted.py](../examples/graph_weighted.py) finds least-cost routes
on the same graph tables as the [minimum-hop API](graph-paths.md).
Use the minimum-hop API when weight should only filter edges.
Use [nearest_sources or nearest_paths](graph-nearest.md) to find which
of several sources can reach a target at the lowest total cost.

```python
from examples.graph_weighted import cheapest_path, cheapest_paths, minimum_costs

route = cheapest_path(db, 1, 3, edge_tag="rail", max_cost=10, max_rows=100000)
if route is not None:
    print(route.cost, route.ids)
pairs = [(1, 3), (2, 3), (3, 1)]
print(cheapest_paths(db, pairs, direction="either"))
print(minimum_costs(db, pairs))
```

Run `python3 examples/graph_weighted.py` or
`PYTHONPATH=build/python python3 examples/graph_weighted.py --engine dsadb`.
The direct rail service costs 20. The two-leg route through vertex 2 costs
5 and yields IDs `(1, 8, 2, 9, 3)`.

The [Python module](graph-api.md) runs these same helpers in C.
Use `backend="native"` to require it, `backend="python"` for the portable
code, or the default `backend="auto"`. All three choices use the supplied
connection. To enumerate every vertex reachable within cost 10, use

```python
from examples.graph_weighted import costs_from

print(costs_from(db, 1, max_cost=10, edge_tag="rail"))
```

The result contains sorted `(vertex, cost)` rows including the visible
start at cost zero. A missing start returns an empty list. Use
`direction="in"` for costs to one destination from all reachable starts.

## Contract

* Return a `Route(cost, ids)` or `None` if unreachable or absent. IDs
  alternate vertex and edge, ending on a vertex. A visible vertex reaches
  itself for zero cost. Batches preserve input order and duplicates.
  An empty batch performs no SQL. `minimum_costs` returns integers or `None`.
* `out` follows stored edges, `in` reverses them and `either` allows both.
  Parallel edges retain their IDs. Minimum total cost wins, then fewer
  hops, then the lexicographically least signed edge-ID sequence in the
  requested direction. Zero-cost cycles cannot improve the hop tie-break.
* Edge costs must be nonnegative INTEGER values through 2147483647.
  NULL weights are skipped. The presence of any negative weight with two
  visible endpoints after SQL filtering rejects the request, even in a
  disconnected region. To deliberately exclude such edges, pass
  `min_weight=0`. Edge tags use SQL equality. Missing endpoints are ignored.
* `max_cost` is an inclusive bound on the whole route. `min_weight` applies
  per edge. Total costs use exact integer arithmetic. The optional
  [row limit](graph-analytics.md) applies before route calculation.

* Use `max_pairs` to bound input batches and `max_output_ids` to cap the
  aggregate number of IDs returned by `cheapest_path` or `cheapest_paths`.
  Both count repeated requests. Exceeding either cap raises `ValueError`.

## Execution

One statement projects vertices and weighted edges. For distinct visible,
nontrivial requests the helper runs Dijkstra from the smaller set of unique
sources or unique destinations, reversing adjacency in the latter case.
Each priority is (cost, hops), which strictly increases along every edge.
Search stops once every requested goal is settled or the queue is empty.

For forward paths, a breadth-first pass through optimal edges in edge-ID
order chooses the first optimal sequence to each vertex. For reverse paths,
the least eligible edge ID at each step selects the first edge in the
original direction. Both recover the same ties. The heap contains no paths.
Cost-only calls skip reconstruction.

With K searches, P requests and L returned IDs, worst-case expected time
including sorting is O(V log(V+1) + E log(E+1) +
K (V + E) log(V+E+1) + P + L). Space is O(V + E + P + L). The portable backend allocates in Python.
The native backend charges graph storage and C results to DSADB. No cross-call cache is used. A large path batch
can exhaust Python memory even with a small graph. Use cost-only calls or
split requests within an appropriate read transaction when needed.

Run `python3 tests/graph_weighted.py build/python/dsadb*.so` for exhaustive
small-graph comparisons, deep zero-cost paths, role changes and pinned readers.
