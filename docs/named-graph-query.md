# Querying a named graph

`graph_named_shortest_path` searches a named property graph from Python or
C. It returns one path with the fewest hops, with equal-hop paths ordered by
the alternating edge and vertex IDs. This is a DSADB API, not a SQL/PGQ
`GRAPH_TABLE` or standalone GQL implementation.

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
Undirected or multi-hop patterns, computed properties,
and use in stored views or routines are outside this slice. This is
not full SQL/PGQ or standalone GQL conformance. Run
`make test-graph-table` for join-oracle, role and catalog regressions.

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
