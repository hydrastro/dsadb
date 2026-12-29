# Roadmap

Where established engines make opposite choices (row or column storage,
embedded or client/server, durable or fast commits, locking or optimistic
transactions), dsadb aims to offer both and let you choose per database,
table, session or build: a runtime setting (`SET name = value`, a table
option, a server flag) or a compile flag (`-DDSADB_...`). Defaults keep
the current behavior, so programs do not change when a switch arrives.

## Where the roadmap stands

dsadb answers eight languages and APIs over one kernel: SQL, [GQL](gql.md),
MongoDB's [document calls](documents.md) with its wire protocol,
[key-value maps](integer-maps.md) with [Redis's protocol](redis.md),
[CQL](cql.md) with Cassandra's protocol, [MDX](mdx.md) on cubes, and the
C library's [embedded API](embedding.md) and native calls
([graph searches](graph-api.md), [vector candidates](vector-ann.md)).
Each compiles into the same plans, transactions, log and catalog
([engines](engines.md)), and each is a subset of its language, not a
conformance claim. A test can be green for the current slice while the
complete feature is still absent or unverified. Run [the core release gate](testing.md#core-release-gate)
against the build you intend to use. For sampling ISO capability claims,
use the separate [capability report](testing.md#capability-and-deployment-report).
Neither check provides a percentage of SQL:2023 conformance. Codes in
parentheses, such as S05, name tasks in the project's planner.

| Track | Current implementation and evidence | Gate before expanding |
| --- | --- | --- |
| SQL & embedded | C89 C library, SQL shell, Python module, and a sampled SQL/CLI implementation. The capability report checks specific statements and compares published metadata with executable probes. | Every feature ID declared supported has an executable sample (RV25). Deepen them clause by clause (boundaries, errors, an independent implementation's answers), and the ten IDs declared unsupported. |
| Storage & recovery | Resident/live stores with WAL, indexed snapshots, and restricted paged writers that compact online while readers keep the files they opened. Live stores encrypted page by page (ChaCha20-Poly1305) when made with a key, with their temporary files and their archive of changes sealed too, and their data files' pages compressed (LZ4) when made so. Whole-script restore covers scoped ordinary UNIQUE indexes, foreign keys and expression/partial indexes. Paged read replay supports layout changes when no old slots need decoding. | Broaden atomic replay beyond the tested DDL, and define nonempty row-layout evolution. Test restore separately from crash recovery. |
| Property graph | `CREATE PROPERTY GRAPH` over tables, `GRAPH_TABLE` with labeled hops in either direction, quantified paths (`{m,n}`), path modes (`TRAIL`, `ACYCLIC`, `SIMPLE`) and searches (`ANY k`, `ALL SHORTEST`, `SHORTEST k [GROUPS]`), and [GQL](gql.md)'s queries (several `MATCH`es, `OPTIONAL MATCH`, `FILTER`, `LET`, label expressions and unlabeled elements over every label that fits, `NEXT`, composite queries) and data changes compiled to the same plans. `MATCH ANY` and `ANY SHORTEST` over integer keys run a native breadth-first search on a compressed adjacency, laid out from an index on the edges that writes keep when there is one, reading only the edges a search reaches, else built per query. Aggregates in COLUMNS read a quantified edge's group per path, in path order (`ARRAY_AGG(e.id)`: the edges each path took). Projections use the caller's grants and row policies. A RETURN after changes reads the graph as they left it, and a part after `NEXT` may change it. | A table is one label: `SET` of another label is refused. No full SQL/PGQ or GQL conformance claim. |
| SQL/JSON | Bounded text-based JSON readers, shape predicates, decoded-key uniqueness and TEXT `JSON_ARRAY`/`JSON_OBJECT`. An explicit TEXT `FORMAT JSON` value validates and embeds one document; `JSON_SERIALIZE` returns the validated token as TEXT or BLOB. | Broader paths, binary input and native JSON remain separate; full SQL/JSON feature families are not claimed. |
| Documents | MongoDB's collection calls (inserts, filters with arrays matched by their elements, `$elemMatch`, `$all` and `$size`, the update operators with `$push`, `$addToSet`, `$pull` and `$pop`, `createIndex`) compiled into SQL over JSON text in ordinary tables; a call's index is an expression index the planner picks like any other, for a field a CHECK keeps free of arrays. The [aggregation pipeline](documents.md#the-aggregation-pipeline) (`$match` with `$expr`, `$group` with every accumulator, `$project`, `$unwind`, `$lookup`, `$facet`, `$unionWith` and the rest) compiled into one query, its expressions in MongoDB's meaning through SQL functions of their own. MongoDB's wire protocol (`--mongo-port`): drivers' commands become those calls, a database a schema, BSON's types kept as Extended JSON. JSONB keeps documents in binary form, with PostgreSQL's operators, functions, set-returning functions and aggregates over it, and PostgreSQL 16's jsonpath (`@?`, `@@`, the `jsonb_path_*` functions); an index answering `@>`, `?`, `@?` and `@@`. | Multikey indexes (an index of each element); `$regex` and the positional `$` updates; the pipeline's `$map`, `$filter`, `$bucket`, `$graphLookup` and `$out`; jsonpath's `.datetime()`. |
| KV | Ordered integer-keyed maps of INTEGER, BIGINT, DOUBLE, BOOLEAN, TEXT, BYTEA and JSONB values, expiry and atomic multi-map writes sharing a UTC cutoff; same data and constraints as SQL. [Redis's protocol](redis.md) (RESP2 and RESP3) on `--redis-port` over tables of the schema `redis`: strings, hashes, lists, sets and sorted sets with Redis 7's replies, expiry, `MULTI`/`EXEC`/`WATCH`, blocking pops, publish and subscribe bridged to `LISTEN`/`NOTIFY`, SCAN cursors that keys removed meanwhile do not shift (LK01), bitmaps, `BITFIELD`, HyperLogLogs byte for byte as Redis encodes them, the sorted sets' unions, intersections and differences, `LMPOP` and `ZMPOP` (LK02). Random commands, in transactions too, are compared with redis-server's replies; redis-py and redis-cli are checked against it. | Deadline indexes on paged tables (W05's timestamp keys). Lua scripts, streams and geospatial commands; a sorted set's ranges by rank far from an end. |
| Wide column | [CQL](cql.md) compiled into SQL over tables with a key layout, and Cassandra's native protocol (v4) with prepared statements, paging, batches, passwords, TLS, and lz4 or snappy frames. Cell write times and [TTLs](cql.md#write-times-and-ttls): `USING TTL` and `TIMESTAMP`, client timestamps, `WRITETIME`, `default_time_to_live`, expiry and `VACUUM`, for each element of a non-frozen collection too. [Materialized views](cql.md#materialized-views) kept in the statement that writes their base, by any language, and [indexes](cql.md#indexes) of a collection's keys, values and entries. [Durations](cql.md#durations) and their arithmetic, [vectors](cql.md#vectors) with Cassandra 5's similarities and `ANN OF`, [operators, blob conversions and Cassandra 5's math, collection and masking functions](cql.md#operators-and-functions), and [user-defined functions and aggregates](cql.md#user-defined-functions-and-aggregates) whose Java is compiled into SQL/PSM. DataStax's Python driver and cqlsh are checked against it. | Tombstones that outlive their rows; a table with views keeps its columns. The write-optimized runs (W03) are a paged writer's; the CQL server writes resident tables. |
| OLAP | [MDX](mdx.md) over cubes declared on star schemas: calculated members and measures, named sets, slicers, subselects, session `CREATE MEMBER` and `CREATE SET`, level types for `Ytd`, `Qtd`, `Mtd` and `Wtd`, `NON EMPTY` and `DRILLTHROUGH`, Analysis Services' regressions, drills and `Exists`, answered by SQL over the tables, or from a cube's aggregates, kept as incremental views. A Python model checks random queries and drillthroughs. [Incremental materialized views](sql.md#incremental-materialized-views) keep grouped aggregates (with HAVING), DISTINCT and joined rows from each statement's changes, over self-joins and outer joins too. | Writeback and XMLA. |
| Vector | Exact SQL metrics; [HNSW indexes](sql.md#hnsw-indexes) by any of pgvector's four distances, whose graph proposes the rows of `ORDER BY` a distance `LIMIT n` and the statement ranks them exactly under its snapshot, `WHERE` and row policies, kept as rows change and in snapshots and compactions, its nodes in floats or eight bits; a filter's share of the rows, by the statistics, chooses between the graph and exact ranking, for parameters by their bound values on each run; opt-in native C/Python cosine candidate search. | |
| Server | PostgreSQL's protocol for psql, the drivers and the monitoring tools, and Cassandra's on `--cql-port`; streaming and logical replication, promotion and rewind. PostgreSQL's subscribers read publications through replication slots and `pgoutput`, the slots' history kept across restarts, crashes and compactions, each message at a position of its own however large its commit; a PostgreSQL 16 subscriber is checked against it. A same-host TCP regression covers concurrent commit prefixes, promotion and rewind, and a direct psycopg benchmark measures 1, 2 and 4 same-host clients. | The sockets' reads and writes may go to I/O threads, and statements to engine threads on copies of the database (S12, checked at one to eight): reads, and [writes](server.md#writes-on-the-engine-threads), in READ COMMITTED blocks too, whose changed rows the server's engine checks and applies (MW01, MW02), drawing sequences' values from ranges they share with it (MW03); the log syncs on a thread of its own (MW04). Tables with foreign keys or triggers still write on one thread, and statements wait for the syncs of the commits they could read. Cross-host failure, TLS and client coverage, replay throughput and fencing are separate evidence. |

## Local search and transactions

The [hybrid search guide](hybrid-search.md) covers the exact reference
workload, whole-partition aggregates, per-region ranks with `QUALIFY`
and optional R-tree. The [benchmarks](hybrid-search.md#measuring-reads-and-updates)
measure the first read after a batch of point changes and compare narrow
and broad searches over clustered and scattered points.
The [transaction guide](transactions.md) describes the checks against
post-snapshot parent and child key changes. The [identity audit](identity.md)
records the lifetime of row IDs, stream positions and store instances.

## Persistent keys and lazy open

[Indexed snapshots](indexed-snapshots.md) and [live indexes](live-index.md)
implement the first two parts of S02. Paged opens skip eligible base rows,
probe a persistent B+ tree and replay later writes. An offline rebuild can
restore the tree without advancing history. The [paged writer](paged-writer.md)
implements a first part of S03 using an immutable base, private changes,
savepoints and one WAL segment per commit. Offline streaming compaction
can build the first index or replace a base with its current visible rows.
A table keyed by BIGINT is paged-written too, with 64-bit keys anywhere
in its range ([BIGINT keys](paged-writer.md#bigint-keys), W04).
[Live views](live-views.md) implement the storage part of S11. Multiple
paged readers pin committed snapshots across paged-writer commits.
The optional `paged_wal_pages` setting bounds new WAL growth during
long reads. A reader still delays recycling for the entire log.

The first part of S04 adds opt-in [secondary keys](paged-secondary.md)
to integer indexes: equality, ranges and IN lists. [Typed
keys](paged-secondary.md#typed-keys) extend them to BIGINT, DATE,
TIMESTAMP, DOUBLE (ranges too), TEXT and BYTEA (equality) columns, so a
paged map's sweep reads its deadline index. Live readers merge
sparse edits in slot order.
The paged writer supports single-column and composite keys with set-wise
UNIQUE checks through the postings (a shared validation scan without
them), atomic key swaps and rollback.
Offline rebuild and compaction can output either format. The setting
defaults to off.

A paged live reader can apply scoped changes to an empty physical
layout, including after a recorded truncate, then decode later inserts
using the new layout. It does not reinterpret existing row pages after
a physical layout change. Keep resident indexed compaction as the
recovery path for that unsupported case. Metadata-only literal defaults
can replay on eligible nonempty tables without changing stored cells;
clock defaults and data-type changes are outside that path. Compacted expression-index
tables still do not imply paged writes or paged use of the expression
index as an access path.

## Embedded key access

The first part of K01 exposes [integer maps](integer-maps.md) in C and
Python. Direct single and bulk reads share SQL table storage. Conditional
writes use bound DML including paged UPSERT. K02 now has ordered
[atomic batches](integer-maps.md#atomic-batches) for one map, including
conditional guards and nested rollback. [Ordered ranges](integer-maps.md#ordered-ranges)
support bidirectional keyset paging and bounded or full interval deletion.
SQL and map scans share the [ordered live index path](live-index.md#ordered-primary-key-scans).
[Key expiry](integer-maps.md#key-expiry) adds automatic visibility cutoffs
and bounded, ordered reclamation; a resident table's index on the deadline
serves sweeps. A map's values can be of
[other types](integer-maps.md#other-value-types) too: BIGINT, DOUBLE
PRECISION, BOOLEAN, TEXT, BYTEA and JSONB. Over the network, a
[pipeline](server.md#pipelines) of point reads and writes is one round
trip and one commit, measured against PostgreSQL. Deadline indexes on
paged tables (timestamp keys, with W05) remain open.

## Graph semantics

The H09 [bounded graph reference](graph-paths.md) generates ordinary SQL
over vertex and edge tables. It defines multiset behavior for zero to
three hops. The G01 prototype builds a compressed adjacency list per
SQL projection and uses DSA breadth-first search for minimum-hop paths
through the C and Python APIs. Batches share one projection and search
once per distinct source. Distance-only requests can reverse the graph
to share searches by destination. Role and row-policy tests cover both
APIs.
[GQL](gql.md) and `GRAPH_TABLE` now read quantified paths over the
property-graph catalog below, and `MATCH ANY` runs this breadth-first
search natively, following an index on the edges' source column, which
writes keep, when there is one ([reachability](named-graph-query.md#reachability-match-any)).
Full SQL/PGQ remains open.

## Cross-model integration milestones

The [multimodel regression](multimodel.md) uses SQL, bounded JSON queries,
graph analytics, exact text/spatial/vector search, and the integer map in
one transaction. It compares all paths with independent oracles before
and after rollback, live reopen, and indexed-snapshot reads.

- [Graph dependency rounds](graph-topology.md) add native ordering and
  cycle witnesses over visible SQL projections, without persistent graph
  definitions; property graphs, `GRAPH_TABLE` and GQL are below.
- [JSON text queries](sql-json.md) provide a bounded SQL/JSON slice.
  Native persisted JSON and a full path evaluator remain separate type
  and expression-engine tasks.
- [Hybrid search](hybrid-search.md), on by default, intersects range,
  text and point candidates before exact ranking. It can also skip a
  spatial index probe for a small complete candidate set and recheck the
  full predicate exactly; that limit (`hybrid_spatial_recheck_rows`) is
  zero, off, by default. [Vector metrics](sql.md#vectors) are exact
  unless an [HNSW index](sql.md#hnsw-indexes) proposes the rows
  (`vector_index_scans`); the checked benchmark in
  [bench/README](../bench/README.md) does not measure approximate indexing.
- [Range-limited expiry](integer-maps.md#key-expiry) lets a caller
  reclaim a specific key band through ordinary transaction, WAL and
  constraint semantics.
- [Capability evidence](testing.md) separates catalog declarations from
  executable release checks. It is not a complete ISO audit.
- [CQL](cql.md) compiles Cassandra's query language into SQL over
  tables with a key layout. Partitions are read through their key's
  index, and joins and MERGE on composite keys probe the key's map.
  Cassandra's drivers connect over [its native protocol](cql.md#cassandras-native-protocol)
  (v4), with prepared statements, paging, batches, passwords and TLS,
  and read the schema from `system_schema`; DataStax's Python driver and
  `cqlsh` are checked against it. Cells carry their write times and
  TTLs: the later write wins, expired cells read as null, and `VACUUM`
  removes them. `CREATE FUNCTION ... LANGUAGE java` and `CREATE
  AGGREGATE` compile the Java into SQL/PSM when the function is made, so
  no JVM runs.
- [MDX](mdx.md) answers queries of cubes declared over star schemas
  (`CREATE CUBE`): calculated members with solve orders, named sets,
  slicers, `NON EMPTY` (pruned by one query of the facts for large
  crossjoins), and nearly 150 functions (regressions, the drills,
  `Exists` among them), evaluated in passes whose
  cells are read by one GROUP BY a shape with the session's privileges,
  coarser shapes rolled up from finer ones. Cubes carry calculated
  measures, and `DRILLTHROUGH` returns the fact rows under a cell. The
  result is one table, flattened as OLE DB for OLAP flattens a cell set,
  over every protocol; a model in Python checks random queries and
  drillthroughs.

## Labeled property graphs

[Graph definitions](property-graphs.md) persist up to eight public vertex
mappings and eight directed edge mappings with explicit INTEGER keys.
The older single-mapping definitions remain readable. Graph definitions
follow the transaction journal and physical snapshots. Mapped tables
and columns are protected from incompatible DDL until the graph is
dropped. Creation and drop currently need a resident owner connection.

`GRAPH_TABLE` projects mapped IDs and declared ordinary-column properties
for labeled hops in either direction and for quantified paths (`{m,n}`),
which [GQL](gql.md) queries compile to as well. The endpoints' identity
includes their label:
the same integer key in two vertex tables does not identify one shared
vertex. The generated joins use caller SELECT grants and row policies;
prepared reads invalidate when their catalog mapping or role/policy
context changes. The compiler-generated graph scans check projected
properties, join keys and policy expressions without requiring grants
on unrelated columns. This narrower wrapper does not change ordinary
SQL row-policy semantics. The [named shortest-path APIs](named-graph-query.md)
still support compatible single-mapping definitions only. These are
bounded graph operations, not full SQL/PGQ or GQL conformance.

The multimodel suite crosses labeled graph reads, JSON validation and
atomic multi-map operations. The
[TCP-only replication smoke](testing.md#tcp-only-replication-smoke) also
checks controlled divergent-primary rewind/rejoin, including an old
graph definition being discarded and the surviving definition working
after a new stream. Neither test is a multi-host fencing guarantee.

The logical export gate checks legacy and labeled graph definitions
alongside the referenced tables, restored grants, row policies and
dependency protection. The independent cross-model fixture uses the
actual CLI to restore the same labeled graph, JSON values and its
row policy, and deadline-bearing KV rows from live and indexed-snapshot
dumps. A logical dump is not a physical backup or a history archive.
Independent gates use both `dsadb -1` and explicit BEGIN/COMMIT, then
reopen resident, indexed snapshot and compacted paged live paths. The
mixed fixture includes a composite ordinary UNIQUE target, cyclic
deferred foreign keys, immediate edge foreign keys, a declared graph
property and a JSON object used as data. It requires late failure to
leave the preexisting target state intact before a retry. This does
not certify arbitrary logical scripts. On graph semantics, add
property metadata, stored-object dependencies and explicit graph ACLs;
variable-length paths already run, bounded, as quantified patterns.

## Explicit native vector candidates

The [native cosine projection](vector-ann.md) lets C and Python callers opt into
bounded approximate search over a filtered, authorized result set. It
copies vectors into a same-session in-memory handle and has an explicit
exhaustive comparator. It cannot change ordinary SQL plans, retain a
transactional index, or claim HNSW/IVFFlat support. The independent
benchmark records recall as well as work; restrictive radius/candidate
settings are workload choices, not defaults. SQL's
[HNSW indexes](sql.md#hnsw-indexes) have their own contract: the graph
only proposes rows, which each statement reads under its snapshot,
privileges and policies and ranks exactly.

## Still open

### Storage and transactions

- **Transactions larger than memory (S05).** The paged writer spills its
  private payloads, a large statement stages its rows
  [a batch at a time](paged-writer.md#transactions-larger-than-the-memory-limit)
  under memory pressure, a DELETE keeps only slots, changed slots keep
  compact versions and move to pages (S03), and the ordered undo
  records of large and interleaved transactions move to private pages.
  COPY reads its file a piece at a time. Under
  64 MiB, a transaction of 2.5 million inserts and 833,000 updates (a
  722 MB store) commits, rolls back, and recovers after a kill before
  or after its commit. A transaction alternating 20,000 updates over two
  tables commits under 2 MiB, and one of 600 savepoints with 1.8 million
  inserts and 2.4 million updates, a seventh of them rolled back to their
  savepoints, under 16 MiB. Prepared transactions wait in their files,
  not in memory ([two-phase commit](server.md#two-phase-commit-parallel-scans-and-logical-replication)).
  Left: `PREPARE TRANSACTION` on a paged writer (it needs a resident
  one), and WAL frame locations and resident sessions, which still grow
  with what they hold.
- **Write-optimized tables (W03).** A paged writer's tail is the LSM
  tree's: recent changes in memory, then [durable runs](paged-writer.md#durable-runs)
  (sorted, with slot bitmaps and Bloom filters, merged four of a size at
  a time), then the base, which an online compaction rewrites; opening
  replays only the segments after the newest run (a million rows with a
  million updates: 176 ms instead of 5 s). A forked child writes each
  run while the writer goes on committing
  ([in the background](paged-writer.md#flushes-in-the-background)): the
  slowest of those thousand commits took 86 ms instead of 207 ms. Left:
  resident tables larger than memory taking runs too.
- **Paged reads of rare terms and whole tables.** An indexed snapshot
  read without [`paged_secondary`](paged-secondary.md) finds a rare text
  term by reading every row's page, and whole-table sums and filters run
  one and a half to under three times slower than SQLite's file does
  (two to three and a half before a row's simple cells were read where
  they lie in their page). Counts of a primary key interval come from
  the key map ([indexed
  snapshots](indexed-snapshots.md#what-uses-the-tree)), four times
  faster than SQLite's file at 64 keys of 100,000, and point reads match
  it now that a reader keeps the index's pages. With `paged_secondary`
  on, the default now, the rare term comes from its postings instead:
  [posting lists](paged-secondary.md#posting-lists) of a few bytes a
  row; for 20,000 documents, an image 1.1 times as large as one without
  postings, built in 2.5 times the time, where an entry for each posting
  made it 3.4 times as large and took 45 times. Rows are read in page
  order, each page once, and a seek that would read more rows than a
  scan scans. A [count](paged-secondary.md#counts) of an equality, a
  range, an IN list or a text search comes from the postings: of a rare
  term in 6.7 µs where SQLite's FTS5 takes 12.1, of 12,987 rows of a
  million in 6.3 µs where SQLite takes 259.

### Server and replication

- **The server on more than one core (S12).** Idle connections cost
  nothing (epoll), prepared statements keep their descriptions, the
  sockets' reads and writes can go to [I/O threads](server.md#io-threads)
  (`--io-threads`), and reads to [engine threads](server.md#engine-threads)
  (`--engine-threads`), each with a copy of the database kept current by
  the primary's change records; both are off by default. An unnamed
  statement's Parse goes to the engine thread with its Bind, and the
  tests run one to eight engine threads. [Writes](server.md#writes-on-the-engine-threads)
  run on the copies too (MW01): the server's engine checks that the rows
  they changed are still the versions they replaced, then applies them,
  or runs the statement itself. A READ COMMITTED block's statements go
  as well (MW02), each replaying what the block changed before it, its
  transaction the server engine's. Sequences' values come from a range
  the server's engine shares with the copies, drawn in one order (MW03),
  and a lone connection's statements of under 2 ms stay with the server's
  engine. Left there: tables with foreign keys or triggers. The log's sync
  runs on a thread of its own while the server goes on (MW04), each reply
  waiting only for the syncs of the commits it could have read; the
  copies' reads wait for none. Left: hiding a commit from other
  transactions until it is synced, as PostgreSQL does, so that they need
  not wait for it. An embedding program's threads write one database
  through a [pool](embedding.md#many-threads-one-database) of such copies
  (MW05), in C and Python, the GIL let go while a statement runs.
  The server [measures](server.md#waits-and-lags) its statements' queues,
  their waits for each other and the syncs, and the copies' lag. Left:
  mixed writes, memory, replay lag and failover measured on a larger
  machine of its own.

### Query engine and analytics

- **Hybrid planning (H05).** The candidate list is now
  [chosen by cost](hybrid-search.md#choosing-a-candidate-list), the text
  posting's length read from the index's term counts, and
  [calibrated](hybrid-search.md#calibrating-the-choice) against each list
  forced under skewed and correlated terms and concurrent processes (the
  worst regret went from 45x to about 2.5x). Right after writes the
  point step is priced too, a dropped tree's extent telling the window's
  share and a cold tree's build counted less the steps it kept from
  being taken, so a query met often enough builds it (worst 17x before,
  1.87x now). Left: the crossover between retaining changed points and
  rebuilding the tree, and the SQLite window comparisons extended to
  native text and geometry operators in other engines.

### Languages

- **CQL's remaining features.** [Tuples and user types](cql.md#tuples-and-user-types),
  [static columns](cql.md#static-columns) and collections whose
  [elements are cells](cql.md#write-times-and-ttls) run through the
  protocol and the drivers, and so do user-defined functions and
  aggregates. Left: tuples and user types in primary keys, sets and map
  keys, non-frozen user types' fields as cells, aggregates of
  collections, and conditional statements on tables with static
  columns.
- **GQL beyond linear queries (G03).** [Data-changing statements](gql.md#changing-the-graph)
  (several to a statement), several `MATCH`es, `OPTIONAL MATCH`,
  `FILTER`, `LET`, `RETURN *`, label expressions, `NEXT`, path variables
  and composite queries (`UNION`, `EXCEPT`, `INTERSECT`, `OTHERWISE`) run,
  path variables over quantified edges too; a RETURN after any changes
  (paths, several clauses, DELETE, INSERTs alone) reads the graph as they
  left it, all in one query whose changes are its delta tables. Path
  modes (`TRAIL`, `ACYCLIC`, `SIMPLE`) and searches (`ANY k`, `ANY` and
  `ALL SHORTEST`, `SHORTEST k`, `SHORTEST k GROUPS`) run in both GQL and
  `GRAPH_TABLE`, each pair of end vertices keeping its paths. [Graph
  types](gql.md#graphs-and-graph-types) (`CREATE GRAPH TYPE`, `LIKE` a
  graph, `AS COPY OF`) are kept in the catalog and dumped, and `CREATE
  GRAPH` makes a graph of one, its tables and property graph in one
  block, which `DROP GRAPH` drops; an `OPTIONAL MATCH` takes several
  paths, and a RETURN after a MATCH reads the elements its INSERTs make,
  keys drawn from their sequences when the maps give none. A NEXT after a
  RETURN that follows changes remains.

## Done since the plan was made

What is left of these is in their text.

- **Index ranges after an equal prefix (EP01).** An index's ordered view
  holds each row's values of its columns (up to four by default, `keys=n`
  in its order spec), so equalities on the first columns and bounds on
  the next, or ORDER BY it, read only the rows that agree with them
  ([indexes](performance.md#indexes)): a timeline's `WHERE user = ? ORDER
  BY at DESC LIMIT 20` reads twenty rows, and a sorted set's ranges by
  score in [Redis](redis.md) read only theirs. Left: a range by rank far
  from an end (Redis's `ZRANGE z 50000 50009`) still reads the rows
  before it, as a view's positions count stale pairs too.
- **Redis's other commands (LK02).** [Bitmaps](redis.md#commands)
  (`SETBIT`, `GETBIT`, `BITCOUNT`, `BITPOS`, `BITOP`, `BITFIELD` and
  `BITFIELD_RO`), HyperLogLogs (`PFADD`, `PFCOUNT`, `PFMERGE`, `PFDEBUG`),
  `ZUNION`, `ZINTER`, `ZDIFF`, their STOREs and `ZINTERCARD`, `LMPOP`,
  `ZMPOP` and their blocking kinds. A HyperLogLog is Redis's encoding
  (MurmurHash64A, the sparse form, Ertl's estimator), not DSA's sketch of
  32-bit hashes, so its counts and its bytes are redis-server's; random
  sequences of each family match redis-server's replies and bytes. Left:
  a bitmap is a string kept whole, so a write of one bit writes the
  string.
- **Incremental index maintenance (S03, S04).** Changed slot and primary
  key metadata [move to pages](paged-writer.md#the-change-tail-on-pages)
  as the tail grows, so replay memory stays bounded, and VACUUM on a
  paged writer [compacts online](paged-writer.md#online-compaction): the
  new base and its tree go into the store's next generation of files,
  published by one rename, while readers keep the generation they
  opened and its files go when they close; `compact_ratio` runs it by
  itself, and a kill at any step leaves one generation. A writer goes on
  committing through `VACUUM (BACKGROUND)`, and in the server a plain
  [VACUUM](server.md#vacuum-while-others-write) compacts in the
  background while the other connections commit, the statement waiting
  for the switch (`VACUUM FULL` is the ordinary one).
- **Background compaction (W06).** A resident store's automatic
  compaction [runs in a forked child](live-storage.md#compact-in-the-background)
  while the writer goes on committing; the writer then copies the commits
  made meanwhile, renumbered as the image numbers slots, and switches to
  the new files: on 1.5 million rows the update it kept waiting 435 ms now
  waits 8 ms at the fork and 1 ms at the switch. The server compacts so
  too: the change stream carries the renumbering (a record of its own),
  which replicas apply and keep in their stores, archives and
  replication slots keep, and engine threads' copies follow. A paged
  writer compacts so too: its tails in memory stay the child's, and the
  commits copied after the image replay as they are copied onto copies of
  its tables, which the switch hands over with the new index (on 1.5
  million rows, 1.39 s of waiting became 9 ms at the start and 1.9 ms at
  the switch, after 15,950 commits).
- **Updatable ledger tables (L02).** [Ledger tables](sql.md#ledger-tables)
  are append-only (`ledger = on`), or [updatable](sql.md#updatable-ledger-tables)
  (`ledger = updatable`): UPDATE, DELETE, MERGE and upserts keep every
  version a row had in an append-only history table beside it, each
  statement's changes in ROW_ID order and nothing of work rolled back
  (`tests/ledger_updatable.py`).
- **Incremental materialized views (A04, X04).** [Incremental views](sql.md#incremental-materialized-views)
  are kept by each statement from the rows it changed, recomputing only
  the groups a change cannot adjust, and over time buckets they are
  continuous aggregates (A05); with HAVING, each group a change touches
  is made again, and `incremental_maintenance = commit` keeps them once
  per transaction; self-joins and outer joins are kept too (a change on
  an outer join's NULL side runs the query again), and a cube's
  [aggregates](mdx.md#aggregates) are such views, which MDX reads in
  the facts' place when one holds a query's cells.
- **Faster cubes (QE14).** A cube's [aggregates](mdx.md#aggregates)
  answer the cells they hold; other cells over a large fact table are
  read from the facts grouped by their dimensions' keys, which column
  mirrors answer a column at a time, and mapped to members in memory
  (revenue by region over a million facts: 9 ms instead of 110). Levels
  that are expressions over the facts' own columns (a degenerate
  dimension) group in the same query beside such dimensions. The join
  still runs for a hierarchy that is not a dimension table with one
  integer key, a key of another type (DECIMAL, DOUBLE PRECISION, text),
  more than 65,536 key combinations, or a degenerate dimension alone
  ([when keys group](mdx.md#aggregates)).
- **SIMD loops (X01).** Behind a compile flag, for column aggregates and
  vector distances, with the portable loop as the reference that
  differential tests compare against. No GPU.
- **Binary documents (D01).** [JSONB](sql-json.md#jsonb) columns keep
  documents in a versioned, canonical binary form (`src/jsonb.c`),
  printed, compared and ordered as PostgreSQL's jsonb, through every
  storage path, client and protocol, and PostgreSQL's operators (`->`,
  `->>`, `#>`, `@>`, `?`, `||`, `-`, `#-`) and `jsonb_*` functions read
  the binary form in place, with its set-returning functions
  (`jsonb_each`, `jsonb_array_elements`, `jsonb_object_keys`) and
  aggregates (`jsonb_agg`, `jsonb_object_agg`).
- **An index for JSONB (D02).** An index on a JSONB column answers `@>`,
  `?`, `?|` and `?&` from an inverted index of its documents, kept as rows
  change.
- **jsonpath.** PostgreSQL 16's language (`src/jsonpath.c`): `@?`, `@@`,
  `jsonb_path_exists`, `_match`, `_query_first` and `_query_array`, and
  `CAST(text AS jsonpath)`, agreeing with PostgreSQL 16 to the item, the
  order and the error (853 paths over 29 documents in
  `tests/jsonpath_postgres16.txt`), with exact arithmetic at any size and
  PostgreSQL's `.keyvalue()` ids. The JSONB index answers `@?` and `@@`
  from the clauses of terms a path's true answers need. `.datetime()`
  remains.

## Not planned

These come from a wider task list and are left out on purpose:

- **Sharding, range moves and distributed joins (C03 to C07).** Years
  of work. Automatic failover exists, on one host so far; take this up
  for a named operational need and workload, once failover has evidence
  across hosts (partitions, sustained lag, quorum, recovery time).
- **Array tiles, sparse tensors and numerical kernels (N01, N02).** SQL
  arrays and vectors cover the database side, and Arrow export hands
  data to numerical libraries.
- **Disaggregated storage (X03).** A design for cloud services; dsadb is
  embedded first.
- **Proofs attached to individual results (U08).** Ledger tables cover
  tamper evidence; receipts for each returned row remain research.
- **A shared operator contract (U02 to U04).** Its row input providers
  (R14) measured no gain on a million rows. Revisit when a feature needs
  the interface.
- **An approval workflow for tasks.** [How a feature is accepted](#how-a-feature-is-accepted)
  already asks for evidence.

## Both sides of every trade-off

| Trade-off | Systems on each side | Switch | Default |
| --- | --- | --- | --- |
| Embedded or isolated server | SQLite / PostgreSQL | the library, or `dsadb --serve` (PostgreSQL's protocol) | embedded |
| One handle or many threads, embedded | SQLite's one writer / a server's backends | `db_pool_open`, Python's `Connection.pool` (copies the threads' statements run on) | one handle |
| Row or column storage | PostgreSQL, InnoDB / DuckDB, ClickHouse | column mirrors, `SET columnar_scans` | mirrors on |
| Durable or fast commits | `synchronous_commit` in PostgreSQL, `synchronous` in SQLite | `SET synchronous_commit`, `wal_writer_delay` | durable |
| Locks or optimism | PostgreSQL, InnoDB / optimistic engines | `SET concurrency_control = pessimistic / optimistic / adaptive`, `deadlock_policy` | pessimistic |
| Isolation | every engine | READ COMMITTED, REPEATABLE READ and SERIALIZABLE beside other sessions; `serializable_isolation = exclusive` holds the database instead | READ COMMITTED |
| Resident or paged data | in-memory engines / buffer pools | `buffer_pool_size`, `buffer_replacement`, `row_eviction_threshold` | resident |
| Written or cost-based join order | rule-based / System R search | `SET join_collapse_limit` (1: as written) | cost-based |
| One thread or parallel scans | SQLite / PostgreSQL, DuckDB | `max_parallel_workers_per_gather`, `min_parallel_rows` | 2 workers past 100,000 rows |
| Hash maps and ordered structures | each engine's one choice | `join_map`, `group_map`, `distinct_map`, `unique_map`, `index_map`, `index_order` | swiss, auto |
| Checkpoint frequency | SQLite / PostgreSQL | `SET checkpoint_pages`, `compact_ratio` | 1,024 pages |
| Plain or compressed pages | most / InnoDB, ClickHouse | `--page-compression lz4`, `page_compression` when a live store is made ([compressed pages](storage.md#compressed-pages)) | plain |
| Plain or encrypted files | most / SQLCipher, TDE | a key when a live store is made ([encrypted stores](storage.md#encrypted-stores): `--key-file`, `encryption_key`, `key=`) | plain |
| B+ tree or LSM tables | InnoDB, PostgreSQL / RocksDB, Cassandra, MyRocks | `paged_runs`, `paged_run_rows`, `paged_run_limit`, `paged_flush_background` ([durable runs](paged-writer.md#durable-runs)) | runs on, flushed in the background, a base B+ tree |
| Exact or approximate vectors | exact scans / HNSW, IVFFlat | [HNSW indexes](sql.md#hnsw-indexes) (`vector_index_scans`, `hnsw_ef_search`, `hnsw_m`, `hnsw_ef_construction`), opt-in [native cosine candidates](vector-ann.md); `USING ivfflat` gets the same graph | approximate with an HNSW index, exact without |
| Plain or tamper-evident tables | most / SQL Server's ledger tables | `WITH (ledger = on)`: [ledger tables](sql.md#ledger-tables), append-only | plain |

## How a feature is accepted

Require an independent oracle or a differential test, error-path tests
where applicable, and faults on mutable storage paths. Use the core
gate for a repeatable smoke pass, and the broader suites, sanitizers,
mode-specific regressions and comparable benchmarks for release claims.
Mark anything not run as unverified. A new performance switch stays
opt-in until it wins its benchmark without a regression elsewhere.
