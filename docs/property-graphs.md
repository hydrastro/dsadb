# Durable named property graphs

The property graph catalog implements a restricted SQL/PGQ-style
definition, not full ISO/IEC 9075-16. Each graph can map up to eight
public vertex tables and eight public edge tables.

```sql
CREATE TABLE city (id INTEGER PRIMARY KEY);
CREATE TABLE road (id INTEGER PRIMARY KEY, source_id INTEGER NOT NULL,
                   destination_id INTEGER NOT NULL);

CREATE PROPERTY GRAPH network
    VERTEX TABLES (city KEY (id))
    EDGE TABLES (road KEY (id)
                 SOURCE KEY (source_id) REFERENCES city (id)
                 DESTINATION KEY (destination_id) REFERENCES city (id));
```

Each mapped table must have one INTEGER primary key. Source and destination
columns must be INTEGER. Each REFERENCES clause must name a declared vertex table and its key.
The two endpoint tables can differ. The references describe the
projection, not foreign keys.
Add ordinary table foreign keys if writes must reject orphaned edges.
The graph adapters validate projected rows, ignore dangling edges, and
apply access controls and policies from the caller's session. A hidden
vertex or edge stays hidden in the graph.

Add a `LABEL` after a vertex key or the edge's destination clause.
Without an explicit label the relation name is used. A table and a label
can occur only once per kind within a graph. Edge and vertex labels have
separate namespaces. A vertex is identified by its `(label,id)` pair;
an ID reused in a different vertex table does not join that vertex.

```sql
CREATE PROPERTY GRAPH travel
  VERTEX TABLES (residents KEY (id) LABEL person, city KEY (id) LABEL city)
  EDGE TABLES (residence KEY (id)
                SOURCE KEY (person_id) REFERENCES residents (id)
                DESTINATION KEY (city_id) REFERENCES city (id) LABEL lives_in);
```

Each mapping may end with `PROPERTIES (backing_column [AS name], ...)`
after its optional label. At most eight explicit properties per mapping
are allowed. A property selects one ordinary non-generated backing
column, with its normal SQL type and NULL values. Quoting follows normal
SQL identifier rules; a property name cannot duplicate a declared key
or another property of that member. A label with no `PROPERTIES`
exposes only its mapped key. See the [one-hop query example](named-graph-query.md#declared-properties).

`EDGE TABLES` may be left out: a graph of vertices alone. A pattern of a
lone vertex (`GRAPH_TABLE (g MATCH (x IS item) ...)`, GQL's `MATCH (n)`)
reads its label's table and properties from the vertex's own mapping,
whether or not an edge touches the label.

The existing native named shortest-path adapter still works for graphs
with one vertex table and one edge table, including definitions created
by the previous release. It rejects heterogeneous graphs instead of
collapsing equal IDs across labels.

Only the database owner can create or drop a graph. To analyze a graph
the caller needs SELECT on the participating identity and endpoint
columns and on any properties it projects, not on unrelated properties. Ordinary data writes are
visible to subsequent reads. Graph names are exact after SQL identifier
normalization; unquoted SQL folds to lowercase, quoted names preserve
case. The C resolver takes the exact name. Graph and source identifiers may
be explicitly public-qualified in the definition; graph resolution is not
redirected by the caller's default schema.

```sql
DROP PROPERTY GRAPH network RESTRICT;
```

While a graph exists, drop or rename of either backing table, column
renames, drops or alterations, constraint drops, and partition attachment
are refused. This includes CASCADE. Drop and redefine the graph in one
transaction to change its mapping. Adding an unrelated column is permitted.
The definition and changes participate in transaction rollback, savepoints,
WAL recovery and physical snapshots. Create and drop through a resident
writer; paged/live readers can use their pinned definitions. Older
engine builds do not understand the labeled catalog, so do not use them
to write an upgraded database containing these definitions. Builds without
property support must not open these databases for writes either.

## Logical backup and restore

An owner-run, full SQL dump includes both old one-table-per-kind graphs
and labeled graphs. The dump emits canonical `CREATE PROPERTY GRAPH`
statements after the backing tables, not inserts into the internal graph
catalog. Names, columns, labels and declared properties retain their exact
quoted spelling. Dumped properties are in canonical name order.
Definitions restore under the database owner; the dump restores backing
table privileges and row policies as it does for other tables.

```sh
dsadb --database source.db --dump > backup.sql
dsadb --database restored.db < backup.sql
```

Check the dump exit status before using the SQL. Use a fresh destination
running a build that supports the graph definitions. The dump is a full
backup; there is no selective graph or table filter.

Limitations: no computed properties, label expressions or multiple
labels per table mapping, composite keys, graph-specific grants, or
standalone GQL language. Use the existing native graph adapters
for paths and analytics. This definition does not create graph indexes or
duplicate underlying rows.

Run `make test-graph-catalog` to verify lifecycle, authorization, dependency
checks, and live reopening. On NixOS use the project's `nix develop` first.

## Inspect a graph definition

`db.graph_definition("places")` returns the definition in the connection's
current read view. It takes the exact stored name: unquoted SQL names fold to
lowercase, while a quoted name keeps its spelling. The two tuples are sorted
by label, independently, and contain copied mappings:

```python
definition = db.graph_definition("places")
for edge in definition["edges"]:
    print(edge["label"], edge["source_label"], edge["destination_label"])
```

| Member | Mapping fields |
| --- | --- |
| Vertex | `label`, `table`, `key` |
| Edge | `label`, `table`, `key`, `source_label`, `source_key`, `destination_label`, `destination_key` |

All tables are in `public`. The two endpoint **keys** are columns of the
edge table; the endpoint **labels** identify vertices in the returned
definition. Old physical catalogs are reported in the same shape, with
their original table names as labels. Mutating a returned Python object
does not change the graph.

This is a key-mapping API. It does not list optional property descriptors
or grant their projection. This is not graph enumeration and there is no
separate graph grant.
The database owner can inspect a valid definition; other callers need
`SELECT` on all of its key and endpoint columns, including keys of isolated vertices.
For nonowners a missing name and insufficient permission both return
SQLSTATE `42501`; the owner gets `42704` for a missing graph. Inspection
does not read backing data rows, count them, or override which rows the
caller can see through a graph query. It checks the current grants again
on each call. C callers use `db_graph_inspect` with a caller-owned
`db_graph_definition_t`, which is cleared on failure and needs no destructor.
Run `make test-graph-inspect` for the native and reopen checks.
