# Graph paths over SQL tables

This H09 reference maps a small property graph to two relations. The
[example](../examples/graph_paths.py) returns parameterized SQL that an
application can run on a DSADB or SQLite connection. Each hop is a join to
an edge and its endpoint. The implementation uses ordinary SQL, without
adding keywords, catalog objects or storage files.

## Example

Run from the repository root with Python 3. Replace the SQLite connection
with a DSADB connection to exercise the same API on DSADB.

~~~python
import sqlite3
from examples.graph_paths import DDL, paths

db = sqlite3.connect(":memory:")
for statement in DDL:
    db.execute(statement)
db.execute("INSERT INTO graph_vertex VALUES(1,'A'),(2,'B'),(3,NULL)")
db.execute("""INSERT INTO graph_edge VALUES
    (10,1,2,'sells',4),(11,1,2,'sells',NULL),(12,2,1,'sells',5),
    (13,2,2,'loop',3),(14,2,3,'sells',1)""")
print(paths(db, 1, 2, 2))
print(paths(db, 1, 1, 2, mode="acyclic", edge_tag="sells", min_weight=2))
~~~

In the first query there are six paths. The two edges from vertex 1 to 2
can each precede any of three outgoing edges. The second query returns
only (1, 10, 2). The parallel edge 11 has no weight and fails the filter.

| First edge | Second edge | End vertex | Reason |
| --- | --- | --- | --- |
| 10 | 12 | 1 | return |
| 10 | 13 | 2 | self-loop |
| 10 | 14 | 3 | continuation |
| 11 | 12 | 1 | distinct parallel edge |
| 11 | 13 | 2 | distinct parallel edge |
| 11 | 14 | 3 | distinct parallel edge |

## Contract

- A vertex or edge has the identity of its own table's integer primary key
  in this read view. Each may carry one text tag. An edge has a source,
  destination and nullable integer weight. Invisible or missing endpoints
  remove the edge from the graph. Every visited vertex is joined explicitly.
- Bounds are inclusive, from zero to three hops. Zero yields the start
  vertex once if visible and eligible. An edge filter is vacuously true on
  a zero-hop path. A target filter always applies to the final vertex.
- Direction is out, in or either. Either traverses a self-loop once.
  A walk permits repetition. A trail prohibits using an edge twice, even
  in reverse. An acyclic path prohibits repeating a vertex.
- The result is a multiset of alternating vertex and edge IDs. The helper
  sorts by hop count and then lexicographically by all IDs. Parallel edges
  preserve multiplicity. Ordinary SQL NULL rules apply to property filters.
- All lengths share one UNION ALL statement and one statement read view.
  The output is materialized in Python. Path count may grow exponentially.
  This small reference targets correctness and has no shortest-path claim.

Run `make test-graph-reference` for SQLite and the independent Python
enumerator. Run `nix develop -c make test-graph` to include DSADB. Tests
cover parallel edges, loops, cycles, nullable tags and weights, dangling
endpoints, property filters, inserts, deletes, relabeling and rollback.

## Native shortest paths

The G01 prototype finds a minimum-hop path with DSA's breadth-first search
on a compressed sparse row (CSR) representation. It accepts a SELECT over
existing relations or views. The hop count has no built-in three-hop cap.

~~~python
import dsadb
from examples.graph_paths import DDL, distances, shortest_path, shortest_paths

with dsadb.connect() as db:
    for sql in DDL:
        db.execute(sql)
    db.execute("INSERT INTO graph_vertex VALUES(1,'A'),(2,'B'),(3,NULL)")
    db.execute("""INSERT INTO graph_edge VALUES
        (11,1,2,'rail',3),(10,1,2,'rail',7),(12,2,3,'rail',5),(13,1,3,'bus',2)""")
    assert shortest_path(db, 1, 3) == (1, 13, 3)
    assert shortest_path(db, 1, 3, edge_tag="rail") == (1, 10, 2, 12, 3)
    assert shortest_path(db, 3, 1, direction="in") == (3, 13, 1)
    assert shortest_path(db, 1, 3, min_weight=4, max_hops=1) is None
    pairs = [(1, 3), (3, 1), (2, 2), (1, 2), (1, 3)]
    assert shortest_paths(db, pairs, edge_tag="rail") == [
        (1, 10, 2, 12, 3), None, (2,), (1, 10, 2), (1, 10, 2, 12, 3)]
    assert distances(db, pairs, edge_tag="rail") == [2, None, 0, 1, 2]
~~~

The return value alternates vertex and edge IDs. The smallest sequence of
edge IDs breaks ties. The weight filter excludes edges below the threshold
or with a NULL weight. Every eligible edge costs one hop. A visible vertex
has a zero-hop path to itself. An unreachable or absent endpoint yields
None. Parallel edges keep distinct IDs, and a loop appears once even in
either-direction mode.

### Project your own graph

Use a single SELECT of four INTEGER columns. The projection can use
filters and parameters. Its column order defines the graph.

| Kind | ID | Source | Destination |
| --- | --- | --- | --- |
| 0 | Visible vertex ID | Ignored | Ignored |
| 1 | Visible edge ID | Vertex ID | Vertex ID |

IDs are signed INTEGER values and must be unique within each kind.
A NULL ID or edge endpoint is an error. An absent endpoint omits the edge.
Access checks, policies and transaction visibility come from the SELECT.
No adjacency state survives the call. For instance, with the example tables
still open, this query keeps edges with a weight of at least four.

~~~python
sql = """SELECT 0,id,0,0 FROM graph_vertex
         UNION ALL SELECT 1,id,src,dst FROM graph_edge WHERE weight>=?"""
assert db.graph_shortest_path(sql, 1, 3, params=(4,)) == (1, 10, 2, 12, 3)
~~~

In C, prepare and bind the same projection, pass the statement to
`db_graph_shortest_path`, then release the returned path before closing
the database. The example assumes an open connection and a prepared
four-column SELECT with one integer parameter.

~~~c
db_graph_path_t path;
db_status_t status;
status = db_bind_integer(stmt, 1, 4);
if (status == DB_OK)
    status = db_graph_shortest_path(stmt, 1, 3, DB_GRAPH_OUT, (size_t)-1, &path);
if (status == DB_OK) {
    /* path.count is the number of IDs. Zero means no path. */
    db_graph_path_destroy(db, &path);
}
~~~

### Several routes in one read view

`db.graph_shortest_paths(sql, pairs, direction="out", max_hops=None, params=())`
takes an iterable of (start, target) pairs and returns a list in the same
order. It runs one projection for the batch, then groups requests by
start vertex. Each group needs at most one breadth-first search. The
search stops when it has found every requested reachable target or run
out of eligible vertices. Duplicates keep their positions. An empty
batch returns an empty list. All pairs share the filters, direction,
depth limit and SQL permissions. A later call reads the graph again.

In C, supply one output slot for each pair. The arrays must be disjoint.
On success each path owns its IDs. An execution error releases partial
results, including paths completed before a later allocation failed.

~~~c
db_graph_pair_t pairs[3] = { {1, 3}, {1, 2}, {3, 1} };
db_graph_path_t paths[3];
db_status_t status;
size_t i;
status = db_graph_shortest_paths(stmt, pairs, 3, DB_GRAPH_OUT, (size_t)-1, paths);
if (status == DB_OK) {
    for (i = 0; i < 3; i++)
        db_graph_path_destroy(db, &paths[i]);
}
~~~

### Minimum hop counts

`db.graph_distances(sql, pairs, direction="out", max_hops=None, params=())`
uses the same graph projection. It returns one integer or None per pair.
A visible vertex has distance zero to itself. An absent endpoint,
an unreachable target or a path beyond the hop limit gives None.

When fewer destination vertices than origins remain, the engine reverses
the arcs and pairs before traversal. Distances are invariant under this
transformation. For instance, travel from 1,200 origins to a single
destination needs one reverse BFS. Full paths retain their original
direction to keep the specified edge-ID tie order.

In C, pass an array of `size_t` in place of the path array and call
`db_graph_distances(stmt, pairs, count, direction, max_hops, distances)`.
Each missing distance is `DB_GRAPH_UNREACHABLE`. The caller owns the
array. The engine does not allocate route IDs or retain parent links for
distance results. On an execution error all distances are cleared to the
missing sentinel.

### Cost and verification

One call reads the entire projection, sorts IDs if needed and maps each
endpoint to a dense vertex number by binary search. The graph and search
arrays take O(V + E) engine memory in addition to the SQL executor.
Construction takes O(V log V + E log E + E log V) time in the worst case.
BFS then takes O(V + E). The depth limit restricts expansion. It does
not reduce the initial read. For P pairs and S distinct sources the batch
adds O(P log P + P log V) for mapping and grouping, up to S traversals
and time proportional to the IDs returned. Scratch storage adds O(P).
All paths must fit in the engine's memory budget at once. Python containers
and the returned Python integers use additional memory.

Run `make test-graph` for both algorithms. The native tests compare
3,240 single routes, 4,800 batched routes and 7,680 hop counts to
exhaustive enumeration. They exercise an authorization change
on a cached query, hide edges and vertices with RLS, and traverse a
1,200-hop chain before and after a paged commit. The C suite covers
cancellation, reuse and allocation failures.

~~~sh
PYTHONPATH=build/python python3 bench/graph_traversal.py --vertices 10000 --repeat 5
nix run .#benchmark-graph -- --vertices 10000 --repeat 5
PYTHONPATH=build/python python3 bench/graph_batch.py --vertices 10000 --pairs 32 --repeat 7
nix run .#benchmark-graph-batch -- --vertices 10000 --pairs 32 --repeat 7
nix run .#benchmark-graph-batch -- --vertices 10000 --pairs 32 --repeat 7 --distances
~~~

The benchmark verifies every returned ID, including the winning parallel
edge. It times projection, construction, traversal and Python output
together for resident and paged databases. Memory counters cover the whole
connection, including setup. The batch comparison alternates the order of
repeated single calls and a single batch after warmup. It compares all
IDs with an independent chain model, including misses, duplicates and
zero-hop paths with one and four different starting vertices. With
`--distances`, it compares full paths and minimum hop counts from
many origins to the same destination. The path side of this benchmark
can require memory proportional to the number of pairs times the length
of the chain. Start with small inputs.

A persistent adjacency index, graph catalog,
SQL/PGQ syntax, weighted paths and cross-generation graph IDs remain open.
