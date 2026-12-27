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

MATCH ALL SHORTEST TRAIL p = (a {name: ?})-[:knows]->{1,4}(b)
RETURN b.name, path_length(p), p;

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
| Quantifiers | `{m,n}` on an edge (n at most 8); `{m,}` under `MATCH ANY` or `ANY SHORTEST` of walks |
| Path modes | `WALK` (the default), `TRAIL` (no edge twice), `ACYCLIC` (no vertex twice), `SIMPLE` (no vertex twice but the last as the first), then `PATH` or `PATHS` if wanted |
| Path searches | `ALL` (the default), `ANY`, `ANY k`, `ANY SHORTEST`, `ALL SHORTEST`, `SHORTEST k`, `SHORTEST k GROUP` or `GROUPS` (`MATCH SHORTEST 2 TRAIL GROUPS p = ...`): what each pair of end vertices keeps |
| Paths | one or more, separated by commas, joined on the variables they share |
| Filters | `WHERE` after the patterns, any SQL condition over `v.property` |
| Statements | more `MATCH`es (joined on shared variables, each with its `WHERE`), `OPTIONAL MATCH path [WHERE ...]` (one path each; its rows kept with nulls when it finds none), `FILTER [WHERE] condition`, `LET name = value, ...` (read later as `name`), in any order before `RETURN` |
| RETURN | `[DISTINCT]` items with `AS`, or `*` (every variable, then every `LET`), aggregates, `GROUP BY`, `ORDER BY`, `OFFSET` or `SKIP`, `LIMIT` |
| Path variables | `p = (a)-[e]->(b)`, quantified edges included (`p = (a)-[e]->{1,3}(b)`, the vertices between steps included): `p` reads as a JSON array of its elements' keys in order; `PATH_LENGTH(p)` (or `LENGTH(p)`) its edges; `NODES(p)`, `EDGES(p)` and `ELEMENTS(p)` those keys |
| `NEXT` | `RETURN ... NEXT` then another part (`MATCH`, `OPTIONAL MATCH`, `FILTER`, `LET`, then `RETURN` or changes): it reads what the part before returned, an element by its key and label, a value by its name |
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
it. An element read without matching it again (`RETURN a NEXT RETURN
a.name`) is read by its key, an edge between vertices of its ends'
labels; a null one, as an `OPTIONAL MATCH` returns, stays a row with
null properties. Each part may end in `NEXT` again.

A path mode or search goes before the path, and its variable after it
(`MATCH ANY SHORTEST p = (a)-[:knows]->{1,3}(b)`): the pattern's
`GRAPH_TABLE` takes them as they are, and the [SQL/PGQ
side](named-graph-query.md#path-modes-and-searches) says how they run. A
search keeps paths for each pair of end vertices, so over label
alternatives (below) it needs arms that cannot end at the same pair of
vertices: `MATCH ALL SHORTEST (a)-[e]->(b)`, whose edges join people to
people or to cities, runs one search in each arm; a path whose arms
could both join two people is refused (0A000) until its labels are
written.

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
MATCH (a:person)-[e:knows]->(b) SET a.age = 1 REMOVE b.age RETURN a.age, b.age, e.since;
MATCH (a)-[e:knows]->(b) WHERE e.since < ? DELETE e RETURN count(*) AS gone, min(e.since);
MATCH (p:person {name: ?}) DETACH DELETE p RETURN p, p.name;
INSERT (n:person {id: 6, name: 'fay'}) RETURN n, n.name;
INSERT (a:person {id: 7})-[e:knows {id: 12}]->(b:person {id: 8}) RETURN a, e, b;
MATCH (p:person {id: ?}) SET p = {name: 'gil', age: p.age + 1};   -- every other property NULL
MATCH (p:person) SET p:person REMOVE p:city;                     -- no change: its table is one label
MATCH (p:person) WHERE p.age > ? RETURN p NEXT SET p.age = p.age + 1;
MATCH (a:person)-[:knows]->(b) RETURN b, max(a.age) AS oldest NEXT SET b.age = oldest RETURN b, b.age;
MATCH (a:person {id: 1}), (b:person {id: 3}) RETURN a, b NEXT INSERT (a)-[:knows {id: 13}]->(b);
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
`SET var = {name: value, ...}` sets every property of the element: those
the map names to its values, every other one its label declares to NULL
(a map that names a property twice is 42601). A vertex or edge has the
one label of its table, so `SET var:label` (or `var IS label`) of that
label and `REMOVE var:label` of another change nothing; any other is a
graph type violation (G2000) for each binding of the element, as it is
read: none when the MATCH binds nothing. A new edge whose end the MATCH
left null (an `OPTIONAL MATCH`) fails with 22004.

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

After `NEXT` the changes take the part before's rows as their bindings:
its elements (matched again by key, a null one changing nothing), its
values (`SET b.age = oldest`), and this part's own MATCH, as after any
MATCH. The block or the RETURN's query reads the part before as a
derived table, once.

A RETURN may follow the changes, one row per binding the MATCH found:
what it reads of an element the changes wrote is as they left it, and an
element they deleted reads as the MATCH found it. The statement is then
one query: the MATCH's bindings are a WITH query, read once before the
first change; each change is a data change delta table of the RETURN's
FROM (an UPDATE or MERGE by the keys bound, a DELETE, an INSERT), and
they run in the statement's order before the RETURN reads a row; each
element whose values the RETURN reads, once the changes may have written
its table, is read again by its key. A failure anywhere fails the whole
statement, as in the block. NODETACH DELETE's check is part of the
vertices' DELETE (`RAISE_ERROR('G1001', ...)` when one has an edge).
DISTINCT, aggregates, window functions, GROUP BY, ORDER BY, OFFSET,
LIMIT and `RETURN *` work as after a MATCH; a LET reads as the MATCH found
it. A value with a `?` goes into the bindings, typed as its property is,
so every `?` keeps its place. INSERTs without a MATCH make one row per
new element, and the RETURN reads each of them, vertices and edges, from
its INSERT's delta table. A RETURN after a MATCH cannot read what its
INSERTs make (0A000): their rows are not tied to bindings.

## Not yet

Several paths in one `OPTIONAL MATCH`, a NEXT after a RETURN that
follows changes, the new elements of a MATCH's INSERT in its RETURN, and
graph types. The two-language design keeps the semantic layer shared:
these come as extensions of the same compilation.

tests/gql.py checks every form above against a Python model of random
graphs with two vertex and two edge labels, the result column names, a row
policy, and the errors for what is not supported; tests/gql_changes.py
runs random data-changing statements against a model of the graph's
tables, their errors, privileges and row policies included, and the rows
of RETURNs after them (paths, several clauses, DELETE, DETACH and NODETACH
DELETE, INSERT after a MATCH, LET, `?` parameters) against the model's.
