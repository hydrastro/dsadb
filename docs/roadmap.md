# Roadmap

Where established engines make opposite choices (row or column storage,
embedded or client/server, durable or fast commits, locking or optimistic
transactions), dsadb aims to offer both and let you choose per database,
table, session or build: a runtime setting (`SET name = value`, a table
option, a server flag) or a compile flag (`-DDSADB_...`). Defaults keep
the current behavior, so programs do not change when a switch arrives.

## Where the roadmap stands

DSADB has a working embedded SQL engine and scoped server, graph, JSON, KV
and vector features. The short-term goal is reliable recovery and
authorization for those features, not a larger syntax checklist. A test
can be green for the current slice while the complete SQL feature is
still absent or unverified. Run [the core release gate](testing.md#core-release-gate)
against the build you intend to use. For sampling ISO capability claims,
use the separate [capability report](testing.md#capability-and-deployment-report).
Neither check provides a percentage of SQL:2023 conformance.

| Track | Current implementation and evidence | Gate before expanding |
| --- | --- | --- |
| SQL & embedded | C89 C library, SQL shell, Python module, and a sampled SQL/CLI implementation. The capability report checks specific statements and compares published metadata with executable probes. | Expand clause-by-clause checks, especially for feature IDs declared supported without an executable sample. |
| Storage & recovery | Resident/live stores with WAL, indexed snapshots, and restricted paged writers. Whole-script restore covers scoped ordinary UNIQUE indexes, foreign keys and expression/partial indexes. Paged read replay supports layout changes when no old slots need decoding. | Broaden atomic replay beyond the tested DDL, and define nonempty row-layout evolution. Test restore separately from crash recovery. |
| Property graph | `CREATE PROPERTY GRAPH` over tables, `GRAPH_TABLE` with labeled hops in either direction and quantified paths (`{m,n}`), and [GQL](gql.md)'s linear `MATCH ... RETURN` compiled to the same plans. `MATCH ANY` and `ANY SHORTEST` over integer keys run a native breadth-first search on a compressed adjacency built per query. Projections use the caller's grants and row policies. | Persistent adjacency maintained by writes, edge identity and path bags under updates, and the GQL statements beyond linear queries. No full SQL/PGQ or GQL conformance claim. |
| SQL/JSON | Bounded text-based JSON readers, shape predicates, decoded-key uniqueness and TEXT `JSON_ARRAY`/`JSON_OBJECT`. An explicit TEXT `FORMAT JSON` value validates and embeds one document; `JSON_SERIALIZE` returns the validated token as TEXT or BLOB. | Broader paths, binary input and native JSON remain separate; full SQL/JSON feature families are not claimed. |
| KV | Ordered integer maps, expiry and atomic multi-map writes sharing a UTC cutoff; same data and constraints as SQL. | Additional value types, durable deadline indexes and network batching. |
| Vector | Exact SQL metrics, plus opt-in native C/Python cosine candidate search with a contiguous exact traversal and bounded Python search batches. | Workload-specific recall and latency evidence, plus a separate persistence/security design. The temporary projection is not a persistent ANN index. |
| Server | Same-host TCP concurrent commit-prefix, promotion and rewind regression. A separate direct psycopg benchmark measures 1, 2 and 4 same-host clients. | Cross-host failure, TLS and client coverage, replay throughput and fencing are separate evidence. |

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
[Live views](live-views.md) implement the storage part of S11. Multiple
paged readers pin committed snapshots across paged-writer commits.
The optional `paged_wal_pages` setting bounds new WAL growth during
long reads. A reader still delays recycling for the entire log.

The first part of S04 adds opt-in [secondary equality](paged-secondary.md)
to integer indexes. Live readers merge sparse edits in slot order.
The paged writer supports single-column integer keys with set-wise
UNIQUE checks, shared validation scans, atomic key swaps and rollback.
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
and bounded, ordered reclamation. Persistent deadline indexes, more value
types and network pipelining remain open.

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
search natively. Persistent graph indexes and full SQL/PGQ remain open.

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
  zero, off, by default. [Vector metrics](sql.md#vectors) remain
  exact; the checked benchmark in [bench/README](../bench/README.md) does
  not measure approximate indexing.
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
  `cqlsh` are checked against it. TTLs, and `SELECT JSON` and
  `INSERT JSON`, remain open.
- [MDX](mdx.md) answers queries of cubes declared over star schemas
  (`CREATE CUBE`): calculated members with solve orders, named sets,
  slicers, `NON EMPTY` (pruned by one query of the facts for large
  crossjoins), and over a hundred functions, evaluated in passes whose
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
settings are workload choices, not defaults. Persistent approximate
indexes need their own transaction, recovery and policy contract.

## Still open

- **Incremental index maintenance.** Move changed slot and primary key metadata
  onto pages. Publish new trees alongside pinned generations, reclaim
  old trees safely and bound replay memory when the tail grows. Persist
  secondary changes, reduce UNIQUE validation cost and add ranges and composite keys.
- **Transactions larger than memory.** S05 spills private paged-writer
  payloads and groups undo metadata. Extend the bound to individual
  statements, distinct changed slots, prepared state and resident sessions.
- **Compressed and encrypted pages**, as a layer under the page store.
- **A standby's own log**, so a synchronous standby can acknowledge a
  commit once it holds the record rather than once it has applied it.
- **The server on more than one core.** One thread serves every
  connection today; it is fast for a single core, but it is one core.
- **pg_dump.** The server answers psql, the drivers and the monitoring
  tools, but not yet every catalog query pg_dump sends. `dsadb --dump`
  writes a database as SQL in the meantime.
- **Finer foreign-key concurrency.** A parent replaced in a different
  slot or an intermediate matching child version can still require a
  retry. Measure contention before narrowing transaction guards further.
- **Faster cubes.** MDX's cells are read by SQL's joins and groupings:
  column mirrors that hold decimals and join a fact to its dimensions
  would answer them at the speed of the mirrors' single-table aggregates.
  Subselects, session `CREATE MEMBER`, and level types for `Qtd` and
  `Mtd` remain open.
- **More of the same kernel.** Protocol compression for Cassandra's drivers.
- **Hybrid planning.** Use the [selectivity benchmark](hybrid-search.md#measuring-selectivity)
  to calibrate the point trial under skewed text frequencies, mixed reads
  and writes and concurrent clients. Extend the SQLite
  window comparisons to native text and geometry operators in other engines.
  Measure the crossover between retaining changed points and rebuilding
  the tree before considering any change to the default.

## Both sides of every trade-off

| Trade-off | Systems on each side | Switch | Default |
| --- | --- | --- | --- |
| Embedded or isolated server | SQLite / PostgreSQL | the library, or `dsadb --serve` (PostgreSQL's protocol) | embedded |
| Row or column storage | PostgreSQL, InnoDB / DuckDB, ClickHouse | column mirrors, `SET columnar_scans` | mirrors on |
| Durable or fast commits | `synchronous_commit` in PostgreSQL, `synchronous` in SQLite | `SET synchronous_commit`, `wal_writer_delay` | durable |
| Locks or optimism | PostgreSQL, InnoDB / optimistic engines | `SET concurrency_control = pessimistic / optimistic / adaptive`, `deadlock_policy` | pessimistic |
| Isolation | every engine | READ COMMITTED, REPEATABLE READ and SERIALIZABLE beside other sessions; `serializable_isolation = exclusive` holds the database instead | READ COMMITTED |
| Resident or paged data | in-memory engines / buffer pools | `buffer_pool_size`, `buffer_replacement`, `row_eviction_threshold` | resident |
| Written or cost-based join order | rule-based / System R search | `SET join_collapse_limit` (1: as written) | cost-based |
| One thread or parallel scans | SQLite / PostgreSQL, DuckDB | `max_parallel_workers_per_gather`, `min_parallel_rows` | 2 workers past 100,000 rows |
| Hash maps and ordered structures | each engine's one choice | `join_map`, `group_map`, `distinct_map`, `unique_map`, `index_map`, `index_order` | swiss, auto |
| Checkpoint frequency | SQLite / PostgreSQL | `SET checkpoint_pages`, `compact_ratio` | 1,024 pages |
| Plain or compressed pages | most / InnoDB, ClickHouse | planned | plain |
| Plain or encrypted files | most / SQLCipher, TDE | planned | plain |

## How a feature is accepted

Require an independent oracle or a differential test, error-path tests
where applicable, and faults on mutable storage paths. Use the core
gate for a repeatable smoke pass, and the broader suites, sanitizers,
mode-specific regressions and comparable benchmarks for release claims.
Mark anything not run as unverified. A new performance switch stays
opt-in until it wins its benchmark without a regression elsewhere.
