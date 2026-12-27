# Querying a named graph

`graph_named_shortest_path` searches a named property graph from Python or
C. It returns one path with the fewest hops, with equal-hop paths ordered by
the alternating edge and vertex IDs. This is a DSADB API, not a SQL/PGQ
`GRAPH_TABLE` or GQL query; see below for `GRAPH_TABLE` and
[gql.md](gql.md) for GQL, which compiles into it.

```python
import dsadb

with dsadb.connect() as db:
    db.execute("CREATE TABLE vertices(id INTEGER PRIMARY KEY)")
    db.execute("CREATE TABLE edges(id INTEGER PRIMARY KEY,src INTEGER,dst INTEGER)")
    db.execute("INSERT INTO vertices VALUES (1),(2),(3)")
    db.execute("INSERT INTO edges VALUES (10,1,2),(11,2,3)")
    db.execute("""CREATE PROPERTY GRAPH routes
        VERTEX TABLES (vertices KEY (id))
        EDGE TABLES (edges KEY (id)
            SOURCE KEY (src) REFERENCES vertices (id)
            DESTINATION KEY (dst) REFERENCES vertices (id))""")
    print(db.graph_named_shortest_path("routes", 1, 3, max_hops=2))
    # (1, 10, 2, 11, 3)
```

- Direction is `out` (default), `in`, or `either`. An inaccessible,
  absent or unreachable vertex yields `None` if both tables are readable;
  denied backing permissions raise an error instead. A visible source
  can reach itself with zero hops. A NULL endpoint in a visible edge is
  invalid; edges with missing or invisible endpoints are omitted.
- Supply the exact stored name: unquoted SQL folds to lowercase, and
  double-quoted SQL retains case. Backing table names are resolved in
  `public`, independent of the SQL search path.
- Each call resolves the catalog again and reads both backing tables in
  one ordinary SQL statement under the invoking SQL role. It reevaluates
  grants and row policies; there is no cached graph or owner bypass.
  It builds adjacency for the visible rows for that call.
- The C function `db_graph_named_shortest_path` uses the same
  `db_graph_path_t` as `db_graph_shortest_path`. Release paths with
  `db_graph_path_destroy` before closing the database. Use `(size_t)-1`
  for no hop limit.
- Test with `make test-graph-named` or `nix develop -c make test-graph-named`.

## Directed one-hop SQL table source

A bounded `GRAPH_TABLE` source supports one explicitly labeled outgoing
edge and a list of projected mapped keys or declared properties. It can participate in
ordinary outer SQL filtering, sorting, grouping, joins and CTEs.

A pattern may also be a vertex alone, `MATCH (c IS city WHERE c.id = ?)
COLUMNS (c.id AS id)`: the rows of the label's vertex table, with its
declared properties bound through an edge mapping that touches the label
(a label on no edge is refused).

```sql
CREATE TABLE people (id INTEGER PRIMARY KEY);
CREATE TABLE cities (id INTEGER PRIMARY KEY);
CREATE TABLE residence (id INTEGER PRIMARY KEY, resident_id INTEGER, city_id INTEGER);
INSERT INTO people VALUES (1), (2);
INSERT INTO cities VALUES (1), (3);
INSERT INTO residence VALUES (10, 1, 1), (11, 1, 3), (12, 2, 1);

CREATE PROPERTY GRAPH places
  VERTEX TABLES (people KEY (id) LABEL person, cities KEY (id) LABEL city)
  EDGE TABLES (residence KEY (id)
                SOURCE KEY (resident_id) REFERENCES people (id)
                DESTINATION KEY (city_id) REFERENCES cities (id) LABEL lives_in);

SELECT m.person_id, m.city_id, COUNT(*) AS matches
FROM GRAPH_TABLE(places
  MATCH (a IS person)-[e IS lives_in]->(b IS city)
  COLUMNS (a.id AS person_id, b.id AS city_id)
) AS m
GROUP BY m.person_id, m.city_id
ORDER BY m.person_id, m.city_id;
```

Every matching visible edge produces one row. The source and destination
are joined to their own label's vertex table, so equal IDs in different
labels do not identify the same vertex. Parallel edges remain separate
rows. NULL, missing and policy-hidden endpoints do not match. The
participating keys and any selected property columns must be readable
by the caller.

Prepared statements recheck the label and property mappings and privileges before
they return rows. If the mapping changes, a C caller should reprepare;
the Python executor can reprepare automatically. Dropped definitions
and unavailable label patterns are errors. A matching relation is not
rebound under a different SQL search path.

All three labels and every projection's `AS` alias are required in this
slice. Projections may name keys and explicitly declared properties.
Undirected patterns, computed properties,
and use in stored views or routines are outside this slice. This is
not full SQL/PGQ or standalone GQL conformance. Run
`make test-graph-table` for join-oracle, role and catalog regressions.

### Paths of several edges

A quantifier after the arrow, `{n}` or `{m,n}` with 1 ≤ m ≤ n ≤ 8, matches
every path of m to n such edges. Each path is one row, counted as SQL/PGQ
counts walks: a vertex or an edge may repeat, and parallel edges give
separate paths. The edge's source and destination must be the same vertex
table, since each intermediate vertex is both.

```sql
CREATE TABLE city (id INTEGER PRIMARY KEY, name TEXT);
CREATE TABLE road (id INTEGER PRIMARY KEY, a INTEGER, b INTEGER);
INSERT INTO city VALUES (1, 'A'), (2, 'B'), (3, 'C');
INSERT INTO road VALUES (10, 1, 2), (11, 2, 3), (12, 1, 3);
CREATE PROPERTY GRAPH net
  VERTEX TABLES (city KEY (id) LABEL place PROPERTIES (name))
  EDGE TABLES (road KEY (id) SOURCE KEY (a) REFERENCES city (id)
               DESTINATION KEY (b) REFERENCES city (id) LABEL road);

-- Cities reachable from A within two roads, and in how many ways.
SELECT g.to_name, COUNT(*) AS paths
FROM GRAPH_TABLE(net MATCH (x IS place)-[r IS road]->{1,2}(y IS place)
                 COLUMNS (x.name AS from_name, y.name AS to_name)) g
WHERE g.from_name = 'A'
GROUP BY g.to_name ORDER BY g.to_name;   -- B 1, C 2
```

Each length becomes a chain of inner joins over the vertex and edge
tables, and the lengths are combined with UNION ALL. Every vertex on a
path, its ends and those between, and every edge must be visible to the
caller: row policies and privileges apply at each step, inside the
caller's snapshot and transaction. The number of rows is the number of
paths, which grows quickly on dense or cyclic graphs; use `EXISTS` or
`DISTINCT` when only reachability matters. `make test-graph-table`
compares random multigraphs with cycles, self-loops, parallel and
dangling edges against an independent walk counter, with policies hiding
vertices and edges along paths.

#### Aggregates over a path's edges

Under a quantifier the edge variable names a group of edges, one per
step, so COLUMNS cannot read its fields directly; an aggregate reads
them, per path, in path order (SQL/PGQ's horizontal aggregation):
`COUNT`, `SUM`, `AVG`, `MIN`, `MAX`, `LISTAGG(e.field [, 'separator'])`,
`STRING_AGG(e.field, 'separator')` and `ARRAY_AGG(e.field)`. NULLs count
as in the ordinary aggregates (`ARRAY_AGG` keeps them in place). An
edge pattern without a quantifier is a group of one. Since every path
is a row, two paths that differ only in a parallel edge come out as two
rows, and `ARRAY_AGG(e.id)` tells them apart: the edges each path took.

```sql
-- Every way from A to C within three roads, and the roads it takes.
SELECT g.route, g.hops
FROM GRAPH_TABLE(net MATCH (x IS place WHERE x.id = 1)-[r IS road]->{1,3}(y IS place WHERE y.id = 3)
                 COLUMNS (ARRAY_AGG(r.id) AS route, COUNT(r.id) AS hops)) g
ORDER BY g.hops;   -- ARRAY[12] 1, ARRAY[10, 11] 2
```

With a declared property, `SUM(r.km)` is each path's length in
kilometres and `LISTAGG(r.name, ' > ')` its itinerary.

A path variable, `MATCH p = (x IS place)-[r IS road]->{1,3}(y IS place)`
(before or after `ANY`), names each path whole: in COLUMNS, `p` or
`ELEMENTS(p)` is a JSON array of its vertices' and edges' keys in path
order, the vertices between a quantified edge's steps included,
`NODES(p)` and `EDGES(p)` those of its vertices or its edges, and
`PATH_LENGTH(p)` its number of edges, as GQL's functions of a path
variable are. Under `MATCH ANY` of unbounded length, whose rows are
pairs of ends, a path variable is refused (0A000); bounded, each pair's
row is one of its paths (see [Path modes and searches](#path-modes-and-searches)).

```sql
SELECT g.path FROM GRAPH_TABLE(net MATCH p = (x IS place WHERE x.id = 1)-[r IS road]->{2}(y IS place)
                               COLUMNS (p AS path)) g;   -- [1,10,2,11,3]
```

Each length's chain reads its edges' values through one lateral
subquery per edge pattern, so the aggregates are the engine's own, with
their types; `MATCH ANY` of unbounded length returns pairs of ends, not
paths, and takes none. `make test-graph-table` compares the bags of (start, end, edges,
aggregates) for every direction against a brute-force walk enumerator,
while the edges change between executions of the same prepared
statements, inside rolled-back transactions and under a row policy
hiding edges.

### Several edge patterns

A pattern may chain up to eight edge patterns, each with its own label,
direction and quantifier, as long as consecutive ones meet at vertices of
one table:

```sql
-- Which supplier's depots stock each product, and how many.
SELECT * FROM GRAPH_TABLE(supply
  MATCH (f IS firm)-[s IS ships]->(d IS depot)-[k IS stocks]->(i IS item WHERE i.title = ?)
  COLUMNS (f.name AS firm, d.city AS depot, k.qty AS qty)) g;
```

Each combination of lengths (at most 64) is one chain of inner joins, so
every vertex and edge on a path is read through the caller's privileges
and policies, and the chains are combined with UNION ALL, one row per
path. Every vertex and every edge pattern that is not quantified can be
projected, by key or declared property, and every vertex can carry a
filter. Each edge pattern keeps its own binding to the catalog, which
prepared statements revalidate. `MATCH ANY` takes several edge patterns
too; see below.

### Edges pointing back

`(a)<-[e IS label]-(b)` matches an edge from b to a; it is the same
pattern as `(b)-[e IS label]->(a)`, written from the other end, and takes
the same quantifiers, prefixes and filters. To ask who can reach a
vertex, start the search at it:

```sql
SELECT g.from_name
FROM GRAPH_TABLE(net MATCH ANY (y IS place WHERE y.id = 3)<-[r IS road]-{1,}(x IS place)
                 COLUMNS (x.name AS from_name)) g;
```

### Edges in either direction

`(a)-[e IS label]-(b)`, without an arrow, matches an edge either way. When
only one direction fits the vertex labels, as for people living in
cities, it is that directed pattern, written from either end. When both
fit, an edge between vertices of one table, every edge is read forward
and backward, and a loop once. It takes quantifiers, `MATCH ANY`,
filters, and in one hop the edge's key and properties.

```sql
-- Cities within two roads of A, whichever way the roads were recorded.
SELECT DISTINCT g.to_name
FROM GRAPH_TABLE(net MATCH (x IS place WHERE x.name = 'A')-[r IS road]-{1,2}(y IS place)
                 COLUMNS (y.name AS to_name)) g;
```

### Path modes and searches

Before the pattern, as SQL/PGQ and GQL write them, a **path mode**
says which walks count, and a **search** which of them each pair of end
vertices keeps:

| Mode | A path counts when |
|---|---|
| `WALK` (the default) | always |
| `TRAIL` | no edge repeats |
| `ACYCLIC` | no vertex repeats |
| `SIMPLE` | no vertex repeats, except that the last may be the first |

| Search | Each pair of end vertices keeps |
|---|---|
| `ALL` (the default) | every path |
| `ANY` | one path, any of them |
| `ANY k` | k paths (or all, if fewer) |
| `ANY SHORTEST`, `SHORTEST 1` | one path of the least length |
| `SHORTEST k` | k paths, shortest first |
| `ALL SHORTEST`, `SHORTEST 1 GROUP` | every path of the least length |
| `SHORTEST k GROUP` (or `GROUPS`) | every path whose length is one of the k least |

They combine as `search mode PATH` (or `PATHS`), with the `GROUP` of a
`SHORTEST k` after the mode: `MATCH ALL SHORTEST TRAIL PATHS ...`,
`MATCH SHORTEST 2 ACYCLIC GROUPS ...`. k is 1 to 1,000,000.

```sql
-- The shortest routes from A to each place, all of them when they tie,
-- never driving a road twice.
SELECT * FROM GRAPH_TABLE(net
  MATCH ALL SHORTEST TRAIL p = (x IS place WHERE x.name = 'A')-[r IS road]->{1,4}(y IS place)
  COLUMNS (y.name AS place, PATH_LENGTH(p) AS roads, p AS path)) g;
```

A mode is one condition for each pair of edges (or vertices) of one
table on the walk, on each length's chain; a search ranks each pair's
paths with a window (`ROW_NUMBER`, `RANK` or `DENSE_RANK` over the pair,
by length) and keeps the first ones. So every element stays readable,
and both take quantifiers up to the bound of eight edges a chain has. An
unbounded quantifier is a search of reachability, below, and takes `ANY`
or `ANY SHORTEST` of walks; with a mode, or another search, it is
refused (0A000): bound it.

### Reachability: MATCH ANY

`MATCH ANY` (or `MATCH ANY SHORTEST`, the same here, since only the end
vertices are projected) returns each pair of end vertices joined by at
least one path of the allowed lengths, once. When the COLUMNS read
more than the ends (a vertex between, an edge or the path) and the
pattern is bounded, it is the search of the section above instead,
which keeps one of each pair's paths. Nothing enumerates paths:
a breadth-first search visits each (vertex, length) state once, so cycles
and dense graphs cost at most vertices × lengths states. The bound may be
as long as 65,535 edges, or open, `{m,}`.

The search runs natively. The starts, every edge and every destination
vertex are read once, through the caller's privileges and policies, laid
out as a compressed sparse row (numbered by key when the keys are compact,
after dsa's radix sort otherwise) and searched with per-search stamps, so
each start costs its own reach. For `{1,n}` and `{1,}` one state per
vertex is enough, since the shortest length decides. `EXPLAIN` shows
`NATIVE BREADTH FIRST SEARCH OVER CSR`. `SET native_graph_search = off`
(default on, `DSADB_DEFAULT_NATIVE_GRAPH_SEARCH`) runs the same search as a
recursive SQL query instead, as before; the tests compare the two. A
search from one vertex of 100,000 over 300,000 edges reaching 94,000
vertices went from 573 ms as a recursive query to 113 ms; short searches
cost about the same either way, the edge read setting the floor.

An index on the edge table's source column lifts that floor. The index is
an adjacency list that writes keep: an insert links its row into the
chain of its source, a delete or an update unlinks it, a rollback (or a
session's transaction parked while another runs, or commits a snapshot
must not see) undoes both, and opening the database links the rows
again. With one, the search reads a vertex's edges from the index the
first time a search could leave that vertex, numbering vertices as it
meets them, so what it lays out is the CSR of the part of the graph the
searches reach, and nothing else is read. An edge pattern without
direction needs an index on the destination column too.
`graph_adjacency` (default `auto`, `DSADB_DEFAULT_GRAPH_ADJACENCY`)
chooses: `index` always follows the indexes when they are there; `build`
always reads every edge; `auto` follows them, but builds when the starts
are a quarter of the vertices or more, and gives up following once it
has read a quarter of the edges, where the build's sequential reads win.
Row security that limits the session on either table means building, as
the policies are in the queries. `EXPLAIN` shows `NATIVE BREADTH FIRST
SEARCH OVER INDEX road_a` (`OVER INDEXES road_a, road_b` both ways, and
`OR CSR` under `auto`).

Over 100,000 vertices and 300,000 edges, here:

| Search | Build | Index | `auto` |
|---|---:|---:|---:|
| one start, `{1,3}` | 25.7 ms | 0.1 ms | 0.05 ms |
| one start, both ways, `{1,2}` | 144 ms | 0.1 ms | 0.05 ms |
| one start, `{1,}`, reaching 25,000 vertices | 39.2 ms | 42.7 ms | 41.4 ms |
| every vertex a start, `{1,1}` | 86.8 ms | 184 ms | 87.1 ms |

```sql
CREATE INDEX road_a ON road (a);   -- the adjacency MATCH ANY follows
```

```sql
-- Every city reachable from A, by any number of roads.
SELECT g.to_name
FROM GRAPH_TABLE(net MATCH ANY (x IS place WHERE x.id = 1)-[r IS road]->{1,}(y IS place)
                 COLUMNS (y.name AS to_name)) g
ORDER BY g.to_name;
```

A vertex filter, `(v IS label WHERE v.field = value)`, compares the
vertex's key or one of its declared properties with a literal or a
parameter. On the start vertex it makes the search start there: without
it every vertex is a start, and a `WHERE` outside `GRAPH_TABLE` filters
only afterwards. On the end vertex it keeps the pairs that end there.
Filters work everywhere: in the chain of a single path length, at the
start of a search, and around all lengths at once when there are
several; each appears once in the generated query, so a `?` keeps its
place among the statement's parameters. A property filter is bound
and revalidated like a projected property. Policies and privileges apply
to every vertex and edge the search passes, as for paths.

#### Several edge patterns

`MATCH ANY` also takes a pattern of several edge patterns, each with its
own label, direction and quantifier, open ones included. The search state
then records which edge pattern it is on: it moves along edges of that
pattern until the pattern's length is reached, or into the next pattern
once its minimum is met, through the meeting vertex and that vertex's
filter. The result is still one row per pair of end vertices, so only the
first and last vertex can be projected.

```sql
-- Firms that can reach, through any chain of suppliers, a depot in Rome
-- stocking some product: one row per firm and product.
SELECT g.firm, g.item
FROM GRAPH_TABLE(supply MATCH ANY (f IS firm)-[s IS supplies]->{1,}(d IS firm WHERE d.city = 'Rome')
                   -[k IS stocks]->(i IS item)
                 COLUMNS (f.name AS firm, i.title AS item)) g;
```

When every length is bounded the answer equals `SELECT DISTINCT` over the
ends of the matching paths, which the tests check; the search reads far
fewer rows. A six-edge search followed by one more edge of another label,
from one start in a graph of 20,000 vertices, takes a few milliseconds.

### Declared properties

```sql
CREATE TABLE account (id INTEGER PRIMARY KEY, display_name TEXT, memo TEXT);
CREATE TABLE transfer (id INTEGER PRIMARY KEY, payer INTEGER, payee INTEGER, cents INTEGER);
INSERT INTO account VALUES (1, 'Alex', NULL), (2, 'Jo', NULL);
INSERT INTO transfer VALUES (17, 1, 2, 400);

CREATE PROPERTY GRAPH payments
  VERTEX TABLES (account KEY (id) LABEL party PROPERTIES (display_name AS name))
  EDGE TABLES (transfer KEY (id)
                SOURCE KEY (payer) REFERENCES account (id)
                DESTINATION KEY (payee) REFERENCES account (id)
                LABEL sent PROPERTIES (cents));

SELECT *
FROM GRAPH_TABLE(payments MATCH (a IS party)-[e IS sent]->(b IS party)
                 COLUMNS (a.name AS payer, b.name AS payee, e.cents AS amount));
```

This returns `('Alex', 'Jo', 400)`. The underlying account `memo` is not
a graph property. An unlisted field is an error even if the caller can
read the underlying table directly. A role with key access can still
query keys without access to `display_name` or `cents`; using one of
these properties requires `SELECT` on its exact backing column. The joins
continue to apply caller row policies, including for same-label endpoints.
Policy predicates use the existing SQL privilege rules; their referenced
columns can require `SELECT` even if they are not returned.
Run `make test-graph-properties` for types, grants, lifecycle and restore.
