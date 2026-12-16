# Auditing dependencies and single points of failure

Use a connection for the caller's own transaction and policies.

```python
from examples.graph_audit import graph_audit
from examples.graph_resilience import resilience

audit = graph_audit(db, edge_tag="requires", details=True, max_rows=100000)
print(audit["cycles"], audit["blocked"], audit["bridges"])
print(resilience(db).vertex_cuts)
```

For local use, the standalone command accepts a disposable SQLite demo or a
trusted indexed DSADB snapshot. The snapshot reader runs as the local owner.
Use the connection API for restricted users. A snapshot path must not come
from an untrusted client.

```sh
python3 examples/graph_audit.py --demo --details
PYTHONPATH=build/python python3 examples/graph_audit.py --snapshot graph.dsix \
    --edge-tag requires --require-dag --details > graph.json
```

The command writes JSON to standard output. It exits 0 on success, 1 on a
read or validation failure, 2 for invalid command syntax and 3 when
`--require-dag` detects a cycle. Exit 3 still writes a complete report.
With a row-cap error it writes no report. The default `--max-rows` is
100000. `--memory-mib` sets the DSADB connection budget, default 64 MiB.
See [resource limits](graph-analytics.md) for what each setting controls.

## Report version 1

The combined report reads exactly one projection. The counts, witnesses
and failure impacts all describe that same view. An edge contributes to
`edges` only if both endpoints are visible. A tag or minimum-weight filter
can change the result. A partial view cannot establish global safety.

* Directed analysis treats each source as a prerequisite. `cycles` has
  one alternating vertex/edge witness per cyclic component. `cyclic_vertices`
  counts all vertices in such components. `blocked` lists noncyclic descendants.
  `runnable` counts the rest. [Dependency plans](graph-dependencies.md)
  explain layer ordering and tie-breaking.
* Undirected analysis treats each edge ID as one independent link. Parallel
  or reverse edges protect each other against a single link failure. A loop
  never connects two pieces. A physical cable represented by two arcs must
  be consolidated to one logical edge in your view if the two fail together.
* `bridges` lists links whose individual removal splits a connected component.
  `vertex_cuts` lists vertices whose individual removal has the same effect.
  `sizes` describes the surviving parts of the affected component, in ascending
  order. `separated_pairs` counts previously connected unordered pairs of
  surviving vertices that could no longer reach one another. Other components
  and the failed vertex contribute nothing. A split into parts of sizes 2 and
  3 disconnects six pairs. The audit ranks failures by descending impact,
  then ascending signed ID.
* `--details` adds weak and strong labels, condensation arcs, component rounds,
  runnable rounds and `bridge_blocks`, the labels after removing all bridges.
  Each label is the smallest vertex ID in that group.

`resilience(db)` returns just the undirected analysis with cuts in ID order.
Its iterative DFS tracks discovery order and the earliest ancestor reachable
from each subtree. Only the exact parent edge is skipped. Subtree sizes
determine the number of disconnected pairs in one pass. Another traversal
ignores all bridges to find the remaining blocks. Time is O(V + E) before
sorting and space is O(V + E) outside the database budget. The audit also
performs the directed component analysis.

Run `python3 tests/graph_resilience.py build/python/dsadb*.so` to compare
against repeated deletion, check row visibility and exercise the CLI.
