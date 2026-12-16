# Find the nearest source

One multi-source search can assign each reachable vertex to the closest
source. A delivery service can ask which depot can reach each customer,
or which depot a customer can drive to along one-way roads. Those are
different questions. The direction determines which one gets answered.

For the closest **two distinct** sources and the cost of losing one,
see [backup sources and coverage](graph-failover.md). The optional
`--backup` flag adds transfers to the JSON report. Use `--html` for
a standalone interactive outage report.

## A complete example

Run from the repository root with the [Python module](graph-api.md)
on the Python path. The same helpers work with the regular DSADB extension
or a SQLite connection through the portable backend.

```python
import dsadb
from examples.graph_paths import DDL
from examples.graph_weighted import Nearest, Route, nearest_paths, nearest_sources

with dsadb.connect() as db:
    for sql in DDL:
        db.execute(sql)
    db.execute("""INSERT INTO graph_vertex VALUES
        (10,'west depot'), (20,'east depot'), (30,'customer'), (40,'island')""")
    db.execute("""INSERT INTO graph_edge VALUES
        (101,10,30,'road',7), (102,20,30,'road',3), (103,30,10,'road',2)""")
    depots = [10, 20]
    outward = nearest_sources(db, depots, [30, 40, 30], edge_tag="road")
    assert outward == [Nearest(30, 20, 3, 1), None, Nearest(30, 20, 3, 1)]

    inward = nearest_sources(db, depots, direction="in", max_cost=5)
    assert inward == [Nearest(10, 10, 0, 0), Nearest(20, 20, 0, 0), Nearest(30, 10, 2, 1)]
    route, = nearest_paths(db, depots, [30], direction="in", max_output_ids=3)
    assert route == Route(2, (10, 103, 30))
    assert route.ids[::-1] == (30, 103, 10)
```

Depot 20 can deliver to the customer for 3. The customer can drive to
depot 10 for 2. Vertex 40 has no roads. A route always starts at the winning
source in **search order**, alternating vertices and edge IDs. For
`direction="in"`, reverse the tuple to follow stored edges from customer to
depot. Tie-breaking uses search order even when displaying a reversed route.

| Direction | Question for each target |
| --- | --- |
| `"out"` (default) | Which source can reach the target most cheaply? |
| `"in"` | Which source can the target reach most cheaply? |
| `"either"` | Which source is closest if edges can be traversed both ways? |

## Check coverage from the command line

The [coverage example](../examples/graph_coverage.py) prints a JSON report
for an explicit list of targets. The demo needs only standard Python.

```sh
python3 examples/graph_coverage.py --demo --details
python3 examples/graph_coverage.py --demo --direction in --target 30 --max-cost 5
```

In the first command, depot 20 covers customer 30 for a cost of 3 and
target 40 is unassigned. The second command finds the return trip to depot 10.
For a trusted indexed DSADB snapshot containing the graph tables, use

```sh
export PYTHONPATH="$PWD/build/python:$PWD"
python3 examples/graph_coverage.py --snapshot roads.dsix --backend native \
    --source 10 --source 20 --target-file customers.txt --edge-tag road \
    --max-cost 50 --max-targets 10000 --require-all
```

Use one signed integer ID per line, up to 64 characters including the
line ending. Empty lines are ignored. Use `--target-file -` for standard
input, or repeat `--target`. The snapshot command runs as the local owner.
For role-specific queries call `graph_coverage(db, sources, targets, ...)`
on the application's current connection. The report uses one nearest-source
query and counts each request, including duplicates.

- `by_source` lists winning sources in signed ID order with counts, total
  cost and highest cost. A source with no assignments has no entry.
- `unassigned_targets` echoes only supplied target IDs. A hidden vertex
  and a missing vertex have the same outcome. `--details` adds ordered
  assignments with JSON null for each unassigned request.
- `--require-all` exits with code 3 after printing the report if any
  request is unassigned. Success exits with 0. Query and file errors exit
  with 1 and leave stdout empty. Argument errors exit with 2.
- The default caps are 100,000 each for rows, sources and targets.
  The snapshot reader defaults to 64 MiB of tracked database memory.

## Results and ties

- `nearest_sources(db, sources)` returns `Nearest(vertex, source, cost, hops)`
  for each reachable vertex, sorted by signed vertex ID.
- `nearest_sources(db, sources, targets)` returns a row or `None` per target,
  keeping input order and duplicates. Hidden, absent, unreachable and
  over-budget targets all give `None`.
- `nearest_paths(db, sources, targets)` requires explicit targets and returns
  a [Route](graph-weighted.md) or `None` per request. A route to a source
  itself has cost zero and one ID.
- Missing and hidden sources cannot win. Repeated sources are seeded once.
  Empty sources give an empty all-vertex result or one `None` per explicit
  target. Empty sources and empty target batches skip SQL.

The winner minimizes total weight, then hop count, then signed source ID,
then the lexicographic sequence of signed edge IDs. Every visible source
therefore wins itself even in a zero-cost cycle. Reordering source inputs
or SQL rows cannot change the winner. IDs must be signed 32-bit integers.
Costs use exact integer arithmetic, including totals above 32 bits.

## Visibility and bounds

Each nonempty request reads one projection through the supplied connection.
The current transaction, pinned reader, role and row policies apply. Each
function call performs its own read. Use one pinned view when answers from
several calls must refer to the same graph. The optional module and the
portable helper share `backend="auto"`, `"native"` and `"python"`. A failed
query propagates the error.

`edge_tag` and `min_weight` are SQL filters. Edges missing a visible endpoint
and edges with NULL weight do not participate. Any remaining negative weight
raises `ValueError`, including in disconnected regions. Use `min_weight=0`
to explicitly filter out negative and NULL weights.

All bounds are keyword arguments. They default to `None`.

| Bound | Effect |
| --- | --- |
| `max_cost` | Include total costs up to and including this value. |
| `max_rows` | Limit projected vertices plus edges before removing dangling or NULL-weight edges. Use 1 through 2,147,483,646. |
| `max_sources` | Limit source inputs, counting duplicates and invisible IDs. |
| `max_targets` | Limit explicit target inputs, including duplicates. With no target list, limit the number of reachable rows returned. |
| `max_output_ids` | For paths, bound the sum of `2 * hops + 1` across successful answers, counting duplicates. |

Each input cap consumes at most the first excess item before raising
`ValueError`. No partial list is returned. The all-vertex result cap applies
after traversal. Use `max_rows` to bound graph size. A connection memory
limit controls DSADB allocations independently. Python input lists and
output objects use separate memory.

## Native interface

For a custom trusted five-column [projection](graph-api.md), call
`db.graph_nearest_sources(sql, sources, targets=None, ...)` or
`db.graph_nearest_paths(sql, sources, targets, ...)`. The projection selects
the edges. Supply bound values through `params`. Both accept `direction`,
`max_rows`, `max_cost`, `max_sources` and `max_targets`. The path method also
accepts `max_output_ids`. These methods return ordinary tuples and `None`.

C callers use [db.h](../include/db.h). Initialize
`db_graph_route_options_t` with `db_graph_route_options_init` and set `paths=0`
for labels only. Passing NULL options to `db_graph_nearest_sources` also
requests labels only. Pass NULL targets with count zero for all reachable
vertices. A non-NULL pointer with count zero requests an empty batch.
Check `row.hops == DB_GRAPH_UNREACHABLE` before using its source, cost
or path. A result with no sources or projected vertices can have a NULL
path array. Release a successful `db_graph_nearest_t` with
`db_graph_nearest_free(db, &result)` before closing the owning connection.
The C caller supplies the input arrays and their lengths.

## How it works

The native search seeds a DSA indexed heap with each distinct visible
source at distance zero. Each edge increases the pair (cost, hops)
strictly, including free edges. Every predecessor on an optimal route
settles before the vertex it reaches. This lets equal-distance candidates
update the winning source without changing the heap key. For explicit
targets the search can stop once all requested reachable goals have settled
or the heap runs out. Paths use a separate breadth-first pass through
optimal edges of the same owner, in signed edge-ID order.

For V vertices, E edges, S source inputs, T target inputs and L returned
path IDs, the native search uses O(V + E + T + L) working and result space
in addition to caller inputs. Each vertex needs one heap slot at most.
The search takes O((V + E) log(V+1)) time. Preparing unsorted IDs or
ordering path neighborhoods can add O(V log(V+1) + E log(E+1)).
Resolving scattered inputs and endpoints takes at most
O((E + S + T) log(V+1)) with binary search. Materializing paths takes O(L).
The database can release the temporary ID map to make room for mandatory
arrays, then use sorted IDs without reading the graph again.

## Reproduce the comparison

```sh
make test-graph
make bench-graph-api BENCH_ARGS="--vertices 10000 --repeat 7"
make bench-graph-nearest BENCH_ARGS="--repeat 7"
python3 -B bench/graph_api_report.py build/graph-api.json build/graph-nearest.json > build/combined.html
```

The general report compares native and portable methods. The second benchmark
compares one native multi-source call against repeated native `costs_from`
calls plus a Python merge. It checks every answer on a 4,096-vertex directed
fixture with scattered IDs, then tests batches of 20,480 requests at eight
memory limits. The winning costs are unique in this fixture. For arbitrary
graphs, a cost-only merge cannot resolve hop-count ties. The test suite
independently enumerates simple paths on small graphs to check all tie rules.
