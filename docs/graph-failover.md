# Find a backup source

Use this query when one source may stop serving requests, while its roads
and its vertex remain open. The primary and backup are **distinct source
IDs**. Their routes can share vertices and edges. A backup can even pass
through the primary depot. To model a closed road or a removed vertex,
use [closures](graph-closures.md). The comparison can track both sources
on each side and show which requests lose their backup.

## Try an outage

From the repository root, run the six-depot demo using standard Python.

```sh
python3 examples/graph_coverage.py --demo-network --html > coverage.html
python3 examples/graph_coverage.py --demo-network --backup
```

Open `coverage.html` in a browser. The file needs no server, network or
database connection. Select a source to see how many requests change
hands, how many lose service and the extra cost of the transfers. The
demo has 77 requests, of which 74 are initially assigned and 63 have
a backup. If source 202 stops serving, 10 requests move to other depots,
5 lose service and the extra cost of the transfers is 61. The other
three unassigned requests were already outside the network.

Use the [Python module](graph-api.md) for the native version.

```sh
make -j4 python
export PYTHONPATH="$PWD/build/python:$PWD"
python3 examples/graph_coverage.py --demo-network --backend native --html > coverage.html
```

For a trusted indexed DSADB snapshot with the standard graph tables,
replace the example inputs with your own.

```sh
python3 examples/graph_coverage.py --snapshot roads.dsix --source 10 --source 20 \
    --target-file customers.txt --edge-tag road --max-cost 50 --require-backup --details
```

The snapshot command reads as the local owner. Call the Python helper on
your application's own connection for its current role and transaction.
The [coverage input format](graph-nearest.md#check-coverage-from-the-command-line)
also supports repeated target arguments and standard input.

## Query both choices

```python
import dsadb
from examples.graph_paths import DDL
from examples.graph_weighted import Nearest, NearestPair, Route, RoutePair
from examples.graph_weighted import nearest_two_sources, nearest_two_paths

with dsadb.connect() as db:
    for sql in DDL:
        db.execute(sql)
    db.execute("""INSERT INTO graph_vertex VALUES
        (10,'west depot'), (20,'east depot'), (30,'customer'), (40,'island')""")
    db.execute("""INSERT INTO graph_edge VALUES
        (101,10,30,'road',7), (102,20,30,'road',3), (103,30,10,'road',2)""")
    depots = [20, 10, 20]
    rows = nearest_two_sources(db, depots, [30, 40])
    assert rows == [NearestPair(Nearest(30, 20, 3, 1), Nearest(30, 10, 7, 1)), None]
    assert nearest_two_sources(db, depots, [30], max_cost=5) == [
        NearestPair(Nearest(30, 20, 3, 1), None)]
    paths = nearest_two_paths(db, depots, [30], max_output_ids=6)
    assert paths == [RoutePair(Route(3, (20, 102, 30)), Route(7, (10, 101, 30)))]
```

| Request | Result |
| --- | --- |
| `nearest_two_sources(db, sources)` | One `NearestPair` per reachable vertex in signed vertex ID order. |
| `nearest_two_sources(db, sources, targets)` | One pair or `None` per request in input order. |
| `nearest_two_paths(db, sources, targets)` | One `RoutePair` or `None` per request. Explicit targets are required. |

The primary is exactly the original [nearest-source](graph-nearest.md)
answer. A target with one eligible source gets `backup=None`. A target
with no eligible source gets `None`. Hidden, missing, unreachable and
over-budget targets have the same outcome. Duplicate sources cannot
occupy both positions. Repeated targets retain their order.

Minimize exact total cost, then hop count, then signed source ID.
For a given source, break any remaining tie by the signed edge-ID sequence.
Use `direction="out"` for delivery, `"in"` for travel toward the source
or `"either"` for two-way travel. Both routes start at their respective
sources in search order. Reverse each tuple to follow stored roads for an
inward query.

Both helpers read the graph once per nonempty call. Each sees the caller's
current read view, including role restrictions. They accept `backend`,
`direction`, `edge_tag`, `min_weight`, `max_cost`, `max_rows`, `max_sources`
and `max_targets` with the original nearest-source semantics. A target
counts once toward `max_targets` even with two answers. For paths,
`max_output_ids` covers the sum of IDs in **both** routes for every
request, including duplicates. A self route uses one ID. Missing routes
use zero. Empty sources or an empty explicit target list require no SQL.

## Report one outage at a time

```python
from examples.graph_coverage import graph_coverage
from examples.graph_coverage_report import render_coverage

report = graph_coverage(db, depots, customers, max_cost=50, backup=True, details=True)
html = render_coverage(report)
```

For the command line, `--backup` adds the same fields to the existing
JSON. Omitting it preserves the original output. Counts refer to requests,
including duplicates.

| Field | Meaning |
| --- | --- |
| `assigned` | Requests served before any outage. |
| `protected` | Assigned requests that also have a backup within budget. |
| `without_backup_targets` | Assigned requests with no eligible alternative. |
| `unassigned_targets` | Requests without a primary. |
| `by_source` | For each primary, the assigned count, sum and highest initial cost, plus reassigned count, lost count and extra cost under its own outage. |
| `transfers` | One row per primary and backup combination, with the number of transfers and the sum of backup cost minus primary cost. |
| `assignments`, `backups` | Ordered primary and secondary labels with `--details`. Each absent answer is JSON null. |

For a given source, requests still served equal `assigned - lost`.
Additional cost counts transferred requests only. A source outage does
not change requests already served by other sources. Each row describes
a separate scenario. Capacity limits and simultaneous outages are outside
this model.

- `--require-all` exits with 3 if any request has no primary.
- `--require-backup` enables backups and exits with 3 if any request
  lacks two distinct sources. The report is still printed.
- `--html` enables backups and prints an offline report with source IDs,
  counts and costs. It omits target lists and per-request assignments.
  Treat aggregates as potentially sensitive. The HTML mode and `--details`
  are mutually exclusive. A static table remains available without scripts.

## Native interface and algorithm

The optional methods `db.graph_nearest_two_sources(sql, sources, targets=None, ...)`
and `db.graph_nearest_two_paths(sql, sources, targets, ...)` accept the
same five-column SELECT and arguments as the corresponding one-source
methods. They return ordinary tuples. C callers use
[db_graph_nearest_two](../include/db.h) with the existing
`db_graph_nearest_t`. Its count is the number of **rows**. For target i,
rows 2i and 2i+1 hold the primary and backup. A missing slot has
`hops == DB_GRAPH_UNREACHABLE`. Always check the sentinel before reading
the cost, source or path. Release the result with `db_graph_nearest_free`
on the owning database.

The indexed DSA heap holds at most two entries per vertex. A candidate
from a known source can improve its own slot. A third distinct source
can replace the worse slot. It can be discarded if both current sources
beat it, because those sources could take the same suffix from this
vertex. Nonnegative weights and increasing hop counts ensure that all
predecessors for equal-cost, equal-hop candidates settle first. Slot
indices stay stable. The result is ordered when materialized. An optional
breadth-first pass follows only optimal edges for the same owner to
recover deterministic routes.

For V vertices and E projected edges, the native search takes
O((V + E) log(V+1)) time. Preparing IDs, ordering neighborhoods and
resolving scattered external IDs can add sorting or binary search work
as in the [original query](graph-nearest.md#how-it-works). With T targets
and L output IDs, native working and result storage is O(V + E + T + L)
in addition to caller inputs. The portable implementation settles at
most two sources per vertex and can leave stale heap entries until popped.
A graph with only one reachable source for a target may require the
entire cost-bounded search to prove that a backup is absent.

## Reproduce the checks

```sh
make test-graph
make bench-graph-failover BENCH_ARGS="--vertices 4096 --repeat 6"
```

The report and raw data are `build/graph-failover.html` and
`build/graph-failover.json`. The benchmark compares native and portable
two-source queries with one native nearest query followed by a targeted
rerun for each affected group. All use the same indexed snapshot and
include Python result conversion. Tests also compare complete route IDs
against exhaustive simple paths and simulate actual removals from the
source list.
