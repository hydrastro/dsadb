# Roadmap

Where established engines make opposite choices (row or column storage,
embedded or client/server, durable or fast commits, locking or optimistic
transactions), dsadb aims to offer both and let you choose per database,
table, session or build: a runtime setting (`SET name = value`, a table
option, a server flag) or a compile flag (`-DDSADB_...`). Defaults keep
the current behavior, so programs do not change when a switch arrives.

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
Persistent graph indexes, graph catalog binding and SQL/PGQ remain open.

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

Every feature ships with differential tests against an engine without it
(or a reference database), the whole suite under AddressSanitizer and
UndefinedBehaviorSanitizer, fault injection where it touches storage, and
a benchmark against the engines on the other side of its trade-off. A
switch is not the default until it wins its benchmark without a
regression elsewhere.
