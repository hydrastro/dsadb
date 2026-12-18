# A shared transaction across data models

The multimodel goal is not only to have several APIs. A change to indexed
documents, graph edges, and key-value state should enter and leave the same
snapshot together, without an external synchronization service. SQL still
provides schema and constraints; the physical access paths need not all be
relational.

The fixture in `tests/multimodel_atomic.py` combines these paths on one
connection:

- An exact vector ranking over full-text and spatial predicates, with
  hybrid planning off, on, and with a bounded exact spatial recheck in the
  resident engine.
- Native graph distances and dependency rounds on a directed SQL projection,
  including edges modified by the same transaction.
- Typed SQL/JSON extraction and an existence check on text metadata updated
  in the same statement as searchable fields.
- C-backed integer-map reads and writes over an ordinary SQL table with a
  `CHECK` constraint.
- A small application-level ranking that combines text/space/vector
  retrieval, reachability, and stock. It is orchestration code, not a new
  SQL operator or proof of a server-side optimizer pipeline.

The seeded history alternates SQL and map writes, tests savepoint rollback
and top-level rollback, and checks statements after a rejected map write.
Python's BFS and dependency-layer oracle, axis-aligned spatial filter,
numeric distance, and dictionaries provide separate expected results. The same fixture runs
in memory, in a live resident directory, after live reopen, and after
loading or querying an indexed snapshot. The paged reader uses its
default planning settings; it does not accept session `SET` operations.

```sh
nix develop -c make test-multimodel
# With the recorded DSA checkout already built:
make DSA_DIR=/path/to/dsa test-multimodel
```

This checks transaction composition, not throughput, ANN recall, full
graph-language conformance, crash fault injection, or concurrent reader
isolation. Keep those claims tied to their own suites. The next extension
that joins this workload should use the existing binder, memory
accounting and visibility rules, and add an independent result oracle
before changing the default access path.

The `tests/multimodel_named.py` fixture adds a **named property graph**,
a bounded `JSON_QUERY` projection and a key-ordered KV expiry sweep
with a continuation key. It checks the graph against an independent BFS, reads JSON
through a decoder, and queries physical KV keys to distinguish removal
from expiry visibility. One savepoint rolls back all three changes.
After commit, live reopen and both indexed-snapshot readers must agree.
A separate role check confirms that filtered vertices break named
paths and revoking a backing table's SELECT privilege blocks a later
traversal. The named graph subset and the text JSON representation
are not claims of complete SQL/PGQ or SQL/JSON support.

The `tests/multimodel_labeled.py` fixture advances this to an explicitly
labeled, one-edge `GRAPH_TABLE` read over separate vertex and edge
relations. IDs intentionally overlap across labels, including an edge
whose destination exists under the wrong label. The fixture checks
`IS JSON ... WITH UNIQUE KEYS` on escaped duplicate keys, and an atomic
TTL-bearing update to two independent integer maps. Savepoint rollback,
failed second-map writes, live reopen, and both indexed-snapshot read
modes are checked. It also checks that a prepared/cached query does not
reuse a graph mapping after the definition is replaced, and that role
policies and SELECT grants still apply.

## One query over every model

`tests/cross_model.py` runs one SQL statement that reads every model
under one snapshot: places whose text mentions coffee
(`to_tsvector ... @@ to_tsquery` over a GIN index), within a radius of a
point (`ST_DWithin`), visited by the people one or two follows away
(`GRAPH_TABLE ... MATCH ANY -[follows]->{1,2}`, the native breadth-first
search), as the visits stood at a past moment (`FOR SYSTEM_TIME AS OF`,
after a later wave of deletes and moves), counted per place and ranked by
how close each place's embedding is to a query vector (`<->`, top k):

```sql
WITH friends AS (
  SELECT DISTINCT f FROM GRAPH_TABLE(social MATCH ANY (a IS person WHERE a.id = ?)
                                     -[e IS follows]->{1,2}(b IS person) COLUMNS (b.id AS f)) g
), candidates AS (
  SELECT id, name, emb <-> CAST(? AS VECTOR(4)) AS dist FROM place
  WHERE to_tsvector('english', body) @@ to_tsquery('english', ?)
    AND ST_DWithin(at, ST_GeomFromText(?), ?)
)
SELECT c.id, c.name, count(*) AS visits
FROM candidates c
JOIN visit FOR SYSTEM_TIME AS OF CAST(? AS TIMESTAMP(6)) v ON v.place = c.id
JOIN friends ON friends.f = v.person
GROUP BY c.id, c.name, c.dist
ORDER BY c.dist, c.id
LIMIT ?;
```

The test checks its answers against a model in Python for several
people, words and limits. With `--report` it times each part alone and
the whole; 5,000 people, 15,000 follows, 10,000 places and 45,000
visits (a quarter of them deleted or moved after the moment):

| | median |
| --- | --- |
| graph: the people one or two follows away | 0.72 ms |
| text: the places mentioning coffee (GIN) | 0.03 ms |
| location: the places within the radius (no spatial index) | 24.0 ms |
| vector: the 10 nearest embeddings | 12.0 ms |
| history: the visits as of the moment | 20.8 ms |
| the whole query | 11.4 ms |
| ... with an R-tree on the points, `hybrid_search` off | 11.1 ms |
| ... with an R-tree on the points, `hybrid_search` on (the default) | 3.06 ms |

The whole costs less than its parts: the text index narrows the places
first, and the visits as of the moment are read only for those places,
by the indexes on `visit (place)` and `"visit$history" (place)` (see
[keys pushed into views, subqueries and history](performance.md#keys-pushed-into-views-subqueries-and-history)).

