# GQL

dsadb reads GQL (ISO/IEC 39075:2024) linear queries next to SQL, on the
same connection, through the same API and server:

```sql
CREATE PROPERTY GRAPH world
  VERTEX TABLES (person KEY (id) LABEL person PROPERTIES (name, age),
                 city   KEY (id) LABEL city   PROPERTIES (name))
  EDGE TABLES (knows KEY (id) SOURCE KEY (a) REFERENCES person (id)
                     DESTINATION KEY (b) REFERENCES person (id) LABEL knows PROPERTIES (since),
               lives KEY (id) SOURCE KEY (who) REFERENCES person (id)
                     DESTINATION KEY (place) REFERENCES city (id) LABEL lives);

MATCH (a:person)-[e:knows]->(b) WHERE a.age < b.age
RETURN a.name, b.name, e.since ORDER BY e.since;

USE world
MATCH (a {name: 'ann'})-[:knows]->{1,3}(b)-[:lives]->(c:city)
RETURN DISTINCT c.name;

MATCH ANY SHORTEST (a {name: ?})-[:knows]->{1,}(b) RETURN b;

MATCH (a)-[:knows]->(b), (b)-[:lives]->(c)
RETURN c.name, count(*) AS n GROUP BY c.name ORDER BY n DESC LIMIT 5;

MATCH (c:city) RETURN c.name;
```

## What a query may contain

| Part | Accepted |
|---|---|
| Graph | `USE graph`, or none when the database has exactly one property graph |
| Vertices | `(v)`, `(v:label)`, `(v IS label)`, `(:label)`, `()`; a property map `{name: value, ...}` of literals or `?`; `WHERE` on the vertex |
| Edges | `-[e:label]->`, `<-[e:label]-`, `-[e:label]-` (either direction), and `->`, `<-`, `-` without a variable |
| Quantifiers | `{m,n}` on an edge (every walk, as SQL/PGQ); `{m,}` and `{m,n}` under `MATCH ANY` or `ANY SHORTEST` |
| Paths | one or more, separated by commas, joined on the variables they share |
| Filters | `WHERE` after the patterns, any SQL condition over `v.property` |
| RETURN | `[DISTINCT]` items with `AS`, aggregates, `GROUP BY`, `ORDER BY`, `OFFSET` or `SKIP`, `LIMIT` |
| Parameters | `?`, in the order they appear |
| `EXPLAIN [ANALYZE]` | before the query |

A missing label is taken from the graph: from the only label of its kind,
from an edge beside the vertex, from the same variable elsewhere, or for an
edge from the only edge label joining its two vertex labels. When none of
these settles it, the query asks for the label.

`RETURN v` of a bare vertex or edge variable gives its key. Columns are
named as written (`a.name`), or by `AS`.

## How it runs

A GQL query is compiled into the SQL/PGQ `GRAPH_TABLE` query that answers
it: one `GRAPH_TABLE` per path, joined on the keys of shared variables,
with `WHERE`, `RETURN`, `GROUP BY`, `ORDER BY`, `OFFSET` and `LIMIT` around
them. Both languages run the same graph matching, take the same
privileges and row policies, and use the same plans (the `WHERE` key
pushdown, joins filled per key, `MATCH ANY`'s native breadth-first search
over a compressed sparse row).
`EXPLAIN MATCH ...` shows that plan.

A property map's first pair and a vertex `WHERE` of the form `v.p = value`
filter inside the pattern; other filters join the outer `WHERE`. A `?`
must keep its place: a query whose parameters would change order (one in
`RETURN` before one in the pattern, for instance) is refused with a note to
write a literal there.

## Not yet

`MATCH` chains (`MATCH ... MATCH`, `OPTIONAL MATCH`, `NEXT`, `LET`,
`FILTER`), path variables (`p = ...`), label expressions (`a:x&y`),
`$name` parameters, `RETURN *`, data modification (`INSERT`, `SET`,
`DELETE` in GQL) and graph types. The two-language design keeps the
semantic layer shared: these come as extensions of the same compilation.

tests/gql.py checks every form above against a Python model of random
graphs with two vertex and two edge labels, the result column names, a row
policy, and the errors for what is not supported.
