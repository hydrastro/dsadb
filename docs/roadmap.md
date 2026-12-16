# Roadmap

Where established engines make opposite choices (row or column storage,
embedded or client/server, durable or fast commits, locking or optimistic
transactions), dsadb aims to offer both and let you choose per database,
table, session or build: a runtime setting (`SET name = value`, a table
option, a server flag) or a compile flag (`-DDSADB_...`). Defaults keep
the current behavior, so programs do not change when a switch arrives.

## Still open

- **Keys on disk.** Each row keeps its slot and primary key in memory
  (about 40 bytes, more with text UNIQUE keys) even when the buffer pool
  has evicted it, and opening a store reads every row once. Persistent
  B+ trees for keys and indexes (dsa's `paged_btree` and `bplus_tree`)
  and an open that reads pages on demand would lift both.
- **Transactions larger than memory.** Rows that the open transaction
  changed stay in memory until it ends.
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
- **Hybrid planning.** Calibrate source costs and memory use, add more
  cross-engine reference workloads and measure larger write-heavy runs.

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
