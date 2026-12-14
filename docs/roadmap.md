# Roadmap: closing every gap

Version 1.1 led the established engines on latency for a database that
fits in memory and is used by one process. Measured against the textbook
DBMS architecture (query manager, access methods, buffer manager,
reliability, transactions and concurrency control), it lacks the parts
that let PostgreSQL, InnoDB, SQLite or DuckDB handle more data, more
writers, more processes and analytical scans. This document lists every
gap and the order of work.

## Principle: both sides of every trade-off

Where established systems make opposite choices (row or column storage,
embedded or client/server, durable or fast commits), DSA DB offers both
and lets the user choose per database, table, session or build: a runtime
setting (`SET name = value`, a table option, a server flag) or a compile
flag (`-DDSADB_...`). Defaults keep the current behavior, so existing
programs do not change.

| Trade-off | Systems on each side | Switch | Default | Phase |
| --- | --- | --- | --- | --- |
| Embedded or isolated server | SQLite / PostgreSQL | `dsadb --serve` (PostgreSQL wire protocol, 1.2) or the library | embedded | 1 |
| Row or column storage | PostgreSQL, InnoDB / DuckDB, ClickHouse | column mirrors with `SET columnar_scans` (1.4); `CREATE TABLE ... WITH (columnar)` | mirrors on | 3 |
| Durable or fast commit | `synchronous_commit` in PostgreSQL, `synchronous` in SQLite | `SET synchronous_commit = on/off`, `wal_writer_delay` (1.2) | on | 1 |
| Many clients, one writer | VoltDB / PostgreSQL, InnoDB | server: group commit (1.2); READ COMMITTED blocks side by side with row locks (1.5); REPEATABLE READ on snapshots (1.11); SERIALIZABLE by serializable snapshot isolation, or holding the database with `serializable_isolation = exclusive` (1.12) | READ COMMITTED | 1, 2 |
| Checkpoints inline or spread out | SQLite / PostgreSQL | `SET checkpoint_pages` (1.2); `SET checkpoint_mode = inline/incremental` | inline | 1, 3 |
| Resident or paged data | in-memory engines / buffer pools | `buffer_pool_size` (0 keeps every row resident) | resident | 3 |
| Rule-based or cost-based joins | written order / System R search | `SET join_reorder = on/off` | off until proven | 2 |
| One thread or parallel scans | SQLite / PostgreSQL, DuckDB | `-DDSADB_THREADS`, `SET parallel_workers` | one | 3 |
| Plain or compressed pages | most / InnoDB, ClickHouse | `SET page_compression = none/lz4` | none | 4 |
| Plain or encrypted files | most / SQLCipher, TDE | `-DDSADB_CRYPTO` and a key | plain | 4 |

## Gaps by component

### Query manager

- Statistics: `ANALYZE` collects row counts, null fractions, distinct
  counts (DSA's `hyperloglog`), most common values (`count_min_sketch`)
  and equi-depth histograms.
- A cost model and join reordering: exhaustive search over inner joins up
  to about ten relations, greedy above; outer joins and LATERAL keep their
  constraints.
- Merge join, and correlated subqueries rewritten into joins.
- Vectorized execution over column batches (with the columnar mirror) and
  parallel scans and aggregates (phase 3).

### Access methods (primary and secondary structures)

- On-disk B+ trees (DSA's `paged_btree`, `bplus_tree`) as clustered
  primary structures and as secondary indexes; ordered access on more than
  an index's first column; index-only scans.
- Dynamic hashing on disk (`extendible_hash`, `linear_hash_map`), bitmap
  indexes (`roaring`), spatial indexes (`rtree`), block min/max maps for
  columnar data.

### Buffer manager

- A buffer pool over DSA's `pager` with a replacement policy
  (`replacement`, `sieve_cache`): fix/unfix, dirty pages, a database larger
  than memory (done in 1.17: rows evicted to a heap file the pool caches),
  and an open that reads pages on demand instead of rebuilding every row
  (left: the store opens under the memory limit, but it still reads every
  row once).

### Reliability manager

- Checkpoints that do not stall a commit; restart time bounded by the log
  since the last checkpoint.
- Point-in-time recovery (done in 1.14: archived records replayed to a
  time or a serial); incremental backups (done in 1.15: a base backup
  refreshed in place with the pages written since); encryption and
  compression of pages.

### Transactions and concurrency control

- Today: one exclusive lock on the database, the degenerate strict 2PL;
  every schedule is serial.
- Server mode: transactions of many clients run whole, in turn; commits
  that arrive together share one sync (group commit).
- Snapshot readers (multiversion rows): reads beside the writer. With one
  writer, snapshot isolation's anomalies (write skew, the read-only
  anomaly) cannot occur, so the schedules stay serializable without lock
  tables or deadlock detection.
- Optimistic validation for interactive transactions that overlap, if
  measurements show the need. A lock manager with deadlock detection
  (wait-for graph; Obermarck's algorithm across sites) only if
  multi-writer locking is ever added.

### Distribution and operation

- A server speaking the PostgreSQL protocol, so psql, psycopg, JDBC and
  other drivers connect unchanged; authentication and TLS.
- Replication by streaming the log to read-only replicas, then failover
  (done in 1.14: hot standbys, synchronous standbys, cascading, promotion,
  replicas following the promoted one's history, libpq's
  target_session_attrs).
- Two-phase commit (`PREPARE TRANSACTION`; done in 1.16, surviving
  restarts), a change stream (done in 1.14), LISTEN and NOTIFY (done),
  logical replication (done in 1.16: publications and subscriptions
  between servers).
- Rewinding an old primary to rejoin as a replica (done in 1.15).
- Statistics views: per table (scans, rows read and written) and per
  statement (calls, time, rows); done in 1.15 for databases, tables,
  indexes, the WAL and checkpoints, with PostgreSQL's predefined roles.

## Phases

| Phase | Release | Work |
| --- | --- | --- |
| 1 | 1.2 | Settings registry and `synchronous_commit`; server mode with the PostgreSQL protocol, sessions and group commit; small commits sharing pages (done) |
| 2 | 1.3 | Concurrent transactions in the server (snapshot readers beside the writer, then validated overlapping writers); `pg_catalog` views for drivers and psql's `\d`; statistics, cost-based join order, merge join |
| 3 | 1.4 | Buffer pool and on-disk B+ trees (data larger than memory, an open that reads on demand); incremental checkpoints; columnar mirror with vectorized scans; parallel scans |
| 4 | 1.5 | Replication; point-in-time recovery and incremental backup; compression; encryption; two-phase commit; change stream; authentication and TLS |

## Progress

1.2 delivered phase 1 but the columnar mirror, which moved to phase 3:
pgbench showed the server's one loss to PostgreSQL is TPC-B with several
clients (2,176 against 3,105 transactions per second at four), where a
transaction block holds the database through its client's round trips.
Concurrent transactions therefore come first in phase 2.

- `SET`/`SET LOCAL`/`RESET`/`SHOW`, `current_setting`, `set_config`,
  `db_set_setting`, `--set`; `synchronous_commit`, `wal_writer_delay` and
  `checkpoint_pages`, with checkpoints the engine runs after its commits.
- `dsadb --serve`: simple and extended queries, text and binary values,
  COPY, failed blocks, sessions (`db_session_*`), group commit
  (`db_set_group_commit`, `db_sync`), the idle-in-transaction timeout.
- Parameters typed by their use (`db_parameter_type`, `db_bind_untyped`)
  and results typed before running (`db_describe`).
- Commits continue the store's last page (format 2 of live pages); CRC-32
  eight bytes a step.

1.3 began phase 2 with what drivers and tools ask for: PostgreSQL's
regular expression operators, a first `pg_catalog` (`pg_settings`,
`pg_cursors`, `pg_database`, `pg_namespace`, `pg_tables`, `pg_views`),
per-table statistics (`pg_stat_user_tables`), PostgreSQL's reports in
`SHOW`, `statement_timeout`, and in the server LISTEN/NOTIFY and
server-side cursors. Still open in phase 2: concurrent transactions,
`pg_class`/`pg_attribute`/`pg_type` with the `::regclass` and
`OPERATOR(...)` syntax psql's `\d` uses, per-statement statistics, and
statistics with join order.

1.4 brought phase 3's column mirror forward: arrays of a table's INTEGER
columns, built by the first aggregate query that reads them and kept
until a write, answer COUNT, SUM, MIN, MAX and AVG with a WHERE of ANDed
comparisons and GROUP BY one column, a column at a time
(`columnar_scans`). Small writes keep their cost: a write marks the
arrays stale, the next query rebuilds what it reads in one pass, and a
table whose writes come between every two queries goes back to rows. The
arrays are a cache the memory limit reclaims. Next in phase 3 for them:
DOUBLE and DECIMAL columns, OR and IN lists, joins probing a mirrored
table, and a mirror kept current by the writes themselves instead of
rebuilt. The benchmark now draws its keys at random.

1.5 closed phase 2's largest gap, the one benchmark the server lost:
transactions of different sessions now run side by side. Rather than
row versions everywhere (the design below), a transaction parks while
another session runs: its changes leave the tables and wait in its
session, so readers see committed rows (READ COMMITTED), and the slots
it updated or deleted and the keys of the rows it wrote stay locked
until it ends; a statement that touches them is undone and waits, and
the server runs it again (deadlocks: 40P01). The live store logs the
slots of transactions still open as holes. pgbench's TPC-B with four
clients went from 2,658 to 4,338 transactions per second, against
PostgreSQL's 3,338. Left in phase 2: REPEATABLE READ and SERIALIZABLE
side by side (snapshots, then SSI's read sets; today they hold the
database), foreign-key tables in parked transactions (key-share locks
on parents), and the parked transaction's size limit (1,024 rows).
Next in phase 3: more than one core (PostgreSQL's processes lead
pgbench's select-only and simple-update runs with four clients on two
cores).

1.6 took most of what was left between the server and PostgreSQL's
pgbench numbers out of the simple protocol: a simple query is prepared
once per shape (its literals bound as parameters), so select-only with
four clients went from 58,897 to 87,490 transactions per second (89,320
for PostgreSQL), and from 75,854 to 121,213 with sixteen (70,816). A live
store now compacts itself once its log outgrows its rows (`compact_ratio`),
so a long-running server's file and its next open stay in proportion to
its data. Next: SCRAM-SHA-256 authentication with roles applied to the
connections that log in, then psql's `\d` and per-statement statistics
(pg_stat_statements); and serving connections on more than one core, the
two cells pgbench still finds within 3% at four clients.

1.7 made the server one a team can put on a network: SCRAM-SHA-256
passwords as PostgreSQL's default authentication, roles that log in and
keep their privileges, PostgreSQL's verifiers carried over by dumps; psql's
`\d` commands over a pg_catalog built from the engine's own catalog; and
pg_stat_statements, fed by the shape cache. Next: TLS (behind a build
flag, with OpenSSL), more cores for the server, and REPEATABLE READ and
SERIALIZABLE side by side.

1.8 opened the engine's structures to choice: every hash map is one of
DSA's seven (Swiss, Robin Hood, cuckoo, open addressing, coalesced,
linear and extendible hashing) with its parameters, per role (joins,
GROUP BY, DISTINCT, UNIQUE keys, indexes), and every index keeps its
values in order in a sorted array or one of six order-statistic trees,
chosen per index (`CREATE INDEX ... WITH (map = ..., order = ...)`,
`ALTER INDEX`) or by setting. Measuring them found the sorted array a
hundred times slower than a tree when writes come between range reads,
so the default became `auto`, which turns the array into an (a,b)-tree
when that happens. Next among DSA's structures: a sort chosen by setting
(its stable sorts), filters on hash joins' probe side (Bloom, cuckoo, xor
and quotient filters), tries and adaptive radix trees for text keys, and
approximate COUNT(DISTINCT) with HyperLogLog.

1.9 made the scheduler a choice: pessimistic (strict two-phase locking of
writes, as before), optimistic (first committer wins, validated forward
at commit) or adaptive (locks on hot rows only, their heat a count-min
sketch), and deadlocks detected, avoided (no_wait) or prevented by age
(wait-die, wound-wait). What is left of the course's schedulers is
multiversion reads: REPEATABLE READ and SERIALIZABLE still keep the whole
database. Next: snapshots for them (older versions kept for the
transactions that still see them, first committer wins on writes, and
serializable snapshot isolation's checks for SERIALIZABLE), statistics
and cost-based join ordering for the query manager, and a buffer manager
for databases larger than memory.

1.10 gave the query manager statistics (ANALYZE, pg_stats, the planner's
own analysis of changed tables) and a cost-based join order (Selinger's
dynamic program over left-deep orders), the server TLS and per-connection
temporary tables, and DISTINCT radix sorts of 64-bit keys. Left in the
query manager: estimates for derived tables, outer joins and LIMIT in the
join order, merge joins, and parallel or vectorized execution.

1.11 ran REPEATABLE READ beside the other sessions: snapshot isolation by
a history of committed journals, taken out of the tables while a snapshot
older than them runs (undo-based time travel over the in-memory rows).
Left in concurrency control: SERIALIZABLE beside the others (serializable
snapshot isolation's read-write dependency checks over these snapshots),
and foreign keys checked against the latest rows rather than refused.

1.12 ran SERIALIZABLE beside the other sessions: serializable snapshot
isolation over 1.11's snapshots, reads holding keys (primary, unique,
index, IN-list and join-probe keys) or tables, writes holding each row's
keys, and COMMIT failing the pivot of a dangerous structure (an edge in,
an edge out to a transaction that committed first), PostgreSQL's rule.
With it every level of the course's schedulers runs beside the others:
strict two-phase locking, optimistic validation, adaptive locking,
snapshot isolation and serializable snapshot isolation, the last two
next to an exclusive way kept as a setting. The access methods gained
bitmap OR scans (a disjunction read from several indexes into a roaring
bitmap). Left: foreign keys checked against the latest rows rather than
refused under snapshots, range holds finer than a table for range reads,
read-only transactions that skip the watch once safe (PostgreSQL's safe
snapshots), the buffer manager for databases larger than memory, and
more than one core.

1.13 locked rows and keys as PostgreSQL's applications lock them:
`SELECT ... FOR UPDATE` and its three weaker modes with NOWAIT and SKIP
LOCKED (row marks held in a map by owner, mode and row, registered when a
transaction parks), and advisory locks with savepoint-aware release. With
these the concurrency-control box has every lock a PostgreSQL program
asks for. The server gained the operations a production deployment
needs: `pg_stat_activity`, cancellation (CancelRequest checked inside
running statements through the progress handler, and lock waits
cancelled), `pg_cancel_backend`, `pg_terminate_backend`, and statement
logs in PostgreSQL's line format. Time zones gained the IANA database
(TZif with POSIX footers, PostgreSQL's gap and overlap rule) and a switch
to PostgreSQL's AT TIME ZONE meaning. Left: foreign keys checked against
the latest rows under snapshots, range holds finer than a table, the
buffer manager for databases larger than memory, more than one core,
replication and point-in-time recovery, and pg_dump's catalog queries.

1.14 delivered replication and point-in-time recovery on a change stream:
each commit of a live store is a numbered record (the serial carried by
compaction images, so copies count alike), archived per history and
streamed over the PostgreSQL protocol to hot standbys. Synchronous
standbys (FIRST, ANY, the levels of `synchronous_commit`), cascading,
delayed and paused replicas, promotion with a new identity, both
replication timeouts and `ALTER SYSTEM` for the server's settings came
with it, and replicas follow a promoted peer's history (identities
remember their ancestors and fork serials). The capture costs nothing
measurable under pgbench (TPC-B 0.99x, select-only 1.01x of 1.13). Left: a standby keeps no log of its own (its
`on` waits for the applying), rewinding an old primary to rejoin as a
replica, incremental backups,
foreign keys checked against the latest rows under snapshots, range
holds finer than a table, the buffer manager, more than one core, and
pg_dump's catalog queries.

1.15 delivered monitoring and the two operations a failover leaves
behind. PostgreSQL 16's statistics views (`pg_stat_database`,
`pg_stat_user_tables` with all its columns, the index, I/O, WAL and
checkpoint views) are backed by counters the engine keeps, and the
fourteen predefined roles make `pg_monitor`, `pg_read_all_data` and
`pg_write_all_data` work as they do there, so postgres_exporter's
default queries run unchanged. `--rewind-from` cuts an old primary back
to the fork in place, since the store is its own log, and
`--incremental` refreshes a base backup with only the pages written
since, guarded by store instance names that every rewrite renews. Left:
two-phase commit that survives a restart, a standby's own log, the
buffer manager, more than one core, and pg_dump's catalog queries.

1.16 closed three of the four gaps left. Two-phase commit keeps a
prepared transaction's commit as a segment in its own synced file, holds
its tables, and commits with a marker record that tells a restarting
store which files are done. Parallel scans give a large table's WHERE to
worker threads, which mark rows the scan then reads in order, so results
do not change. Logical replication writes each commit's row changes in
logical form while a publication exists, filters them per publication in
the walsender, and applies them on a subscriber by key, one transaction
per commit with its progress. The fourth, data larger than memory, is
still open: every write path, index and constraint assumes resident
rows. The paged reader already reads stores larger than memory, but only
read-only, so a buffer pool with writable pages (DSA's pager and
paged_btree) means a storage layer underneath the executor, not a
feature beside it.

1.17 closed the last of the four: data larger than memory. Rather than
a storage layer of pages under the executor, rows leave memory as a
whole (anti-caching, as H-Store does it): an evicted row's slot keeps a
handle, its keys stay in their maps, and the row itself waits in a heap
file that DSA's pager caches, under a replacement policy of DSA's. The
executor reads evicted rows in place, decoded for one row as a paged
table's are, or brings them back; rows that journals and snapshots name
stay. A torture mode that evicts every row at every statement ran the
whole suite through those paths. Left: each row keeps its slot and keys
in memory (about 40 bytes, more with string UNIQUE keys), a
transaction's own changes must fit, and opening a store reads every row
once; persistent B+ trees for the keys and an open that reads on demand
would lift those. Also left: page compression and encryption, a
standby's own log, the server on more than one core, and pg_dump's
catalog queries.

## Design: concurrent transactions

pgbench's TPC-B measures the gap: with four clients PostgreSQL ran 3,105
transactions per second and the server 2,176, as each transaction block
holds the database through its client's round trips. Why the obvious
shortcuts fail, and what will work:

- Table locks (strict 2PL at table granularity) would let disjoint
  transactions overlap, but TPC-B writes the same four tables in every
  transaction: nothing would overlap.
- Snapshot readers over in-place rows (undo images as an overlay) break
  on indexes: an updated key is already in the index, its old key gone.
- Row versions are the way. Each row slot gets the transaction that
  created it and the one that replaced or deleted it; a snapshot sees a
  version created by a transaction committed before it and not yet
  replaced by one; an update appends a version; indexes keep entries for
  every version until VACUUM removes the dead ones. Writers of the same
  row: the first to commit wins and the other gets 40001 (snapshot
  isolation with first-committer-wins, the course's "TS multi under SI"),
  or waits on a row lock, with a wait-for graph to find deadlocks (40P01).
- The log must stop naming row slots by position: two open transactions
  append slots in interleaved order, and a commit's inserts are no
  longer a contiguous run at the table's end. Commits will name rows by
  their row ids, and replay will place them.
- Serializable on top: SI's anomalies (write skew) need read-set
  tracking (SSI) or the server's serial mode, which stays available as a
  setting (`SET concurrency = serial | snapshot`).

## Acceptance gates

Every feature ships with differential tests against an engine without it
(or a reference database), the whole suite under AddressSanitizer and
UndefinedBehaviorSanitizer, fault injection where it touches storage, and
a benchmark against the engines on the other side of its trade-off. A
switch is not the default until it wins its benchmark without a
regression elsewhere.
