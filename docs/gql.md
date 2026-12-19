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

## Changing the graph

```sql
INSERT (:person {id: 1, name: 'ann', age: 30});
INSERT (a:person {id: 2, name: 'bob'})-[:knows {id: 10, since: 2020}]->(b:person {id: 3, name: 'cy'});
MATCH (p:person {name: ?}), (c:city {name: 'rome'}) INSERT (p)-[:lives {id: 50}]->(c);
MATCH (a:person {id: 2}), (b:person {id: 3}) INSERT (b)-[:knows {since: a.age}]->(a);
MATCH (p:person) WHERE p.age > ? SET p.age = p.age + 1;
MATCH (a:person)-[:knows]->(b:person) SET a.age = b.age;
MATCH (p:person {name: 'cy'}) REMOVE p.age;
MATCH (a)-[e:knows]->(b) WHERE e.since < 2000 DELETE e;
MATCH (p:person {name: 'ann'}) DETACH DELETE p;     -- with its edges
MATCH (p:person {name: 'ann'}) DELETE p;            -- G1001 while it has edges
```

GQL's data-changing statements (`INSERT`, `SET`, `REMOVE`, `DELETE`)
change the tables a graph is defined over. `INSERT pattern, ...` makes
every vertex and edge its patterns describe: a new vertex with its label
(or the graph's only one) and properties, a new edge with a direction,
its label (or the only one joining its ends' labels) and properties,
between new vertices (whose properties give the key the edge refers to)
or, after a `MATCH`, vertices the MATCH binds, once per binding; an edge
or vertex whose key is left out takes a generated one when its key
column makes them. After a `MATCH ... [WHERE ...]`, `SET var.property
= value, ...` and `REMOVE var.property, ...` change properties of the
vertices and edges bound, values reading any variable of the binding;
`DELETE var, ...` deletes them, edges first, and a vertex that keeps an
edge fails the statement with G1001 unless it is `DETACH DELETE`, which
deletes the vertex's edges first (`NODETACH DELETE` is the default
spelled out). Property names map to the graph's backing columns; a key
cannot change (0A000), and an unknown property fails with 42703.

A statement runs as one `BEGIN ATOMIC` block: the MATCH once, into a
temporary table of its bindings (each variable's key, each value that
reads a variable), then the change over all of them, so a change never
moves the bindings it acts on, and a failure (a duplicate key, G1001,
21000 when two bindings set one property two ways) changes nothing.
Privileges and row policies apply as to the SQL it runs. `?` works as in
queries; a `?` inside a value that reads a variable must keep its place
after the MATCH's own. One data-changing clause per statement, and no
RETURN after it.

## Not yet

`MATCH` chains (`MATCH ... MATCH`, `OPTIONAL MATCH`, `NEXT`, `LET`,
`FILTER`), path variables (`p = ...`), label expressions (`a:x&y`),
`$name` parameters, `RETURN *`, several data-changing clauses in one
statement, `SET` of labels or of whole property maps, and graph types.
The two-language design keeps the semantic layer shared: these come as
extensions of the same compilation.

tests/gql.py checks every form above against a Python model of random
graphs with two vertex and two edge labels, the result column names, a row
policy, and the errors for what is not supported; tests/gql_changes.py
runs random data-changing statements against a model of the graph's
tables, their errors, privileges and row policies included.
