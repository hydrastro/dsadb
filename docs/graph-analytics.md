# Graph analytics

These tools operate on the [existing SQL graph](graph-paths.md). They add
no tables, persistent caches or storage formats. The native algorithms are
in the library, declared in [db.h](../include/db.h), and the
[Python module](graph-api.md) exposes them. The Python helpers in
`examples/` run on DSADB or SQLite and need only the standard library, plus
the dsadb module when using DSADB. `make -j4 python` builds the module;
`make test-graph` runs every graph test.

## Start here

Use the [closure guide](graph-closures.md) to compare a road or vertex
closure against the original graph. You can measure service losses,
backup availability, network splits and changes to a dependency schedule.
The [ranking tool](graph-closures.md#rank-independent-closures) compares
independent failures and can export an interactive offline report.

From the repository root in an environment with the pinned DSA library
and Python development headers, run

```sh
make test-graph
make bench-graph BENCH_ARGS="--vertices 10000 --repeat 9 --memory-mib 128"
python3 examples/graph_audit.py --demo --details
python3 examples/graph_coverage.py --demo --details
python3 examples/graph_coverage.py --demo-network --html > coverage.html
```

With a Nix checkout use `nix develop -c make test-graph`.

| Question | Entry point | What it returns |
| --- | --- | --- |
| Which vertices are connected ignoring direction? | [weakly_connected_components](graph-components.md) | Sorted vertex and label pairs |
| Which vertices can reach each other? | [strongly_connected_components](graph-dependencies.md) | Sorted vertex and label pairs |
| What can run, and why is work blocked? | [dependency_plan](graph-dependencies.md) | Rounds, cycle witnesses, blocked vertices and condensed arcs |
| What would a single failure disconnect? | [resilience](graph-audit.md) | Bridges, articulation points, affected pairs and blocks |
| Is the graph acyclic? | [graph_audit](graph-audit.md) | JSON-ready diagnostics with optional detail |
| What is the cheapest route? | [cheapest_path, cheapest_paths, minimum_costs](graph-weighted.md) | Exact total costs with optional paths |
| How large are my components, and are two vertices connected? | [components, component_sizes, component_count, connected](graph-api.md) | Labels, sizes, count or ordered pair answers |
| Which vertices are within a total cost budget? | [costs_from](graph-api.md) | Sorted reachable vertices and exact costs |
| Which of several sources is closest? | [nearest_sources, nearest_paths](graph-nearest.md) | Winning sources, costs, hop counts or selected routes |
| Who takes over if one depot goes offline? | [nearest_two_sources, nearest_two_paths](graph-failover.md) | Distinct backups, exact routes and outage impact |
| Can my depots serve this batch within budget? | [graph_coverage](graph-nearest.md#check-coverage-from-the-command-line) | JSON with costs by source and unassigned requests |
| Which closures cost the most service? | [rank_closures](graph-closures.md#rank-independent-closures) | Ranked single failures with lost service, lost backups, transfers and added cost |
| Can C compute labels under the DSADB budget? | [db_graph_partition_run](graph-partition.md) | Native weak or strong component rows |

### Visibility and resource limits

All database-facing Python helpers take a connection. A nonempty request reads
the graph in one parameterized SQL statement and observes that statement's
read view and the caller's policies. Filters apply to edges. A missing vertex
cannot bridge visible ones. Each call rebuilds its working graph. Vertex and
edge identity is scoped to the current view. IDs can be reused after deletion.
Do not use these labels as persistent identifiers or for authorization.

The new directed, weighted and resilience helpers accept an optional positive
`max_rows`. This counts projected vertices and filtered edge rows **before**
discarding dangling edges. The query asks for at most one row beyond the cap.
If that extra row exists, the helper raises `ValueError` without returning a
partial answer. The combined audit always applies a finite cap. The earlier
standalone weak helper keeps its original interface.

The Python module adds limits on requested pairs and returned
route IDs. See [query limits](graph-api.md#limit-work-and-output-independently).
The row cap bounds returned input rows. Python allocations, requested pairs,
route output and Python execution time remain outside DSADB's budget. A SQL
limit cannot guarantee bounded internal work for arbitrary views. Use
`minimum_costs` for large batches when route IDs are unnecessary. For native
components use the engine memory limit and progress handler.

### Timings and reproduction

`graph-report` writes `build/graph-partition.html` and `build/graph-partition.json`.
Open the HTML locally. Every pair of bars has its own scale and expandable
samples. To regenerate a chart from the raw data, run

```sh
python3 bench/graph_partition_report.py build/graph-partition.json > report.html
```

The driver generates seven graph families with known labels and checks every
returned ID in the warm-up and all measured runs. Two rings separate the cost
of scattered signed keys from the topology. One-way clusters have a single
directed arc for each unordered pair. Two-way cliques add reverse arcs with
negative IDs. Isolates stress per-vertex work. The star and chain have only
singleton strong components.

C and Python each read the same indexed snapshot on a fresh DSADB reader.
The implementation measured first alternates. The C runner prepares once.
Python uses the extension and its statement cache. Times include execution,
graph construction and labels in the implementation's own output format.
Fixture creation, process startup, opening readers, C serialization,
correctness checks and final result release are outside the timed interval.
Ratios combine algorithm, object conversion and interface costs. This is a
single-reader graph benchmark. It cannot establish general DBMS performance,
a concurrency limit or an advantage over another database.

### Test scope

`make test-graph` runs the bounded path and native BFS tests and every
graph Python suite; `make test` runs the C tests. Use
`DSADB_EVICT_TORTURE=1 make test-graph`
to repeat with forced eviction. The Python suites also run individually
without an extension argument, skipping DSADB-specific cases.
