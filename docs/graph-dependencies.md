# Dependencies and cycles in a visible SQL graph

Use the graph tables or equivalent views described in [graph paths](graph-paths.md).
Each edge points from a prerequisite to a consumer. Reverse the endpoints
in your view if you store “depends on” edges in the opposite direction.

```python
from examples.graph_dependencies import dependency_plan, strongly_connected_components

plan = dependency_plan(db, edge_tag="requires", min_weight=1)
if plan.order is None:
    print("Cycle witnesses", plan.cycles)
    print("Waiting on a cycle", plan.blocked)
print("Runnable rounds", plan.runnable_layers)
```

Each call reads the graph once with bound parameters. It uses the current
role, policies and transaction snapshot. Both endpoints must be visible.
An isolated vertex is a task with no prerequisites. A filtered or restricted
view can hide real dependencies. Only use the plan for actual scheduling
if the caller can see the full dependency set and has ensured it is current.
This read-only helper never executes tasks.

* `strongly_connected_components(db, **filters)` returns a sorted list of
  (vertex, minimum ID in its mutually reachable group) pairs. Use
  [weak components](graph-components.md) to ignore direction instead.
* `plan.labels` contains those pairs as a tuple. `arcs` lists distinct
  cross-group dependencies. `component_layers` groups component IDs into
  topological rounds. These rounds include cycles for diagnostic use.
* `cycles` contains one closed witness per cyclic group, including self-loops.
  Each starts at the least vertex in its group, takes the fewest hops back
  to that vertex and breaks ties by signed edge ID sequence. It alternates
  vertex and edge IDs, ending on the starting vertex. Other members of the
  same group may be absent from that witness. Use labels for full membership.
* `blocked` lists noncyclic descendants of cycles. `runnable_layers` includes
  all remaining acyclic tasks, sorted within each round. `order` is the
  flattened complete schedule for a DAG, an empty tuple for an empty graph
  and `None` if even one cycle exists.

The demo has a 3 → 4 → 3 cycle. Task 5 waits on 4. Tasks 1 and 2 can run
in that order. The cycle witness is `(3, 12, 4, 13, 3)`.

```sh
python3 examples/graph_dependencies.py
PYTHONPATH=build/python python3 examples/graph_dependencies.py --engine dsadb
python3 tests/graph_dependencies.py build/python/dsadb*.so
```

For preselected four-column rows, `strong_labels(rows)` and `plan_rows(rows)`
accept the same projection as the weak components helper. IDs must be unique
per kind, signed 32-bit integers. Row order is immaterial.

Iterative Kosaraju passes, Kahn rounds and reverse searches visit O(V + E)
items before sorting. The reverse searches operate on disjoint groups.
Including deterministic output ordering, expected time is
O(V log(V+1) + E + A log(V+1)) with A distinct cross-group arcs.
Strong labels alone omit the A term. Space is O(V + E) in Python, outside
the engine memory budget, in addition to the SQL results. No adjacency
or labels are retained across calls. No recursive DFS or database writes.
