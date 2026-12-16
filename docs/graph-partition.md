# Connected components in C

[db.h](../include/db.h) declares the component functions of the library:
bounded and unbounded reads (`db_graph_partition_run`, `_bounded`,
`_filtered`), label lookup, size aggregation and cleanup. `make test` runs
[their C tests](../tests/graph_partition.c). The
[Python module](graph-api.md) exposes the same results on a connection.

The call accepts an idle prepared read-only SELECT with four INTEGER columns.
Each vertex is `(0,id,NULL,NULL)`. Each edge is `(1,id,src,dst)`. Other vertex
endpoint values are ignored. IDs must be unique within a kind. Duplicate edge
IDs are rejected even when an endpoint is missing. Supply a trusted projection
and bind filter values. For example, with `db` open and the graph tables in place

```c
db_stmt_t *s;
db_status_t status;
db_graph_partition_t result;
size_t i;

status = db_prepare(db,
    "SELECT 0,id,0,0 FROM graph_vertex UNION ALL "
    "SELECT 1,id,src,dst FROM graph_edge WHERE tag=?", &s);
if (status == DB_OK) {
    status = db_bind_text(s, 1, "rail", 4);
    if (status == DB_OK) {
        status = db_graph_partition_run(s, DB_GRAPH_STRONG, &result);
        if (status == DB_OK) {
            for (i = 0; i < result.count; i++)
                printf("%ld %ld\n", result.rows[i].vertex, result.rows[i].label);
        }
        db_graph_partition_free(db, &result);
    }
    db_finalize(s);
}
/* Inspect status and report any failure to the caller. */
```

Include `db.h` and `stdio.h`. Use `DB_GRAPH_WEAK` for undirected
connectivity. Output rows are sorted by signed vertex ID and labeled with
the least ID in their component. `groups` counts distinct labels.
Pass a fresh output object each time. Free it on the owning database handle
before closing that handle. The call consumes and resets the statement on
execution and retains bindings. An error yields empty output. A stale
statement after a role or schema change must be prepared and bound again.
Propagate access failures to the caller. Serialize access as required by
the DSADB C API.

## Implementation and limits

* DSA vectors collect SQL batches, independent of delivery order. Already
  ordered unique IDs take one scan. Compact unordered edge IDs use a DSA
  bitset with at most eight bits per edge before word rounding. Sparse
  keys or a failed bitset allocation fall back to an in-place vector sort.
* After checking vertex uniqueness and order, a contiguous range supports
  constant-time endpoint mapping. Larger sparse projections use a temporary
  DSA Robin Hood hash map when there is enough budget. Small or constrained
  projections use binary search. Unsigned differences cover the entire signed ID range.
* Weak mode uses DSA disjoint sets. A final sorted pass selects canonical
  labels independently of union order. Strong mode builds compressed sparse
  rows and runs DSA's iterative Tarjan traversal. It releases the edge vector
  before allocating traversal stacks. The surviving component numbers are
  converted to canonical labels.
* Working memory is O(V + E) through the database allocator, including
  result rows. With binary lookup, time including unordered IDs and sparse lookup
  is O(V log(V+1) + E log(E+1) + E log(V+1)). Sorting and sparse lookup
  costs drop out on ordered contiguous input. Weak unions have amortized
  inverse-Ackermann cost. Strong traversal is linear once adjacency exists.
* Progress callbacks can cancel scans and label construction. DSA's sort
  has no callback inside it. Tarjan stops following arcs on cancellation
  and still unwinds its frames. Neither is a hard real-time deadline.
  No graph spills to disk if the engine budget runs out.

The native tests include failed allocations and retry on the same statement,
a constrained memory budget, cancellation, cached statements across role
changes, row policies, revoked access, transaction rollback, a 50,000-vertex
cycle, signed extremes, and independent transitive closure over random graphs
with both sparse and dense keys.
