# GQL

dsadb reads GQL (ISO/IEC 39075:2024) queries next to SQL, on the same
connection, through the same API and server:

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

MATCH (a:person) OPTIONAL MATCH (a)-[:lives]->(c)
LET decade = a.age / 10 FILTER decade > 2
RETURN a.name, c.name, decade;

MATCH (a:person)-[:lives]->(c {name: 'rome'}) RETURN a.name
UNION
MATCH (a:person)-[:knows]->(b)-[:lives]->(c {name: 'rome'}) RETURN a.name;
```

## What a query may contain

| Part | Accepted |
|---|---|
| Graph | `USE graph`, or none when the database has exactly one property graph |
| Vertices | `(v)`, `(v:label)`, `(v IS label)`, `(:label)`, `()`; a property map `{name: value, ...}` of literals or `?`; `WHERE` on the vertex |
| Labels | a name, or an expression: `a\|b`, `a&b`, `!a`, `%` (any label) and parentheses, `!` binding tightest |
| Edges | `-[e:label]->`, `<-[e:label]-`, `-[e:label]-` (either direction), and `->`, `<-`, `-` without a variable |
| Quantifiers | `{m,n}` on an edge (every walk, as SQL/PGQ); `{m,}` and `{m,n}` under `MATCH ANY` or `ANY SHORTEST` |
| Paths | one or more, separated by commas, joined on the variables they share |
| Filters | `WHERE` after the patterns, any SQL condition over `v.property` |
| Statements | more `MATCH`es (joined on shared variables, each with its `WHERE`), `OPTIONAL MATCH path [WHERE ...]` (one path each; its rows kept with nulls when it finds none), `FILTER [WHERE] condition`, `LET name = value, ...` (read later as `name`), in any order before `RETURN` |
| RETURN | `[DISTINCT]` items with `AS`, or `*` (every variable, then every `LET`), aggregates, `GROUP BY`, `ORDER BY`, `OFFSET` or `SKIP`, `LIMIT` |
| Path variables | `p = (a)-[e]->(b)`, quantified edges included (`p = (a)-[e]->{1,3}(b)`, the vertices between steps included): `p` reads as a JSON array of its elements' keys in order; `PATH_LENGTH(p)` (or `LENGTH(p)`) its edges; `NODES(p)`, `EDGES(p)` and `ELEMENTS(p)` those keys |
| `NEXT` | `RETURN ... NEXT` then another part (`MATCH`, `OPTIONAL MATCH`, `FILTER`, `LET`, `RETURN`): it reads what the part before returned, an element by its key and label, a value by its name |
| Composite queries | queries joined by `UNION`, `EXCEPT` or `INTERSECT` (`DISTINCT` unless `ALL`) and `OTHERWISE` (the left side's rows, or the right side's when it has none), taken from the left |
| Parameters | `?`, in the order they appear, and `$name` anywhere, one parameter however often named |
| `EXPLAIN [ANALYZE]` | before the query |

A label expression, or a missing label, stands for every table of its
kind whose labels meet it and that the path's edges and variables let
fit: `MATCH (n) RETURN count(*)` counts every vertex, `MATCH (a)-[e]->(b)`
reads every edge, and `MATCH (n:!person)` every vertex that is no person.
A property its table lacks reads as NULL (`MATCH (n:person|city) RETURN
n.age`), and a label expression no table meets matches no rows.

`RETURN v` of a bare vertex or edge variable gives its key. Columns are
named as written (`a.name`), or by `AS`.

## How it runs

A GQL query is compiled into the SQL/PGQ `GRAPH_TABLE` query that answers
it: one `GRAPH_TABLE` per path, joined on the keys of shared variables
(an `OPTIONAL MATCH`'s left joined, with its `WHERE` in the join), with
`WHERE`, `RETURN`, `GROUP BY`, `ORDER BY`, `OFFSET` and `LIMIT` around
them; a `LET` name is its value wherever it is read, and a composite
query is SQL's `UNION`, `EXCEPT` or `INTERSECT` of its parts (`OTHERWISE`
keeps the first part's rows, or the second's when there are none). Both languages run the same graph matching, take the same
privileges and row policies, and use the same plans (the `WHERE` key
pushdown, joins filled per key, `MATCH ANY`'s native breadth-first search
over a compressed sparse row, or over an index on the edges' source
column that writes keep, reading only the edges it reaches).
`EXPLAIN MATCH ...` shows that plan.

A part after `NEXT` reads the part before as a derived table: its
paths join it on the keys of the elements it returned (`MATCH (a:person)
RETURN a NEXT MATCH (a)-[:knows]->(b) RETURN b.name`), a value it
returned is read by name (`RETURN count(*) AS n NEXT RETURN n * 2`), and
an element it returned keeps its row through an `OPTIONAL MATCH` after
it. Each part may end in `NEXT` again.

A path whose elements may take more than one label is a `UNION ALL` of a
`GRAPH_TABLE` per assignment of labels that fits (32 at most): each arm
gives every column the query reads, NULL for a property its labels lack,
and the label of each variable another path names. Paths that share a
variable join on its key and its label, so an `OPTIONAL MATCH` over
label alternatives keeps a row with nulls only when no alternative
matches, and a filter on such a path is applied to the union rather than
inside each pattern. A data-changing statement's `MATCH` names one label
for each element.

A property map's first pair and a vertex `WHERE` of the form `v.p = value`
filter inside the pattern; other filters join the outer `WHERE`. A `?`
must keep its place: a query whose parameters would change order (one in
`RETURN` before one in the pattern, for instance) is refused with a note to
write a literal there, or name the parameter: a `$name` may stand
anywhere, as often as needed.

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
MATCH (a:person {name: 'ann'})-[e:knows]->(b) SET a.age = 31 REMOVE b.age DELETE e;
INSERT (x:person {id: 4, name: 'dee'}) INSERT (x)-[:knows {id: 11}]->(:person {id: 5, name: 'eve'});
MATCH (p:person {id: ?}) SET p.age = p.age + 1 RETURN p.name, p.age;
INSERT (n:person {id: 6, name: 'fay'}) RETURN n, n.name;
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
after the MATCH's own.

Several data-changing clauses may follow one MATCH, or none for
INSERTs: they run in their order over the bindings the MATCH found, in
the same block, so a failure in a later one undoes the earlier ones too,
and a vertex an INSERT made can be an edge's end in a later INSERT.
Values come from the bindings as the MATCH found them, so a value that
reads a property an earlier clause of the statement changed, and a
clause that uses a variable an earlier DELETE deleted, are refused with
0A000 rather than given what the MATCH saw. No NEXT follows the changes
yet.

A RETURN may follow one SET or REMOVE clause of the one element a MATCH
binds, or the INSERT of one vertex: the change runs as a data change delta
table (`FINAL TABLE`) of a MERGE by the keys the MATCH binds, or of the
INSERT, and the RETURN reads the changed rows as the change left them,
with DISTINCT, aggregates, GROUP BY, ORDER BY, OFFSET and LIMIT. The
values read the element's own columns, so `?` parameters keep their order.
Other shapes (a path, DELETE, several clauses, `RETURN *`) are refused
with 0A000.

## Not yet

Several paths in one `OPTIONAL MATCH`, a RETURN after changes to a path
or after several clauses, a change after `NEXT`,
`SET` of labels or of whole property maps, and graph types. The two-language design keeps the
semantic layer shared: these come as extensions of the same
compilation.

tests/gql.py checks every form above against a Python model of random
graphs with two vertex and two edge labels, the result column names, a row
policy, and the errors for what is not supported; tests/gql_changes.py
runs random data-changing statements against a model of the graph's
tables, their errors, privileges and row policies included.
