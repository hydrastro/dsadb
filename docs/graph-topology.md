# Native dependency rounds and cycle witnesses

Use dependency rounds when an edge from A to B means A must finish before
B can start. The adapter runs one bound graph SELECT, under the current
role and snapshot, and never starts tasks or writes to the database.
This is a graph adapter, not SQL/PGQ syntax.

```python
import dsadb

with dsadb.connect() as db:
    db.execute("CREATE TABLE task (id INTEGER PRIMARY KEY)")
    db.execute("CREATE TABLE dependency (id INTEGER PRIMARY KEY, before_id INTEGER, after_id INTEGER)")
    db.execute("INSERT INTO task VALUES (1),(2),(3),(4),(5),(6)")
    db.execute("INSERT INTO dependency VALUES (1,1,2),(2,2,3),(3,3,2),(4,3,4),(5,5,6)")
    projection = """
        SELECT 0,id,0,0 FROM task
        UNION ALL
        SELECT 1,id,before_id,after_id FROM dependency
    """
    assert db.graph_topology(projection) == ([[1, 5], [6]], [2, 3, 4], (2, 3, 2))
    assert db.graph_topology(projection, closures=((), (3,))) == (
        [[1, 5], [2, 6], [3], [4]], [], None
    )
```

`graph_topology(sql, params=(), max_rows=None, closures=None)` returns
`(layers, blocked, cycle)`.

- The first round contains every vertex with no prerequisites. Each later
  round contains all vertices whose last prerequisite was processed in the
  previous round. IDs within each round are in ascending signed order.
  Flatten the rounds for a complete topological order when `cycle is None`.
- `blocked` includes both vertices on a cycle and vertices downstream of
  any cycle, in ascending signed order. A cyclic graph can have runnable
  rounds. An empty graph returns `([], [], None)`.
- `cycle` is one directed witness, starting at its smallest vertex and
  repeating it at the end. A self-loop yields `(v, v)`. If there are multiple
  cycles, the solver starts at the smallest blocked vertex and follows the
  smallest blocked predecessor until it repeats a vertex. The witness is
  independent of projection order and parallel edge ordering. It need not
  be the shortest cycle or include every cyclic vertex. For a full SCC
  analysis and a witness per cyclic SCC, see the [dependency example](graph-dependencies.md).

## Projection, closures and bounds

The SELECT exposes four INTEGER columns `(kind,id,src,dst)`. Kind 0 is
a vertex row whose two endpoint fields are ignored. Kind 1 is an edge row
with non-NULL endpoints. Vertex and edge IDs are signed 32-bit INTEGERs
and must be unique within their own kind. Missing endpoints, including
vertices not visible under policy, remove the corresponding edge;
parallel edges do not change the rounds. The Python closure argument
`(vertex_ids, edge_ids)` takes two tuples of sorted, distinct IDs. It temporarily excludes those
IDs and never writes to the database. Validation and the row cap run before applying closures.
`max_rows` counts dangling edges as well as vertices and usable edges.

Supply a projection that includes every relevant dependency if the plan
will be used for scheduling. A valid plan for a filtered graph can omit
real blockers. A pinned reader sees its pinned graph even after another
connection commits.

## C entry point

Prepare an idle SELECT and bind parameters normally.

```c
db_graph_topology_t result;
db_status_t status;

status = db_graph_topology_run(stmt, (size_t)-1, NULL, &result);
if (status == DB_OK) {
    /* rows[i].layer == DB_GRAPH_UNREACHABLE means blocked; otherwise a
       zero-based runnable round. result.cycle_count is 0 for a DAG. */
    db_graph_topology_free(db, &result);
}
```

Pass a fresh output and free it on the owning database before reuse or
close. Errors leave the output empty. Cycles are successful results.
The call resets the statement without clearing its binds.

The implementation builds compact adjacency with the existing graph ID
resolver, then uses Kahn rounds and a linear predecessor walk. After
projection validation and endpoint resolution, runtime is O(V + E) and
working space O(V + E). ID resolution can use in-range dense indexing, a
budgeted DSA map, or binary search over sorted IDs when memory is tight.
Native work and result arrays count toward the database memory limit;
Python result objects do not. Use a smaller projection if the graph
does not fit. There is no recursive call stack or persistent index.

On NixOS enter `nix develop`, then use `make test-graph-topology`. The suite
checks all 512 three-vertex directed graphs, random multigraphs with
closures, input-order independence, C allocation failures and cancellation,
an 8,192-vertex sparse ring under two budgets, failure and retry under a
smaller budget, authorization changes, and pinned live readers.
