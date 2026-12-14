# DSA DB 1.17.0

An embedded relational database in strict C89, built on
[hydrastro/dsa](https://github.com/hydrastro/dsa): one library that keeps
a database in memory or durably in a live directory (write-ahead log,
pages, checkpoints), with snapshots, SQL dumps, a command-line tool and a
Python module. It speaks most of SQL:2023's relational language (see
[SQL supported now](#sql-supported-now)) and much of PostgreSQL's and
MySQL's dialects, whose dumps load as they are written.

```sh
make -j4 && make python                      # or: nix build
./build/dsadb -e "CREATE TABLE t(id INTEGER PRIMARY KEY, name TEXT);
                  INSERT INTO t VALUES (1, 'ann'); SELECT * FROM t"
./build/dsadb --database shopdb < shop.sql   # a live directory, from a dump
```

```python
import dsadb                                 # build/python, or nix build .#dsadb-python
db = dsadb.connect()                         # in memory; live="dir" for a durable one
db.execute("CREATE TABLE t(id INTEGER PRIMARY KEY, price DOUBLE PRECISION)")
db.execute("INSERT INTO t VALUES (?, ?)", (1, 9.5))
print(db.execute("SELECT * FROM t WHERE price < ?", (10,)))
```

From C, see [Embed it](#embed-it). The sections that follow describe the
features, newest first; [Build on NixOS](#build-on-nixos), [Build with
Make](#build-with-make), [SQL supported now](#sql-supported-now), [Embed
it](#embed-it) and [Tests and measurements](#tests-and-measurements) close
the document. [CHANGELOG.md](CHANGELOG.md) has every release.

## Performance

`bench/complete.py --rows 10000` (92 cases: 78 reads, 7 writes, durable
commits and the native C harness) runs DSADB in memory and as a live
directory against SQLite in memory and in WAL mode (synchronous=FULL),
PostgreSQL 16 and MariaDB 10.11 on a local socket, all through Python,
every operation with keys drawn at random. DSADB was faster in all 264
comparisons, and every result agreed across the engines; the geometric
means of the median-latency ratios (1.4.0):

| DSADB against | reads (78 cases) | writes | durable commits | native C |
| --- | --- | --- | --- | --- |
| SQLite | 4.9x | 1.75x | 2.25x | 8.3x |
| PostgreSQL | 14.7x | 88x | 8.2x | |
| MariaDB | 24.6x | 66x | 3.2x | |

The reads include eight text searches, each engine with its own index
(GIN, FTS5, FULLTEXT); the closest case is a phrase search (702 µs
against SQLite's 822). A durable one-row commit took 61 µs (SQLite in
WAL mode 107, PostgreSQL 129, MariaDB 123) and a 100-row transaction 143
µs (411, 4,472, 732). Ratios move with the machine from run to run, and
durable commits, which wait for fsync, move most (over the last seven
releases the one-row commit took 48 to 88 µs against SQLite's 101 to
170). The write ratios against the servers are lower than 1.3's (88x
against PostgreSQL, 192x before) because writes now touch random rows
rather than the same few. Over the server, against PostgreSQL
with pgbench, see [A server](#a-server-postgresqls-protocol-dsadb---serve).
The four-engine scaling benchmark measures throughput and p95 latency by
worker count:

```sh
nix run .#benchmark-scaling -- --rows 1000 --operations 100 --workers 1 2 --repeat 2 --workloads point range hot_update rollback mixed
```

It starts private PostgreSQL and MariaDB servers and prints the path to
an HTML report. DSADB uses a live database for single-worker writes and a
shared snapshot for parallel reads. For remote hosts, see the [network
benchmark guide](bench/network/README.md).

## Features

### Buffer pool: data larger than memory

```sh
dsadb --database /srv/main --serve --memory-limit 8GB --buffer-pool 2GB   # rows past memory leave for the pool
```

```sql
SHOW buffer_pool_size;                              -- 2GB (shared_buffers answers too)
SET buffer_replacement = 'sieve';                   -- lru, fifo, clock (default) or sieve
SET row_eviction_threshold = 85;                    -- percent of memory_limit that starts eviction
SELECT evicted_rows, hits, reads, writes, rows_restored FROM dsadb_buffer_pool;
SELECT relname, heap_blks_read, heap_blks_hit FROM pg_statio_user_tables;
```

With a buffer pool (`--buffer-pool`, `buffer_pool_size` in `db_config_t`,
`buffer_pool=` in Python), a database is no longer bound by its
`memory_limit`. When memory passes `row_eviction_threshold` percent of the
limit (80) at a safe point, rows leave for a heap file until memory is
back under `row_eviction_target` (60). The heap file holds them on
slotted pages that DSA's pager caches: the pool is its frames, with pin
counts, dirty pages written back when a frame is reused, and the
replacement policy `buffer_replacement` chooses (DSA's LRU, FIFO, CLOCK or
SIEVE). The file is a cache beside the store (or in `--temp-dir`),
unlinked from the start: the store stays the database.

- An evicted row's slot keeps a handle; its keys stay in the primary-key
  map, the UNIQUE maps and the indexes, so lookups find it as before. A
  lookup or a write brings it back; a scan reads it in place, decoded
  into the scan's own buffer, and it stays evicted. Rows are chosen by a
  clock per table: rows read by key or brought back are spared once, rows
  a scan passed are not.
- Safe points are the start of a top-level statement with no cursor
  open, and every 1,024 rows while a store opens, so a store larger than
  memory opens under the limit. Rows a transaction's journal names (its
  own changes, a parked transaction's, or commits a snapshot still reads)
  stay in memory: one transaction's changes must fit. Since rows leave
  only between statements, a safe point also keeps free what the largest
  recent statement added (decaying, at most half the limit), so loads in
  large batches fit.
- In C, set `buffer_pool_size` after `db_config_init`. Programs built
  against an older header keep working with this library: the header's
  macros pass the struct's size, and the plain symbols read the 1.0
  fields.
- Statements over tables that may evict are planned as a paged table's
  are: what they keep past the next row, they copy.
- Each row keeps about 40 bytes in memory (its slot and primary key),
  plus its UNIQUE keys' strings; the rest leaves.
- `DSADB_EVICT_TORTURE=1` gives every database a pool and evicts every row
  it may at every safe point; `make test-torture` runs the whole suite so.

Against SQLite on the same machine, 400,000 rows of 300 bytes (120 MB)
with DSA DB limited to 64 MB and a 16 MB pool, SQLite with a 16 MB page
cache, both durable (`bench/buffer_pool.py`): random point lookups took
3.9 µs at the median (SQLite 3.8), lookups of a hot 1% 1.0 µs (2.1) and
durable updates 54 µs (51); a full scan took 0.18 s (0.13) and the load
1.5 s (0.5), as evicted rows are written once to the heap file besides
the store. With every row resident, nothing measurable changed: the
embedded benchmark's 44 comparisons with SQLite gave no losses in one run
and one within noise in another (a primary-key join, 1.4 µs against 1.3,
which measured 0.62 against 1.25 when rerun); alternating runs of 1.16
and 1.17 differed by less than their run-to-run spread, and pgbench gave
0.97x (TPC-B) and 1.00x (select-only) of 1.16 over six paired rounds.

### Two-phase commit, parallel scans and logical replication

```sh
dsadb --database /srv/main --serve --max-prepared-transactions 64     # two-phase commit on
```

```sql
BEGIN; UPDATE accounts SET balance = balance - 30 WHERE id = 1;
PREPARE TRANSACTION 'transfer-42';            -- durable now; the session is free
COMMIT PREPARED 'transfer-42';                -- from any session of its owner, after a restart too
SELECT gid, prepared, owner FROM pg_prepared_xacts;

SET max_parallel_workers_per_gather = 4;      -- worker threads decide a large table's WHERE
SELECT count(*) FROM events WHERE payload LIKE '%timeout%';

CREATE PUBLICATION shop FOR TABLE orders, items;                     -- on one server
CREATE SUBSCRIPTION shop_copy CONNECTION 'host=main.lan user=dsadb' PUBLICATION shop;   -- on another
SELECT pubname, tablename FROM pg_publication_tables;
```

**Two-phase commit.** `PREPARE TRANSACTION 'gid'` first checks the
transaction as `COMMIT` would: deferred constraints, assertions,
serializable validation, and a REPEATABLE READ snapshot's rebase. Other
transactions that wrote its rows lose, as at a commit. It then keeps the
commit's segment in `dsadb.prepared/`, synced before the statement
returns. The transaction leaves the session, which is free for the next
one.
- Until it ends, the tables it wrote and their foreign-key neighbours
  take no other change: a write fails at once with 55P03, and VACUUM and
  compaction wait. PostgreSQL holds row locks and makes writers wait, so
  a client here retries instead.
- `COMMIT PREPARED 'gid'` applies the segment as a replica applies one.
  It appends the segment with a marker record naming the prepared file,
  syncs, and only then removes the file. A store opened after a crash in
  between finds the marker and drops the file.
- `ROLLBACK PREPARED` removes the file first.
- Prepared transactions survive restarts and are listed in
  `pg_prepared_xacts`. Only their owner or the superuser may end them
  (42501).
- It is off by default, as in PostgreSQL. `--max-prepared-transactions N`
  turns it on (`db_set_max_prepared_transactions` embedded), and SHOW
  reports the limit; SET refuses it (55P02).
- PostgreSQL's errors: a gid in use (42710), an unknown one (42704),
  inside a transaction block (25001), the limit reached (53400). A
  transaction that changed the schema, roles or privileges, used
  temporary tables, or sent NOTIFY cannot be prepared (0A000).
- psycopg's two-phase API (`tpc_begin`, `tpc_prepare`, `tpc_recover`,
  `tpc_commit`, `tpc_rollback`) works, recovery after a restart included.
- Unlike PostgreSQL, a prepared transaction reaches replicas only once
  committed, and row locks it took with FOR UPDATE end at PREPARE.

**Parallel scans.** Before a scan of a large resident table reads its
rows, worker threads decide its WHERE for every row. Each thread takes a
share of the slots, and the statement's own thread works too. The scan
then reads the marks in slot order, so rows come out, and aggregates add
up, exactly as with one thread.
- Workers run only the fast filters' pure part: comparisons, ranges, NULL
  tests, LIKE shapes, IN lists and INTEGER arithmetic over the row,
  literals and parameters. A row they cannot decide is left to the
  statement's thread. Predicates with subqueries, outer references or
  variables stay serial.
- A leading INTEGER comparison that decides the whole WHERE keeps its
  single-thread skip, which is faster.
- It covers SELECT scans, COUNT(*), the INTEGER aggregates and grouped
  aggregates; joins, UPDATE, DELETE and EXPLAIN ANALYZE scan as before.
- Settings: `max_parallel_workers_per_gather` (2, as PostgreSQL; 0 turns
  it off; never more than the processors less one) and
  `min_parallel_rows` (100,000).
- On this two-core machine, over two million rows: a `LIKE '%99%'` count
  went from 66 to 25 ms, `v + g > 99000` from 71 to 33 ms, and a filtered
  COUNT/MIN/MAX from 23 to 14 ms.

**Logical replication** between DSA DB servers, both writable.
- `CREATE PUBLICATION name [FOR TABLE a, b | FOR ALL TABLES]`, `ALTER
  PUBLICATION name ADD | DROP | SET TABLE ...` and `DROP PUBLICATION [IF
  EXISTS]`.
- `CREATE SUBSCRIPTION name CONNECTION 'conninfo' PUBLICATION pub [WITH
  (copy_data = false, enabled = false)]`, `ALTER SUBSCRIPTION name ENABLE
  | DISABLE | CONNECTION '...'` and `DROP SUBSCRIPTION [IF EXISTS]`.
- They are the owner's. Views: `pg_publication`,
  `pg_publication_tables`, `pg_subscription`.

How it works:
- While a publication exists, each commit's segment starts with its row
  changes in logical form: table, column names, and values as text, with
  UPDATE's and DELETE's rows before the change. Opening a store passes
  over that record.
- A walsender asked for `START_REPLICATION LOGICAL pub SERIAL n` sends
  each streamed or archived commit's changes to the publication's
  tables. Serial 0 starts with a copy of those tables.
- The server follows each enabled subscription over a connection and
  session of its own. It applies each record in one transaction together
  with the serial reached, so a restart resumes without applying
  anything twice.
- Rows are matched by the subscriber's primary key, when the publisher
  sends that column, else by all columns. Columns are matched by name, so
  the subscriber may order them differently or add its own, which take
  their defaults. Values are read as the subscriber's columns' types.
- An error, such as a missing table, stops the stream; it is logged and
  retried every five seconds. The subscriber stays writable throughout.

As in PostgreSQL, DDL is not replicated. Unlike it, the protocol is this
engine's own (no `pgoutput`), triggers fire on applied changes, and the
first copy goes as one record (at most 64 MiB). A subscriber that falls
behind across a publisher's restart needs the publisher's `--archive`.

Stores with prepared commits or publications carry new record kinds, so
1.15 cannot open them.

Where they are not used, the new paths cost nothing measurable. Against
1.15, pgbench with one
client over six interleaved rounds ran TPC-B at 1.05x and select-only at
1.01x, inside the rounds' spread of about 10%. The embedded benchmark
(10,000 rows, below `min_parallel_rows`) lost none of its 44 comparisons
with SQLite; a durable one-row commit took 51 µs against SQLite WAL's
107 µs.

### Monitoring, rewinding an old primary, and incremental base backups

```sh
# After a failover: the old primary, with commits its replica never got, cut back to the fork.
dsadb --database /srv/main --rewind-from "host=east.lan user=dsadb password=secret"
dsadb --database /srv/main --serve --replica-of "host=east.lan user=dsadb application_name=main"
# A base backup brought up to date in place: only the pages written since travel.
dsadb --base-backup /backups/nightly --replica-of "host=main.lan user=dsadb" --incremental
```

```sql
GRANT pg_monitor TO exporter;           -- what postgres_exporter and pgwatch log in as
SELECT xact_commit, xact_rollback, deadlocks, temp_bytes, sessions_killed FROM pg_stat_database;
SELECT relname, seq_scan, idx_scan, n_live_tup, last_autovacuum, autovacuum_count FROM pg_stat_user_tables;
SELECT indexrelname, idx_scan, last_idx_scan FROM pg_stat_user_indexes;
SELECT wal_records, wal_bytes, wal_sync, wal_sync_time FROM pg_stat_wal;
SELECT pg_database_size(current_database()), pg_postmaster_start_time(), txid_current();
SELECT name, size FROM pg_ls_waldir();
SELECT pg_stat_reset(); SELECT pg_stat_reset_shared('wal');
```

**Monitoring.** The statistics views that monitoring tools read have
PostgreSQL 16's columns, and the engine keeps the counters behind them:

- `pg_stat_database`: commits and rollbacks (statements outside a
  transaction block count as one each), rows returned, fetched,
  inserted, updated and deleted, deadlocks, replica conflicts, temporary
  files and bytes (sorts and hashes that spill), and sessions with how
  they ended (killed, fatal, abandoned in a transaction). The session,
  active and idle-in-transaction times read 0 for now.
  `pg_stat_database_conflicts` counts a replica's cancelled queries as
  snapshot conflicts.
- `pg_stat_user_tables` (and `_all_`, `_sys_`): sequential and index
  scans, with the time of the last one, rows read, live and dead rows,
  changes since the last ANALYZE and inserts since the last VACUUM,
  manual and automatic VACUUM and ANALYZE with counts and times. A
  store's own compaction counts as autovacuum, a replica's too.
- `pg_stat_user_indexes` (and `_all_`): scans per index, the primary key's
  included, and rows fetched through it. `pg_statio_*` answer with the
  same counts, as hits (there is no buffer cache yet: every block read is
  a hit).
- `pg_stat_wal` (records, bytes, writes, syncs and their time) and
  `pg_stat_bgwriter` (checkpoints, their time and pages).
- `pg_replication_slots` and `pg_stat_user_functions` exist and are empty;
  `pg_prepared_xacts` lists two-phase commit's prepared transactions
  (1.16).
- Functions: `pg_database_size`, `pg_postmaster_start_time`,
  `pg_conf_load_time`, `txid_current`/`pg_current_xact_id` and their
  `_if_assigned` forms, `pg_stat_reset`, `pg_stat_reset_shared` (`bgwriter`,
  `checkpointer`, `wal`, `archiver`), `pg_stat_reset_single_table_counters`,
  and `pg_ls_waldir()` (the log files, for the owner and `pg_monitor`).

**Predefined roles.** PostgreSQL's fourteen: `pg_monitor` (holding
`pg_read_all_settings`, `pg_read_all_stats` and `pg_stat_scan_tables`),
`pg_read_all_data` and `pg_write_all_data` (SELECT, or INSERT, UPDATE
and DELETE, on every table, and USAGE on every schema),
`pg_signal_backend`, `pg_checkpoint`, `pg_database_owner` and the rest.
`pg_stat_activity` shows another role's query as `<insufficient
privilege>` unless the viewer is the owner, a member of that role or
holds `pg_read_all_stats`. Names beginning `pg_` are reserved, and the
predefined roles cannot be dropped (42939). The queries postgres_exporter
runs by default all answer; the server tests run them as a `pg_monitor`
member. The counters cost little. Against 1.14, pgbench with one client
over twelve interleaved rounds ran TPC-B at 1.01x and select-only at
0.98x, inside the rounds' spread of about 10%. The embedded benchmark
again lost none of its 44 comparisons with SQLite; a durable one-row
commit took 54 µs against SQLite WAL's 126 µs.

**Rewinding an old primary** (`pg_rewind`'s job). After a replica is
promoted, the old primary usually holds commits the replica never
received, so it cannot follow it. `dsadb --database DIR --rewind-from
CONNINFO`, with the old primary stopped, asks the new primary for its
identity and history (`IDENTIFY_SYSTEM`) and finds where that history
left this store's (`dsadb.history`). It replays the store up to that
serial, cuts the log at the end of that commit (the page holding it
rewritten shorter, the pages after it dropped, one sync), and takes the
new primary's identity and history. Started with `--replica-of`, it then
streams. The commits past the fork are gone from the store; they remain
in the old history's archive, if it had one. A store already on that
history, or behind the fork, only takes the history; a second run finds
nothing to do. Unlike `pg_rewind`, it needs no `wal_log_hints` and copies
nothing, because the store is itself the log. But a store compacted
after the fork (VACUUM, or its own compaction) no longer holds the
commits before it separately. It is refused with that reason, as is a
store of an unrelated history, and must be made again from a base
backup. A replica turned away for having changes past the fork now says
so and names `--rewind-from`.

**Incremental base backups.** A live store only grows at its end between
compactions. A store that a base backup is taken from or written into
gets an instance name (`dsadb.instance`), renewed whenever its pages are
rewritten in any other way: a compaction, a rewind, a base backup copied
or refreshed into it. `backup_label` records
the source's instance and the backup's own (`source`, `store`), and the
first page the last refresh copied (`first`). With `--incremental`,
`--base-backup` refreshes a directory that holds a base backup. When
neither instance has changed, and page 0 and the last page kept are
alike on both, only the pages from the label's last page on are copied;
then the copy is cut to the source's length and synced. Over the
network the client sends `BASE_BACKUP INCREMENTAL instance page check
kept` (the two pages' checksums) and the server, which compares, answers
with the first page it sends. Otherwise every page is
copied, as is a directory with no backup yet. In the tests, a 155-page
backup was refreshed by copying 1 page. A backup that was started and
changed on its own is brought back to its source. An interrupted refresh
leaves the directory marked (`dsadb.restoring`) under a new instance,
so the next run copies everything. PostgreSQL 17 instead writes each
incremental backup to a new directory, to be combined with
`pg_combinebackup`. Here the backup is updated in place, so keep a copy
(`cp -r`) to hold an older one for point-in-time recovery.

**Smaller things.**
- In the server's sessions, `LIKE` and `ILIKE` without `ESCAPE` take a
  backslash as their escape, as PostgreSQL's do, so `'a\_%'` matches a
  literal underscore. `ESCAPE ''` turns escaping off, and a pattern that
  ends in the escape fails with 22025. Django's and Rails' escaped
  `contains` and `startswith` patterns rely on this. Embedded use keeps
  the standard's rule, with no default escape (`db_session_set_like_backslash`
  chooses per session). Index ranges, the fast filters and parameters
  all follow the session's rule.
- A `TIMESTAMP WITH TIME ZONE` compared with, or subtracted from, a
  `TIMESTAMP` or `DATE` reads the zoneless value in the session's time
  zone, as PostgreSQL does (`now() - pg_postmaster_start_time()`). Date-only
  literals take a zone: `'1970-01-01Z'`, `'1970-01-01+02'`,
  `'1970-01-01 Europe/Rome'`.
- Two-phase commit answered as PostgreSQL does with
  `max_prepared_transactions` 0: `PREPARE TRANSACTION` failed with 55000,
  and `COMMIT PREPARED` and `ROLLBACK PREPARED` found no such
  transaction (42704). 1.16 implements it (see above); 0 is still the
  default.

### Replication, hot standbys and point-in-time recovery

```sh
# A primary that archives every change and asks for passwords.
dsadb --database /srv/main --serve --archive /srv/archive --auth scram-sha-256 \
      --synchronous-standby-names 'FIRST 1 (east, west)'
# A replica: made from a base backup when its directory is missing, then streaming.
dsadb --database /srv/east --serve --port 5433 \
      --replica-of "host=main.lan user=dsadb password=secret application_name=east"
# A base backup, and a copy brought to a moment from the archive.
dsadb --base-backup /backups/monday --replica-of "host=main.lan user=dsadb password=secret"
cp -r /backups/monday /srv/restored
dsadb --database /srv/restored --recover-from /srv/archive --recovery-target-time '2026-12-14 10:41:55+00'
```

```sql
SELECT application_name, state, sync_state, replay_lag FROM pg_stat_replication;   -- on the primary
SELECT status, sender_host, latest_end_lsn FROM pg_stat_wal_receiver;              -- on a replica
SELECT pg_is_in_recovery(), pg_last_wal_replay_lsn(), pg_last_xact_replay_timestamp();
SELECT pg_wal_replay_pause(); SELECT pg_wal_replay_resume();                      -- on a replica
SELECT pg_promote();                                                               -- the replica becomes a primary
ALTER SYSTEM SET synchronous_standby_names = 'ANY 2 (east, west, south)';          -- at once, and kept
SET synchronous_commit = remote_write;      -- this session waits for the standbys' receipt only
```

A live store numbers its commits (the change stream: one record per
commit, sequence state or compaction, synced before it goes out), and
everything here is built on those records:

- **Archiving.** `--archive DIR` appends every record to files of 16 MiB
  in `DIR/<identity>/`, a directory per history, synced at most a second
  after a record, when full, and at `pg_switch_wal()`. A torn record at
  the end after a crash is cut off when archiving resumes. One server
  writes a history at a time (its directory's `.lock`). `pg_stat_archiver`
  shows the counts, the last file and any failure.
- **Base backups.** `--base-backup DIR` copies a store's pages: over the
  network from a server (`--replica-of`, the `BASE_BACKUP` replication
  command) or from a local directory (`--database`). It also copies the
  store's identity and writes `backup_label`. A server answers queries
  while a backup runs; the copy is written through its own log in runs of
  1024 pages, and a half-restored directory refuses to open.
  `--incremental` refreshes an earlier backup in place with the pages
  written since (see above).
- **Point-in-time recovery.** `--recover-from ARCHIVE` applies the archive
  to a backup up to `--recovery-target-time`, up to
  `--recovery-target-serial`, or to the archive's end, with
  `--recovery-target-exclusive` to stop just before the target. With
  `--serve` it then serves; without, it exits. A recovery that stops
  short of the archive's end begins a new history: the database takes a
  new identity and archives beside the old one. It does the same as
  PostgreSQL's new timeline, without timeline following.
- **Replicas (hot standbys).** `--replica-of CONNINFO` (libpq's key=value
  form: host, port, user, password, dbname, application_name,
  connect_timeout) follows a primary over the PostgreSQL protocol: a
  `replication=dsadb` connection with trust, password or SCRAM
  authentication, and only the owner role `dsadb` may start one. A
  replica answers queries; writes, DDL, `nextval`, `FOR UPDATE`,
  `LISTEN` and `NOTIFY` fail with 25006, and temporary tables work.
  Changes are applied between its clients' transactions. A transaction
  that holds them back longer than `--max-standby-streaming-delay` (30 s;
  -1 waits forever) ends with 40001. A replica that falls behind catches
  up from the primary's memory (`--wal-keep-size`, 64 MiB) or from its
  archive; past both it must be made again. VACUUM on the primary
  compacts the replica at the same point. `pg_stat_replication` and
  `pg_stat_wal_receiver` have PostgreSQL's columns; positions are serials
  shown as LSNs (`0/2A`).
- **Synchronous replication.** `--synchronous-standby-names` (or
  `ALTER SYSTEM SET synchronous_standby_names`) takes PostgreSQL's forms:
  `FIRST n (a, b, ...)`, `ANY n (a, b, ...)`, `a, b` (FIRST 1), and `*`
  for any standby, matched against `application_name`. A commit's reply
  then waits for the standbys at the session's `synchronous_commit` level:
  - `remote_write`: they received it.
  - `on` and `remote_apply`: they applied and synced it, so a read on a
    synchronous standby right after the commit returns sees it.
  - `local` and `off`: no wait.
  Other sessions see a commit before the standbys confirm it, as in
  PostgreSQL. A cancel ends the wait with PostgreSQL's warning (the
  commit stands). Changing the list releases the waits that no longer
  apply. `sync_state` (`sync`, `potential`, `quorum`) and `sync_priority`
  show the choice. Over a local socket a synchronous commit took 0.44 ms.
- **Failover.** `pg_promote()` (the owner's) applies what the replica
  received, ignoring any delay or pause, then makes it a primary with a
  history of its own. It gets a new identity, and `dsadb.history` records
  the identity it left and at which serial; its timeline, as
  `IDENTIFY_SYSTEM` and `pg_stat_wal_receiver` report it, is one more
  per ancestor. The other replicas follow it:
  - Its cascaded replicas are disconnected at the promotion and take the
    new history when they reconnect.
  - A peer follows once pointed at it, by restart or by
    `ALTER SYSTEM SET primary_conninfo = 'host=... application_name=...'`,
    which reconnects at once. It catches up through the promoted
    server's memory or archive, reading the old history's directory up to
    the fork, then the new one's.
  - A replica that already has changes past the fork (from the old
    primary) is refused. `dsadb --rewind-from` cuts it back to the fork
    (see above), or it is made again.
  With `--archive`, the new history goes into its own directory. Replicas
  report `in_hot_standby` and `transaction_read_only`, at login and when
  promoted. So libpq's `host=a,b target_session_attrs=read-write` (or
  `standby`, `prefer-standby`) finds the primary by itself.
- **Cascading, delayed and paused replicas.** A replica serves base
  backups and streams to its own replicas, and `--archive` on a replica
  archives what it applies. `--recovery-min-apply-delay MS` keeps a replica
  behind by that much: a standby to recover from an accident. It holds up
  to 64 MiB of records in memory, and past that the primary holds the rest.
  `pg_wal_replay_pause()` stops applying until `pg_wal_replay_resume()`;
  `pg_get_wal_replay_pause_state()` and `pg_is_wal_replay_paused()` report
  it.
- **Timeouts.** A walsender whose replica has not answered for
  `--wal-sender-timeout` (60 s) ends, after asking for a reply halfway. A
  replica that hears nothing for `--wal-receiver-timeout` (60 s) connects
  again; connecting may take `connect_timeout` (10 s).
- **ALTER SYSTEM.** `ALTER SYSTEM SET name { TO | = } value | DEFAULT` and
  `ALTER SYSTEM RESET name | ALL` change the server's own settings at
  once: `synchronous_standby_names`, `wal_sender_timeout`,
  `wal_receiver_timeout`, `max_standby_streaming_delay`,
  `recovery_min_apply_delay`, `wal_keep_size`, and on a replica
  `primary_conninfo` (shown without its password; the file is the
  owner's alone). Times take `ms`, `s`,
  `min`, `h`, `d`; sizes take `kB`, `MB`, `GB` (bare: MB). Values are kept in
  `DIR/dsadb.auto.conf` for the next start, where the command line's own
  settings win. `SHOW` and `current_setting` read them, and `pg_reload_conf()`
  answers true. It is the owner's, outside transaction blocks (25001).

`pg_stat_activity` lists walsenders with `backend_type = 'walsender'`.
Capturing the stream costs nothing measurable: pgbench TPC-B and
select-only (one client, six interleaved rounds, alternating which goes
first) ran within noise of 1.13, at ratios 0.99 and 1.01. The protocol is
PostgreSQL's (`IDENTIFY_SYSTEM`, `BASE_BACKUP`, `START_REPLICATION SERIAL
n` or `X/Y`, CopyBoth, standby status updates), but the records are this
engine's. So `pg_basebackup` and PostgreSQL standbys cannot follow a DSA DB
primary, and the replicas must be DSA DB servers. A replica's `on` waits for
the applying, as it keeps no log of its own; for commits that must not wait
on a standby's long transactions, use `remote_write`. A store compacted by
1.14 (its images carry the serial) cannot be opened by 1.13 or earlier.

### Operations: pg_stat_activity, cancelling, terminating, statement logs

```sql
SELECT pid, usename, application_name, client_addr, state, wait_event_type, wait_event,
       now() - query_start AS running, query
FROM pg_stat_activity WHERE state <> 'idle';
SELECT pg_cancel_backend(42);        -- its waiting statement fails with 57014
SELECT pg_terminate_backend(42);     -- the connection ends, its transaction rolls back
SET log_min_duration_statement = 250;  -- log statements that take 250 ms or more
SET log_statement = 'ddl';             -- or mod, all, none
```

`pg_stat_activity` lists the server's connections with PostgreSQL's 22
columns. Each row has the connection's pid (`pg_backend_pid()`), the role it
runs as, `application_name`, the client's address and port (NULL and -1
over the Unix socket), and when it connected, began its transaction and
began its last query. Its state is `active`, `idle`, `idle in transaction`
or `idle in transaction (aborted)`. A statement that waits for a row or
advisory lock is `active` with wait event `Lock` / `tuple`,
`transactionid` or `advisory`; idle connections wait on `Client` /
`ClientRead`. Queries are cut to 1 KB at a character boundary. Embedded,
the view has the running session's row.

A cancel works as PostgreSQL's does. psql's Ctrl-C and drivers' `cancel()`
send a CancelRequest on a connection of their own, matched by pid and
secret key (now read from `/dev/urandom`). The running statement stops
with 57014 `canceling statement due to user request`: every 16384 steps it
checks for a cancel and for new connections, which costs nothing
measurable. A statement waiting for a lock fails the same way, and inside
a block that block fails. A cancel that finds nothing running does
nothing. `pg_cancel_backend(pid)` cancels the same way from SQL;
`pg_terminate_backend(pid)` ends the connection with 57P01 and rolls back
its transaction, releasing its locks. Both answer false for a pid that
is no connection. As in PostgreSQL, the database owner may signal anyone.
Other roles may signal connections of roles they hold (or with
`pg_signal_backend`), never the owner's; otherwise the call fails with
42501.

`log_min_duration_statement` (milliseconds, -1 off, 0 everything) and
`log_statement` (`none`, `ddl`, `mod`, `all`, classed as PostgreSQL
classes them) are session settings. They can be set per connection,
in libpq's `options` (`-c log_statement=mod`) or for the server
(`--set`). Lines go to the server's standard error in PostgreSQL's
default format, so log analyzers read them:
`2026-12-14 10:41:55.253 UTC [7] LOG:  duration: 312.044 ms  statement: SELECT ...`.

### Row locks and advisory locks

```sql
BEGIN;
SELECT id, payload FROM jobs WHERE state = 'queued' ORDER BY id LIMIT 10
  FOR UPDATE SKIP LOCKED;                          -- each worker its own jobs
UPDATE accounts SET balance = balance - 10 WHERE id = 7;   -- after SELECT ... FOR UPDATE
COMMIT;
WITH next AS (SELECT id FROM jobs WHERE state = 'queued' ORDER BY id LIMIT 1 FOR UPDATE SKIP LOCKED)
UPDATE jobs SET state = 'running' FROM next WHERE jobs.id = next.id RETURNING jobs.id;
SELECT pg_advisory_lock(hashtext('nightly-report'));      -- one runner at a time
SELECT pg_try_advisory_xact_lock(42);                    -- or false at once
SELECT locktype, objid, pid, mode, granted FROM pg_locks;
```

`SELECT ... FOR UPDATE`, `FOR NO KEY UPDATE`, `FOR SHARE` and `FOR KEY
SHARE` lock the rows they return, with PostgreSQL's conflict table: two
modes conflict when their strengths add up past four, and a row written
by an open transaction counts as `FOR UPDATE`. An `UPDATE` that keeps the
key counts as `NO KEY UPDATE`. Another transaction's conflicting lock or
write waits (deadlocks are detected as for writes). `NOWAIT` fails at once
with 55P03, and `SKIP LOCKED` passes such rows over, before `ORDER BY`
and `LIMIT`, so job-queue workers each take their own. `OF table, ...`
limits the locking to the tables it names. The rows' locks go at COMMIT
and ROLLBACK, and with ROLLBACK TO SAVEPOINT when taken after it. A
REPEATABLE READ or SERIALIZABLE transaction that locks a row a later
commit changed fails with 40001. The errors PostgreSQL gives for `GROUP
BY`, `DISTINCT`, window functions, set operations, outer joins' nullable
sides and names not in FROM are the same, under the same SQLSTATEs.
`WITH ... INSERT | UPDATE | DELETE | MERGE` runs a data change after
common table expressions, so the job-queue idioms above run their
subquery once.

Advisory locks are PostgreSQL's: `pg_advisory_lock`,
`pg_try_advisory_lock`, `pg_advisory_unlock`, their `_shared` forms,
`pg_advisory_unlock_all`, and the transaction-level `pg_advisory_xact_lock`
and `pg_try_advisory_xact_lock`. Each takes one bigint or two integers
(two separate key spaces). A session's locks stack and never conflict with
its own; another's waits (a cycle of waits is a deadlock, 40P01), and a
`try` answers false. Session-level locks outlive ROLLBACK, as PostgreSQL's
do. Transaction-level ones go at the end of the transaction, or with
ROLLBACK TO SAVEPOINT when taken after it; outside a block they last one
statement. A statement that waits takes back what it locked or unlocked
before the wait, since the server runs it again from the start:
`SELECT pg_advisory_lock(id) FROM jobs` locks each id once.
`pg_locks` lists them with PostgreSQL's columns.

### Named time zones

```sql
SET TIME ZONE 'Europe/Rome';                    -- or SET timezone TO 'America/New_York'
SELECT TIMESTAMP WITH TIME ZONE '2024-07-01 12:00 Asia/Tokyo';
SELECT ts AT TIME ZONE 'America/Los_Angeles' FROM events;
SET at_time_zone = postgresql;                  -- PostgreSQL's AT TIME ZONE
SELECT created_at AT TIME ZONE 'UTC' FROM events;   -- UTC's local TIMESTAMP, as in PostgreSQL
```

Time zones may be named as in the IANA tz database. A zone's file is read
from `$TZDIR`, the build's `DSADB_TZDIR` (Nix builds pass tzdata's),
`/usr/share/zoneinfo` or `/etc/zoneinfo`, matched without regard to case
as PostgreSQL matches it, and kept for the database's life. Rules after a
file's last transition come from its POSIX TZ footer, so slim files work
for every year. A name that is no file may be a POSIX TZ string such as
`'EST5EDT,M3.2.0,M11.1.0'` or `'<+0330>-3:30'`. Names that would leave the
directory are refused without opening anything. `SET TIME ZONE`, `SET
timezone`, `set_config('TimeZone', ...)`, `RESET timezone`, a literal
ending in a zone's name, `AT TIME ZONE` and `AT LOCAL` take them, and the
server reports the zone to drivers (ParameterStatus `TimeZone`, at login
and after each change). pgjdbc's `TimeZone` startup parameter and libpq's
`PGTZ` thus work unchanged. The displacement at an instant comes from
the zone's rules. A local time in a gap or an overlap reads as
PostgreSQL's does: the displacement before a spring-forward gap and the
one after a fall-back overlap. Times of day use today's displacement.

`at_time_zone` chooses what `AT TIME ZONE` means. `standard` (the default)
is SQL's: the same instant shown in the zone, with a value without a zone
read first in the session's. `postgresql` is PostgreSQL's:
`timestamptz AT TIME ZONE z` is z's local `TIMESTAMP`, and `timestamp AT
TIME ZONE z` (or a date) is the instant whose local time in z it is,
shown in the session's zone. `AT TIME ZONE` chains left to right. A
statement keeps the meaning it was prepared with; changing the setting
prepares statements again. Time literals may now omit seconds
(`'12:00'`), and SET takes negative numbers
(`log_min_duration_statement = -1`).

### SERIALIZABLE beside other sessions: serializable snapshot isolation

```sql
BEGIN ISOLATION LEVEL SERIALIZABLE;              -- or SET default_transaction_isolation = serializable
SELECT count(*) FROM doctors WHERE on_call;      -- 2: one of them may go off call
UPDATE doctors SET on_call = FALSE WHERE id = 1;
COMMIT;   -- another did the same for doctor 2 and committed first: 40001, and the retry sees 1
```

A SERIALIZABLE transaction used to keep the whole database until it
ended: every other session waited while it ran, and while its client
thought between statements. It now runs beside them, as PostgreSQL's
has since 9.1: on the snapshot REPEATABLE READ reads (the first updater
wins, COMMIT puts its changes onto the latest rows), with its reads and
writes watched for the dependencies snapshot isolation alone lets
through (Cahill, Röhm and Fekete's serializable snapshot isolation, with
Ports and Grittner's refinements; `src/ssi.c`).

- What a serializable transaction reads, it holds: the key a primary-key,
  unique-key or index lookup probed (a key it did not find, too), each
  key of an IN list over the primary key, each row a primary-key join
  probed; any other read holds the whole table. Past
  `max_pred_locks_per_relation` keys of one table it holds the table.
- What it writes, it holds too: each row's keys before and after, under
  the table's primary key, unique keys and indexes.
- Reading what a concurrent serializable transaction wrote, or writing
  what one read, is a read-write antidependency: an edge from the reader
  to the writer, which every equivalent serial order puts later.
- Every schedule snapshot isolation allows but no serial order explains
  has a pivot: a transaction with an edge in, and an edge out to one that
  committed first (Fekete et al.). COMMIT fails such a pivot with 40001;
  a read that would make a committed transaction one dooms the reader.
  Write skew fails one of its two transactions, the second to commit,
  not both; transactions over different keys never meet.
- A committed transaction's holds stay until every transaction that ran
  beside it has ended; a rolled back one's go at once. As in PostgreSQL,
  only serializable transactions take part, and an autocommit statement
  does when `default_transaction_isolation` is serializable.

Three settings tune it: `serializable_isolation = exclusive` brings back
the old way (others wait; none fails for a dependency),
`max_pred_locks_per_relation` (256) trades kept keys for false
conflicts, and `predicate_lock_map` picks which of DSA's seven hash maps
keeps the holds. `default_transaction_isolation` is a setting now too
(`SET SESSION CHARACTERISTICS AS TRANSACTION ISOLATION LEVEL` sets it,
and so does libpq's `options=-c ...` at connection), and `SHOW
TRANSACTION ISOLATION LEVEL` reports the level in force: read committed
unless set, where it used to answer serializable whatever ran.

Through the server, pgbench ran a transfer between two random accounts
of 100,000 (two reads, two updates) at SERIALIZABLE, retrying 40001
(`--max-tries`); median transactions per second by clients:

| SERIALIZABLE transfer | 1 | 4 | 16 |
| --- | --- | --- | --- |
| DSA DB 1.12 | 6,589 | 7,097 | 6,377 |
| PostgreSQL 16 | 4,990 | 3,880 | 3,735 |
| with 1 ms of client work between the reads and the writes: | | | |
| DSA DB 1.12 | 675 | 2,359 | 4,634 |
| DSA DB 1.12, `serializable_isolation = exclusive` (1.11's way) | 715 | 703 | 682 |
| PostgreSQL 16 | 627 | 1,882 | 3,520 |

The exclusive way cannot pass one transaction at a time, whatever the
clients; beside each other, 16 clients ran 6.8 times as many, with 11 to
17 retries in about 23,000 transactions. Watching costs a lone session
about 0.6 µs per transaction (a point read and update: 1.9 to 2.1 µs,
exclusive 1.3 to 1.5); a 50,000-row update holds its table after 256
rows and costs no more than the others.

`tests/serializable.py` runs the anomalies (write skew, which REPEATABLE
READ lets both commit; the read-only anomaly of a deposit, a withdrawal
and a report; a reader doomed by a committed pivot; phantoms; keys
inserted that another read as missing; a rolled back transaction's
edges), the precision cases (different primary, unique, index and IN
keys all commit), escalation, autocommit statements, the exclusive way
and the levels reported; then random rounds of sessions running
serializable transactions and autocommit statements of point, IN, index,
range and full reads and updates, each update writing a new version: the
committed transactions' dependency graph (write-write along each row's
versions, write-read, read-write to the next version) must have no
cycle. The same rounds under REPEATABLE READ made cycles in 10 of 20.
`test_db.c` fails every allocation of two crossing serializable
transactions and checks nothing leaks; through the server, write skew
fails one of two psycopg connections, and four threads that each take a
doctor off call while another is on, retrying on 40001, never leave
nobody on call.

### Bitmap OR scans: disjunctions over indexes

```sql
SELECT * FROM orders WHERE customer = 42 OR referrer = 42;   -- two indexes, no scan
EXPLAIN SELECT * FROM t WHERE a IN (1, 2) OR b BETWEEN 10 AND 12 OR id = 7;
--   ... BITMAP OR USING INDEX ta, INDEX tb, INTEGER PRIMARY KEY
```

A WHERE, or one of its conjuncts, that is a disjunction of terms an index
answers (`column = value`, `IN (values)`, `<`, `<=`, `>`, `>=`,
`BETWEEN`) used to scan every row: no single index answers an OR. Each
term's rows now come from its own index (the INTEGER primary key's
keymap or key order, a one-column UNIQUE map, an index's hash chains or
ordered view) into a roaring bitmap from DSA; the union is read in slot
order and the WHERE checked again on each row. Up to 64 terms; a term
its index cannot answer for the values given (another type, a
collation), or a union past half the table, leaves the scan to read
every row. On a million rows with indexes on `a` and `b` (median through
Python, the same rows from all three):

| WHERE | 1.11 | 1.12 | SQLite |
| --- | --- | --- | --- |
| `a = 5 OR b = 7` (17 rows) | 29.9 ms | 0.004 ms | 0.005 ms |
| `a IN (1, 2, 3) OR b BETWEEN 10 AND 12` (54) | 55.6 ms | 0.008 ms | 0.016 ms |
| `a = 5 OR b = 7 ORDER BY id` | 32.1 ms | 0.004 ms | 0.005 ms |
| `id = 77 OR a = 9 OR b < 3` (40) | 37.5 ms | 0.004 ms | 0.003 ms |

`tests/bitmaps.py` builds random tables and disjunctions and compares
every result with a scan's (`(...) IS TRUE`), then runs UPDATE and
DELETE through them against a twin table.

### REPEATABLE READ beside other sessions: snapshot isolation

```sql
BEGIN ISOLATION LEVEL REPEATABLE READ;    -- or SET TRANSACTION ... before its first statement
SELECT sum(balance) FROM accounts;        -- the same answer until COMMIT, whatever others commit
UPDATE accounts SET balance = 0 WHERE id = 7;   -- 40001 if another committed row 7 since the snapshot
COMMIT;
```

A REPEATABLE READ transaction used to keep the whole database until it
ended, as SERIALIZABLE did until 1.12: a long report, or a consistent
copy, held every writer. It now runs beside the other sessions under snapshot
isolation, PostgreSQL's REPEATABLE READ. Its snapshot is the number of
commits when it began; while snapshots are open, each commit's journal
stays in a history with its undo, and when a transaction with a snapshot
runs, the commits after its snapshot leave the tables (newest first, as a
parked transaction's changes leave them) before its own changes return:
it reads the database as of its snapshot, no row changed, none added or
gone. When it yields they come back, in commit order. Its writes follow
the first updater: updating or deleting a row a later commit wrote fails
with 40001 (after waiting for its lock, too, when the holder commits);
its COMMIT puts its changes onto the latest rows, each row still the
version it replaced and each key still free, or fails with 40001 and
rolls back. A write to a table foreign keys involve, while later commits
to such tables are out, fails with 40001 (its checks would see the
snapshot). A commit history cannot take out (one on disk, unjournaled)
or history past a million rows ends the open snapshots (40001 at their
next statement); history no snapshot needs is released in commit order,
as the commits would have released it. VACUUM and CHECKPOINT refuse to
run inside a snapshot that hides commits.

`tests/snapshots.py` runs fixed cases (repeatable rows and sums, no
phantoms, the first updater, a key taken at COMMIT, ROLLBACK, snapshots
of different ages, a freed session, a schema change waiting, SERIALIZABLE
beside it or exclusive, foreign keys), then random rounds of sessions moving
amounts between accounts under both levels: each REPEATABLE READ read
gets the same rows summing to zero, no increment is lost, and a reopened
live database gives back the same rows; `test_db.c` fails every
allocation of a snapshot's reads, writes and commit, and checks nothing
leaks. Through the server, a REPEATABLE READ connection read the same
1,000 rows summing to zero while another committed 1,185 writes.

### Statistics and the cost-based join order

```sql
ANALYZE;                                   -- or ANALYZE orders, customers
SELECT attname, null_frac, n_distinct, most_common_vals, histogram_bounds, correlation
  FROM pg_stats WHERE tablename = 'customers';
EXPLAIN SELECT count(*) FROM items i JOIN orders o ON i.order_id = o.id
          JOIN customers c ON o.customer = c.id WHERE c.country = 'IT';
-- SCAN TABLE | JOIN ORDER BY COST (c, o, i) | FILTER LEFT INPUT | INNER HASH JOIN | ...
SET join_collapse_limit = 1;               -- the order as written
```

`ANALYZE` reads a sample of each table's rows (all of them up to 300 times
`default_statistics_target`, 100: 30,000; past that a reservoir, Vitter's
algorithm R) and keeps PostgreSQL's statistics per column: the fraction of
NULLs, the average width, the number of distinct values (exact when every
row was read, else Haas and Stokes's Duj1 estimate), the most common values
and their frequencies, an equi-depth histogram of the others, and the
correlation between their order and the rows'. `pg_stats` shows them in
PostgreSQL's form (`n_distinct` negative where it grows with the rows).
The planner analyzes a table of 1,000 rows or more itself when it has no
statistics, when its committed changes since outnumber a tenth of its rows
and 50 (PostgreSQL's autovacuum thresholds), or when its columns changed.

With them a SELECT whose FROM is two to `join_collapse_limit` (8) base
tables joined by inner and comma joins takes its tables in the order that
costs least. The executor runs joins left deep, each table probed by a key
of the tables before it (its primary key or an index, else a hash table
built once) or scanned for each of their rows without one; the cost model
counts those row operations from each table's rows (exact: they are in
memory), the selectivity of its own conditions (most common values and the
histogram, else PostgreSQL's defaults) and, for each equality between two
tables, 1 / the larger number of distinct values. A dynamic program over
the subsets of tables (Selinger et al., System R) finds the order up to
12 tables, a greedy choice past that. The order changes only when it costs
under half the written order and that is at least 10,000 row operations,
so small queries keep their plans. LEFT JOINs after the inner and comma
joins keep their place while the tables before them move (their input is
the same rows whatever the order); LIMIT, LATERAL, USING, NATURAL, RIGHT
and FULL joins and derived tables keep the written order. ON conditions go to the first
join where all their tables are; `SELECT *` lists the columns in the order
written; `EXPLAIN` names the order.

What it buys: three tables of 3,000 rows written as a cross join first
(`FROM t1, t2, t3 WHERE t1.k = t3.k AND t2.k = t3.k2`) ran in 339 ms, and
in 0.4 ms reordered; items (400,000) to orders (200,000) to customers
(20,000) filtered on the last, with indexes on the join columns, 173 ms
and 41 ms. `tests/optimizer.py` checks the statistics against data whose
statistics are known, then runs random queries over three to six tables
of random sizes and distributions, with and without reordering, and
compares their answers (rows, and columns in order).

### TLS, and each connection's temporary tables

```sh
dsadb --database ./data --serve --tls-cert server.crt --tls-key server.key [--require-tls]
psql "host=localhost sslmode=require"
```

The server answers an SSLRequest with S when it has a certificate and key
(PEM; a build with OpenSSL, `make TLS=1`, which it is wherever pkg-config
finds OpenSSL, and in the Nix flake) and goes on in TLS 1.2 or later;
`--require-tls` refuses TCP connections in the clear (28000), not the Unix
socket's. Writes and reads go through OpenSSL without blocking, in the
same loop as the rest; a connection that does not ask stays in the clear.

Each connection's temporary tables are now its own, as PostgreSQL's: in
the namespace `pg_temp_<n>`, which unqualified names search first and
`pg_temp.name` names; two connections each have their own `t`, beside a
permanent `t` they hide, and the tables (with their sequences) go when
their connection does. Before, the server's connections shared one
namespace and kept them.

### Choose your scheduler: pessimistic, optimistic or adaptive

Transactions side by side ([below](#transactions-side-by-side-read-committed))
keep the rows they wrote while other sessions run. How they keep them is
now a choice, per session, with `concurrency_control`:

```sql
SET concurrency_control = pessimistic;                    -- the default
SET concurrency_control = optimistic;
SET concurrency_control = 'adaptive(hot=2, window=16)';
SET deadlock_policy = wound_wait;      -- detect (default), no_wait, wait_die, wound_wait
SELECT * FROM dsadb_structures WHERE family IN ('scheduler', 'deadlock');
```

- `pessimistic`: a parked transaction locks every row it updated or
  deleted and holds the keys of every row it wrote; another session's
  statement that writes one of them waits until it ends (strict
  two-phase locking of writes, PostgreSQL's READ COMMITTED behaviour, no
  serialization failures).
- `optimistic`: no locks and no key holds. Two transactions may write the
  same row; whoever commits first wins, and its commit dooms the parked
  transactions that wrote one of its rows: their next statement fails
  with 40001, as a SERIALIZABLE transaction's would (validation done
  forward at commit, after Kung and Robinson). A transaction coming back
  checks that each row it wrote is still the version it replaced and
  locked by no one, and that its keys are free.
- `adaptive`: locks only the rows that met `hot` conflicts (2) within the
  last `window` × 256 commits (16: 4,096), optimistic on the others: the
  rows' heat is a count-min sketch from DSA, halved every window, so a row
  turns pessimistic while it is contended and optimistic once it cools
  (Wang and Kimura's mostly optimistic concurrency control, VLDB 2016).

Locks are honoured whatever the scheduler: a statement never writes a row
another transaction locked, so sessions can mix schedulers, and a lock
holder is never doomed by an optimistic writer (the writer loses).

What a waiting statement does is `deadlock_policy`'s: `detect` waits and
fails the transaction whose wait closes a cycle (40P01); `no_wait` fails
at once (55P03, as `FOR UPDATE NOWAIT` for every row); `wait_die` and
`wound_wait` order transactions by age (Rosenkrantz, Stearns and Lewis),
so no cycle can form: under `wait_die` an older transaction waits for a
younger one and a younger one fails (40P01); under `wound_wait` an older
one dooms the younger holder (its next statement fails with 40001) and
goes on at once, while a younger one waits.

Which is best depends on the conflicts. Optimistic wins when they are
rare: no lock is taken, kept or checked. Four sessions inserting 50 rows a
statement into a table with a primary key and a UNIQUE key, each parking
200 rows: optimistic ran 13,491 statements a second, adaptive 11,327,
pessimistic 8,639 (1.8.0's pessimistic 1,860: its key holds were compared
with every written row, and are now looked up by hash). Pessimistic wins
on hot rows, where an optimistic transaction keeps losing: pgbench's TPC-B
updates its one branch row in every transaction, and with 4 / 16 clients
optimistic ran 3,006 / 1,418 transactions a second (with `--max-tries` to
retry) against pessimistic's 5,821 / 4,624; adaptive learns that row and
locks it, and ran 5,603 / 4,707, while on simple updates (`-N`, no hot
row) the three stayed within the runs' spread (7,677 to 8,352 with 4
clients). Pessimistic stays the default:
with it a READ COMMITTED transaction never fails for a concurrent update,
as PostgreSQL's does not, and applications that do not retry 40001 keep
working. Adaptive is the better choice for applications that retry.

A waiting statement waits until the holder ends, or for `lock_timeout`
milliseconds at most (PostgreSQL's setting): past it, the statement fails
with 55P03, and its transaction can roll back to a savepoint and go on.

`tests/schedulers.py` runs sessions with random schedulers (changing
between transactions) moving amounts between accounts and counting their
commits: the committed sum stays zero at every step, no counter loses an
increment, and a reopened live database gives back the same rows; the
server's tests run concurrent transfers under each scheduler and policy;
`test_db.c` fails every allocation of a park, a commit and a return under
each scheduler.

### Choose your structures: DSA's hash maps and ordered views

Every hash map the engine builds is now one of DSA's seven, with its own
parameters, and every index keeps its values in order in a structure you
choose, among a sorted array and six of DSA's trees that count their
subtrees:

```sql
SET join_map = 'cuckoo(ways=3, slots=8)';      -- hash joins
SET group_map = robin_hood;                      -- GROUP BY
SET distinct_map = 'extendible(bucket=32)';      -- DISTINCT, UNION, INTERSECT, EXCEPT, COUNT(DISTINCT)
SET unique_map = 'open(probe=double)';           -- UNIQUE keys and primary keys made from now on
CREATE INDEX orders_day ON orders (day) WITH (map = robin_hood, order = 'ab(a=16, b=64)');
CREATE INDEX orders_ref ON orders USING hash (ref);       -- equality only: no ordered view
ALTER INDEX orders_day SET (order = avl);                 -- rebuilt, in the transaction
ALTER INDEX orders_day RESET (map, order);                -- back to the defaults
SELECT * FROM dsadb_indexes;     -- each index: method, map, ordered view, its entries and height
SELECT * FROM dsadb_structures;  -- every kind, its parameters, the settings that take it
```

The maps (`join_map`, `group_map`, `distinct_map`; `unique_map` and
`index_map`, and an index's `WITH (map = ...)`, for the three whose
reserved room is a promise):

| map | parameters | what it is |
| --- | --- | --- |
| `swiss` (default) | | Swiss table: open addressing that matches a word of control bytes at a time (Abseil, hashbrown) |
| `robin_hood` | | linear probing whose entries yield to ones further from home; deletion shifts back, no tombstones |
| `open` | `probe=linear\|quadratic\|double`, `discipline=fcfs\|lcfs\|robin_hood` | open addressing with a chosen probe sequence and collision discipline |
| `cuckoo` | `ways=2..4`, `slots=1..8`, `stash=0..120` | d-ary bucketized cuckoo hashing (Pagh and Rodler): a lookup probes at most ways × slots places |
| `coalesced` | `insertion=late\|early`, `address=1..100` (% of the table) | coalesced hashing (Williams; Vitter): chains through the table's own slots, overflow to a cellar |
| `linear` | `split=load\|overflow`, `bucket=1..120`, `load=1..100` (%) | linear hashing (Litwin): grows and shrinks one bucket at a time |
| `extendible` | `bucket=1..120` | extendible hashing (Fagin et al.): a directory of buckets that split one at a time |

A UNIQUE key's or an index's map takes its rows after they are placed,
from room reserved before, so it must not fail then: `unique_map`,
`index_map` and `WITH (map = ...)` take `swiss`, `robin_hood` or `open`,
the three whose reserve is a promise; cuckoo hashing's room is a
likelihood, and coalesced, linear and extendible hashing reserve none.
The engine's hashes are 32 bits wide, so a cuckoo or extendible map can
meet more keys with one full hash than its buckets and stash take: it
then moves its entries to a Swiss table and goes on.

The ordered views (`index_order`, and an index's `WITH (order = ...)`),
which ranges, `IN` lists, `LIKE 'prefix%'`, `ORDER BY ... LIMIT` and
`MIN`/`MAX` read:

| order | parameters | what it is |
| --- | --- | --- |
| `auto` (default) | | the sorted array while reads dominate; once writes keep coming between reads of a view of 4,096 pairs or more, an `ab(a=16,b=64)` tree |
| `array` | | a sorted array: the cheapest reads; writes are noted and merged in one pass by the next reader |
| `ab` | `a=2..60`, `b=3..120` (2a − 1 ≤ b; 4, 8) | (a,b)-tree (Huddleston and Mehlhorn) with subtree counts and linked levels: rank and select in O(log n), steps in O(1) |
| `weight_balanced` | `delta=1.1..12.7`, `gamma=1.0..12.6` (3, 2) | BB[α] tree (Nievergelt and Reingold), rotations chosen by delta and gamma |
| `randomized` | | randomized binary search tree (Martínez and Roura): balanced in expectation whatever the order of writes |
| `treap` | | treap with subtree sizes (Aragon and Seidel) |
| `avl` | | AVL tree with subtree sizes |
| `chromatic` | `deferred=off\|on`, `routers=pointer\|inline` | chromatic tree (Nurmi and Soisalon-Soininen): a red-black tree with relaxed balance; deferred, a reader takes a burst of writes in and rebalances once |
| `none` | | no ordered view (as `USING hash`): ranges and ORDER BY read the table, equality still uses the map |

Writers never touch a view: they note the rows they change, and the next
reader takes the notes in, merged into the array in one pass over it, or
inserted into a tree in O(log n) each; a tree's positions are its ranks,
so every reader (ranges, cursors, ORDER BY's runs of equal values) reads
any of them alike. What that costs and buys, from `bench/structures.py`
on 50,000 rows (operations per second, the median of three runs, this
2-core machine):

| case | default | others |
| --- | --- | --- |
| an insert, then `ORDER BY k LIMIT 10` from a random key | auto 148,674 | ab(16,64) 155,038; ab 132,071; avl 104,895; weight_balanced 101,345; treap 95,796; randomized 85,285; chromatic 75,393; array 1,331 |
| a 40-key range, no writes | auto 522,502 | array 563,261 (auto's own structure here: the gap is noise); ab(16,64) 458,565; ab 417,390; weight_balanced 354,944; avl 332,190; randomized 305,618; treap 302,048; chromatic 290,979 |
| equality on a text key | swiss 1,248,866 | robin_hood 1,220,368; open(linear, robin_hood) 1,195,899; open(double) 1,105,801 |
| GROUP BY a text key, 5,000 groups | swiss 171 | coalesced 181; open(double) 164; extendible(32) 164; open(linear, robin_hood) 162; robin_hood 149; cuckoo 142; linear 134 |
| a hash join on a text key | swiss 144 | robin_hood 135; extendible(32) 134; open(double) 126; cuckoo 123; coalesced 122; linear 110 |
| COUNT(DISTINCT) of two text columns | swiss 93 | robin_hood 81; open(double) 75; coalesced 68; extendible(32) 68; cuckoo 52; linear 46 |
| bulk inserts under a UNIQUE key | swiss 1,047,255 rows/s | open(double) 976,756; robin_hood 851,755; open(linear, robin_hood) 807,094 |

The sorted array, the default until 1.8, merged every write into the
whole view before the next range read: a hundred times slower than a tree
for a table that takes writes between its range reads, which is what
`auto` now notices. Swiss tables won every map case but GROUP BY, where
coalesced hashing was 6% ahead, so they stay the default; which map wins
depends on the keys, the memory and the machine, and now it can be
measured in place. A single INTEGER key's hash joins and GROUP BY keep
their own open-addressing tables, which no setting changes: the maps
serve text, other types and keys of several columns.

An index's structures are its own: the store and the log keep them
(earlier releases read a database whose indexes all have the defaults),
dumps write `USING` and `WITH`, `pg_indexes`, `pg_get_indexdef` and
psql's `\d` show them, and `pg_class.relam` is the method's (`hash`
405). A build changes any default: `-DDSADB_DEFAULT_INDEX_ORDER='"ab"'`,
`-DDSADB_DEFAULT_JOIN_MAP='"cuckoo(ways=3)"'`. PostgreSQL's own storage
parameters (`fillfactor`, `fastupdate`, `lists`, `m`, ...) are read and
mean nothing here, as before.

### Passwords (SCRAM-SHA-256), psql's `\d`, and pg_stat_statements

`dsadb --serve --auth scram-sha-256` asks every connection for its
password the way PostgreSQL 14 and later do by default, with SCRAM-SHA-256
(RFC 5802 and 7677): psql, libpq, psycopg, JDBC and the other drivers log
in unchanged, and the password never crosses the wire. `--auth password`
takes it in the clear (over a Unix socket or a trusted network), `md5`
asks for SCRAM as PostgreSQL's does, and `--auth-local METHOD` sets the
Unix socket apart (say `trust` there, passwords over TCP). Without
`--auth` the server trusts every connection as before, and says so when
it listens on an address other than the loopback.

Passwords belong to roles: `CREATE USER alice PASSWORD 'x'`, `CREATE ROLE
bob LOGIN PASSWORD 'y' VALID UNTIL '2027-01-01'`, `ALTER ROLE ... [NO]LOGIN`,
`ALTER USER CURRENT_USER PASSWORD 'z'`, MySQL's `IDENTIFIED BY 'x'`, and
`ALTER ROLE dsadb PASSWORD 'w'` for the database owner, the superuser.
What is kept is PostgreSQL's verifier (`SCRAM-SHA-256$4096:salt$key:key`),
never the password: a dump writes it as `ALTER ROLE ... PASSWORD
'SCRAM-SHA-256$...'`, and a verifier taken from PostgreSQL's pg_authid
logs in here with the same password (non-ASCII passwords are normalized
with SASLprep, as libpq does). A connection that logs in becomes its role:
its privileges apply (GRANT, REVOKE, row-level security), `SET SESSION
AUTHORIZATION` to another user needs the owner's login (42501), `RESET
SESSION AUTHORIZATION` comes back to the login, and a NOLOGIN role cannot
connect (28000). A wrong password, a role without one, a VALID UNTIL in
the past and a name that is no role all fail alike (28P01, `password
authentication failed`), and a connection that has not authenticated
within a minute is closed. With trust, a name that is a role runs as that
role and any other name as the owner, as before. TLS is not there yet: use
SCRAM, or a socket, until it is.

psql's `\d` family works against the server: `\d`, `\dt[+]`, `\d table`
(columns, types, defaults, indexes, check and foreign-key constraints,
"Referenced by"), `\d+` with comments, `\di`, `\dv`, `\ds`, `\d sequence`,
`\dn[+]`, `\du`, `\l`, `\df`, `\dp`. Behind them is a `pg_catalog`
made from the database's own catalog when a query reads it: `pg_class`,
`pg_attribute`, `pg_type`, `pg_index`, `pg_constraint`, `pg_attrdef`,
`pg_proc`, `pg_roles` (`pg_authid` and `pg_shadow` for the owner only),
`pg_user`, `pg_auth_members`, `pg_description`, `pg_am`, `pg_collation`,
`pg_sequence`, `pg_enum`, `pg_indexes`, `pg_matviews`, `pg_sequences`
and the rest psql names, with stable oids; the functions over them
(`format_type`, `pg_get_indexdef`, `pg_get_constraintdef`,
`pg_get_expr`, `pg_get_viewdef`, `pg_get_function_arguments`,
`obj_description`, `col_description`, `pg_get_serial_sequence`,
`pg_size_pretty`, `pg_table_size`, `quote_ident`, ...); `'orders'::regclass`
and `oid::regclass`, `regtype`, `regnamespace`, `OPERATOR(pg_catalog.~)`,
`COLLATE pg_catalog.default`, a bare `pg_class` for `pg_catalog.pg_class`,
an array column compared with `'{...}'`, and functions in FROM (`FROM
generate_series(1, n) s` names its value `s` too).

`pg_stat_statements` counts each statement an application prepares (the
server's simple queries by shape, so `WHERE id = 1` and `WHERE id = 2`
are one): `calls`, `rows`, `total_exec_time`, `min_exec_time`,
`max_exec_time`, `mean_exec_time`, `stddev_exec_time` (milliseconds),
`queryid`, `userid`; `pg_stat_statements_reset()` empties it. The
setting `track_statements` turns it on, as `dsadb --serve` does (an
embedded database keeps its memory to itself unless asked). A statement that fails is
not counted, nor are the engine's own.

### Simple queries at the speed of prepared ones, and stores that compact themselves

A simple query (psql's, pgbench's by default, any driver's that writes
its values into the text) now costs the server about what a prepared
statement's execution does. The server reads the query's shape: an
integer or string literal where a parameter would mean the same
(compared with something, assigned by SET or VALUES, listed by IN, a
LIMIT or OFFSET, an integer in arithmetic) becomes a parameter, and the
statement prepared for that shape, one of the 64 a connection keeps,
runs with the literals bound. Literals a parameter would change (in a
select list, ORDER BY or GROUP BY, a string in arithmetic, a decimal)
stay in the text, and a statement the shape cannot run runs from its
text, so results and errors are the text's: `tests/shapes.py` runs
thousands of random queries and changes against two servers, one with
`--no-shapes`, and compares every answer. pgbench's select-only ran
24,303 / 87,490 / 121,213 transactions per second with 1 / 4 / 16
clients (21,471 / 58,897 / 75,854 with `--no-shapes`).

A live database rewrites its store, as VACUUM does, once its log holds
more than `compact_ratio` changes per live row (2, plus 65,536 in all):
its file and the log an open replays stay in proportion to its rows,
not to its history. Embedded, the rewrite follows the commit that
crosses the line; the server waits for a moment with no transaction
open (holding new ones back for at most two seconds, then trying again
later). VACUUM rewrote a store of 340,000 rows and 75 MB of history in
0.55 s, to 18.6 MB, and its open went from 0.83 s to 0.15 s. A server's
`--set` values now reach every connection.

### Transactions side by side: READ COMMITTED

Sessions (`db_session_new`, `db_session_use`, and every connection of
`dsadb --serve`) run their transactions side by side. While another
session runs, an open transaction is parked: its changes leave the tables
(its inserted rows' slots stay as holes, keeping their row ids) and wait
in its session, so the others read the committed rows, and its changes
come back, in order, when its session runs again. A statement therefore
sees what was committed when it began, and its own transaction's
changes: PostgreSQL's default, READ COMMITTED.

What a parked transaction wrote stays its own until it ends. A statement
that would update or delete a row it updated or deleted, or add a key
one of the rows it wrote holds (a primary key or UNIQUE key, any version
it wrote), is undone and fails with DB_BUSY, SQLSTATE 55P03, and
`db_lock_holder` names the session to wait for; the server waits and
runs the statement again after that transaction's COMMIT or ROLLBACK, as
PostgreSQL's row locks do. Two transactions waiting for each other: the
second to ask fails with 40P01 (deadlock detected) and the other goes on.
A statement outside a transaction that writes beside parked ones runs in
a transaction of its own, so it can be checked and undone.

Some transactions keep the database until they end, the other sessions
waiting (`db_session_use` fails with DB_BUSY): a SERIALIZABLE one under
`serializable_isolation = exclusive`; one that changed the schema, ran
`LOCK TABLE`, or wrote a table that foreign keys or WITHOUT OVERLAPS
keys involve; one of more than 1,024 rows; one with an open cursor; any
in a database with assertions.
While transactions are parked, statements that change the schema wait
for them. A transaction whose changes could not come back (a key taken
meanwhile, which the holds prevent) is doomed: its statements fail with
40001 until ROLLBACK. REPEATABLE READ runs beside them too ([snapshot
isolation](#repeatable-read-beside-other-sessions-snapshot-isolation)),
and so does SERIALIZABLE ([serializable snapshot
isolation](#serializable-beside-other-sessions-serializable-snapshot-isolation)).
That is the default scheduler; `concurrency_control`
chooses an optimistic or adaptive one, and `deadlock_policy` what a
statement that meets a lock does ([schedulers](#choose-your-scheduler-pessimistic-optimistic-or-adaptive)).

The live store logs commits that overlapped: a transaction that commits
while another, begun earlier, still holds slots before its own logs them
as holes, which the other's commit fills; replay gives back the same rows
in the same slot order (`tests/concurrency.py` checks every statement
against a model of the committed rows and each session's changes, and
the slot order after reopening). pgbench's TPC-B with four clients went
from 2,658 to 4,338 transactions per second against PostgreSQL's 3,338
(see [the server](#a-server-postgresqls-protocol-dsadb---serve)).

### Column mirrors: aggregates a column at a time

An aggregate query over one table can run over arrays of the table's
INTEGER columns instead of its rows, as a column store reads them. The
first such query builds an array for each column it reads, in one pass
over the rows; the queries after it read only the arrays, a column at a
time, until a write changes the table. `SET columnar_scans = off` (or a
build with `-DDSADB_DEFAULT_COLUMNAR_SCANS=0`) keeps every query on rows.

What the arrays answer: `COUNT(*)`, and `COUNT`, `SUM`, `MIN`, `MAX` and
`AVG` of INTEGER columns; a WHERE of comparisons (`=`, `<>`, `<`, `<=`,
`>`, `>=`, `BETWEEN`) between a column, or a column modulo a constant,
and constants or parameters, joined by AND; `GROUP BY` one INTEGER
column or such a column modulo a constant, with HAVING, ORDER BY, LIMIT
and cursors over the groups. Anything else (joins, OR, other
expressions, DOUBLE or TEXT columns, DISTINCT or FILTER, tables of fewer
than 64 rows) runs on rows as before. The results are the same either
way, the groups in the same order, and a SUM past the INTEGER range fails
as it does on rows; a randomized test compares the two paths after
inserts, updates, deletes, rollbacks, savepoints, cascades, VACUUM,
ALTER TABLE and reopening, with each grouping strategy.

Median times through the Python module, a table of `id`, `grp` (100
values) and `val` (1,000 values), on rows and on the arrays:

| query | 10,000 rows | 1,000,000 rows |
| --- | --- | --- |
| `SELECT SUM(val)` | 29 µs, 9.5 µs | 18.5 ms, 0.79 ms |
| `COUNT(*) WHERE val < 1000` | 36 µs, 17 µs | 20.3 ms, 1.5 ms |
| `COUNT(*) WHERE val % 2 = 1` | 59 µs, 39 µs | 24.2 ms, 4.3 ms |
| `MIN(val), MAX(val), COUNT(*) WHERE grp < 50` | 72 µs, 28 µs | 18.2 ms, 3.8 ms |
| `SUM(val) WHERE grp = 7 AND val > 500` | 176 µs, 21 µs | 26.3 ms, 2.8 ms |
| `grp, COUNT(*), SUM(val) GROUP BY grp` | 272 µs, 38 µs | 47.9 ms, 8.4 ms |
| `val % 7, COUNT(*), SUM(grp) GROUP BY val % 7` | 418 µs, 51 µs | 52.0 ms, 8.5 ms |
| `grp, AVG(val), MIN(val), MAX(val) WHERE val < 500 GROUP BY grp` | 552 µs, 127 µs | 61.4 ms, 11.7 ms |

The trade-off with small writes: a write makes the arrays stale, and the
next aggregate query builds the columns it reads again, in one pass,
about what one scan of the rows costs. When a write comes between every
two aggregate queries, the table goes back to rows until two queries
meet with no write between them, so that pattern costs what it did
before (an insert, then a SUM of 1,000,000 rows: 21.6 ms with mirrors on, 21.5 off). The arrays are a cache under the memory
limit: an allocation that would pass the limit frees them first, so as
many rows fit with mirrors as without. The progress handler and
`statement_timeout` interrupt the array passes as they do a scan.

At the memory limit, `ROLLBACK` (and `ROLLBACK TO SAVEPOINT`) now always
runs, with a small reserve past the limit: before, a transaction whose
INSERT filled the budget could not be rolled back.

### What PostgreSQL's drivers and tools ask for

- `text ~ pattern`, `~*` (any case), `!~` and `!~*`: PostgreSQL's
  regular expression matches (`LIKE_REGEX`'s engine).
- `pg_catalog.pg_settings`, `pg_cursors`, `pg_database`, `pg_namespace`,
  `pg_tables`, `pg_views` and `pg_stat_user_tables` (also
  `pg_stat_all_tables`): the views drivers and tools read, read-only.
  `pg_stat_user_tables` counts, per table since the database opened,
  reads by scan (`seq_scan`, `seq_tup_read`) and by index (`idx_scan`),
  the rows committed by INSERT, UPDATE and DELETE (`n_tup_ins`,
  `n_tup_upd`, `n_tup_del`; a rollback's are not counted), and the live
  and dead rows.
- `SHOW` and `current_setting` answer PostgreSQL's reports:
  `server_version`, `server_version_num`, `TimeZone` (the session's,
  also `SHOW TIME ZONE`), `DateStyle`, `standard_conforming_strings`,
  `client_encoding`, `transaction_isolation`, `max_identifier_length`
  and the like. `current_database()`, `pg_backend_pid()`,
  `pg_table_is_visible()` and `pg_get_userbyid()` exist; since 1.7 the
  rest of the catalog psql's `\d` reads (see
  [Passwords](#passwords-scram-sha-256-psqls-d-and-pg_stat_statements)).
- `SET statement_timeout = ms`: a statement that runs longer (in
  processor time) is cancelled with SQLSTATE 57014 and the next one runs.
- Over the server: `LISTEN channel`, `UNLISTEN channel | *` and `NOTIFY
  channel [, 'payload']`, delivered at once outside a transaction block,
  at its COMMIT inside one and never after ROLLBACK; server-side cursors
  (psycopg's named cursors): a `DECLARE` opens its cursor as
  PostgreSQL's does, a cursor's columns are described like a portal's,
  and its query takes `$n` parameters.

### A server: PostgreSQL's protocol (`dsadb --serve`)

The `dsadb` program serves a database over PostgreSQL's
frontend/backend protocol, so psql, libpq, psycopg, pgbench, JDBC and
the other PostgreSQL clients and drivers connect to it:

```sh
./build/dsadb --database shopdb --serve --port 5433            # TCP on 127.0.0.1 and /tmp/.s.PGSQL.5433
psql -h 127.0.0.1 -p 5433 -c "SELECT count(*) FROM orders"
pgbench -h 127.0.0.1 -p 5433 -i -s 10 && pgbench -h 127.0.0.1 -p 5433 -c 16 -T 30
```

Simple and extended queries (Parse, Bind, Describe, Execute, Sync, Close,
Flush, pipelines), `$n` parameters in text or binary (a parameter with no
declared type is read as the type its use asks for, as a quoted string in
its place would be: a column it is compared with or assigned to, a
LIMIT), results in text or binary for every type (numeric, dates and
timestamps, intervals, bytea, arrays in text), command tags with their
row counts, PostgreSQL's errors with their SQLSTATE, and its transaction
rules: an error in a transaction block fails the block until ROLLBACK
(COMMIT of a failed block rolls it back), and several statements in one
simple query run as one transaction. `COPY ... FROM STDIN` and `TO
STDOUT` (psql's `\copy`, pgbench's loading, psycopg's `copy()`) work.

One thread serves every connection. Each connection has a session of its
own (`db_session_new`/`db_session_use`): its SETs, time zone, schema,
user and role, PREPAREd statements, cursors and open transaction.
Transaction blocks run side by side, READ COMMITTED as PostgreSQL's
default (see [Transactions side by
side](#transactions-side-by-side-read-committed)): a statement that needs
a row another open block wrote waits for that block's end, a deadlock
fails one of the two (40P01), and a simple query whose second statement
waits resumes there. REPEATABLE READ and SERIALIZABLE blocks run beside
the others on snapshots ([serializable](#serializable-beside-other-sessions-serializable-snapshot-isolation)).
A block that changed the schema, a SERIALIZABLE one under
`serializable_isolation = exclusive`, and a connection reading a result
it suspended hold the database until they end; settings a connection
names at startup (libpq's `options=-c name=value`, or a setting's name,
as asyncpg's `server_settings` send them) are SET in its session; `--idle-transaction-timeout MS` rolls back
and closes a connection that idles in a block. Commits run with their sync
owed (`db_set_group_commit`) and one `db_sync` pays for all the commits
of a round, whose replies wait for it: group commit. `--auth
scram-sha-256` (or `password`) asks for passwords and logs each
connection in as its role (see
[Passwords](#passwords-scram-sha-256-psqls-d-and-pg_stat_statements)).
`--host`, `--port`,
`--socket-dir`, `--no-tcp`, `--no-socket` and `--max-connections` place
it, and `--no-shapes` turns off the [shape
cache](#simple-queries-at-the-speed-of-prepared-ones-and-stores-that-compact-themselves); a server's database may use half the machine's memory unless
`--memory-limit` says otherwise. `--tls-cert` and `--tls-key` turn on TLS
([TLS](#tls-and-each-connections-temporary-tables)); without them an
SSLRequest is answered N.

pgbench against PostgreSQL 16 (1.10.0, its default scheduler, with
pg_stat_statements on; both on this 2-core VM, pgbench there too with a
thread per client, scale 1 freshly initialized, live and durable, the
median of three 5 s runs, transactions per second):

| workload | clients | DSA DB | PostgreSQL 16 |
| --- | --- | --- | --- |
| TPC-B (`BEGIN`, five statements, `END`) | 1 / 4 / 16 | 2,772 / 5,585 / 4,089 | 1,952 / 3,512 / 2,398 |
| TPC-B, prepared (`-M prepared`) | 1 / 4 / 16 | 3,056 / 5,234 / 4,005 | 2,661 / 4,369 / 3,044 |
| simple update (`-N`: no hot rows) | 1 / 4 / 16 | 4,093 / 7,578 / 10,948 | 3,370 / 7,945 / 7,847 |
| select-only (`-S`) | 1 / 4 / 16 | 27,290 / 92,123 / 139,401 | 17,941 / 97,146 / 79,311 |

1.9.0 ran TPC-B at 3,112 / 5,821 / 4,624 and select-only at 28,369 /
90,266 / 133,758 the same morning, within the runs' spread of these.

TPC-B with `--max-tries=1000` under the other schedulers (1.9.0): adaptive
3,238 / 5,603 / 4,707, optimistic 3,158 / 3,006 / 1,418 (every transaction
updates the one branch row: [schedulers](#choose-your-scheduler-pessimistic-optimistic-or-adaptive)).
1.8.0 ran 2,901 / 5,262 / 3,564 on TPC-B, 27,619 / 85,499 / 122,358 on
select-only.

Two cells are PostgreSQL's, both with four clients (by 5%), where the machine's
two cores are shared by pgbench's four threads and, on PostgreSQL's side,
its four processes, while one thread serves every DSA DB connection and
gets a smaller share (it spends most of its time in the kernel's reads
and writes, one of each a transaction). Run again back to back they held:
simple update 7,450 and 7,888 against 8,084 and 8,162, select-only 84,932
and 86,202 against 95,950 and 94,870; 1.7.0 on the same database ran
7,966 and 92,569 to 1.8.0's 7,622 and 90,547, within the runs' spread.
With pgbench on two threads, the machine's cores: select-only 92,013 /
167,689 with 4 / 16 clients against 53,723 / 77,180, simple update 7,719
/ 11,156 against 9,694 / 8,628. pg_stat_statements cost nothing
measurable (1.7.0: select-only with 4 / 16 clients 84,754 / 100,986 with
it, 84,689 / 106,762 without). Serving connections on more than one core
is on the [roadmap](docs/roadmap.md). Before 1.5 a transaction block held
the database through its client's round trips, and TPC-B with four
clients lost (1.4.1: 2,658).

### Settings: SET, SHOW and RESET of what the engine trades off

The engine's switches are settings, for a connection: `SET name =
value`, `SET LOCAL` (to the end of the transaction), `RESET name | ALL`,
`SHOW name | ALL`, `current_setting(name [, missing_ok])`,
`set_config(name, value, is_local)`, `db_set_setting`/`db_get_setting`
from C, `--set name=value` on the command line. A rollback undoes a SET
made in its transaction, as PostgreSQL's does. A build changes a default
with `-DDSADB_DEFAULT_<NAME>=value` (a structure's as a string:
`-DDSADB_DEFAULT_GROUP_MAP='"robin_hood"'`).

| setting | default | what it switches |
| --- | --- | --- |
| `synchronous_commit` | on | off: a commit returns once its log is written, synced at the next checkpoint, synchronous commit or close, or once the last sync is `wal_writer_delay` old: a system crash can lose those commits, never consistency (a killed process loses none) |
| `wal_writer_delay` | 200 | milliseconds: with synchronous_commit off, the most a crash can lose of an active database's commits |
| `checkpoint_pages` | 1024 | a live database checkpoints after a commit once its log holds this many 4 KB pages; 0 only on CHECKPOINT |
| `statement_timeout` | 0 | milliseconds of processor time a statement may run before it is cancelled (57014); 0: no limit |
| `columnar_scans` | on | off: aggregate queries read rows, never the [column mirrors](#column-mirrors-aggregates-a-column-at-a-time) |
| `track_statements` | off (a server: on) | on: pg_stat_statements counts each statement an application prepares |
| `compact_ratio` | 2 | a live database rewrites its store after a commit once its log holds more than this many changes per live row, plus 65,536 (the server: at a moment with no transaction open); 0: only on VACUUM |
| `index_order` | auto | the ordered view of an index made without `WITH (order = ...)` ([structures](#choose-your-structures-dsas-hash-maps-and-ordered-views)) |
| `index_map` | swiss | the map of an index made without `WITH (map = ...)`: swiss, robin_hood or open |
| `unique_map` | swiss | the map of a UNIQUE key or primary key made from now on: swiss, robin_hood or open |
| `join_map` | swiss | the map a hash join builds: any of the seven |
| `group_map` | swiss | the map GROUP BY gathers its groups in: any of the seven |
| `distinct_map` | swiss | the map DISTINCT, set operations and DISTINCT aggregates keep the rows seen in: any of the seven |
| `concurrency_control` | pessimistic | how this session's transactions keep the rows they wrote: pessimistic, optimistic or adaptive(hot, window) ([schedulers](#choose-your-scheduler-pessimistic-optimistic-or-adaptive)) |
| `deadlock_policy` | detect | what a statement does on a locked row: detect, no_wait, wait_die or wound_wait |
| `lock_timeout` | 0 | milliseconds a statement waits in the server for a locked row before it fails (55P03); 0: no limit |
| `hll_precision` | 12 | approx_count_distinct's sketch: 2^p one-byte registers per group (4 to 16), error about 1.04 / sqrt(2^p) |
| `join_collapse_limit` | 8 | a SELECT of up to this many base tables joined by inner and comma joins takes them in the order that costs least ([statistics](#statistics-and-the-cost-based-join-order)); 1: as written |
| `default_statistics_target` | 100 | ANALYZE samples 300 times this many rows and keeps up to this many most common values and histogram buckets per column |
| `default_transaction_isolation` | read committed | the level of a transaction that names none, and of an autocommit statement: read uncommitted, read committed, repeatable read or serializable |
| `serializable_isolation` | ssi | how SERIALIZABLE runs: ssi, beside the others with its dependencies watched ([serializable](#serializable-beside-other-sessions-serializable-snapshot-isolation)); exclusive, keeping the database until it ends |
| `max_pred_locks_per_relation` | 256 | SERIALIZABLE: past this many keys of one table read or rows written, the whole table is held |
| `predicate_lock_map` | swiss | the map a SERIALIZABLE transaction keeps its holds in: any of the seven |

With synchronous_commit off a one-row commit through the Python module
took 15 µs at the median (on: 53 to 64 µs, the fsync's). `db_sync`
makes every commit durable at once; `db_set_group_commit` leaves the
syncs owed to it, which is how the server commits.

### Small commits share pages

A commit's changes now continue the last page of the live store while it
has room, so 3,000 one-row commits take an 86 KB data file (1.1: 10.5
MB, a page each) and a checkpoint copies home the few pages they share
rather than one per commit: the longest commit, the one that runs the
checkpoint, went from 12.8 ms to under 4 ms, and the mean one-row commit
with synchronous_commit off from 45 to 20 µs. The pages' CRC-32 is
computed eight bytes a step (2 µs a page, against 10 µs a byte at a
time). A directory written by 1.1 opens and takes the new commits; 1.1
cannot open one written since (`unsupported snapshot version`).

### The complete benchmark

```sh
nix run .#benchmark-complete                 # 10,000 and 100,000 rows, every engine
nix run .#benchmark-complete -- --quick      # 1,000 rows, a minute or two
nix run .#benchmark-complete -- --full       # 1,000 to 1,000,000 rows
make bench-complete BENCH_ARGS=--quick       # without Nix: the engines found here
```

One command runs every workload against every engine and writes one
report: `report.html` (tables and charts, self-contained), `summary.md`,
`summary.csv` and the raw `results.jsonl`, under `bench/results/`. The
Nix app starts private PostgreSQL and MariaDB servers (as an unprivileged
user; as root, or if they fail to start, it runs the embedded engines
alone) and includes the native C harness. The engines are DSADB in memory,
DSADB as a paged snapshot reader, SQLite in memory, SQLite on a read-only
file, PostgreSQL and MariaDB. Sections: bulk load; key access (point,
miss, IN list, ranges, keyset pages, key joins); scans and filters;
grouping; DISTINCT; sorting and top-N; joins (key, hash, outer, self,
three-way, cross); subqueries and CTEs, recursive included; window
functions; set operations; string functions; text search (each engine's
own index: GIN, FTS5, FULLTEXT); writes (autocommit inserts,
key and range updates, delete and reinsert, upserts, MERGE, 100-row
transactions); durable commits on each engine's durable storage;
concurrent reader processes; opening a stored database; the native C
harness. Every read result is checked against the reference engine and
every write workload's end state across engines; a mismatch, an error or
a statement over `--timeout` (20 s) is reported and the run continues.
The summary gives DSADB's speed relative to each engine as the geometric
mean of the median-latency ratios. Keys are drawn at random (1.4): every
read operation binds fresh parameters (a point lookup reads a different
row each time, ranges and pages start at random places), and the writes
insert and update random ids among the existing ones, so no engine is
measured on one cached row. See [bench/README.md](bench/README.md).

### Partitioned tables

```sql
CREATE TABLE events (id INTEGER, at DATE NOT NULL, body TEXT) PARTITION BY RANGE (at);
CREATE TABLE events_2024 PARTITION OF events FOR VALUES FROM ('2024-01-01') TO ('2025-01-01');
CREATE TABLE events_2025 PARTITION OF events FOR VALUES FROM ('2025-01-01') TO ('2026-01-01');
CREATE TABLE events_rest PARTITION OF events DEFAULT;
INSERT INTO events VALUES (1, '2024-05-01', 'a');        -- read back from events_2024 too
ALTER TABLE events DETACH PARTITION events_2024;          -- a table of its own, with its rows
DROP TABLE events_rest;                                   -- and its rows
```

PostgreSQL's declarative partitioning by RANGE (several columns,
MINVALUE and MAXVALUE), LIST (NULL included) and HASH (MODULUS and
REMAINDER), with DEFAULT partitions, ATTACH and DETACH. The partitioned
table stores every row; each partition is a view of the rows within its
bound, so writes through it are checked against the bound and writes to
the table must find a partition (23514). There is no partition pruning
to gain: queries of a partition filter the table. MySQL's PARTITION BY
clauses (RANGE, LIST, HASH, KEY, COLUMNS) are read as written and their
bounds enforced, with ALTER TABLE ... DROP and TRUNCATE PARTITION.

### Dumps

```sh
dsadb --database ./data --dump > backup.sql      # or --load snapshot.db --dump
dsadb --save copy.db < backup.sql                # a new database from it
```

`--dump` writes the database as SQL: roles, schemas, types, sequences,
tables and their rows, views, routines, triggers, policies, privileges
and comments, in an order a new database accepts. The command-line tool
also reads MySQL's `DELIMITER` lines, so mysqldump's routines and
triggers load. Large dumps want `--memory-limit`.

### Indexes on expressions, and UNIQUE indexes with WHERE

```sql
CREATE UNIQUE INDEX users_email ON users (lower(email));
SELECT * FROM users WHERE lower(email) = 'ann@example.com';  -- SEARCH USING UNIQUE KEY users_email
CREATE UNIQUE INDEX one_live_name ON items (name) WHERE NOT deleted;
ALTER TABLE orders ADD COLUMN total_cents BIGINT GENERATED ALWAYS AS (qty * price_cents) STORED;
```

An index may have one expression among its parts. Its value is kept in
a hidden generated column, computed by every write, so the index is as
current as any other; equalities on the expression use it (EXPLAIN shows
it), a UNIQUE one enforces it, and statements never see the column
(`SELECT *`, INSERT without a column list, MERGE, views, information_schema,
SHOW CREATE TABLE and dumps, which show the index as it was written). A
UNIQUE index with WHERE constrains only the rows its condition keeps. An
ordinary index on more than one expression, or on an expression whose
type a column could round (DECIMAL, intervals), is accepted on its plain
columns as before; a system-versioned table takes no expression index.
`ALTER TABLE ... ADD COLUMN ... GENERATED ALWAYS AS (expr)` computes the
column for the rows already there, and generated columns can be dropped.

### Loading PostgreSQL dumps

```sh
pg_dump shop > shop.sql
dsadb --database shopdb < shop.sql
```

A plain-format pg_dump file loads as it is written: psql's
meta-commands (`\restrict`, `\connect`, ...) are skipped, `COPY ...
FROM stdin` reads the rows that follow it up to `\.` (text format, `\N`,
escapes, `{a,"b c"}` arrays), and the session settings and
`pg_catalog.set_config` change nothing. Serial columns come as
sequence defaults, `DEFAULT nextval('t_id_seq'::regclass)` or the
standard `DEFAULT NEXT VALUE FOR t_id_seq`, with `ALTER SEQUENCE ...
OWNED BY t.id` (dropping the column or table drops the sequence);
identity columns as `ALTER COLUMN ... ADD GENERATED ... AS IDENTITY
(SEQUENCE NAME ...)`, whose sequence name reaches the identity through
`setval` and `nextval`. Defaults written as expressions (`'x'::character
varying`, `(0)::numeric`, `'{}'::text[]`, `now()`) are computed once when
constant; `IN` lists deparsed as `x = ANY (ARRAY[...])` work, as `= ANY`
and `<> ALL` over any array do. `ALTER ... OWNER TO` is accepted for
every object: objects belong to their schema's owner here, and `ALTER
SCHEMA s OWNER TO r` changes that owner. `ALTER TABLE ONLY` is
`ALTER TABLE`. Not loaded: PL/pgSQL functions, PostgreSQL's own types
(`jsonb` is kept as text) and intervals mixing months with days.

### Spatial functions

```sql
CREATE TABLE shops (id INTEGER PRIMARY KEY, name TEXT, at POINT SRID 4326);
INSERT INTO shops VALUES (1, 'north', ST_GeomFromText('POINT(12.49 41.90)', 4326));
SELECT name FROM shops
WHERE ST_Within(at, ST_MakeEnvelope(12.4, 41.8, 12.6, 42.0, 4326))
ORDER BY ST_DistanceSphere(at, 'SRID=4326;POINT(12.48 41.89)');
```

Points, lines, polygons with holes, their MULTI forms and collections,
as well-known text: constructors, accessors, area, length, distance,
centroid, envelope, and DE-9IM relations (ST_Intersects, ST_Contains,
ST_Within, ST_Covers, ST_Touches, ST_Equals, ST_DWithin, MySQL's MBR
predicates), in PostGIS's and MySQL's names.

### Foreign tables

```sql
CREATE EXTENSION file_fdw;
CREATE SERVER files FOREIGN DATA WRAPPER file_fdw;
CREATE FOREIGN TABLE prices (sku TEXT, price NUMERIC(10,2)) SERVER files
  OPTIONS (filename '/data/prices.csv', format 'csv', header 'true');
SELECT p.sku, p.price FROM prices p JOIN items i USING (sku);   -- reads the file now
ALTER FOREIGN TABLE prices OPTIONS (SET filename '/data/prices-2026.csv');
```

SQL/MED's foreign tables with PostgreSQL's file_fdw: a CSV or text file
read as a table with COPY's options each time a statement reads it,
never written. Wrappers, servers and user mappings are kept as
PostgreSQL keeps them, so dumps that make them load.

### Row-level security

```sql
ALTER TABLE docs ENABLE ROW LEVEL SECURITY;
CREATE POLICY mine ON docs USING (owner = CURRENT_USER);
CREATE POLICY readable ON docs FOR SELECT USING (NOT secret);
CREATE POLICY hours ON docs AS RESTRICTIVE TO staff USING (EXTRACT(HOUR FROM LOCALTIME) BETWEEN 8 AND 18);
CREATE POLICY add ON docs FOR INSERT WITH CHECK (owner = CURRENT_USER);
```

PostgreSQL's row security. Users other than the table's owner (and the
database owner, who is never limited) read only the rows the policies
for their command and roles let through: those any permissive policy's
USING accepts and every restrictive policy's accepts, and none when no
permissive policy applies. Every read of the table counts (joins,
subqueries, views, INSERT ... SELECT, COPY ... TO); UPDATE and DELETE
change only such rows; new rows from INSERT, UPDATE and COPY ... FROM
must pass WITH CHECK (USING when a policy has no WITH CHECK), else
42501. `FORCE ROW LEVEL SECURITY` limits the table's owner too. ALTER
POLICY and DROP POLICY change them; they are kept in hidden tables, so
ROLLBACK, snapshots and the live store keep them.

### Loading MySQL dumps

```sh
mysqldump shop > shop.sql
dsadb --database shopdb < shop.sql
```

A mysqldump file loads as it is written. Its executable comments
(`/*!40101 ... */`, up to version 5.7.99) are read as SQL; its `SET
SQL_MODE=...` turns on MySQL's string syntax for the session (backslash
escapes, "double-quoted" strings, `_binary '...'`, `0x41`, `b'101'`,
`#` comments) until the dump restores the mode; `SET
FOREIGN_KEY_CHECKS=0` makes the foreign keys of the tables it creates
wait for the tables they reference, which are created later in name
order, and adds them, checking the rows, when the dump turns the checks
back on. MySQL's types (DATETIME, TINYTEXT .. LONGTEXT, LONGBLOB, JSON,
YEAR, BIT(n), SET, INT(11), UNSIGNED, ZEROFILL, CHARACTER SET latin1,
MySQL's collations), quoted defaults (`DEFAULT '0.00'`), ON UPDATE
CURRENT_TIMESTAMP (a trigger named `table_column_on_update`), KEY,
UNIQUE KEY, FULLTEXT KEY, CREATE ALGORITHM=... DEFINER=... VIEW, LOCK
TABLES, ALTER TABLE ... DISABLE KEYS and backquoted names are read too.
PostgreSQL's `SET standard_conforming_strings = off` reads backslash
escapes the same way. The MySQL syntax is rewritten into standard SQL
before it is parsed, so views and routines are stored in standard SQL.

### SHOW CREATE TABLE

```sql
SHOW CREATE TABLE orders;   -- 'orders', 'CREATE TABLE "orders" (...);\nCREATE INDEX ...'
SHOW CREATE VIEW big_orders;
```

The table's definition as this engine's SQL, which makes the same table
again: columns (types, collations, defaults, identity and generated
columns, NOT NULL), constraints (PRIMARY KEY, UNIQUE, CHECK, FOREIGN KEY
with actions), periods and system versioning, then a CREATE INDEX for
each index, separated by `;` and a new line.

### Strings read as other types

```sql
SELECT * FROM orders WHERE created >= '2024-01-01' AND total > '99.50' AND paid = 'yes';
UPDATE orders SET shipped = '2024-03-01 10:00:00' WHERE id IN ('7', '8');
```

A quoted string with no type of its own takes the type of what it meets,
as PostgreSQL's unknown-typed literals do: compared with a number,
BOOLEAN, datetime or interval column or expression (=, <, IN, BETWEEN,
and COALESCE, NULLIF, GREATEST, LEAST), in arithmetic with a number, or
assigned to such a column in INSERT, UPDATE, upserts and DEFAULT. A
string that does not read as that type is an error (22P02 for numbers),
not a false comparison.

### Full-text search

```sql
CREATE TABLE notes (id INTEGER PRIMARY KEY, body TEXT, tsv TSVECTOR);
INSERT INTO notes VALUES (1, 'The quick brown foxes', to_tsvector('english', 'The quick brown foxes'));
SELECT id, ts_rank(tsv, q) FROM notes, to_tsquery('english', 'fox & (quick | slow)') AS q WHERE tsv @@ q;
SELECT * FROM notes WHERE to_tsvector('english', body) @@ websearch_to_tsquery('english', '"brown fox" -dog');
SELECT ts_headline('english', body, to_tsquery('english', 'fox'), 'MaxWords=20, MinWords=5') FROM notes;
SELECT id, MATCH (body) AGAINST ('+quick -slow' IN BOOLEAN MODE) FROM notes;
```

PostgreSQL's text search with the `english` and `simple` configurations:
to_tsvector (the Snowball English stemmer and its stop words),
to_tsquery, plainto_tsquery, phraseto_tsquery, websearch_to_tsquery,
`@@`, ts_rank and ts_rank_cd, setweight, strip, ts_headline (MaxWords,
MinWords, ShortWord, HighlightAll, MaxFragments, StartSel, StopSel,
FragmentDelimiter), and tsvector and tsquery values. Text is split by a
port of PostgreSQL 16's default parser (its states and 23 token types:
words, numbers, versions, e-mail, hosts, URLs, paths, hyphenated words,
tags, entities), with letters and spaces as a UTF-8 locale classifies
them, and websearch_to_tsquery reads its input as PostgreSQL does; the
results equal PostgreSQL 16's on the documents, queries and random
strings of tests/fts_postgres16.txt, tests/fts_parser_postgres16.txt and
the headlines of tests/headline_postgres16.txt. MySQL's MATCH ...
AGAINST in natural language and boolean mode. `@@` searches use an index
of tsvectors (see Indexes): `CREATE INDEX ... USING GIN
(to_tsvector('english', body))` and a WHERE that searches the same
expression read only the matching rows. MATCH ... AGAINST reads every
row: FULLTEXT indexes are accepted and do not narrow it.

### COPY, LOAD DATA and INTO OUTFILE

```sql
COPY orders TO '/tmp/orders.csv' (FORMAT csv, HEADER);
COPY (SELECT id, total FROM orders WHERE total > 100) TO '/tmp/big.txt';
COPY orders FROM '/tmp/orders.csv' (FORMAT csv, HEADER MATCH, ON_ERROR ignore) WHERE total > 0;
LOAD DATA INFILE '/tmp/orders.tsv' REPLACE INTO TABLE orders IGNORE 1 LINES (id, total);
SELECT * FROM orders INTO OUTFILE '/tmp/o.csv' FIELDS TERMINATED BY ',' OPTIONALLY ENCLOSED BY '"';
```

PostgreSQL's COPY in its text and CSV formats, with DELIMITER, NULL,
HEADER [MATCH], QUOTE, ESCAPE, FORCE_QUOTE, FORCE_NOT_NULL, FORCE_NULL,
ON_ERROR and ENCODING 'UTF8' (also spelled the pre-9.0 way, `WITH CSV
HEADER`), and MySQL's LOAD DATA INFILE and SELECT ... INTO OUTFILE or
INTO DUMPFILE with FIELDS TERMINATED BY, [OPTIONALLY] ENCLOSED BY,
ESCAPED BY, LINES STARTING BY and TERMINATED BY, IGNORE n LINES, REPLACE
and IGNORE. COPY ... FROM is an INSERT: columns not listed take their
defaults, generated columns compute, identity columns take the file's
values, and checks, keys and triggers apply; a row that does not
convert fails the whole file, naming its line and column, unless
ON_ERROR ignore skips it. Values are written as PostgreSQL writes them
(booleans t and f, binary strings as \x and hex digits, arrays as
{1,2,NULL}) and read in those forms and PostgreSQL's boolean words. Only
the database owner reads and writes files; STDIN, STDOUT, PROGRAM and
the binary format are not supported.

### Vectors

```sql
CREATE TABLE items (id INTEGER PRIMARY KEY, embedding VECTOR(3));
INSERT INTO items VALUES (1, '[1, 2, 3]'), (2, '[4, 5, 6]');
SELECT id FROM items ORDER BY embedding <-> '[3, 1, 2]' LIMIT 5;
SELECT id, embedding <=> ? AS distance FROM items WHERE embedding <-> ? < 0.5;
CREATE INDEX ON items USING hnsw (embedding vector_l2_ops);
```

pgvector's vectors: a VECTOR(n) column is a DOUBLE PRECISION ARRAY[n]
and takes the text form '[1, 2, 3]' (or '{1, 2, 3}'), an array, or a
list from the Python module. `<->` is the L2 (Euclidean) distance, `<=>`
the cosine distance, `<#>` the negative inner product and `<+>` the L1
distance, between any two arrays of numbers or such strings; the
functions L2_DISTANCE, COSINE_DISTANCE, INNER_PRODUCT, L1_DISTANCE,
VECTOR_DIMS, VECTOR_NORM and L2_NORMALIZE take them too. The operators
bind more tightly than comparisons and less than `+`, as in PostgreSQL.
A nearest-neighbour query reads every row and keeps the k best: exact,
and 1.5 ms for the 10 nearest of 10,000 128-dimensional vectors. HNSW
and IVFFlat index definitions (with their operator classes and
parameters) are accepted and build an ordinary index, so the search
stays exact. Vectors of different dimensions, or with a NULL element,
are an error; a cosine distance with a zero vector is NULL. Between two
operands that are not arrays, `<=>` is MySQL's NULL-safe equality.

### DISTINCT ON

```sql
SELECT DISTINCT ON (customer_id) customer_id, id, total FROM orders ORDER BY customer_id, placed_at DESC;
```

PostgreSQL's DISTINCT ON keeps the first row of each group of rows whose
expressions are equal (NULLs equal), first by the query's ORDER BY;
without ORDER BY, any row of each group. The expressions and the ORDER BY
may name output columns or positions, and the ORDER BY need not begin
with the expressions (PostgreSQL requires it). Underneath it is
`QUALIFY ROW_NUMBER() OVER (PARTITION BY ... ORDER BY ...) = 1`.

### UPDATE ... FROM and DELETE ... USING

```sql
UPDATE accounts SET balance = balance + p.amount FROM payments p WHERE p.account_id = accounts.id AND p.day = ?;
DELETE FROM sessions s USING users u WHERE u.id = s.user_id AND u.disabled;
UPDATE accounts a JOIN payments p ON p.account_id = a.id SET a.balance = a.balance + p.amount;
DELETE s FROM sessions s LEFT JOIN users u ON u.id = s.user_id WHERE u.id IS NULL;
```

PostgreSQL's joined UPDATE and DELETE, and MySQL's UPDATE and DELETE of
joined tables: a target row changes when some row of the other items
joins it under WHERE, an UPDATE taking the values of the first such row.
MySQL's `DELETE t FROM items` and `DELETE FROM t USING items` (items
naming t, with any joins) delete the rows of t that the joined rows hold,
as `DELETE FROM t WHERE ROW_ID() IN (SELECT ROW_ID(t) FROM items ...)`;
one target table.
Triggers, RETURNING, views, transactions and the change count are an
ordinary UPDATE's or DELETE's. A SET target may name its table or alias
(`SET a.balance = ...`), in UPDATE, MERGE and ON CONFLICT. Underneath,
`SET (c, ...) = (SELECT e, ... FROM items WHERE w FETCH FIRST 1 ROW ONLY)
WHERE EXISTS (SELECT ... FROM items WHERE w)`, whose parameters bind once.

### Set-returning functions in the select list

```sql
SELECT id, UNNEST(tags) AS tag FROM posts;
SELECT GENERATE_SERIES(1, 10);
SELECT day, GENERATE_SERIES(1, quantity) AS unit FROM orders WHERE day = ?;
```

UNNEST, GENERATE_SERIES and STRING_TO_TABLE as an item of the select
list repeat each row of the FROM items once for each of their values, as
a LATERAL FROM item does. One per select list, as a whole item, outside
grouped and windowed queries.

### Other engines' functions and syntax

MySQL's LOCATE, UCASE, LCASE, SPACE, CHAR, DATABASE, CURDATE, CURTIME,
SYSDATE, ISNULL(x), UNIX_TIMESTAMP, FROM_UNIXTIME, SHA1, SHA2, CRC32,
DATE_FORMAT and STR_TO_DATE (their % formats become format models); SQL
Server's LEN, CHARINDEX, GETDATE, SYSDATETIME, NEWID, ISNULL(x, y) and
EOMONTH; PostgreSQL's LOG2, DIV, PG_TYPEOF, QUOTE_LITERAL,
QUOTE_NULLABLE, TO_TIMESTAMP(seconds), STATEMENT_TIMESTAMP and
TRANSACTION_TIMESTAMP; SQLite's UNIXEPOCH; and VERSION() and SCHEMA().
PostgreSQL's E'\n' strings and $$dollar-quoted$$ (or $tag$...$tag$)
strings; `CREATE FUNCTION f(x INT) RETURNS INT AS $$ SELECT x + 1 $$
LANGUAGE SQL IMMUTABLE STRICT` with `$1` for the first parameter; SET
search_path TO ..., SET timezone TO ... and the session settings drivers
send (client_encoding, application_name, SET NAMES, ...); CREATE
UNLOGGED TABLE and table options (WITH (fillfactor = 70), TABLESPACE,
ENGINE=InnoDB, DEFAULT CHARSET=..., WITHOUT ROWID, STRICT, ...); WITH
name AS [NOT] MATERIALIZED (...). tests/dialects.py checks them against
Python.

### Enumerated types

```sql
CREATE TYPE mood AS ENUM ('sad', 'ok', 'happy');
CREATE TABLE person (name TEXT, current_mood mood);
INSERT INTO person VALUES ('Moe', 'happy'), ('Larry', 'sad'), ('Curly', 'ok');
SELECT name FROM person WHERE current_mood > 'sad' ORDER BY current_mood;   -- Curly, Moe
ALTER TYPE mood ADD VALUE 'ecstatic' AFTER 'happy';
INSERT INTO person VALUES ('Joe', 'angry');                                -- 23514
CREATE TABLE shirts (name TEXT, size ENUM('small', 'medium', 'large'));     -- MySQL
```

PostgreSQL's enumerated types: a value is one of the labels (1 to 63
bytes each), and labels compare and sort in the order the type lists
them: ORDER BY, MIN and MAX, GROUP BY, window orders, BETWEEN, IN,
GREATEST and LEAST, comparisons between columns of the type, and with
strings and parameters, which must be labels (22P02 when not). Labels of
two different types do not compare (42883). `ALTER TYPE ... ADD VALUE
[IF NOT EXISTS] 'label' [BEFORE | AFTER 'label']` adds one; DROP TYPE
drops an unused type. The type is a domain over VARCHAR(63), so CAST,
information_schema.domains, live databases and snapshots treat it as
one. MySQL's column type `ENUM('a', 'b')` is a VARCHAR(63) checked to
hold a label; its values sort as strings. tests/enums.py compares random
types and rows with a Python model.

### Hierarchical queries (CONNECT BY)

```sql
SELECT LPAD(' ', 2 * (LEVEL - 1)) || ename AS chart, SYS_CONNECT_BY_PATH(ename, '/') AS path,
       CONNECT_BY_ROOT ename AS top, PRIOR ename AS boss, CONNECT_BY_ISLEAF AS leaf
FROM emp
START WITH mgr IS NULL
CONNECT BY PRIOR empno = mgr
ORDER SIBLINGS BY ename;
SELECT ename FROM emp START WITH ename = 'adams' CONNECT BY empno = PRIOR mgr;   -- up the chain
SELECT LEVEL FROM DUAL CONNECT BY LEVEL <= 10;                                    -- 1 to 10
SELECT empno, CONNECT_BY_ISCYCLE FROM emp START WITH empno = 1 CONNECT BY NOCYCLE PRIOR empno = mgr;
```

Oracle's hierarchical queries. START WITH picks the roots (every row
without it); CONNECT BY joins each row found to its children, with
PRIOR naming the found row's columns and LEVEL the depth (`CONNECT BY
PRIOR id = parent AND LEVEL <= 3`). Rows come depth first, siblings in
ORDER SIBLINGS BY's order (ASC or DESC, NULLs last ascending and first
descending as in Oracle, or NULLS FIRST/LAST), else by the PRIOR
columns. WHERE filters the rows after the walk. LEVEL, PRIOR c,
CONNECT_BY_ROOT c, SYS_CONNECT_BY_PATH(x, 's'), CONNECT_BY_ISLEAF and
CONNECT_BY_ISCYCLE work in the select list and the later clauses. A row
whose PRIOR columns repeat an ancestor's is a loop: an error (SQLSTATE
22000) unless NOCYCLE, which stops there and sets CONNECT_BY_ISCYCLE on
the row above it. The FROM item is one table, view or derived table;
parameters may appear in START WITH and CONNECT BY, or in WHERE. The
query becomes a recursive WITH query with SEARCH DEPTH FIRST and CYCLE,
whose recursive step is a hash join: 10,000 rows in a tree take 27 ms.
DUAL is Oracle's and MySQL's one-row table when no table has the name.
SEARCH DEPTH FIRST BY columns of recursive queries also take ASC or DESC
and NULLS FIRST or LAST. tests/hierarchical.py compares 300 random
forests, some with loops, with a Python model of Oracle's rules.

### Joins written in WHERE, and repeated correlated subqueries

```sql
SELECT c.name, SUM(o.total) FROM customer c, orders o WHERE o.customer_id = c.id GROUP BY c.name;
SELECT p.name FROM product p WHERE p.price = (SELECT MAX(price) FROM product q WHERE q.category = p.category);
```

An equality in WHERE between the columns of two FROM items joined by a
comma (or CROSS or INNER JOIN), or between a column and an expression of
another item's columns, is that join's key, as if written in ON: such a
join is now a hash join or a primary-key probe instead of a nested loop
(a 10,000-row self-join in 0.8 ms instead of 1.3 s). It stays in WHERE
when a RIGHT or FULL join follows, which could bring back rows WHERE
rejects. A correlated scalar or EXISTS subquery in a query remembers its
result for each set of outer values within one execution, when it calls
nothing that could change from row to row (RANDOM, sequences, routines)
and its outer values repeat often enough: the query above over 10,000
products in 100 categories runs the subquery 100 times (67 ms to 1.6 ms).
A correlated subquery's equalities with the outer row (`b.y = a.x AND
b.z = a.z`) all narrow one automatic index, sorted by every key, so the
order they are written in no longer matters (40 ms or 9 ms before, 8 ms
now). EXPLAIN takes PostgreSQL's options in parentheses (`EXPLAIN
(ANALYZE, BUFFERS) SELECT ...`), and VACUUM its tables and options.

### Filtered scans, and subqueries in WHERE

```sql
SELECT COUNT(*) FROM orders WHERE day = ?;
SELECT id, total FROM orders WHERE day BETWEEN ? AND ? AND status <> 'void';
SELECT COUNT(*) FROM orders o WHERE o.day = ? AND EXISTS (SELECT 1 FROM item i WHERE i.id = o.item AND i.grp = o.qty);
```

When a row must pass a comparison of a column with an INTEGER parameter
or literal (`=`, `<>`, `<`, `<=`, `>`, `>=` or BETWEEN, alone or as a
conjunct of an AND) for WHERE to pass it, a scan of a table in memory
compares the cells itself and skips the rows it rejects without running
the rest of the predicate: in plain scans, COUNT(*), aggregates without
GROUP BY, GROUP BY input and the left input of joins. Over 20,000 rows
`COUNT(*) WHERE day = ?` went from 184 µs to 82 µs and `SELECT id ...
WHERE day = ?` from 214 µs to 73 µs. A WHERE with subqueries tests its
conjuncts without one first, and an AND or OR with a subquery operand
evaluates its other operand first and stops when that decides, so the
EXISTS above runs only for the rows of that day (3.7 ms to 0.04 ms).
tests/scans.py compares random predicates, joins, aggregates and
subqueries over tables with NULLs, deleted and updated rows and INTEGER
extremes with SQLite.

### Collations

```sql
CREATE TABLE people (id INTEGER PRIMARY KEY, email VARCHAR(80) COLLATE NOCASE UNIQUE, city TEXT COLLATE NOACCENT);
INSERT INTO people VALUES (1, 'Ada@example.com', 'Zürich');
INSERT INTO people VALUES (2, 'ADA@EXAMPLE.COM', 'Bern');      -- 23505: the same email under NOCASE
SELECT id FROM people WHERE city = 'zurich';                   -- 1
SELECT id FROM people WHERE email LIKE 'ada@%';                -- 1: LIKE folds under NOCASE
SELECT name FROM staff ORDER BY name COLLATE UNICODE;          -- a, A, á, b, B ...
SELECT 'a' COLLATE "C" < 'B', 'ab  ' COLLATE RTRIM = 'ab';     -- FALSE, TRUE
CREATE COLLATION ci (provider = icu, locale = 'und-u-ks-level2', deterministic = false);
CREATE DOMAIN tag AS VARCHAR(20) COLLATE ci;
```

Five collations: `UCS_BASIC` (the default: code point order, also
`"C"`, `POSIX`, `BINARY`, `DEFAULT`, `utf8mb4_bin`), `NOCASE` (case
folded, as SQLite's NOCASE for ASCII and Unicode's simple case mapping
beyond it; `case_insensitive`, `und-u-ks-level2`, `utf8mb4_0900_as_ci`),
`NOACCENT` (canonical decomposition without combining marks, case
folded; `utf8mb4_0900_ai_ci`, `utf8mb4_general_ci`, `und-u-ks-level1`),
`RTRIM` (trailing spaces ignored, PAD SPACE) and `UNICODE` (letters,
then accents, then case with lowercase first, then code points: a
deterministic order for people; `und`, `unicode`). A column, a
domain, `ALTER COLUMN ... TYPE ... COLLATE` and `ADD COLUMN` take one;
`expr COLLATE name` gives an expression one explicitly. A comparison
uses an explicit collation, else its left operand's, else its right
operand's (a column without one does not override the other side's, as
in PostgreSQL); string functions that return their argument's text
(`||`, CONCAT, UPPER, SUBSTRING, TRIM, REPLACE, ...) keep it, and views,
derived tables and WITH queries pass a column's on. Everything that
compares strings follows it: `=` and `<`, ORDER BY, DISTINCT, GROUP BY,
MIN and MAX, joins, IN and EXISTS, set operations, window partitions,
CASE, LIKE (case- and accent-insensitive collations fold both sides),
UNIQUE constraints and primary keys, ON CONFLICT and foreign keys (under
the parent key's). Indexes over a collated column are not used for
lookups; UNIQUE maps are kept under the collation, so a primary key under
NOCASE still finds rows in one probe. `CREATE COLLATION name FROM
existing`, `(LOCALE = ..., DETERMINISTIC = ...)` with the ICU locales
these stand for, and `DROP COLLATION [IF EXISTS]`;
information_schema.collations, character_sets and
collation_character_set_applicability list them, and columns.collation_name
names a column's. Live databases, snapshots and the paged reader keep
them. tests/collations.py compares 2,100 rows of ASCII text under NOCASE,
RTRIM and BINARY with SQLite through 47 query shapes, and Unicode text
under NOCASE, NOACCENT and UNICODE with Python models of the rules.

### More statements from other engines

```sql
SELECT price::INTEGER, '2026-12-12'::DATE + 1;                        -- PostgreSQL casts
SELECT TOP 3 name FROM staff ORDER BY wage DESC;                       -- SQL Server; TOP 10 PERCENT, WITH TIES
SELECT 17 DIV 5, 17 MOD 5;                                            -- 3, 2
SELECT DECODE(grade, 'A', 'top', 'B', 'good', 'other') FROM marks;     -- Oracle
SELECT DATEADD(month, 1, d), DATEDIFF(day, a, b), ADD_MONTHS(d, -1),
       MONTHS_BETWEEN(a, b), DATE_ADD(d, INTERVAL '2' DAY), DAYNAME(d), WEEKDAY(d) FROM t;
SELECT CONCAT('n=', 42, ' at ', CURRENT_DATE), TO_HEX(255);            -- n=42 at 2026-12-12, ff
SELECT * FROM GENERATE_SERIES(DATE '2026-01-01', DATE '2026-12-01', INTERVAL '1' MONTH) AS g(d);
SELECT STRING_TO_ARRAY('a,b', ','), ARRAY_TO_STRING(ARRAY[1, 2], '-'), ARRAY_POSITION(ARRAY[5, 6], 6),
       ARRAY_APPEND(ARRAY[1], 2), ARRAY_LENGTH(ARRAY[1, 2], 1);
CREATE USER 'ana'@'localhost' IDENTIFIED BY 'x';  ALTER ROLE ana WITH LOGIN;  DROP USER IF EXISTS ana;
CREATE INDEX CONCURRENTLY t_a ON t (a) INCLUDE (b) WITH (fillfactor = 90);
ANALYZE t;  CLUSTER t;  OPTIMIZE TABLE t;
```

`x::type` is CAST(x AS type), with the type names int2, int4, int8,
tinyint, mediumint, timestamptz and timetz. `TOP n [PERCENT] [WITH
TIES]` after SELECT is FETCH FIRST (WITH TIES needs ORDER BY; TOP with
LIMIT, OFFSET or FETCH is 42601). DIV is integer division truncated
toward zero and MOD the remainder. DECODE with three or more arguments
compares as IS NOT DISTINCT FROM, so a NULL search matches NULL (with
two it is PostgreSQL's decode of encoded text). SQL Server's DATEADD and
DATEDIFF count boundaries crossed (weeks start on Sunday), MySQL's
DATEDIFF(a, b) counts days, Oracle's ADD_MONTHS keeps a month's last day
the last day, and MONTHS_BETWEEN gives whole months when both days are
the same or both are last days, else a fraction over 31 days. DATE_ADD
and ADDDATE add an interval as `+` does (a DATE and a day interval give
a TIMESTAMP, as in PostgreSQL), DATE_SUB and SUBDATE subtract one;
DAYOFWEEK (Sunday 1), WEEKDAY (Monday 0), DAYOFMONTH, WEEKOFYEAR,
DAYNAME and MONTHNAME are MySQL's. CONCAT
and CONCAT_WS take values of any type as text, as does `||` with one
string side. TO_HEX is two's complement for negative numbers (32 bits
for INTEGER, 64 for BIGINT). GENERATE_SERIES also counts dates and
timestamps by an interval (dates by whole days). CREATE USER, DROP USER
and ALTER USER/ROLE are the role statements (`'name'@'host'` names the
role; login options are accepted and ignored). ANALYZE, CLUSTER and
OPTIMIZE TABLE check their tables and have nothing to do; INCLUDE
columns must exist, and CONCURRENTLY and WITH options are accepted.
tests/compat.py compares 3,600 writes with SQLite and the date
functions, TO_HEX and TOP with Python.

### Format models

```sql
SELECT TO_CHAR(TIMESTAMP '2026-12-12 13:05:09', 'FMDay, DDth FMMonth YYYY HH12:MI AM');
-- Saturday, 12th December 2026 01:05 PM
SELECT TO_CHAR(DATE '2026-12-12', 'IYYY-"W"IW-ID "day" DDD "Q"Q');   -- 2026-W50-6 day 346 Q4
SELECT TO_CHAR(1234567.891, 'FM9,999,999.00'),                      -- 1,234,567.89
       TO_CHAR(-42, 'S000'), TO_CHAR(-7, '9999PR');                 -- -042, <   7>
SELECT TO_DATE('12/12/2026', 'DD/MM/YYYY'),                         -- 2026-12-12
       TO_TIMESTAMP('2026-12-12 13:05', 'YYYY-MM-DD HH24:MI'),
       TO_NUMBER('-1,234.50', 'S9,999.99');                         -- -1234.50
```

Oracle's and PostgreSQL's format models. For datetimes: YYYY, YYY, YY,
Y, IYYY, MM, MONTH, MON, DD, DDD, D, ID, DAY, DY (each name in the case
it is written: MONTH, Month or month), IW, WW, Q, J, CC, HH24, HH12, HH,
MI, SS, SSSS, MS, US, FF1 to FF6, AM/PM and A.M./P.M., TZH, TZM and OF;
FM turns padding off and on, TH or th adds an ordinal suffix, and
"quoted" text is copied. For numbers: 9 and 0, `.` or D, `,` or G, S
(at either end), MI, PL, SG, PR and FM; a number too wide for its model
prints as #s. TO_DATE and TO_TIMESTAMP read the same fields back: text
that does not match the model is 22007, an impossible date 22008
(`TO_DATE('31/02/2026', 'DD/MM/YYYY')`). tests/formats.py compares 4,500
values with Python's datetime and decimal.

### UUIDs

```sql
CREATE TABLE accounts (id UUID PRIMARY KEY DEFAULT gen_random_uuid(), name VARCHAR(20));
INSERT INTO accounts (name) VALUES ('ada'), ('grace');   -- each row its own id
```

`UUID` is PostgreSQL's type name for VARCHAR(36). `DEFAULT
GEN_RANDOM_UUID()` (or `UUID()`, `UUID_GENERATE_V4()`) on any character
column of 36 or more gives each row a version 4 UUID of its own, whether
the INSERT leaves the column out, writes DEFAULT, or comes through
INSERT ... SELECT, MERGE or an upsert; ADD COLUMN gives every existing
row its own. information_schema shows the default as
`GEN_RANDOM_UUID()`.

### PIVOT and UNPIVOT

```sql
SELECT * FROM sales PIVOT (SUM(amount) FOR quarter IN ('Q1', 'Q2', 'Q3'));
SELECT * FROM (SELECT region, quarter, amount FROM sales)
  PIVOT (SUM(amount) AS total, COUNT(*) AS n FOR quarter IN ('Q1' AS q1, 'Q2' AS q2));
SELECT * FROM readings UNPIVOT (value FOR sensor IN (t1, t2, t3 AS 'outside'));
SELECT * FROM wide UNPIVOT INCLUDE NULLS ((lo, hi) FOR band IN ((a_lo, a_hi) AS 'a', (b_lo, b_hi) AS 'b'));
```

PIVOT follows the FROM items it reads (the first ones, joined by JOIN):
the columns the clause does not name group the rows, and each aggregate
gives one column per IN value, its rows those whose FOR column equals the
value. A single aggregate's columns take the values' names (a string's
characters, `AS name`, or SQL Server's bare and bracketed names, which are
values too); several take `value_aggregate`. An aggregate may keep its
FILTER; `FOR (a, b) IN ((1, 'x') AS ax, ...)` compares rows. UNPIVOT makes
one row per input row and IN item, the item's literal (by default its
column names, joined by `_`) in the FOR column and its columns in the
value columns; rows whose values are all NULL are left out unless
INCLUDE NULLS. The result is a derived table named by the alias after the
clause, else by the FROM item's; it joins, nests and takes WHERE, GROUP
BY and ORDER BY like any other. The clause cannot contain parameters
(the FROM items can).

### Materialized views

```sql
CREATE MATERIALIZED VIEW totals AS
  SELECT region, SUM(amount) AS total FROM sales GROUP BY region;
CREATE INDEX totals_region ON totals (region);
REFRESH MATERIALIZED VIEW totals;
CREATE MATERIALIZED VIEW later (r, t) AS SELECT region, amount FROM sales WITH NO DATA;
DROP MATERIALIZED VIEW IF EXISTS later;
```

A materialized view keeps its query's rows as a table of its name, read
and indexed like one; `REFRESH` runs the query again in place of the
rows (`WITH NO DATA` empties it), and nothing else changes it (INSERT,
UPDATE, DELETE, MERGE, TRUNCATE, ALTER TABLE and DROP TABLE fail with
42809). CREATE, REFRESH and DROP each commit or roll back as one, inside
a transaction or as their own; the query is read in the view's schema
and with the session's privileges each time. information_schema.tables
lists the view as `MATERIALIZED VIEW`. The definition lives in a hidden
table, so snapshots, live databases and readers keep it. Not done:
incremental refresh, and dependencies (dropping a table the query reads
leaves the rows; REFRESH then fails).

### COMMENT ON

```sql
COMMENT ON TABLE orders IS 'one row per order';
COMMENT ON COLUMN orders.total IS 'in cents';
COMMENT ON FUNCTION net(INTEGER) IS 'after tax';
COMMENT ON INDEX orders_day IS NULL;              -- removes it
SELECT object_name, object_type, column_name, comment FROM information_schema.comments;
```

Tables, views, materialized views, columns, schemas, sequences,
functions and procedures, triggers, domains and indexes take a comment,
set by the owner of the object's schema. Comments follow renames, go
with drops and with ROLLBACK, persist like the catalog, and show in
`information_schema.comments` (an extension: the standard has no
comments), `SHOW TABLES` and `DESCRIBE`.

### Statements from other engines

```sql
SHOW TABLES;  SHOW TABLES FROM shop LIKE 'o%';  SHOW SCHEMAS;
DESCRIBE orders;  SHOW COLUMNS FROM orders;  SHOW INDEXES FROM orders;
CREATE DATABASE shop;  USE shop;  DROP DATABASE shop;      -- schemas
CREATE TABLE t (id INTEGER AUTO_INCREMENT PRIMARY KEY, v TEXT);
CREATE TABLE u (id SERIAL PRIMARY KEY, n BIGINT);
INSERT INTO t VALUES (DEFAULT, 'a');                        -- numbered
INSERT IGNORE INTO t VALUES (1, 'b');  INSERT OR IGNORE INTO t VALUES (1, 'b');
REPLACE INTO t VALUES (1, 'c');        INSERT OR REPLACE INTO t VALUES (1, 'c');
INSERT INTO stock VALUES (1, 5) ON DUPLICATE KEY UPDATE qty = stock.qty + VALUES(qty);
BEGIN; LOCK TABLE t IN EXCLUSIVE MODE NOWAIT; SELECT * FROM t WHERE id = 1 FOR UPDATE SKIP LOCKED; COMMIT;
```

Functions people reach for: `MD5(s)` gives hex text and `SHA256(s)` a
binary string (`HEX(SHA256(s))` for text); `RANDOM()` and `RAND()` a
DOUBLE in [0, 1); `GEN_RANDOM_UUID()`, `UUID()` and `UUID_GENERATE_V4()`
a random version 4 UUID; `NOW()` is CURRENT_TIMESTAMP, `STRPOS(s, t)`
and `INSTR(s, t)` are POSITION(t IN s), `DATE_PART('year', d)` is
EXTRACT(YEAR FROM d).

SHOW and DESCRIBE are queries of information_schema (DESCRIBE's columns:
name, type, nullability, default, key, identity or generation, comment;
an unknown table is 42P01); `SHOW search_path`, `SHOW TRANSACTION
ISOLATION LEVEL` and `SHOW server_version` answer too. A database is a
schema: CREATE DATABASE creates one, USE sets it, DROP DATABASE drops it
with its objects. AUTO_INCREMENT (MySQL) and AUTOINCREMENT (SQLite) name
the numbering an INTEGER or BIGINT primary key has already; elsewhere
they are 42601. DEFAULT for such a key numbers the row as leaving it out
does; NULL is still 23502. SERIAL, BIGSERIAL and SMALLSERIAL are identity
columns BY DEFAULT, as in PostgreSQL. INSERT IGNORE and INSERT OR IGNORE
skip rows whose key is taken (ON CONFLICT DO NOTHING); REPLACE and
INSERT OR REPLACE replace them, every column from the new row (defaults
for the ones it leaves out) but identity and generated columns; ON
DUPLICATE KEY UPDATE is DO UPDATE on the primary key, with VALUES(c)
the value proposed for c. A transaction already holds every lock, as one
writer runs at a time: LOCK TABLE (any mode, NOWAIT, in a transaction:
25P01 outside one), MySQL's LOCK TABLES and UNLOCK TABLES, and the
locking clauses of queries (FOR UPDATE, NO KEY UPDATE, SHARE and KEY
SHARE, with OF, NOWAIT or SKIP LOCKED, and LOCK IN SHARE MODE) check
their tables and wait for nothing.

### Table functions

```sql
CREATE FUNCTION staff(d INTEGER)
  RETURNS TABLE (who VARCHAR(20), wage DECIMAL(10,2))
  READS SQL DATA
  RETURN TABLE (SELECT name, pay FROM emp WHERE dept = d);

SELECT * FROM TABLE (staff(10)) AS s;
SELECT d.title, s.who FROM dept AS d, staff(d.id) AS s;      -- per department
SELECT d.title, s.who FROM dept AS d LEFT JOIN staff(d.id) AS s ON TRUE;
```

A function that `RETURNS TABLE (...)` (T326) is read in FROM, as
`TABLE (f(args))` or `f(args)`, with an optional alias and column names
(the function's name and columns otherwise). Its arguments may read the
FROM items before the call, as LATERAL does, and its body runs again
only when they change. Arguments are assigned to the parameters and rows
to the declared columns, so types convert and lengths are checked; with
RETURNS NULL ON NULL INPUT a NULL argument gives no rows. The body is one
query (`RETURN TABLE (query)` or `RETURN query`); it may use set
operations, derived tables and other table functions over the
parameters. information_schema.routines shows data_type `TABLE`, and
information_schema.parameters lists the columns as OUT.

Set operation inputs read the queries around the compound too:
`EXISTS (SELECT ... WHERE x = t.a UNION SELECT ... WHERE y = t.b)`
correlates, as do INTERSECT, EXCEPT, grouping sets and recursive arms.

### Overloaded routines

```sql
CREATE FUNCTION describe(x INTEGER) RETURNS VARCHAR(20) RETURN 'integer';
CREATE FUNCTION describe(x VARCHAR(20)) RETURNS VARCHAR(20) RETURN 'text';
CREATE FUNCTION describe(x INTEGER, y INTEGER) RETURNS VARCHAR(20) RETURN 'pair';
SELECT describe(1), describe('a'), describe(1, 2);
DROP FUNCTION describe(VARCHAR(20));
```

Functions may share a name when their parameters differ, procedures when
their parameter counts differ (T341). A call takes the overload its
arguments' types fit best, CALL the procedure with as many parameters;
DROP names the parameter types (or the specific name, `name#n`) when the
name is overloaded.

### Subqueries in CHECK

```sql
CREATE TABLE items (id INTEGER PRIMARY KEY,
                    code VARCHAR(5) CHECK (code IN (SELECT code FROM codes)));
ALTER TABLE tree ADD CONSTRAINT rooted
  CHECK (parent IS NULL OR EXISTS (SELECT 1 FROM tree AS t WHERE t.id = tree.parent));
```

A CHECK may read other rows and tables (F671). It is checked as each data
change statement ends: over its whole table when the statement changed a
table the condition reads, over the added rows when the statement only
added rows to the table; a violation (23514) undoes the statement. Tables
such a CHECK reads cannot be dropped or renamed while it does.

### Modules

```sql
CREATE MODULE payroll
  PROCEDURE raise_pay(IN d INTEGER, IN pct INTEGER) MODIFIES SQL DATA
    UPDATE emp SET pay = pay * (100 + pct) / 100 WHERE dept = d;
  FUNCTION payroll_total(d INTEGER) RETURNS DECIMAL(10,2) READS SQL DATA
    RETURN (SELECT SUM(pay) FROM emp WHERE dept = d);
END MODULE;
CALL raise_pay(10, 5);
DROP MODULE payroll RESTRICT;
```

A module (SQL/PSM P001) creates its procedures and functions together, in
its schema, and they are called like any routine; DROP MODULE drops them
together (RESTRICT refuses while something still uses one), and they
cannot be dropped or replaced one by one. information_schema.modules and
routines.module_name describe them.

### Result sets from procedures

```sql
CREATE PROCEDURE report(IN d INTEGER) READS SQL DATA DYNAMIC RESULT SETS 2
BEGIN
  DECLARE totals CURSOR WITH RETURN FOR
    SELECT dept, COUNT(*) AS n FROM emp GROUP BY dept ORDER BY dept;
  DECLARE people CURSOR WITH RETURN FOR
    SELECT name FROM emp WHERE dept = d ORDER BY name;
  OPEN totals;
  OPEN people;
END;
CALL report(10);            -- two results: totals, then people
```

A procedure returns the WITH RETURN cursors still open as it ends (T471),
in the order they opened and at most as many as DYNAMIC RESULT SETS says,
each from the first row it has not fetched. In C, the first is the CALL
statement's result after `db_execute` (after the OUT parameters' row,
when there are OUT parameters), and `db_next_result(stmt)` moves to the
next until it returns DB_DONE; SQL/CLI's SQLMoreResults does the same, the
shell prints them one after another, and in Python
`db.results("CALL report(10)")` returns a list of row lists.

### Named arguments, schema and dynamic statements in procedures

```sql
CREATE PROCEDURE build(IN n INTEGER) BEGIN
  DECLARE i INTEGER DEFAULT 0;
  CREATE TABLE built (x INTEGER PRIMARY KEY, y INTEGER);
  WHILE i < n DO
    SET i = i + 1;
    EXECUTE IMMEDIATE 'INSERT INTO built (x) VALUES (' || CAST(i AS VARCHAR(5)) || ')';
  END WHILE;
  UPDATE built SET y = x * 10;
END;
CALL build(n => 4);
```

CALL takes named arguments (`name => value`, T521) after any positional
ones. A procedure's body may contain SQL-schema statements (T651); its
statements then compile when they run, since what they name may not
exist before. `EXECUTE IMMEDIATE value` (T652) runs a statement built at
run time in the routine's scope: not a query (42601), not transaction
control (2D000), not NULL (22004), and within the routine's data access
indication (schema statements need MODIFIES SQL DATA; functions contain
none). Routines with compound bodies may call each other in cycles
(T655): a call of a routine not created yet resolves when it runs.

### SQL/CLI

```c
#include <sqlcli.h>                  /* cc app.c -ldsadb-cli -ldsadb -ldsa -lm */
SQLHENV env; SQLHDBC dbc; SQLHSTMT stmt; SQLINTEGER id, n; SQLCHAR name[32];
SQLAllocHandle(SQL_HANDLE_ENV, SQL_NULL_HANDLE, &env);
SQLAllocHandle(SQL_HANDLE_DBC, env, &dbc);
SQLConnect(dbc, (SQLCHAR *)"live:/var/lib/app", SQL_NTS, NULL, 0, NULL, 0);
SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt);
SQLPrepare(stmt, (SQLCHAR *)"SELECT name FROM t WHERE id = ?", SQL_NTS);
SQLBindParameter(stmt, 1, SQL_PARAM_INPUT, SQL_C_INTEGER, SQL_INTEGER, 0, 0, &id, 0, NULL);
SQLBindCol(stmt, 1, SQL_C_CHAR, name, sizeof(name), &n);
id = 7; SQLExecute(stmt);
while (SQLFetch(stmt) != SQL_NO_DATA) puts((char *)name);
```

The Call-Level Interface of ISO/IEC 9075-3 over the C API, in its own
library (`libdsadb-cli.a`, `include/sqlcli.h`), as its routine names are
the standard's: environment, connection and statement handles;
SQLConnect (a server name of `:memory:`, `live:DIR`, `reader:DIR`,
`snapshot:FILE`, `paged:FILE`, or a live directory); SQLPrepare,
SQLExecute and SQLExecDirect; input parameters bound to C buffers read at
each execution (CHAR, INTEGER, SMALLINT, DOUBLE, REAL, BIT and BINARY
buffers to any SQL type, with SQL_NTS and SQL_NULL_DATA indicators);
SQLNumResultCols, SQLDescribeCol and SQLColAttribute; SQLBindCol,
SQLFetch and forward-only SQLFetchScroll; SQLGetData in pieces;
conversions with the standard's SQLSTATEs (01004 truncation, 01S07
fractional truncation, 22002, 22003, 22018); SQLRowCount; SQLGetDiagRec,
SQLGetDiagField and SQLError with the engine's SQLSTATEs; autocommit off
(statements then run in a transaction SQLEndTran ends; disconnecting with
it open is 25000); SQLGetInfo and SQLGetFunctions; and the catalog
functions SQLTables, SQLColumns and SQLPrimaryKeys over information_schema.
Not provided: descriptor handles, data at execution (SQLPutData),
scrollable cursors, output parameters. `db_column_type` gives a prepared
result column's type for SQLDescribeCol. tests/sqlcli.c checks it.

### Latency against SQLite, PostgreSQL and MariaDB

The current figures are under [Performance](#performance). Each engine
runs a case in three turns, the engines alternating (`--rounds`), so that
a server's background flushing or another process on the machine falls on
every engine alike rather than on one engine's window. A count of orders
on one day that have a matching item (`WHERE o.day = ? AND EXISTS (...)`),
the one case 0.99.7 lost (3.7 ms against SQLite's 0.24 ms), takes 0.04 ms:
the subquery runs only for the rows of that day.

Counted in instructions (callgrind, 10,000 rows), DSADB does the same
work with 2 to 10 times fewer than SQLite: a CASE over every row takes
326 per row against 703, `COALESCE(NULLIF(...))` 278 against 676, a
GROUP BY of 100 groups 524 against 2,395. The paths behind this (fast
filters, register programs, branch-free CASE and COALESCE, inline
aggregates, EXISTS answered from automatic indexes, a log that reuses
its blocks, and the rest) are listed in [CHANGELOG.md](CHANGELOG.md) and
in [docs/architecture.md](docs/architecture.md); tests/fast_paths.py and
tests/expressions.py check them against SQLite or the general path.

### Conformance metadata

```sql
SELECT feature_id, sub_feature_id, feature_name, sub_feature_name
  FROM information_schema.sql_features WHERE is_supported = 'NO';
SELECT * FROM information_schema.sql_parts;
SELECT * FROM information_schema.sql_implementation_info;   -- DBMS NAME, DBMS VERSION, ...
SELECT * FROM information_schema.sql_sizing;                -- identifier and column limits
```

`information_schema.sql_features` lists the SQL:2023 features and
subfeatures by their identifiers (E011, F312, T321-04 ...) with whether
this version supports them: all of Core SQL and some 130 optional
features are marked supported, and a feature only when all of its listed
subfeatures are; the notable gaps (collations, distinct and structured
types, row types, routine overloading, SQL modules, JSON, XML) are
listed as unsupported. `sql_parts` gives the parts of the
standard, `sql_implementation_info` the DBMS name and version,
identifier case, default isolation and null collation, and `sql_sizing`
the limits (identifiers of 63 bytes, 64 columns in a table or a select
list, the statement size the database was opened with). tests/conformance.py
runs a statement for supported features it names and checks that some
unsupported ones fail.

### Functions with SQL/PSM bodies

```sql
CREATE FUNCTION fib(n INTEGER) RETURNS BIGINT DETERMINISTIC
BEGIN
  DECLARE a BIGINT DEFAULT 0;
  DECLARE b BIGINT DEFAULT 1;
  DECLARE t BIGINT;
  WHILE n > 0 DO
    SET t = a + b; SET a = b; SET b = t; SET n = n - 1;
  END WHILE;
  RETURN a;
END;
CREATE FUNCTION owner_of(k INTEGER) RETURNS VARCHAR(20) READS SQL DATA
BEGIN
  DECLARE o VARCHAR(20);
  DECLARE CONTINUE HANDLER FOR NOT FOUND SET o = 'nobody';
  SELECT owner INTO o FROM accounts WHERE id = k;
  RETURN o;
END;
SELECT id, fib(id), owner_of(id) FROM accounts WHERE owner_of(id) <> 'nobody';
```

A function's body may be any SQL/PSM statement instead of `RETURN
value` (SQL:2023 Part 4): everything a procedure body may hold, except
changes to data, plus `RETURN value`, which ends it. Such a function is
called anywhere an expression may be (select lists, WHERE, GROUP BY,
ORDER BY, VALUES, SET, other routines), once per row; its arguments are
assigned to the parameters' types, its RETURN value to the result type
(22001, 22003), and a call that ends without RETURN fails with 2F005.
It may call itself and procedures; neither may change data while it
runs (2F002, also when CREATE FUNCTION sees a data change). Each call
site compiles the body once per execution of its statement and reuses
it for every row, so a function over a large table costs a few
microseconds a call. `RETURN value` bodies are still inlined into the
calling statement, as before.

### Procedures and SQL/PSM

```sql
CREATE PROCEDURE transfer(IN src INTEGER, IN dst INTEGER, IN amount DECIMAL(10,2), OUT remaining DECIMAL(10,2))
  MODIFIES SQL DATA
BEGIN ATOMIC
  DECLARE have DECIMAL(10,2);
  DECLARE EXIT HANDLER FOR SQLSTATE '23514'
    RESIGNAL SET MESSAGE_TEXT = 'balance cannot go negative';
  SELECT balance INTO have FROM accounts WHERE id = src;
  IF have < amount THEN
    SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT = 'insufficient funds';
  END IF;
  UPDATE accounts SET balance = balance - amount WHERE id = src;
  UPDATE accounts SET balance = balance + amount WHERE id = dst;
  SET remaining = have - amount;
END;
CALL transfer(1, 2, 30, NULL);             -- one row: remaining

CREATE PROCEDURE totals(OUT report VARCHAR(200))
BEGIN
  DECLARE n INTEGER DEFAULT 0;
  SET report = '';
  each: FOR a AS SELECT id, balance FROM accounts ORDER BY id DO
    SET n = n + 1;
    IF a.balance > 100 THEN ITERATE each; END IF;
    SET report = report || CAST(id AS VARCHAR(10)) || ' ';
  END FOR each;
END;
```

`CREATE [OR REPLACE] PROCEDURE name ([IN | OUT | INOUT] param type, ...)
[characteristics] body` and `DROP PROCEDURE` (SQL:2023 11.60, 11.62),
`CALL name (arguments)` (15.1) and SQL/PSM (Part 4) bodies. The
characteristics are `LANGUAGE SQL`, `[NOT] DETERMINISTIC`, `NO SQL`,
`CONTAINS SQL`, `READS SQL DATA`, `MODIFIES SQL DATA`, `SPECIFIC name`,
`PARAMETER STYLE SQL`, `DYNAMIC RESULT SETS 0` and `{NEW | OLD} SAVEPOINT
LEVEL`. A body is one statement, usually `[label:] BEGIN [[NOT] ATOMIC]
declarations statements END [label]`, whose declarations are variables
(`DECLARE a, b type [DEFAULT value]`), conditions (`DECLARE c CONDITION
[FOR SQLSTATE 'xxxxx']`), cursors (`DECLARE c CURSOR FOR query`) and
handlers (`DECLARE {CONTINUE | EXIT | UNDO} HANDLER FOR {SQLSTATE
'xxxxx' | condition | SQLEXCEPTION | SQLWARNING | NOT FOUND}, ...
statement`). The statements are `SET v = value` and `SET (a, b) =
(row)`, `SELECT ... INTO v, ...`, INSERT, UPDATE, DELETE, MERGE and
TRUNCATE, `CALL`, `IF ... THEN ... ELSEIF ... ELSE ... END IF`, both
`CASE` statements (20000 when nothing matches and there is no ELSE),
`[label:] LOOP`, `WHILE ... DO`, `REPEAT ... UNTIL`, `FOR [name AS] query
DO ... END FOR`, `LEAVE label`, `ITERATE label`, `OPEN`, `FETCH [NEXT]
[FROM] c INTO ...` and `CLOSE`, `SIGNAL` and `RESIGNAL [SQLSTATE 'xxxxx'
| condition] [SET MESSAGE_TEXT = value]`, and `GET [CURRENT | STACKED]
DIAGNOSTICS` with ROW_COUNT and NUMBER, or `CONDITION 1` with
RETURNED_SQLSTATE, MESSAGE_TEXT, MESSAGE_LENGTH, CLASS_ORIGIN and
SUBCLASS_ORIGIN.

A name that no column binds is a variable or parameter, the innermost
first: a column of a table hides a variable of its name, and `label.v`
or `procedure.param` names one explicitly; a FOR loop's columns are
variables of its body, also as `name.column`. Values are assigned as an
INSERT stores them (22001, 22003). When a statement raises an exception
or a completion condition, the innermost block with a handler for it
runs its most specific one (an SQLSTATE or condition before the general
classes) in that block's context: CONTINUE goes on after the statement,
EXIT leaves the block, UNDO undoes the block's changes first (it needs
BEGIN ATOMIC); an unhandled exception ends the call, and an unhandled
completion condition, such as SELECT INTO or FETCH finding no row
(02000), is noted and passed over. SELECT INTO with more than one row
fails with 21000, cursor misuse with 24000, RESIGNAL outside a handler
with 0K000, stacked diagnostics outside one with 0Z002.

CREATE PROCEDURE compiles every statement, so a misspelled name or a
missing table is reported then; a procedure may call itself, and calls
nest up to 32 deep. CALL returns one row with the final values of the
OUT and INOUT parameters, named after them, and no row when there are
none; inside a routine an OUT argument must be a variable. A call is
one statement: in autocommit it is a transaction, and a call that fails
inside a transaction undoes all it did. Queries that a FOR loop or a
cursor reads are read whole when they open, so later assignments and
changes do not alter them. A routine that says READS SQL DATA or
CONTAINS SQL cannot change (2F002) or read (2F004) SQL data, nor call a
procedure that would; one that says nothing may do both. CALL needs
EXECUTE (`GRANT EXECUTE ON PROCEDURE p`), and the body runs with the
privileges of the procedure's schema owner. Triggers may CALL
procedures. Procedures are catalog entries like functions, listed in
`information_schema.routines` (`PROCEDURE`) and `parameters` with
`parameter_mode`; the CLI keeps the semicolons of a body together. Not
done: dynamic result sets, savepoint levels, scrollable cursors in
routines, and SQLWARNING conditions, which nothing raises yet.

### Roles and privileges

```sql
CREATE SCHEMA shop AUTHORIZATION ann;      -- ann owns shop and what is in it
CREATE ROLE clerk;                          -- the creator holds it WITH ADMIN OPTION
GRANT SELECT, INSERT (id, qty) ON stock TO clerk;
GRANT clerk TO bob;
GRANT USAGE ON SEQUENCE ticket TO PUBLIC;
GRANT EXECUTE ON FUNCTION price TO bob WITH GRANT OPTION;
SET SESSION AUTHORIZATION 'bob';
SELECT * FROM stock;                        -- 42501: clerk is not enabled yet
SET ROLE clerk;
SELECT id, qty FROM stock;                  -- bob, PUBLIC and clerk's privileges
REVOKE SELECT ON stock FROM clerk CASCADE;  -- RESTRICT (the default) refuses to strand grants
```

Privileges follow SQL:2023 4.41, 12 and 19.2-19.3. A session acts as
its user, PUBLIC, and its current role with every role that role
contains; roles granted to the user are enabled by `SET ROLE`, which
takes a role granted to the user or to PUBLIC, directly or through
another role (0P000 otherwise), and `SET ROLE NONE` or `SET SESSION
AUTHORIZATION` drop it. The database owner `dsadb`, the user a session
starts as, holds every privilege. A schema's owner (its AUTHORIZATION)
owns the schema's objects and alone creates, changes or drops objects
in it, as user or through an enabled role; `public` is `dsadb`'s, and
only `dsadb` creates a schema for someone else. Temporary tables are
their session's.

`CREATE ROLE r [WITH ADMIN CURRENT_USER | CURRENT_ROLE]`, `DROP ROLE r`
(with ADMIN OPTION on r; 2BP01 while r owns a schema), `GRANT r, ... TO
grantee, ... [WITH ADMIN OPTION] [GRANTED BY CURRENT_USER |
CURRENT_ROLE]` and `REVOKE [ADMIN OPTION FOR] r FROM ...`. `GRANT
privileges ON [TABLE] t | SEQUENCE s | DOMAIN d | FUNCTION f | ROUTINE f
TO grantee, ... [WITH GRANT OPTION] [GRANTED BY ...]`, with SELECT,
INSERT, UPDATE, DELETE, REFERENCES and TRIGGER on tables and views
(SELECT, INSERT, UPDATE and REFERENCES also for listed columns), USAGE
on sequences and domains, EXECUTE on functions, and ALL PRIVILEGES for
every one the grantor may grant; `REVOKE [GRANT OPTION FOR] ... FROM
... [RESTRICT | CASCADE]`. A grant needs the privilege WITH GRANT
OPTION, held by the session, or by the current role with `GRANTED BY
CURRENT_ROLE`. A grant stays only while a chain of grant options leads
back to the object's owner: REVOKE RESTRICT fails with 2BP01 if it
would leave grants without one, CASCADE revokes them, and DROP ROLE
always does. Dropping an object revokes its privileges and renaming it
or its columns carries them along, in the same transaction.

Each statement is checked when it runs: SELECT on every column it reads
(RETURNING and WHERE included), INSERT or UPDATE on the columns it
writes, DELETE (also for TRUNCATE), what MERGE's actions do, REFERENCES
on a foreign key's parent columns, TRIGGER on a trigger's table, USAGE
on the sequences and domains it uses and EXECUTE on the functions it
calls. A view's query, a function's body, a trigger, an assertion and
a domain's constraint run with the rights of their schema's owner, so a
view grants what it shows and no more; a change through a view
needs the privilege on the view, and the view's owner needs it on the
table. Missing privileges fail with `DB_DENIED`, SQLSTATE 42501;
GRANTED BY CURRENT_ROLE without a role with 0L000, an inapplicable
privilege or a role cycle with 0LP01, and a role named PUBLIC, dsadb,
NONE or _SYSTEM with 42939. Roles and grants are transactional and
persist in snapshots, live logs and paged reads.

`information_schema` has `table_privileges`, `column_privileges`,
`usage_privileges`, `routine_privileges`, `role_table_grants`,
`applicable_roles`, `enabled_roles` and
`administrable_role_authorizations`, each with the grants made to or by
the session's identifiers (all of them for `dsadb`); its other views
list only objects the session owns or holds a privilege on.
`with_hierarchy` is YES for SELECT, which covers what WITH HIERARCHY
OPTION would. An embedded database has no login: `SET SESSION
AUTHORIZATION` takes any user name, so privileges guard a cooperating
application's users from each other's mistakes, not from code in the
same process. Not done: dropping the views and routines a revoked
privilege leaves without rights (they fail when used instead),
privileges on character sets, collations and transliterations, and
UNDER.

### Arrays and multisets

```sql
CREATE TABLE post (id INTEGER PRIMARY KEY, tags VARCHAR(20) ARRAY[8], votes INTEGER MULTISET);
INSERT INTO post VALUES (1, ARRAY['sql', 'c89'], MULTISET[5, 3, 5]);
UPDATE post SET tags[3] = 'dsa' WHERE id = 1;            -- extends the array, up to 8
SELECT tags[1], CARDINALITY(tags), 5 MEMBER OF votes, SET(votes) FROM post;
SELECT p.id, t.tag, t.n FROM post AS p, UNNEST(p.tags) WITH ORDINALITY AS t(tag, n);
SELECT ARRAY_AGG(id ORDER BY id), COLLECT(id), FUSION(votes) FROM post;
SELECT votes MULTISET UNION ALL MULTISET[1] FROM post WHERE MULTISET[5] SUBMULTISET OF votes;
```

Arrays and multisets of any predefined type are column, domain,
parameter, function and result types (SQL:2023 4.10): `type ARRAY[n]`,
whose maximum cardinality n defaults to 1048576, and `type MULTISET`,
which has none. They are built with `ARRAY[...]`, `MULTISET[...]`,
`ARRAY(query)` (in the query's order) and `MULTISET(query)`, and read
with `a[i]` (2202E outside 1 to CARDINALITY), `CARDINALITY`,
`ARRAY_MAX_CARDINALITY` (the declared maximum), `TRIM_ARRAY`, array
`||`, and CAST to a collection of the same kind, element by element.
Storing one converts each element as into a column of its type (22001,
22003) and then checks the declared maximum (2202F). `UPDATE ... SET
a[i] = v` and `ON CONFLICT DO UPDATE SET a[i] = v` replace an element,
extending the array with NULLs; a NULL array or position fails with
2200E, a position outside 1 to the maximum with 2202E. Multisets have
`MULTISET UNION`, `INTERSECT` and `EXCEPT` (ALL or DISTINCT), `SET`,
`ELEMENT` (21000 unless there is one element), `[NOT] MEMBER [OF]`,
`[NOT] SUBMULTISET [OF]`, `IS [NOT] A SET` and `IS [NOT] EMPTY`. `=` and
`<>` are three-valued: arrays compare position by position, multisets
by any pairing of their elements, so `MULTISET[1, NULL] = MULTISET[1,
2]` is unknown; `<` and kin are refused. GROUP BY, DISTINCT, set
operations, keys, indexes and ORDER BY treat equal collections as
duplicates (NULL elements alike; a multiset's order does not count) and
order them element by element, NULLs and prefixes first.

`UNNEST(c, ...) [WITH ORDINALITY] [AS] t [(names)]` in FROM lists the
elements of each collection side by side, the shorter ones padded with
NULLs, then their position; it may read the FROM items before it, as
LATERAL does (after RIGHT, FULL or NATURAL JOIN only the queries around
it), and each operand is evaluated once. Without names its columns are
`unnest` (`unnest1`, `unnest2`, ...) and `ordinality`. A derived table
may now read the columns of the queries around its FROM clause (7.6), so
`SELECT id, (SELECT SUM(x) FROM UNNEST(t.a) AS u(x)) FROM t` works, while
the FROM items beside it stay out of reach unless LATERAL. `ARRAY_AGG(v
[ORDER BY ...])` keeps NULL elements; `COLLECT(v)` (a multiset),
`FUSION(m)` and `INTERSECTION(m)` skip NULLs; all take FILTER, and no
rows give NULL. `information_schema.columns` reports `ARRAY` or
`MULTISET` with `maximum_cardinality` and `dtd_identifier`, and
`information_schema.element_types` describes the elements of each
collection column and domain. The C API binds collections with
`db_bind_collection` and reads them with `db_collection_size` and
`db_collection_next`; the Python module binds a list as an array and a
`collections.Counter` as a multiset, and returns lists (a multiset's
sorted, NULLs first); the CLI prints `ARRAY[...]` literals. Not done: a
collection of collections, and `UNNEST(?)` needs a CAST to type its
parameter.

### Schemas

```sql
CREATE SCHEMA shop AUTHORIZATION ann
  CREATE TABLE item (id INTEGER PRIMARY KEY, price INTEGER CHECK (price > 0))
  CREATE TABLE sale (item_id INTEGER REFERENCES item, n INTEGER)
  CREATE VIEW revenue AS SELECT SUM(price * n) AS total FROM item JOIN sale ON item.id = item_id;
INSERT INTO shop.item VALUES (1, 5);
SELECT shop.item.price, dsadb.shop.item.id FROM shop.item;
SET SCHEMA shop;                 -- unqualified names now look in shop first
SELECT total FROM revenue;
SELECT * FROM public.t;          -- and public names stay reachable
DROP SCHEMA shop CASCADE;        -- RESTRICT (the default) refuses a non-empty schema
```

Tables, views, sequences, functions, domains, triggers and assertions
live in schemas (SQL:2023 4.20, 11.1, 11.2, 19.6): `CREATE SCHEMA [IF NOT
EXISTS] name [AUTHORIZATION user] [DEFAULT CHARACTER SET UTF8]` with
schema elements that run in the new schema in one transaction with it,
`DROP SCHEMA name [RESTRICT | CASCADE]`, `SET SCHEMA 'name' | name` and
`CURRENT_SCHEMA`. Names may be written `[dsadb.][schema.]name` anywhere
a table, view, sequence, function, domain, trigger or assertion is named,
and columns as `[dsadb.][schema.]table.column`; `public` is the default
schema and `MODULE` names declared local temporary tables. An
unqualified name means the default schema's object if it has one, else
public's. A stored definition (a view's query, a function's body, a
trigger, an assertion, a domain) reads its unqualified names in its own
schema first, from its creation on, whatever the session's default
schema is when it is used. `DROP SCHEMA ... CASCADE` drops every object
of the schema as `DROP ... CASCADE` would, including what depends on them
in other schemas, all or nothing. `information_schema.schemata` lists
the schemas, and every `information_schema` view reports each object's
schema. A schema-qualified name has at most 63 bytes in all, and new
names cannot contain `.`. Prepared statements are prepared again when
SET SCHEMA or a new schema object may change what their names find.

### Session statements

`SET TRANSACTION` outside a transaction now sets the mode of the next
transaction, as the standard says (17.2): the next `BEGIN`, or the next
autocommit statement, which is a transaction of its own; inside a
transaction it changes that transaction, as before. `SET SESSION
AUTHORIZATION 'name'` and `SET ROLE name | NONE` set what `CURRENT_USER`,
`SESSION_USER` and `CURRENT_ROLE` report, and so whose privileges a
statement has (see Roles and privileges). `DECLARE c CURSOR FOR stmt` declares a dynamic cursor over a
statement named by `PREPARE`. A `READ ONLY` transaction may still change
temporary tables, as the standard allows, so cursors open in one.

### Cursors

```sql
DECLARE recent SCROLL CURSOR WITH HOLD FOR
    SELECT id, total FROM orders WHERE total > 100 ORDER BY id FOR UPDATE;
OPEN recent;
FETCH NEXT FROM recent;           -- one row
FETCH FORWARD 10 FROM recent;     -- up to ten rows; FETCH ALL, BACKWARD n, PRIOR, FIRST, LAST
FETCH ABSOLUTE -1 FROM recent;    -- RELATIVE n too; MOVE takes the same orientations
UPDATE orders SET total = total * 0.9 WHERE CURRENT OF recent;
CLOSE recent;
```

Cursors (SQL:2023 14.1 to 14.6 and 14.11) are session objects. `DECLARE
name [INSENSITIVE] [[NO] SCROLL] CURSOR [WITH HOLD] FOR query [FOR READ
ONLY | FOR UPDATE [OF columns]]` checks and names a query; `OPEN` runs it
and keeps its rows (cursors are insensitive: later changes do not show);
`FETCH [orientation] [FROM] name` returns the rows the orientation selects
as a result set and moves the cursor, following the standard's positions
(before the first row, on a row, after the last); `MOVE` moves without
returning rows; `CLOSE name | ALL`. Without SCROLL only NEXT and forward
counts are allowed. COMMIT closes cursors without HOLD and ROLLBACK closes
every cursor; outside an explicit transaction cursors stay open until
closed. A cursor over one table's rows (no joins, grouping or DISTINCT) is
updatable: `UPDATE ... WHERE CURRENT OF` and `DELETE ... WHERE CURRENT OF`
change the base row the cursor is on; `FOR UPDATE` makes OPEN insist on
it. Failures carry the standard's SQLSTATEs (34000 unknown cursor, 24000
invalid cursor state, 42P03 duplicate). A FETCH is an ordinary prepared
query over the cursor's rows (kept in a hidden local temporary table), so
it can be prepared once and executed repeatedly; each execution moves on.

### Time zones

```sql
CREATE TABLE events (id INTEGER PRIMARY KEY, at TIMESTAMP WITH TIME ZONE DEFAULT CURRENT_TIMESTAMP,
                     opens TIME WITH TIME ZONE);
INSERT INTO events (id, at) VALUES (1, TIMESTAMP '2026-03-01 09:15:00-03:30');
SELECT at AT TIME ZONE INTERVAL '+05:30' HOUR TO MINUTE, at AT TIME ZONE 'UTC',
       EXTRACT(HOUR FROM at), EXTRACT(TIMEZONE_HOUR FROM at) FROM events;
SET TIME ZONE INTERVAL '+01:00' HOUR TO MINUTE;
SELECT CAST(at AS TIMESTAMP), at AT LOCAL FROM events;   -- in the session's zone
```

`TIME WITH TIME ZONE` and `TIMESTAMP WITH TIME ZONE` (also `TIMETZ` and
`TIMESTAMPTZ`, with a fractional precision) hold a UTC instant and a
displacement in whole minutes, -14:00 to +14:00; they show the local time
of their own zone followed by the displacement, `2026-03-01
09:15:00-03:30`. A `TIME` or `TIMESTAMP` literal or a bound value that ends
in a displacement (`+02:00`, `-0530`, `+02`, `Z`) is WITH TIME ZONE; one
without a displacement read into such a column takes the session's zone.
Comparisons, keys, GROUP BY, DISTINCT and ORDER BY go by the instant, so
`12:00+02:00` equals `10:00Z`. `x AT TIME ZONE z` shows the same instant
in zone z (an `INTERVAL HOUR TO MINUTE`, or text such as `'+05:30'`,
`'UTC'`, `'Z'`), `x AT LOCAL` in the session's zone; a datetime without a
zone is first read in the session's zone. `SET TIME ZONE LOCAL | interval |
'+HH:MM'` sets the session's displacement (LOCAL is UTC here); CAST to and
from types without a zone, storing into such columns and
`CURRENT_TIMESTAMP` defaults of zoned columns go through it, and
`CURRENT_TIMESTAMP`, `LOCALTIMESTAMP` and their kin give the session's
local time (unchanged with the default UTC). EXTRACT reads the local
fields, `TIMEZONE_HOUR` and `TIMEZONE_MINUTE` the displacement and EPOCH
the instant; adding an interval keeps the zone and subtracting two zoned
values gives the exact interval. Values with and without a time zone do
not compare or combine without a CAST or AT (a TYPE error), and
`CURRENT_TIMESTAMP` stays a `TIMESTAMP` without a zone, as it was; write
`CURRENT_TIMESTAMP AT LOCAL` for the zoned value. Zones may also be named
(`'Europe/Rome'`, from the tz database: see [Named time
zones](#named-time-zones)). The C API's `db_bind_time` and
`db_bind_timestamp` take a trailing displacement, and the Python module
binds aware `datetime` and `time` values with their offsets.

### Binary strings and dynamic SQL

```sql
CREATE TABLE files (name VARCHAR(100) PRIMARY KEY, digest BINARY(32), body BLOB);
INSERT INTO files VALUES ('a.txt', X'9F86D081 884C7D65', X'48656C6C6F');
SELECT name, OCTET_LENGTH(body), SUBSTRING(body FROM 1 FOR 2), ENCODE(digest, 'base64') FROM files;
SELECT * FROM files WHERE body = DECODE('SGVsbG8=', 'base64');

PREPARE by_name FROM 'SELECT body FROM files WHERE name = ?';
EXECUTE by_name USING 'a.txt';
EXECUTE IMMEDIATE 'CREATE INDEX files_digest ON files (digest)';
DEALLOCATE PREPARE by_name;
```

Binary strings (SQL:2023 4.3, 6.31): `BINARY(n)` (padded with X'00'),
`BINARY VARYING(n)` or `VARBINARY(n)`, and `BINARY LARGE OBJECT` or `BLOB`
(with an optional `(n K|M|G)` length) or `BYTEA`, all one new type,
`DB_BINARY`. Literals are `X'...'` (hex digit pairs, spaces allowed,
continued across lines like strings). Binary strings compare octet by
octet (a prefix sorts first) and work as keys, UNIQUE constraints,
indexes, join keys, GROUP BY and DISTINCT keys, in sorts that spill, in
snapshots, the live log and the paged reader. Operations: `||` and
`CONCAT`, `OCTET_LENGTH` (also `CHAR_LENGTH` and `BIT_LENGTH`),
`SUBSTRING`, `LEFT`, `RIGHT`, `POSITION`, `OVERLAY`, `TRIM` (X'00' by
default, or one octet) and `LTRIM`/`RTRIM`/`BTRIM` with a set of octets,
`HEX`, `ENCODE(b, 'hex' | 'base64')` and `DECODE(text, 'hex' |
'base64')`, comparisons, IN, BETWEEN, CASE, COALESCE, NULLIF, MIN, MAX,
COUNT. `CAST` converts between binary types (a cast cuts to the length)
and between binary strings and text as UTF-8; storing a longer value in a
column fails unless only X'00' octets are cut. A binary string never
compares with or combines with text: that is a TYPE error, as in the
standard. The C API has `db_bind_blob` and `DB_BINARY` vectors of raw
octets; the Python module binds `bytes`, `bytearray` and `memoryview` as
binary strings and returns `bytes` (it bound `bytes` as text before); the
CLI prints binary values as `X'...'`; information_schema reports `binary`,
`binary varying` and `binary large object`.

Dynamic SQL at the SQL level (20.6 to 20.10): `PREPARE name FROM 'text'`
(or `PREPARE name [(types)] AS statement`) checks a statement and names
it for the connection, replacing a statement of that name; `EXECUTE name
[USING values]` runs it with the values bound to its parameters in order
(without USING, the parameters are left for the caller to bind); `EXECUTE
IMMEDIATE 'text'` runs a statement without parameters; `DEALLOCATE
[PREPARE] name | ALL`. An EXECUTE returns the named statement's rows. Names
are session state: transactions do not undo them, and an EXECUTE prepared
before a later PREPARE or DEALLOCATE prepares again (the Python module
does that by itself). Statements may EXECUTE others up to eight deep.

### Temporary tables, column type changes, and faster paged probes

```sql
CREATE GLOBAL TEMPORARY TABLE work (id INTEGER PRIMARY KEY, v TEXT);   -- emptied at COMMIT
CREATE TEMP TABLE scratch (k INTEGER) ON COMMIT PRESERVE ROWS;         -- kept until dropped
DECLARE LOCAL TEMPORARY TABLE MODULE.batch (id INTEGER) ON COMMIT DELETE ROWS;
ALTER TABLE orders ALTER COLUMN qty SET DATA TYPE BIGINT;              -- values converted
ALTER TABLE orders ALTER COLUMN total DROP EXPRESSION;                 -- generated -> ordinary
ALTER TABLE orders DROP COLUMN note CASCADE;                           -- with what uses it
CREATE TABLE t (a INTEGER, CONSTRAINT soft CHECK (a > 0) NOT ENFORCED);
SET SESSION CHARACTERISTICS AS TRANSACTION READ ONLY;
CREATE TABLE names (n NATIONAL CHARACTER VARYING(40) CHARACTER SET UTF8, body CLOB(10M));
```

Temporary tables (SQL:2023 11.3, 14.16): `CREATE GLOBAL TEMPORARY`,
`CREATE LOCAL TEMPORARY`, `CREATE TEMP[ORARY]` and `DECLARE LOCAL
TEMPORARY TABLE [MODULE.]name`. They live in the connection and are never
written: snapshots, the live log and checkpoints leave them out, so a
reopened database does not have them, and changes to them commit without
a log record. `ON COMMIT DELETE ROWS` (the default for GLOBAL and LOCAL,
as in the standard) empties the table at every COMMIT, autocommit
statements included; `ON COMMIT PRESERVE ROWS` (the default for TEMP)
keeps the rows. Rollback, savepoints, constraints, indexes, identity
columns and upserts work as for any table. Views, triggers and assertions
cannot read a temporary table, a trigger cannot be defined on one, and a
foreign key cannot join a temporary and a permanent table.
`information_schema.tables` reports `GLOBAL TEMPORARY` or `LOCAL
TEMPORARY`.

Changing columns: `ALTER COLUMN c SET DATA TYPE t` (or `TYPE t`) converts
every stored value and the default as an assignment would, CASTing first
between kinds of type: a string too long for a new VARCHAR, or a number
out of range, fails the statement and leaves the table as it was; CHECK
constraints and generated columns are recompiled for the new type and
must still hold. A column that keys a primary key, UNIQUE constraint,
index or foreign key, an identity column, a generated column and a period
column keep their types. `ALTER COLUMN c DROP EXPRESSION [IF EXISTS]`
turns a generated column into an ordinary one that keeps its values. `DROP
COLUMN c RESTRICT` (the default) now also refuses a column that a view or
trigger needs (a view's `*` counts every column it had when created), and
`DROP COLUMN c CASCADE` drops the CHECK and UNIQUE constraints, indexes,
foreign keys (here and in referencing tables), views and triggers that use
the column. All three are journaled: ROLLBACK undoes them, and the live
log replays them. A transaction may now drop constraints and indexes of a
table before changing its columns.

`CHECK (...) NOT ENFORCED` keeps a condition in the catalog (and in
`information_schema.check_constraints`) without evaluating it;
`information_schema.table_constraints.enforced` says which.
`information_schema.columns` gained `is_identity`, `identity_generation`,
`is_generated` and `generation_expression`. `SET SESSION CHARACTERISTICS
AS TRANSACTION READ ONLY | READ WRITE` sets the access mode of later
transactions, autocommit statements included (an explicit mode on BEGIN
or SET TRANSACTION still wins). Character types accept the standard's
other spellings: `NCHAR`, `NATIONAL CHAR[ACTER] [VARYING]`, `NVARCHAR`,
`CHAR VARYING`, `CLOB`, `NCLOB`, `CHAR[ACTER] LARGE OBJECT [(n K|M|G)]`,
a `CHARACTERS` length unit, and `CHARACTER SET` with a Unicode set
(strings are UTF-8; other sets are refused). Assigning a string with
excess trailing spaces to a VARCHAR now cuts the spaces, as the
standard's store assignment does for CHAR and VARCHAR alike, instead of
failing.

The paged snapshot reader no longer decodes a block per probe. Joins
probe the right table's primary key through the decoded block cache (a
binary search in sorted blocks), `IN` lists visit only the blocks and the
rows of their keys, a correlated subquery over a paged table builds its
automatic index from a copy of the needed columns, and ORDER BY the key
with a row limit stops at the first block past the limit. On 10,000 rows
(complete benchmark, medians): a 10-key IN list 800 → 14 µs, a primary
key join 43 → 1 µs per probe, a three-way join 26 → 0.4 ms, a self join
10.5 → 0.3 ms, NOT EXISTS 1.6 s → 15 ms, EXISTS 9.4 → 4 ms; a keyset page
reads one block.

### Primary key order, faster expressions, computed join keys

```sql
SELECT id, name FROM items WHERE id > ? ORDER BY id LIMIT 20;   -- reads 20 rows
SELECT COUNT(*) FROM items WHERE id >= ?;                       -- a key range, any length
SELECT COUNT(*) FROM orders o JOIN groups g ON g.weight = o.qty * 10;  -- a hash join
```

A resident table's INTEGER or BIGINT primary key now has an ordered key
view: a sorted array of its keys, built when a statement first needs key
order and kept current by inserts (keys inserted out of order wait in a
pending list that the next reader merges). The primary-key hash map stays
the authority, so deletes and rollbacks need no maintenance: readers skip
keys the map no longer holds. Key ranges of any length, one-sided ones
included, read only their rows, for SELECT, UPDATE and DELETE (EXPLAIN:
`ADAPTIVE PRIMARY KEY RANGE`); ORDER BY the key with a row limit reads rows
in key order and stops when the limit is met (`TOP-N IN PRIMARY KEY
ORDER`), which makes keyset pagination cost the page, not the table. The
view counts toward the memory limit; when it cannot get memory it is
dropped and statements scan as before; there is nothing to declare.

Expressions over INTEGER and BOOLEAN values (arithmetic, comparisons,
AND/OR/NOT, IS tests, ABS, MOD, NULLIF, CASE and COALESCE) run on machine
integers instead of the general interpreter; any other value falls back to
it, and both raise the same errors. A join condition `right_column =
expression of earlier columns` (`g.weight = o.qty * 10`, `d.day = o.day +
1`) now probes a hash join or the primary key with the expression's value,
computed once per row, instead of a nested loop; this covers EXISTS and
NOT EXISTS too. Sorts check first whether their input is already in order.

The Python module gained `save(path)` (write a snapshot), `timeout`
(seconds per statement, as `connect(timeout=...)` or an attribute; a
statement over it fails with CANCELLED, SQLSTATE 57014) and
`integrity_check()`.

Measured with the complete benchmark through Python on 10,000 rows
against SQLite in memory (medians): keyset page of 20 rows 7 µs (was
510 µs; SQLite 5 µs), a 100-row key range 17 µs (was 220 µs; 20), a
100-row range UPDATE 47 µs (was 290 µs; 14), the expression hash join 2.2
ms (was 62 ms; 1.4), `SUM(val * 3 + grp - 7)` 0.5 ms (1.1 ms; 0.3). Over
the 67 read cases DSADB's geometric mean went from 0.84 to 1.0 of
SQLite's speed. Still slower: correlated EXISTS (the automatic index is
rebuilt per execution), TEXT-heavy filters and sorts, recursive CTEs, and
the paged snapshot reader's joins and IN lists, which decode a block per
probe.

### SQLSTATE codes and hash grouping within the sort budget

```python
try:
    db.execute("INSERT INTO t VALUES (1, 'dup')")
except dsadb.Error as e:
    e.status, e.sqlstate                 # ('CONSTRAINT', '23505')
```

```c
if (db_execute(stmt) != DB_OK) puts(db_last_error(db)->sqlstate);   /* "22012" ... */
```

Every failure now reports an SQLSTATE (SQL:2023 24.1): `db_error_t` has a
`sqlstate` field ("00000" after a success), `db_status_sqlstate` gives a
status's class, the Python module's `dsadb.Error` has `sqlstate`, and the
CLI prints the code after the status name (`RANGE 22012 at byte 8:
division by zero`). Standard subclasses are used where the standard has
one: cardinality 21000, string truncation 22001, numeric range 22003,
datetime format and overflow 22007 and 22008, division by zero 22012, cast
22018, regular expressions 2201B, read-only transaction 25006, savepoints
3B001, WITH CHECK OPTION 44000, among others. Integrity and catalog
failures use the implementation-defined subclasses PostgreSQL made
familiar: 23502 NOT NULL, 23503 foreign key, 23505 unique, 23514 check,
23P01 overlapping periods, 42601 syntax, 42P01 unknown table, 42703 unknown
column, 42803 grouping, 2BP01 dependent objects. A trigger's `SIGNAL
SQLSTATE 'xxxxx'` reports its own code. The module's own failures report
07001 (parameter count) and 08003 (closed connection).

GROUP BY no longer sorts every input row under the sort memory target.
Groups enter a hash map while it fits the target; once it is full, rows
of groups it lacks go to the group sort, which spills as before, and those
groups fold after the map's groups (hybrid hash aggregation). Grouping
with few groups now costs one pass over the input. A sorted DISTINCT
first drops the repeats it finds in a bounded set and, when the set held
every row and there is no ORDER BY, skips the sort. The default sort
target is still an eighth of the memory limit but is capped at 64 MiB
instead of 1 MiB. Measured through Python on 10,000 rows against SQLite
in memory: GROUP BY over 100 groups 1.3 ms (SQLite 1.8 ms), over 50 TEXT
keys 1.3 ms (2.9), over 5,000 groups 4.4 ms (4.5), DISTINCT over 100
values 0.77 ms (0.80); before, the same GROUP BYs took 5 to 10 ms while
their sorts spilled.

### Extended CASE, row values, hypothetical set functions and more syntax

```sql
SELECT CASE score WHEN < 50 THEN 'low' WHEN BETWEEN 50 AND 79 THEN 'mid'
                  WHEN 80, 90, 100 THEN 'round' WHEN IS NULL THEN 'none' ELSE 'high' END
FROM results;                                   -- F262, F263
SELECT * FROM t WHERE (a, b) < (SELECT x, y FROM u WHERE u.id = t.id) OR (a, b) IS NULL;
UPDATE t SET (a, b) = (SELECT x, y FROM u WHERE u.id = t.id), c = 0;   -- T641
SELECT RANK(70) WITHIN GROUP (ORDER BY score DESC),
       CUME_DIST(70) WITHIN GROUP (ORDER BY score) FROM results;      -- T612
CREATE RECURSIVE VIEW reach (src, dst) AS
    SELECT a, b FROM edge UNION SELECT r.src, e.b FROM reach r JOIN edge e ON r.dst = e.a;
SELECT j.k, l.x, r.y FROM l FULL JOIN r USING (k) AS j;               -- F404
SELECT NTH_VALUE(v, 2) FROM LAST IGNORE NULLS OVER (ORDER BY id) FROM w;
SELECT SUBSTRING('foobar' SIMILAR '%#"o_b#"%' ESCAPE '#');            -- 'oob', T581
SELECT CHAR_LENGTH(s USING OCTETS), POSITION('é' IN s USING CHARACTERS) FROM t;
SELECT /* comments /* nest */ */ UNKNOWN IS NULL, CURRENT_TIMESTAMP(0), SINH(1);
SELECT U&"t\00e4ble".id FROM U&"t\00e4ble";
SELECT t.id FROM NEW TABLE (INSERT INTO t VALUES (9, 1, 2, 'x'));
```

- A simple CASE's WHEN operand can be a predicate missing its first
  operand, the CASE operand: a comparison (also with ANY, SOME or ALL), [NOT]
  BETWEEN, [NOT] IN (list or query), [NOT] LIKE, SIMILAR TO, IS [NOT] NULL,
  IS [NOT] DISTINCT FROM, IS TRUE and the rest; and a WHEN can list several
  operands, any of which selects it. The operand is evaluated once
  (`OP_EXTENDED_CASE`; its WHEN predicates read it as `OP_CASE_VALUE`).
  Plain simple CASEs keep their equality-only form.
- Row values: `(a, b) IS [NOT] NULL` (every field, or none, is NULL);
  `(a, b) op (row subquery)` for =, <>, <, <=, >, >= and IS [NOT] DISTINCT
  FROM, where no row reads as a row of NULLs and two rows are an error;
  `(a, b) = ANY | SOME (query)` and `<> ALL (query)`, which are IN and NOT IN.
- Multiple column assignment in UPDATE, MERGE and ON CONFLICT DO UPDATE:
  `SET (a, b) = (x, y)`, `= ROW (x, DEFAULT)` or `= (row subquery)`. A row
  subquery is read once per assigned column, its copies binding the first
  copy's parameters, so a query whose rows do not change gives each column
  its field of the same row. Subqueries stay unsupported in ON CONFLICT.
- Hypothetical set functions RANK, DENSE_RANK, PERCENT_RANK and CUME_DIST
  (args) WITHIN GROUP (ORDER BY keys) [FILTER (WHERE ...)]: the rank a row of
  the arguments would have among the group's rows, sorted with them like
  the ordered aggregates (spilling when needed). An empty group ranks the
  row first. The arguments are one value per group: they cannot read the
  group's rows.
- CREATE [OR REPLACE] RECURSIVE VIEW v (columns) AS query, kept as `WITH
  RECURSIVE v (columns) AS (query) SELECT columns FROM v`.
- `JOIN ... USING (k, ...) AS name`: `name.k` is the join column (the
  coalesced value in RIGHT and FULL joins) and `name.*` lists them.
- NTH_VALUE (x, n) FROM LAST counts from the end of the frame, with IGNORE
  NULLS and EXCLUDE too.
- SUBSTRING (text SIMILAR pattern ESCAPE e): two escape-quote separators
  split the pattern into R1, R2 and R3; when the text matches R1 R2 R3 the
  result is the part matching R2 after the shortest prefix matching R1 and
  before the shortest suffix matching R3, else NULL. SIMILAR TO now
  compiles a pattern once for many runs.
- `USING CHARACTERS | OCTETS` in CHAR_LENGTH, CHARACTER_LENGTH, POSITION,
  SUBSTRING and OVERLAY. OCTETS counts bytes and refuses to cut a UTF-8
  character in two.
- Bracketed comments nest (`/* a /* b */ c */`), in the library and the
  CLI's statement splitter; `UNKNOWN` is the null BOOLEAN literal, also as
  a column default; `U&"..." [UESCAPE 'c']` identifiers; SINH, COSH and
  TANH; CURRENT_TIME (p), CURRENT_TIMESTAMP (p), LOCALTIME (p) and
  LOCALTIMESTAMP (p) round to p fractional digits like a cast.
- A data change delta table without a correlation name is named by the
  table it changes.
- The Python module prepares a cached statement again when a schema
  change made it stale (a dropped and recreated table, a replaced view, a
  new column) instead of raising.

### Latency: the Python module, fast filters and cached page blocks

```python
import dsadb                                   # make python, or nix build .#dsadb-python
db = dsadb.connect()                           # in memory
db = dsadb.connect(snapshot="data.snap")       # paged, read-only
db = dsadb.connect(load="data.snap")           # snapshot loaded into memory
db = dsadb.connect(live="dir")                 # live directory; reader=True for a paged view
db.execute("SELECT v FROM t WHERE id = ?", (7,))   # [(v,)]
db.executemany("INSERT INTO t VALUES (?, ?)", rows); db.changes
```

`dsadb` is a CPython extension: one C call binds, executes and collects a
statement, and prepared statements are cached by SQL text (256 of them).
Parameters map None, bool, int (BIGINT beyond 32 bits), float, str,
bytes, Decimal, date, time and datetime; results come back as int, bool,
str, Decimal (DECIMAL), int (BIGINT), float (DOUBLE PRECISION), and text
for dates, times and intervals. Errors raise `dsadb.Error` with `code`
and `status`. `memory_limit` and `sort_memory` set the budgets; a
connection is not thread-safe. The module is optional and follows
CPython's C dialect; the engine stays C89. Through ctypes each query paid
about 3 µs; through the module, a point read costs about 0.35 µs where
Python's sqlite3 takes about 1 µs.

The engine side:

- A WHERE, ON or HAVING condition that is a conjunction of up to four
  comparisons, BETWEEN [SYMMETRIC], IS [NOT] NULL of columns, parameters,
  outer references and literals runs without the expression interpreter
  while its operands are INTEGERs; anything else uses the interpreter as
  before, with the same results.
- A single COUNT, SUM, MIN or MAX of an INTEGER column, or COUNT(*), over
  one resident table reads the candidate rows directly, also under a
  WHERE, key ranges, point lookups and index probes.
- Sorts, grouping and DISTINCT order rows by INTEGER keys (up to eight,
  DISTINCT's tie-breaking columns included) with stable radix passes, and
  by other keys with a merge sort of pointers; either way each row then
  moves once, instead of being heap-sorted byte by byte.
- The same single INTEGER aggregate over a paged table reads its rows
  straight from the page cursor.
- Paged readers keep decoded blocks of 256 rows. A key lookup or range
  that selects at most two blocks of a table with ordered keys keeps the
  blocks it decodes and binary-searches them on later reads; a forward
  scan of a whole table keeps a block from its second read when the
  table's estimated decoded size fits a quarter of the memory limit, so a
  one-off query still decodes only the rows it consumes. Unused blocks
  leave when the cache passes a quarter of the limit, or when a query
  needs the memory. `base_rows` counts the rows decoded into a block.

Measured here with 10,000 rows, medians against SQLite 3 in memory.
Native C: point read 0.10 µs (SQLite 0.41), miss 0.08 (0.25), COUNT 0.20
(0.61), sum scan 25 µs (240), top-N 39 µs (347). Through Python: point
0.41 µs (1.00), key join 0.52 (1.02), 64-key range count 2.0 (2.2),
filtered cross join 221 µs (247), scan 22 µs (209), top-N 78 µs (297).
On a paged snapshot reader a point read went from 41 µs to 0.37 µs, a
64-row range sum from 42 µs to 3.1 µs and a 1,000-row sum from 30 µs to
6 µs; GROUP BY over 1,000 resident rows went from 655 µs to 104 µs.
Still slower than SQLite then: GROUP BY and DISTINCT on large paged
tables (grouping sorts; a hash aggregate would not), top-N over paged
rows, and durable commits (since 0.99.2 faster; see above).

### DROP ... RESTRICT and CASCADE, DEFAULT in MERGE

```sql
DROP TABLE orders RESTRICT;      -- refused while a view, trigger, assertion or foreign key needs it
DROP TABLE orders CASCADE;       -- drops those views, triggers and assertions, and the foreign keys
DROP VIEW recent CASCADE;
MERGE INTO stock USING arrivals AS a ON stock.sku = a.sku
 WHEN MATCHED THEN UPDATE SET qty = stock.qty + a.qty, updated = DEFAULT
 WHEN NOT MATCHED THEN INSERT VALUES (DEFAULT, a.sku, a.qty, DEFAULT);
```

`DROP TABLE` and `DROP VIEW` take a drop behavior. A view needs a dropped
table or view when it mentions it and no longer compiles; a trigger of
another table, when its statements mention it and no longer compile; a
trigger of a dropped table or view goes with it; an assertion, when it
mentions it; a foreign key of another table, when it references it.
RESTRICT refuses the drop while any needs it; CASCADE drops the views,
triggers and assertions in turn, and the foreign keys, in one statement
that a failure undoes. Without a behavior, DROP keeps its earlier rules:
foreign keys and assertions refuse it, views and triggers are left to
fail when used. Functions, domains, sequences, triggers and assertions
take RESTRICT only.

MERGE's `UPDATE SET` and `INSERT VALUES` take `DEFAULT`: the column's
default, the next identity value, or the generated value; generated and
GENERATED ALWAYS identity columns take only DEFAULT, as in INSERT and
UPDATE.

### System-versioned tables

```sql
CREATE TABLE account (
    id INTEGER PRIMARY KEY, owner TEXT, balance DECIMAL(12,2),
    sys_start TIMESTAMP(6) GENERATED ALWAYS AS ROW START,
    sys_end   TIMESTAMP(6) GENERATED ALWAYS AS ROW END,
    PERIOD FOR SYSTEM_TIME (sys_start, sys_end)
) WITH SYSTEM VERSIONING;

UPDATE account SET balance = balance - 10 WHERE id = 7;    -- the old row is kept
SELECT * FROM account;                                       -- current rows only
SELECT * FROM account FOR SYSTEM_TIME AS OF TIMESTAMP '2024-06-30 23:59:59';
SELECT id, balance, sys_start, sys_end FROM account FOR SYSTEM_TIME ALL WHERE id = 7;
SELECT * FROM account FOR SYSTEM_TIME FROM TIMESTAMP '2024-01-01 00:00:00' TO TIMESTAMP '2024-02-01 00:00:00';
SELECT now.id, now.balance - a.balance                       -- change since then
  FROM account FOR SYSTEM_TIME AS OF ? AS a JOIN account AS now ON now.id = a.id;
```

A system-versioned table (SQL:2011 T180) keeps every version of its rows.
Its `ROW START` and `ROW END` columns, TIMESTAMPs of one precision named
by `PERIOD FOR SYSTEM_TIME`, are generated: INSERT, UPDATE, MERGE, upserts
and referential actions set a new version's start to the transaction's
time and its end to the type's highest value (`9999-12-31
23:59:59.999999`), and only DEFAULT may be written to them. The version
an UPDATE or DELETE replaces is kept with its end set to the
transaction's time, unless it began in the same transaction. The
transaction's time is the clock at its first change of a versioned row
(each statement outside a transaction is a transaction); a row that began
after it cannot be replaced ("invalid row version"). A table may also have
an application-time period, and FOR PORTION OF works on it.

Queries read current rows unless a table in FROM says `FOR SYSTEM_TIME`:
`AS OF t` (start <= t < end), `FROM t1 TO t2` (versions overlapping
[t1, t2)), `BETWEEN [ASYMMETRIC | SYMMETRIC] t1 AND t2` (up to and
including t2), or `ALL`. The bounds are dates or timestamps read once,
parameters included; a NULL bound selects nothing. Keys, foreign keys,
CHECK constraints and indexes apply to current rows.

The kept versions are in a hidden table, `name$history`, which follows the
table through RENAME and DROP and which statements may read but not
change; names ending in `$history` are reserved, and a versioned table's
name has at most 55 bytes. A versioned table's columns cannot be added,
dropped, altered or renamed, and it cannot be truncated. CREATE TABLE ...
LIKE copies its row start and row end as plain columns.
`information_schema.periods` lists `SYSTEM_TIME`.

`db_set_clock(db, "2024-01-01 00:00:00")` fixes the UTC clock that
CURRENT_TIMESTAMP and system versioning read, for tests and for loading
history; `db_set_clock(db, NULL)` returns to the system clock.

Fixes: an upsert (`ON CONFLICT ... DO UPDATE`) did not check WITHOUT
OVERLAPS keys; DEFAULT in INSERT, UPDATE and MERGE for a NOT NULL
generated column failed with a NOT NULL error.

### UPDATE and DELETE FOR PORTION OF, and correlation names

```sql
UPDATE products FOR PORTION OF valid_at FROM DATE '2023-09-01' TO DATE '2025-03-01'
   SET price = 12.00
 WHERE product_no = 5;                 -- one row becomes three: before, changed, after
DELETE FROM products FOR PORTION OF valid_at FROM DATE '2021-08-01' TO DATE '2023-09-01'
 WHERE product_no = 5;
UPDATE accounts AS a SET balance = a.balance + 1
 WHERE EXISTS (SELECT 1 FROM bonus AS b WHERE b.id = a.id);
DELETE FROM log l WHERE l.at < DATE '2020-01-01' RETURNING l.id;
```

`FOR PORTION OF period FROM start TO end` after the table of an UPDATE or
DELETE (SQL:2011 T181) changes only the history between the bounds. The
rows it changes are those that meet the WHERE clause and whose period
overlaps [start, end): UPDATE narrows each to the bounds and applies SET to
it, DELETE removes it. The parts of each old period before `start` and
after `end` are inserted again as new rows with the old values, the
"leftovers". The bounds are read once, when the statement executes: they
may use parameters and functions but no columns or subqueries, and have
the period's type (a DATE also bounds a TIMESTAMP period). A NULL bound,
or `start` not before `end`, is a range error. SET cannot assign the
period's columns, and the target must be a table, not a view.

Leftovers are inserted as INSERT inserts rows: BEFORE INSERT row triggers,
generated columns, CHECK constraints, keys and foreign keys, then AFTER
INSERT row triggers; such a statement also fires INSERT statement
triggers, and UPDATE OF triggers on the period's columns. The row count,
RETURNING and delta tables report the changed rows only. Leftovers copy
every column, so a key without the period, such as an INTEGER PRIMARY KEY,
refuses them; use `PRIMARY KEY (key, period WITHOUT OVERLAPS)`.

UPDATE and DELETE take a correlation name, `UPDATE t [AS] name` and
`DELETE FROM t [AS] name` (after FOR PORTION OF), which then names the
target everywhere in the statement instead of the table's name, views and
INSTEAD OF triggers included.

### Application-time periods and WITHOUT OVERLAPS

```sql
CREATE TABLE booking (
    room INTEGER, guest TEXT, arrive DATE, leave DATE,
    PERIOD FOR stay (arrive, leave),
    PRIMARY KEY (room, stay WITHOUT OVERLAPS));          -- one guest per room at a time

INSERT INTO booking VALUES (7, 'ada', DATE '2024-05-01', DATE '2024-05-04'),
                           (7, 'bob', DATE '2024-05-04', DATE '2024-05-06');  -- meets, no overlap
SELECT room FROM booking WHERE stay CONTAINS DATE '2024-05-03';
SELECT a.guest, b.guest FROM booking AS a, booking AS b
 WHERE a.stay IMMEDIATELY PRECEDES b.stay;
SELECT * FROM booking WHERE stay OVERLAPS PERIOD (DATE '2024-05-02', DATE '2024-05-05');
ALTER TABLE rates ADD CONSTRAINT one_rate UNIQUE (room, valid WITHOUT OVERLAPS);
SELECT * FROM information_schema.periods;
```

`PERIOD FOR name (start, end)` in CREATE TABLE (an application-time
period, feature T181 of SQL:2011 and later) names two columns of one type, both DATE or both
TIMESTAMP of one precision, as the half-open interval [start, end). The
columns become NOT NULL, and every row must have start < end (a "period
name must start before it ends" constraint error). A table has at most one
application-time period; its name is not a column's name. The period's
columns cannot be dropped or made nullable; other columns can.

A key with `period WITHOUT OVERLAPS` last, in `PRIMARY KEY (...)` or
`UNIQUE (...)`, in CREATE TABLE or ALTER TABLE ADD CONSTRAINT, allows
rows with equal key columns as long as their periods do not overlap. It
is checked once each statement is complete, including referential
actions and MERGE, so rows may trade periods within one statement. NULL
key columns never conflict unless the key says NULLS NOT DISTINCT. Such
a key cannot be referenced by a foreign key or used as an ON CONFLICT
target, and an INTEGER PRIMARY KEY with WITHOUT OVERLAPS is a composite
key, not the table's integer key.

Period predicates (T502) compare a period named by the table (`p` or `alias.p`) or `PERIOD (start, end)` with another period:
`OVERLAPS`, `EQUALS`, `CONTAINS`, `PRECEDES`, `SUCCEEDS`,
`IMMEDIATELY PRECEDES` and `IMMEDIATELY SUCCEEDS`. `CONTAINS` also takes
a single date or timestamp. All intervals are half-open: [a, b) PRECEDES
[c, d) when b <= c, and IMMEDIATELY PRECEDES when b = c. A NULL bound
gives UNKNOWN, and `PERIOD (start, end)` with start >= end is a range
error. A period name is not a value: it is valid only in these predicates.
`information_schema.periods` lists every period with its start and end
columns.

### Primary keys of any type, and upserts on any key

```sql
CREATE TABLE stock (shop INTEGER, sku TEXT, qty INTEGER, PRIMARY KEY (shop, sku));
CREATE TABLE days (day DATE CONSTRAINT days_key PRIMARY KEY, note TEXT);
CREATE TABLE moves (shop INTEGER, sku TEXT, FOREIGN KEY (shop, sku) REFERENCES stock);  -- the primary key

INSERT INTO stock VALUES (1, 'a', 5)
    ON CONFLICT (shop, sku) DO UPDATE SET qty = stock.qty + excluded.qty;
INSERT INTO accounts (email, n) VALUES ('x@y', 1)
    ON CONFLICT (email) DO UPDATE SET n = accounts.n + 1;               -- any UNIQUE constraint

ALTER TABLE log ADD CONSTRAINT log_key PRIMARY KEY (at, seq);
ALTER TABLE log DROP CONSTRAINT log_key;
```

A primary key (E141-03) may have any columns of any comparable types:
one INTEGER or BIGINT column is the table's integer key, as before, and
any other key is kept as a UNIQUE map flagged as the primary key. Its
columns are NOT NULL; `CONSTRAINT name` names either kind (default
`pk_table`). `ALTER TABLE ... ADD [CONSTRAINT name] PRIMARY KEY (columns)`
checks that the table has no primary key and no NULLs in the columns, and
makes them NOT NULL (undone with the change); DROP CONSTRAINT removes such
a key and leaves the columns NOT NULL. An INTEGER key cannot be dropped.
`REFERENCES table` without columns references the primary key, whatever
its width, and the information schema reports `PRIMARY KEY` with the
key's name.

`ON CONFLICT (columns)` names the integer key or any UNIQUE constraint or
UNIQUE index over exactly those columns, in any order; `DO UPDATE` without
a target uses the primary key. As in PostgreSQL, rows with NULL in the
target never conflict, and another key the row violates is an error.

### Data change delta tables

```sql
SELECT id FROM FINAL TABLE (INSERT INTO orders (note) VALUES ('a'), ('b')) AS o;   -- generated keys
SELECT o.id, o.total FROM OLD TABLE (UPDATE orders SET total = 0 WHERE id < 10) AS o;  -- values before
SELECT COUNT(*) FROM OLD TABLE (DELETE FROM orders WHERE total = 0) AS gone;
SELECT * FROM NEW TABLE (MERGE INTO stock USING arrivals AS a ON stock.sku = a.sku
                         WHEN MATCHED THEN UPDATE SET qty = stock.qty + a.qty
                         WHEN NOT MATCHED THEN INSERT VALUES (a.sku, a.qty)) AS s;
SELECT a.id, c.name FROM FINAL TABLE (INSERT INTO orders (customer) VALUES (7)) AS a
       JOIN customers AS c ON c.id = a.customer;
```

`{OLD | NEW | FINAL} TABLE (data change) AS name [(columns)]` (SQL:2023
7.6) is a FROM item whose rows are every column of the rows an INSERT,
UPDATE, DELETE or MERGE changes: OLD TABLE as they were before it (UPDATE,
DELETE, MERGE), NEW TABLE as it wrote them, after defaults, identity,
generated columns and BEFORE triggers (INSERT, upserts, UPDATE, MERGE).
FINAL TABLE is NEW TABLE checked once the change is complete: if an AFTER
trigger or a referential action changed or removed one of its rows, the
statement fails with DB_STATE. A delta table may appear only in the FROM
clause of the outermost query of a SELECT statement, not in subqueries,
WITH, set operations, views, functions or other statements; a view
changed through INSTEAD OF triggers cannot be its target.

The change and the query are one statement. The change runs when the
query executes, before the query reads anything else, so other FROM items
and subqueries see the changed tables. The whole result is computed then,
in a transaction of its own in autocommit, and fetched afterwards: an
error in the query, a constraint, an assertion or FINAL TABLE's check
undoes the change. Each execution of a prepared statement changes again.
EXPLAIN shows `DATA CHANGE name [plan | OLD TABLE]` without running it.

Fix: a referential action (CASCADE, SET NULL, SET DEFAULT) that updates
referencing rows fired `AFTER UPDATE OF column` triggers whatever their
columns; it now fires those that name a referencing column.

### LIKE, chained transactions and session values

```sql
CREATE TABLE archive (LIKE orders INCLUDING ALL, archived_at TIMESTAMP);
CREATE TABLE scratch (LIKE orders);          -- columns, types, domains, NOT NULL

BEGIN;
INSERT INTO orders VALUES (1, 'a');
COMMIT AND CHAIN;                           -- a new transaction, same access mode
UPDATE orders SET note = 'b';
ROLLBACK AND NO CHAIN;

SELECT CURRENT_USER, SESSION_USER, CURRENT_SCHEMA, CURRENT_CATALOG;  -- dsadb, dsadb, public, dsadb
DROP TABLE scratch RESTRICT;
```

`LIKE source` in CREATE TABLE (T171) copies the columns of a table or
view, with their types, domains and NOT NULL, at the point where it
appears among other column and constraint definitions; `{INCLUDING |
EXCLUDING} {DEFAULTS | CONSTRAINTS | GENERATED | ALL}` (T173) also copies
the columns' own defaults, the CHECK constraints and the generation
expressions. Primary keys, UNIQUE, foreign keys, indexes and identity are
not copied. The source is read when the statement is prepared.

`COMMIT` and `ROLLBACK` take `AND [NO] CHAIN` (T261): with CHAIN a new
transaction starts at once with the same access mode, and SET CONSTRAINTS
modes start afresh. CURRENT_USER, SESSION_USER and SYSTEM_USER are
`dsadb`, CURRENT_ROLE is NULL, and CURRENT_SCHEMA and CURRENT_CATALOG
are the schema and catalog the information schema reports. DROP of any
object takes RESTRICT, which is what it does; CASCADE is refused.

### Unicode normalization

```sql
SELECT NORMALIZE('e' || CHR(769)) = CHR(233);              -- TRUE: NFC composes
SELECT NORMALIZE(CHR(64257), NFKD);                          -- 'fi'
SELECT name FROM users WHERE name IS NOT NFC NORMALIZED;
SELECT NORMALIZE(name, NFKC) AS key, COUNT(*) FROM users GROUP BY NORMALIZE(name, NFKC);
```

`NORMALIZE(text [, NFC | NFD | NFKC | NFKD])` (SQL:2023 T061) returns the
text in the Unicode normalization form (NFC when omitted), and `text IS
[NOT] [NFC | NFD | NFKC | NFKD] NORMALIZED` tests whether it is in that
form, following UAX #15: full canonical or compatibility decomposition,
canonical ordering of combining marks, and canonical composition for NFC
and NFKC, with Hangul syllables composed and decomposed algorithmically.
The tables (src/unicode_norm.c, generated by scripts/unicode_norm.py) are
from Unicode 15.1.0, the version of the case mappings. NULL gives NULL;
text that is not valid UTF-8 fails with DB_TYPE.

### Assertions

```sql
CREATE ASSERTION no_overdraft
    CHECK (NOT EXISTS (SELECT 1 FROM accounts WHERE balance < 0));
CREATE ASSERTION within_budget
    CHECK ((SELECT SUM(balance) FROM accounts) <= (SELECT SUM(total) FROM budget))
    DEFERRABLE INITIALLY DEFERRED;

UPDATE accounts SET balance = balance - 500 WHERE id = 1;  -- fails if it overdraws
BEGIN;
INSERT INTO accounts VALUES (9, 1000);                     -- may exceed the budget for now
UPDATE budget SET total = total + 1000;
COMMIT;                                                    -- within_budget decides here
SET CONSTRAINTS within_budget IMMEDIATE;                   -- in a transaction: check now
DROP ASSERTION within_budget;
SELECT * FROM information_schema.assertions;
```

`CREATE ASSERTION name CHECK (condition) [[NOT] DEFERRABLE] [INITIALLY
{IMMEDIATE | DEFERRED}]` (SQL:2023 F521) states a condition over the whole
database; it may read any tables, views and functions. The condition must
hold when the assertion is created, and is then checked when a data
change (INSERT, UPDATE, DELETE, MERGE, TRUNCATE, also through views)
ends, if the change wrote rows of a table the assertion reads: false
fails the statement and undoes it, triggers included; unknown passes.
Changes made by triggers are checked when the statement that fired them
ends. A deferred assertion is checked at COMMIT instead, which rolls the
transaction back when it fails; `SET CONSTRAINTS {ALL | name, ...}
{DEFERRED | IMMEDIATE}` changes the mode for the rest of the
transaction, checking at once what becomes immediate. Which tables an
assertion reads is found by the names in its text and in the views and
functions it names, so a change may check an assertion that does not
depend on it. DROP TABLE, DROP VIEW and RENAME of a table an assertion
names fail; `DROP ASSERTION [IF EXISTS] name` removes one. Assertions
share the namespace of tables and are not tables; parameters are not
allowed in them. `information_schema.assertions` lists them with their
deferral, and `check_constraints` gives their conditions.

### The MATCH predicate

```sql
SELECT o.id FROM orders AS o
WHERE NOT ((o.customer, o.region) MATCH FULL (SELECT id, region FROM customers));

SELECT (1, NULL) MATCH PARTIAL (SELECT a, b FROM t),          -- some row has a = 1
       (3, 3) MATCH UNIQUE SIMPLE (SELECT a, b FROM t),        -- exactly one row equals it
       5 MATCH (VALUES (1), (5));
```

`row MATCH [UNIQUE] [SIMPLE | PARTIAL | FULL] (query)` (SQL:2023 F741)
tests a row, or a single value, against a query's rows with the rules of
referential constraints, and is never unknown. SIMPLE (the default) is
true when the row has a NULL; PARTIAL and FULL are true when it is all
NULL, and FULL is false when only some of it is. Otherwise a row of the
query must equal it, for PARTIAL in its non-NULL values, and with UNIQUE
exactly one row must. The query may be correlated and its width must be
the row's. Predicate subqueries (MATCH, IN, ANY, ALL and UNIQUE) read
their columns by position, so their select lists may repeat a name.

### Domains

```sql
CREATE DOMAIN quantity AS INTEGER DEFAULT 1 NOT NULL
    CONSTRAINT positive CHECK (VALUE > 0);
CREATE DOMAIN sku AS VARCHAR(12) CHECK (VALUE LIKE 'SKU-%');

CREATE TABLE line (id INTEGER PRIMARY KEY, item sku, qty quantity, spare quantity DEFAULT 5);
INSERT INTO line (id, item) VALUES (1, 'SKU-7');       -- qty 1, spare 5
INSERT INTO line VALUES (2, 'SKU-8', 0, 1);             -- fails: positive
SELECT CAST(? AS quantity);                             -- checks the value
CREATE FUNCTION half(q quantity) RETURNS quantity RETURN q / 2;

ALTER DOMAIN quantity SET DEFAULT 10;                   -- qty now defaults to 10
ALTER DOMAIN quantity ADD CONSTRAINT bounded CHECK (VALUE <= 1000);
ALTER DOMAIN quantity DROP CONSTRAINT bounded;
ALTER DOMAIN quantity RENAME CONSTRAINT positive TO above_zero;
ALTER DOMAIN quantity DROP NOT NULL;
DROP DOMAIN sku;                                        -- fails while line.item uses it
SELECT * FROM information_schema.domains;
```

`CREATE DOMAIN name [AS] type` (SQL:2023 F251) names a built-in data type
with a literal or clock DEFAULT and constraints: `NOT NULL` or `NULL`, and
`[CONSTRAINT name] CHECK (condition)`, where `VALUE` is the value being
checked; unnamed checks are called `domain_check`, `domain_check1`, and so
on. A domain types table columns (CREATE TABLE and ADD COLUMN), CAST
targets and function parameters and results. Every value written to a
column of the domain, cast to it, passed to such a parameter or returned
by such a function must satisfy its constraints; an unknown result
passes a CHECK, as for table constraints. A column without a DEFAULT of
its own takes the domain's, including later changes to it; `ALTER COLUMN
... DROP DEFAULT` returns a column to the domain's default. ADD COLUMN
checks the value existing rows receive.

`ALTER DOMAIN` sets or drops the default and NOT NULL, adds a CHECK
(stored values of every column of the domain must satisfy it), drops one
(`IF EXISTS`) and renames one. `DROP DOMAIN [IF EXISTS] name [RESTRICT]`
refuses while a column or function uses the domain; CASCADE, `NOT VALID`,
`COLLATE`, renaming a domain and domains of domains are not supported.
Domains share the namespace of tables, views, functions and triggers and
cannot take a built-in type's name. Statements prepared before a domain
changes fail with DB_STATE. CHECK conditions take no subqueries,
parameters, SQL-invoked functions, clocks, sequences or casts to domains;
TRY_CAST cannot target a domain. `information_schema.domains`,
`domain_constraints` and `check_constraints` describe domains, and
`information_schema.columns` names a column's domain (`domain_name`);
`column_default` shows only a column's own default.

### Row pattern recognition (MATCH_RECOGNIZE)

```sql
SELECT * FROM ticker MATCH_RECOGNIZE (
  PARTITION BY symbol ORDER BY day
  MEASURES strt.day AS start_day, LAST(down.day) AS bottom, LAST(up.day) AS end_day,
           COUNT(*) AS days, AVG(price) AS mean, MATCH_NUMBER() AS match
  ONE ROW PER MATCH
  AFTER MATCH SKIP TO LAST up
  PATTERN (strt down+ up+)
  DEFINE down AS down.price < PREV(down.price),
         up AS up.price > PREV(up.price)
) AS mr;

SELECT symbol, day, price, step, run_length FROM ticker MATCH_RECOGNIZE (
  PARTITION BY symbol ORDER BY day
  MEASURES CLASSIFIER() AS step, FINAL COUNT(*) AS run_length
  ALL ROWS PER MATCH
  PATTERN (flat{2,}? | PERMUTE(rise, fall) {- noise -}*)
  SUBSET move = (rise, fall)
  DEFINE flat AS price = PREV(price), rise AS price > PREV(price),
         fall AS price < PREV(price), noise AS COUNT(move.*) < 2
) AS mr;
```

`table MATCH_RECOGNIZE (...) [AS] name` (SQL:2016 and SQL:2023 R010)
finds runs of rows that match a regular expression over pattern
variables, in each partition in ORDER BY order. A variable matches a row
when its DEFINE condition is true with the row mapped to it; undefined
variables match any row. PATTERN takes concatenation, `|`, grouping,
`*`, `+`, `?`, `{n}`, `{n,}`, `{,m}` and `{n,m}`, each reluctant with a
trailing `?`, the anchors `^` and `$`, `PERMUTE(...)` and exclusion
`{- ... -}`; alternatives and repetitions are tried in the standard's
preference order, as by a backtracking regular expression engine.
`SUBSET u = (a, b)` names a union of variables.

In DEFINE and MEASURES, `a.col` is the column of the last row mapped to
`a`, and a bare column the last row so far (in DEFINE, the row being
tested). `FIRST(expr [, n])` and `LAST(expr [, n])` read the n-th row of a
variable from the start or the end of the match, `PREV(expr [, n])` and
`NEXT(expr [, n])` move n rows from it, also around FIRST and LAST; an
expression is NULL when there is no such row. `CLASSIFIER()` gives the
variable of a row, `MATCH_NUMBER()` numbers the partition's matches, and
COUNT (also `COUNT(a.*)`), SUM, AVG, MIN and MAX aggregate a variable's
rows. In MEASURES these see the match up to the row being reported
(RUNNING) unless marked FINAL, which sees the whole match.

ONE ROW PER MATCH (the default) returns the PARTITION BY columns and the
measures; ALL ROWS PER MATCH returns every row of every match: the
PARTITION BY and ORDER BY columns, the measures, then the input's other
columns. ALL ROWS PER MATCH shows empty matches as one row unless OMIT
EMPTY MATCHES; WITH UNMATCHED ROWS adds the rows no match covers, with
NULL measures. AFTER MATCH SKIP PAST LAST ROW (the default), TO NEXT ROW,
TO FIRST v and TO [LAST] v choose where the next match may start; a skip
to a variable the match did not use, or back to its first row, fails
with DB_STATE. Unquoted variable names fold to lower case, so CLASSIFIER
returns them in lower case. The input is any table, view or derived table
(the first FROM item, joined with others afterwards); the output is a
derived table, so it can be filtered, grouped, joined and used in views.
Conditions that read only the tested row and its neighbours are computed
once per row and variable; others are evaluated on every attempt, and a
match attempt stops with DB_LIMIT after four million steps. DEFINE and
MEASURES take no subqueries, parameters or window functions.

### OVERLAPS and UNIQUE predicates

```sql
SELECT * FROM bookings a JOIN bookings b ON a.room = b.room AND a.id < b.id
WHERE (a.starts, a.ends) OVERLAPS (b.starts, b.ends);
SELECT (TIMESTAMP '2026-01-01 10:00:00', INTERVAL '2' HOUR) OVERLAPS (slot_start, slot_end);
SELECT dept FROM staff s WHERE UNIQUE (SELECT email FROM staff t WHERE t.dept = s.dept);
SELECT ABS(TIMESTAMP '2026-01-01 00:00:00' - TIMESTAMP '2026-01-03 12:00:00');   -- 2 12:00:00
```

`(start, end) OVERLAPS (start, end)` (SQL:2023 8.14, F053) compares two
periods of DATE, TIME or TIMESTAMP values; either end may be written
first, or given as an interval from the start. Each period runs from its
smaller end, and the result follows the standard's definition under
three-valued logic, so periods that only touch do not overlap and a NULL
end usually makes the answer unknown. `UNIQUE (query)` (8.11, F291) is
true when no two rows of the query without NULLs are equal, and may be
correlated. `ABS` also takes intervals.

### Triggers

```sql
CREATE TRIGGER audit_balance AFTER UPDATE OF balance ON accounts
  REFERENCING OLD ROW AS o NEW ROW AS n
  FOR EACH ROW WHEN (o.balance <> n.balance)
  INSERT INTO audit VALUES (n.id, o.balance, n.balance, CURRENT_TIMESTAMP);
CREATE TRIGGER normalize BEFORE INSERT OR UPDATE ON accounts FOR EACH ROW
  BEGIN ATOMIC
    SET new.owner = UPPER(TRIM(new.owner));
    SET new.balance = COALESCE(new.balance, 0);
  END;
CREATE TRIGGER no_overdraft BEFORE UPDATE ON accounts FOR EACH ROW WHEN (new.balance < 0)
  SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT = 'balance cannot go negative';
CREATE TRIGGER totals AFTER INSERT ON orders REFERENCING NEW TABLE AS added
  FOR EACH STATEMENT UPDATE stats SET orders = orders + (SELECT COUNT(*) FROM added);
DROP TRIGGER totals;
```

`CREATE TRIGGER name {BEFORE | AFTER} event [OR event ...] ON table
[REFERENCING ...] [FOR EACH {ROW | STATEMENT}] [WHEN (condition)] action`
(SQL:2023 T211, T212, T213, T217) runs an action when INSERT, UPDATE
[OF columns] or DELETE changes a base table. The action is one statement
or `BEGIN ATOMIC statement; ... END`. Row triggers see the changed row as
`NEW` and `OLD` unless REFERENCING renames them (`OLD [ROW] [AS] o`,
`NEW [ROW] [AS] n`); AFTER triggers may also name `OLD TABLE` and
`NEW TABLE` transition tables, which their statements read like tables.
Statement triggers are FOR EACH STATEMENT, the default, and fire once per
statement even when it changes no rows.

BEFORE row triggers run on each proposed row, before generated columns,
CHECK constraints and keys are checked: `SET new.column = expression`
changes the row, and `SIGNAL SQLSTATE 'xxxxx' [SET MESSAGE_TEXT =
'text']` rejects the statement with DB_CONSTRAINT. BEFORE triggers cannot
change data. AFTER triggers run INSERT, UPDATE, DELETE or MERGE
statements, or SIGNAL, once the statement's changes and its referential
actions are done: row triggers for every changed row, including rows that
cascading foreign keys changed, and statement triggers for the
statement's own table. Triggers of one timing fire in the order they
were created (name order until 0.99.3), each for all its rows in turn. MERGE fires the triggers of the events its clauses
cause, and `INSERT ... ON CONFLICT DO UPDATE` runs BEFORE INSERT on every
proposed row, then BEFORE UPDATE and UPDATE triggers for rows it updates.
`UPDATE OF columns` fires when the SET list names one of them (referential
actions count as naming their columns).

Everything a trigger does belongs to the triggering statement: it commits
or rolls back with it, and in autocommit mode the statement runs in a
transaction of its own. Triggers may fire other triggers, up to 16 levels
deep. A trigger is checked when created by compiling its statements, and
compiled again whenever it fires, so it sees the tables and columns as
they are then. Trigger names share the namespace of tables. DROP TABLE
drops the table's triggers and RENAME TABLE keeps them;
`information_schema.triggers` lists them with one row per event. The CLI
keeps the semicolons inside `BEGIN ATOMIC ... END` together.

#### INSTEAD OF triggers

```sql
CREATE VIEW dept_totals AS SELECT dept, SUM(salary) AS total, COUNT(*) AS n
  FROM emp GROUP BY dept;
CREATE TRIGGER raise INSTEAD OF UPDATE ON dept_totals FOR EACH ROW
  UPDATE emp SET salary = salary + (new.total - old.total) / old.n WHERE dept = old.dept;
CREATE TRIGGER close_dept INSTEAD OF DELETE ON dept_totals
  DELETE FROM emp WHERE dept = old.dept;
UPDATE dept_totals SET total = total + 1000 WHERE dept = 'dev';
DELETE FROM dept_totals WHERE n < 2 RETURNING dept;
```

`CREATE TRIGGER name INSTEAD OF {INSERT | UPDATE | DELETE} [OR ...] ON
view [REFERENCING OLD [ROW] AS o NEW [ROW] AS n] [FOR EACH ROW] [WHEN
(condition)] action` (T213) makes a view take changes of that kind,
whatever its query: the statement changes nothing itself, and the
triggers run once for each row of the view it would change. DELETE and
UPDATE read the view and keep the rows their WHERE accepts, with OLD the
view's row; UPDATE's NEW is OLD with the SET list applied; INSERT's NEW is
a row of the view built from VALUES or a query, NULL in columns it does
not list. Every row is computed before any trigger fires. A trigger for
the event takes precedence over updating the view automatically; without
one, a view that is not updatable refuses the change. RETURNING returns
the NEW rows, or the OLD rows of DELETE, and the statement counts the rows
the triggers were run for. INSTEAD OF triggers are row triggers on views,
without transition tables or an UPDATE column list; BEFORE and AFTER
triggers stay on base tables. DROP VIEW drops a view's triggers and
renaming it keeps them; `information_schema.triggers` reports the timing
`INSTEAD OF`, and `information_schema.views` reports
`is_trigger_updatable`, `is_trigger_deletable` and
`is_trigger_insertable_into`. A statement prepared before an INSTEAD OF
trigger for its view and event was created or dropped fails with
`DB_STATE` and must be prepared again.

### SQL-invoked functions

```sql
CREATE FUNCTION net(price DECIMAL(10,2), rate DECIMAL(4,3)) RETURNS DECIMAL(10,2)
  DETERMINISTIC RETURN price * (1 - rate);
CREATE FUNCTION customer_name(k INTEGER) RETURNS VARCHAR(40) READS SQL DATA
  RETURN (SELECT name FROM customers WHERE id = k);
CREATE OR REPLACE FUNCTION label(k INTEGER) RETURNS TEXT RETURNS NULL ON NULL INPUT
  RETURN customer_name(k) || ' #' || CAST(k AS TEXT);
SELECT label(customer_id), SUM(net(price, 0.2)) FROM orders GROUP BY label(customer_id);
SELECT * FROM information_schema.routines;
DROP FUNCTION label;
```

`CREATE [OR REPLACE] FUNCTION name ([IN] param type, ...) RETURNS type
[characteristics] RETURN expression` (SQL:2023 T321) defines a function
whose body is one expression over its parameters (see Functions with
SQL/PSM bodies for the others): CASE, subqueries that
read tables, calls of other functions and any built-in. The
characteristics `LANGUAGE SQL`, `[NOT] DETERMINISTIC`, `CONTAINS SQL`,
`READS SQL DATA`, `NO SQL`, `SPECIFIC name`, `PARAMETER STYLE SQL` and
`{RETURNS NULL | CALLED} ON NULL INPUT` may come in any order. Arguments
are assigned to the parameter types as an INSERT assigns to columns
(numbers convert and round, DATE widens to TIMESTAMP, VARCHAR limits are
enforced), and the body's value is cast to the return type, which must be
assignable from it. Inside the body a column of an inner query hides a
parameter of the same name, and `name.param` names the parameter
explicitly.

The definition is stored as text, like a view, and compiled at each call
site, so the body sees the tables, views and functions that exist when the
calling statement is prepared. A statement prepared before a function or
view it uses is replaced or dropped fails with DB_STATE and must be
prepared again; a rolled back replacement leaves it valid. Bodies cannot
call themselves, use aggregates or window functions at their top level,
contain parameters, or use NEXTVAL, SETVAL or NEXT VALUE FOR, and CHECK
constraints and generated columns cannot call functions. A name already
used by a built-in function or keyword form is refused. Calls work
anywhere an expression does, including GROUP BY (calls of the same
function with the same arguments match), window clauses, RETURNING, MERGE
and recursive queries; each call site counts toward the limit of 64
nested queries per statement. An error inside a body points at the call
and names the function. `information_schema.routines` and
`information_schema.parameters` describe functions and their parameters.

### Intervals

```sql
CREATE TABLE trips(id INTEGER, took INTERVAL HOUR TO MINUTE, term INTERVAL YEAR TO MONTH);
INSERT INTO trips VALUES (1, INTERVAL '2:30' HOUR TO MINUTE, INTERVAL '1-6' YEAR TO MONTH);
SELECT DATE '2026-01-31' + INTERVAL '1' MONTH;             -- 2026-02-28
SELECT TIMESTAMP '2026-01-02 06:00:00' - TIMESTAMP '2026-01-01 00:00:00';  -- 1 06:00:00
SELECT AVG(took), SUM(took) FROM trips WHERE took > INTERVAL '90' MINUTE;
SELECT INTERVAL '1 day 2 hours', CAST('3 weeks' AS INTERVAL), EXTRACT(HOUR FROM took) FROM trips;
SELECT SUM(v) OVER (ORDER BY at RANGE BETWEEN INTERVAL '1' HOUR PRECEDING AND CURRENT ROW) FROM events;
```

`INTERVAL YEAR TO MONTH` and `INTERVAL DAY TO SECOND` (SQL:2023 F052)
are two types: a year-month interval counts months, a day-time interval
counts seconds to the microsecond, and the two never mix. Columns, CASTs
and literals take any qualifier — `YEAR`, `YEAR TO MONTH`, `MONTH`, `DAY`,
`DAY TO HOUR|MINUTE|SECOND`, `HOUR`, `HOUR TO MINUTE|SECOND`, `MINUTE`,
`MINUTE TO SECOND`, `SECOND`, with `(p)` leading and `(s)` fractional
seconds precisions — which decides how text is read and what an
assignment keeps: trailing fields are truncated and seconds rounded to
the precision. A bare `INTERVAL` is DAY TO SECOND. Literals use the
qualifier's format (`'2-6' YEAR TO MONTH`, `'3 12:30:45.5' DAY TO SECOND`)
or quantities with units (`'1 year 2 months'`, `'1.5 hours'`,
`'3 days 04:05:06'`). Values print as `[-]Y-M` or `[-][D ]HH:MM:SS[.f]`.

Intervals add and subtract, negate, multiply and divide by numbers
(months truncate toward zero, seconds round to microseconds), compare,
group, sort, index and aggregate with SUM, AVG, MIN and MAX. Adding a
year-month interval to a DATE or TIMESTAMP keeps the day within the month
(January 31 plus one month is February 28); a DATE plus a day-time
interval is a TIMESTAMP, and a TIME wraps around midnight. TIMESTAMP and
TIME differences are DAY TO SECOND intervals, while DATE - DATE still
counts days. EXTRACT reads YEAR and MONTH or DAY, HOUR, MINUTE, SECOND
and EPOCH, each with the interval's sign, and RANGE window frames over
datetime keys take interval offsets. Months stay below 10^9 and seconds
below 10^14.

### Unicode case mapping and trims

`UPPER`, `LOWER` and `INITCAP` map every Unicode letter with the simple
case mappings of Unicode 15.1 (one character to one character: `ß` stays
`ß`, `İ` lowers to `i`); text that is not valid UTF-8 keeps the ASCII
rules. `LTRIM(text, characters)`, `RTRIM(text, characters)` and
`BTRIM(text [, characters])` (SQL:2023 T056) remove any of the given
characters from the start, the end or both; with one argument they remove
spaces. `TRIM(LEADING|TRAILING|BOTH c FROM text)` still takes a single
character, as the standard requires.

### Sampling, percentages and CORRESPONDING

```sql
SELECT AVG(amount) FROM orders TABLESAMPLE BERNOULLI (5) REPEATABLE (42);
SELECT * FROM orders TABLESAMPLE SYSTEM (1);
SELECT * FROM scores ORDER BY points DESC FETCH FIRST 10 PERCENT ROWS WITH TIES;
SELECT * FROM staff UNION CORRESPONDING SELECT * FROM contractors;
SELECT * FROM a EXCEPT CORRESPONDING BY (id, email) SELECT * FROM b;
```

`TABLESAMPLE BERNOULLI (p)` keeps each row of a base table with
probability p percent, `SYSTEM (p)` each block of 64 row IDs (SQL:2023
T613). Decisions hash the row ID with the `REPEATABLE (seed)` value, so a
repeatable sample stays the same while rows are added or removed around
it; without REPEATABLE every execution draws a new seed. Sampling the
inner side of a LEFT JOIN happens before null extension; RIGHT and FULL
joins of a sampled table are refused. `FETCH FIRST p PERCENT ROWS ONLY |
WITH TIES` (F866) returns ceil(p × n / 100) rows of the n ordered rows,
computed exactly, after OFFSET; it requires ORDER BY, and p may be a
parameter. `UNION`, `INTERSECT` and `EXCEPT` take `CORRESPONDING [BY
(columns)]` (F301, F302): operands are matched by column name, in the
left operand's order.

### SEARCH and CYCLE in recursive queries

```sql
WITH RECURSIVE reach(node, depth) AS (
  SELECT 1, 0
  UNION ALL
  SELECT e.dst, r.depth + 1 FROM reach AS r JOIN edges AS e ON e.src = r.node)
  SEARCH DEPTH FIRST BY node SET visit
  CYCLE node SET looped USING trail
SELECT node, depth, looped FROM reach ORDER BY visit;
```

`SEARCH DEPTH FIRST` or `SEARCH BREADTH FIRST BY cols SET name` (SQL:2023
T131) adds a column whose order is the depth-first or breadth-first order
of the walk. `CYCLE cols SET mark [TO value DEFAULT value] USING path`
marks a row whose CYCLE values already appear on its path and does not
expand it, so a walk over a cyclic graph ends. Without TO and DEFAULT the
mark is a BOOLEAN (T133); otherwise the values are text, boolean or
integer literals. The sequence and path are opaque TEXT keys for ordering
and comparison: each element is the hexadecimal of an order-preserving
encoding of the BY or CYCLE values (NULL first), followed by `/`. The arms
must be SELECTs that each name the recursive query once in FROM.

### Regular expressions

```sql
SELECT name FROM people WHERE name LIKE_REGEX '^[A-Z]' FLAG 'i';
SELECT OCCURRENCES_REGEX('a' IN 'banana'),                         -- 3
       POSITION_REGEX(AFTER 'an' IN 'banana' OCCURRENCE 2),        -- 6
       SUBSTRING_REGEX('(\w+)@(\w+)' IN 'mail bob@example' GROUP 2), -- example
       TRANSLATE_REGEX('(\w+) (\w+)' IN 'hello world' WITH '$2 $1'); -- world hello
SELECT REGEXP_REPLACE(phone, '[^0-9]', '') FROM contacts;
```

`LIKE_REGEX`, `OCCURRENCES_REGEX`, `POSITION_REGEX`, `SUBSTRING_REGEX` and
`TRANSLATE_REGEX` (SQL:2023 F841–F847) take XQuery regular expressions:
`.`, classes with ranges, negation and subtraction (`[a-z-[aeiou]]`),
`\d \s \w \i \c` and their complements, Unicode categories `\p{Lu}` and
`\P{N}`, groups and `(?:…)`, alternation, greedy and reluctant quantifiers
(`*? +? ?? {m,n}?`), anchors `^ $` and back-references `\1`. `FLAG` takes
`s` (dot matches newlines), `m` (anchors at lines), `i` (case-insensitive,
with Unicode simple case mappings), `x` (ignore whitespace outside classes)
and `q` (literal pattern). The functions accept `FROM start`, `USING
CHARACTERS | OCTETS`, `OCCURRENCE n` (or `ALL` for TRANSLATE_REGEX, the
default), `GROUP g`, `START | AFTER` and `WITH replacement`, where `$N`
names a group and `\$` and `\\` are literal. Patterns may be computed per
row. `REGEXP_LIKE`, `REGEXP_COUNT`, `REGEXP_INSTR`, `REGEXP_SUBSTR` and
`REGEXP_REPLACE` take the same patterns with Oracle-style positional
arguments; REGEXP_REPLACE replaces every match unless given an occurrence.

Matching runs on Unicode code points (the subject must be UTF-8) with
the priorities of a backtracking matcher: the leftmost match, preferring
earlier alternatives and greedy or reluctant repetitions as written.
Without back-references a Pike VM runs in time linear in the subject;
with them a backtracking executor stops with `DB_LIMIT` after 20 million
steps. After an empty match the next one starts at the same place only if
it is not empty, as in Python 3.7 and later. A loop iteration that
matches nothing ends the loop. Searches from `FROM start` see the subject
from that position, so `^` matches there; positions are still counted
from the start of the whole subject. Invalid patterns, flags or
replacements raise `DB_SYNTAX`; bad positions, occurrences or groups
`DB_RANGE`. Unicode block escapes (`\p{IsBasicLatin}`) are not supported.
Up to 16 compiled patterns are cached per database.

### Deferred constraints

```sql
CREATE TABLE employee(id INTEGER PRIMARY KEY, team_id INTEGER);
CREATE TABLE team(id INTEGER PRIMARY KEY,
  lead_id INTEGER REFERENCES employee DEFERRABLE INITIALLY DEFERRED);
ALTER TABLE employee ADD FOREIGN KEY (team_id) REFERENCES team DEFERRABLE;
BEGIN;
INSERT INTO team VALUES (1, 10);        -- employee 10 does not exist yet
INSERT INTO employee VALUES (10, 1);
COMMIT;                                 -- checked here
BEGIN;
SET CONSTRAINTS ALL DEFERRED;           -- or a list of names; IMMEDIATE checks at once
...
```

A foreign key declared `DEFERRABLE` (SQL:2023 F271) can wait for COMMIT:
`INITIALLY DEFERRED` ones always do inside an explicit transaction, and
`SET CONSTRAINTS {ALL | name, ...} {DEFERRED | IMMEDIATE}` switches them
for the rest of the transaction. While deferred, the checks that a child
row has its parent and that no NO ACTION parent key still in use has gone
run at COMMIT over every change of the transaction; a violation refuses
the COMMIT and rolls the transaction back. Making a constraint IMMEDIATE
first checks what is pending. Referential actions (CASCADE, SET NULL, SET
DEFAULT) and RESTRICT never wait, and in autocommit every check runs at the
statement's end. `table_constraints` shows `is_deferrable` and
`initially_deferred`.

### Row membership, column aliases and transaction modes

```sql
SELECT * FROM orders WHERE (customer_id, sku) IN (SELECT customer_id, sku FROM returns);
SELECT * FROM orders WHERE (customer_id, sku) NOT IN (SELECT customer_id, sku FROM returns);
SELECT c, d FROM pairs AS p(c, d) JOIN totals t(c2, n) ON p.c = t.c2;
SELECT EXTRACT(DOW FROM d), EXTRACT(EPOCH FROM ts), EXTRACT(MILLISECONDS FROM ts),
       EXTRACT(CENTURY FROM d), CAST(code AS VARCHAR(3)), CAST(flag AS CHAR(5));
START TRANSACTION ISOLATION LEVEL SERIALIZABLE, READ ONLY;
SET TRANSACTION READ WRITE;
```

A row-valued `IN` (or `NOT IN`) subquery compares whole rows under
three-valued logic: TRUE for an equal row, UNKNOWN when no row is equal but
one could be (a NULL on either side, every other column equal), else FALSE.
The subquery's rows are hashed once per evaluation, so the common case
without NULLs costs one lookup. A table, view or WITH query in FROM takes a
list of column names after its alias, as derived tables do. EXTRACT adds
DOW (Sunday 0), DECADE, CENTURY, MILLENNIUM, MILLISECONDS (exact, with the
microseconds) and EPOCH (exact DECIMAL seconds since 1970-01-01). CAST to
`VARCHAR(n)` keeps the first n characters and `CHAR(n)` also pads, as SQL
specifies for casts; CAST to VARCHAR without a length is unbounded.
`START TRANSACTION`/`BEGIN` and `SET TRANSACTION` accept isolation levels
(read committed, repeatable read and serializable run as PostgreSQL's
do, see [Features](#features)), `READ ONLY` (writes and DDL are refused
until COMMIT or ROLLBACK), `READ WRITE` and `[NOT] DEFERRABLE`, apart by
commas or spaces; SET TRANSACTION must come before the transaction's
first change, and its isolation level before its first query.

### Indexes

```sql
CREATE INDEX orders_customer ON orders (customer_id);
CREATE INDEX ON line (sku, warehouse);                 -- named line_sku_warehouse_idx
CREATE UNIQUE INDEX IF NOT EXISTS customer_email ON customer (email);
EXPLAIN SELECT * FROM orders WHERE customer_id = ?;    -- SEARCH USING INDEX orders_customer
CREATE INDEX orders_placed ON orders (placed_at);
EXPLAIN SELECT * FROM orders WHERE placed_at >= ? AND placed_at < ?;
                                                       -- RANGE USING INDEX orders_placed
EXPLAIN SELECT * FROM orders ORDER BY placed_at DESC LIMIT 20;
                                                       -- ORDER USING INDEX orders_placed | TOP-N IN INDEX ORDER
EXPLAIN SELECT count(*) FROM orders WHERE placed_at < CAST(? AS DATE);
                                                       -- RANGE USING INDEX orders_placed | AGGREGATE
CREATE INDEX orders_status ON orders (status);
CREATE INDEX customer_name ON customer (name);
EXPLAIN SELECT * FROM orders WHERE status IN ('new', 'held');
                                                       -- IN-LIST RANGE USING INDEX orders_status
EXPLAIN SELECT * FROM customer WHERE name LIKE ? || '%';
                                                       -- PREFIX RANGE USING INDEX customer_name
EXPLAIN SELECT max(placed_at) FROM orders;             -- SCAN TABLE | MIN/MAX FROM INDEX
CREATE INDEX notes_fts ON notes USING GIN (to_tsvector('english', body));
EXPLAIN SELECT id FROM notes WHERE to_tsvector('english', body) @@ websearch_to_tsquery('english', ?);
                                                       -- TEXT SEARCH USING INDEX notes_fts
DROP INDEX IF EXISTS orders_customer;
SELECT * FROM information_schema.indexes;
```

A secondary index maps the hash of its key columns to a chain of the rows
holding that key, kept current by every INSERT, UPDATE, DELETE, upsert,
MERGE, TRUNCATE, VACUUM and ROLLBACK, and rebuilt from the rows when a
database loads. When WHERE has equalities between every column of an index
and constants, parameters or outer references (correlated subqueries), the
scan reads only that chain; the whole WHERE still runs on each candidate.
UNIQUE constraints and unique indexes serve the same lookups through their
maps. Without a primary-key path the planner prefers a UNIQUE key, then the
widest covered index. Foreign key actions and checks find referencing rows
through an index on the referencing columns instead of scanning the child
table. A unique index enforces uniqueness like a UNIQUE constraint but is
not one: it is dropped with DROP INDEX and does not appear in
`table_constraints`. Indexed columns cannot be dropped. Index names are
unique in the database. Prepared statements on a table are prepared again
after CREATE INDEX or DROP INDEX on it (C callers see `DB_STATE`, "prepare
again"; the Python module does it for them), so they plan with the
indexes the table has.

Ranges and ORDER BY use an index's first column too. The first statement
that needs it builds the index's ordered view, the column's values in
order with NULLs first; later writes note the rows they link, and the next
reader merges them in. WHERE bounds on the column (`<`, `<=`, `>`, `>=`,
`BETWEEN`, or `=` on the first column of a longer index) read just the
rows between them (`RANGE USING INDEX`); when the bounds are the whole
WHERE the rows need no other test, and `count(*)` counts them. A range
that holds much of the table scans it instead. A bound may be computed,
as `CAST(? AS DATE)`, `? + 1` or `lower(?)`: it is worked out once per
execution, unless it changes from row to row (random(), uuid(), user
functions), when the WHERE reads every row. `col IN (values)` reads each
value's rows (`IN-LIST RANGE USING INDEX`), and `col LIKE pattern [ESCAPE
e]` the rows whose text begins with the pattern's literal prefix
(`PREFIX RANGE USING INDEX`; LIKE compares bytes, case-sensitive, and the
WHERE judges the rest of the pattern); a pattern that opens with `%` or
`_` has no prefix. MIN and MAX of the column, alone in an aggregate over
the table or over a range of the same column, come from the ends of the
view without reading rows (`MIN/MAX FROM INDEX`); among values that
compare equal, as times with different zones, the one in the row a scan
meets first. ORDER BY the column under
a LIMIT reads rows in that order, NULLs where the ORDER BY puts them and
ties in table order, and stops once no later row can enter the result
(`ORDER USING INDEX`), with or without a range on the same column. Given
a range on one index and an order on another index or the primary key,
the cheaper is chosen at execution from the range's size. Indexes on an
expression serve all of this on that expression. Strings under a
collation, or of an enumerated type, compare otherwise than as stored, so
their indexes serve none of this, and the WHERE reads the table. `USING
BTREE`, `ASC` and `DESC` are accepted; the view is read either way.

Text searches use an index of tsvectors: an index on `to_tsvector(...)`
(or `setweight`/`strip` of one), on a generated column of tsvectors, or
on a TSVECTOR column. The first `vector @@ query` that names it builds
an inverted index over the rows' tsvectors (the hidden column of an
expression index already holds them, so nothing is split again), and
writes are folded in at the next search. The query's lexemes name the
candidate rows (`TEXT SEARCH USING INDEX`): AND intersects, OR unites,
NOT complements and a prefix (`ab:*`) unites the lexemes it begins.
Those rows are the matches when the query has no phrase and no weights;
otherwise each is judged from a forward index of the rows' lexemes,
positions and weights, built when first wanted, so phrases (`<->`,
`<N>`) need no row either. A query alone in the WHERE then answers
`count(*)` without reading rows, and, while rows have come in ascending
INTEGER primary keys (the inverted index is built in key order), `ORDER
BY` the key `LIMIT n` stops at the first n matches. Where the WHERE has
more conditions, or the search sits under OR or NOT, the WHERE still
checks the rows, reading the stored tsvector instead of splitting each
document again. A TSVECTOR column that holds a value that is no
tsvector, which @@ splits as a document, makes the index give up and the
search read the table, until the next write.
`USING GIN`, `GIST` and the other methods are accepted alike.

MySQL's spellings are read too: `KEY name (columns)`, `INDEX`, `UNIQUE
KEY`, `FULLTEXT KEY` and `SPATIAL KEY` inside CREATE TABLE, `ALTER TABLE
... ADD INDEX | KEY | UNIQUE INDEX` and `DROP INDEX | KEY name`, prefix
lengths (`name(20)`, which index the whole value) and `USING BTREE`
before or after the columns. A MySQL index name already used by another
table's index becomes `table_name`. An index on an expression, and a
UNIQUE index with WHERE, work as "Indexes on expressions" describes; an
ordinary index with WHERE indexes every row, which serves the same
queries.

### Changing constraints

```sql
ALTER TABLE orders ADD CONSTRAINT positive_total CHECK (total >= 0);
ALTER TABLE customer ADD UNIQUE NULLS NOT DISTINCT (phone);
ALTER TABLE orders ADD FOREIGN KEY (agent_id) REFERENCES agent ON DELETE SET NULL;
ALTER TABLE orders DROP CONSTRAINT IF EXISTS positive_total;
```

`ALTER TABLE ... ADD [CONSTRAINT name]` takes a CHECK, UNIQUE or FOREIGN
KEY constraint with the same syntax and default names as CREATE TABLE,
and first checks every row the table holds: a CHECK that some row fails,
a repeated UNIQUE key or a row without its parent refuses the statement.
`DROP CONSTRAINT [IF EXISTS] name [RESTRICT]` removes one; a UNIQUE
constraint that a foreign key references and the primary key stay. Both
are transactional and logged, so later references, cycles between tables
and constraints on existing data are possible. Prepared statements that
write the table are prepared again after a CHECK or UNIQUE change. A table
created in the open transaction takes constraint changes after COMMIT (its
CREATE TABLE log record carries its constraints as of COMMIT).

### Foreign keys

```sql
CREATE TABLE customer(id INTEGER PRIMARY KEY, email TEXT UNIQUE);
CREATE TABLE orders(
  id INTEGER PRIMARY KEY,
  customer_id INTEGER REFERENCES customer ON DELETE CASCADE ON UPDATE CASCADE,
  contact TEXT REFERENCES customer(email) ON DELETE SET NULL,
  parent_id INTEGER REFERENCES orders(id));            -- self-reference
CREATE TABLE line(order_id INTEGER, n INTEGER, UNIQUE (order_id, n));
CREATE TABLE shipment(id INTEGER PRIMARY KEY, order_id INTEGER, n INTEGER,
  CONSTRAINT shipped_line FOREIGN KEY (order_id, n) REFERENCES line (order_id, n) MATCH FULL);
DELETE FROM customer WHERE id = 7;   -- removes 7's orders, and their children in turn
SELECT * FROM information_schema.referential_constraints;
```

A `REFERENCES` column constraint or a `FOREIGN KEY (...)` table
constraint (SQL:2023 E141-04, F191, T191 to T193) names a parent table
and its primary key or the columns of one of its UNIQUE constraints. A
child row whose key has no NULL must match a parent row; `MATCH FULL`
also rejects partly NULL keys. `ON DELETE` and `ON UPDATE` take `NO
ACTION` (the default), `RESTRICT`, `CASCADE`, `SET NULL` or `SET
DEFAULT`. Checks are per statement: the statement first makes its own
changes, then the actions run generation by generation (so cascades
reach grandchildren and self-referencing trees), and finally every new
or changed child row must have its parent and no parent key in use by a
`NO ACTION` constraint may have gone. Rows that actions change still meet
their CHECK constraints, NOT NULL, UNIQUE and recomputed generated
columns. Any failure undoes the whole statement, with its actions.

Referenced tables cannot be dropped or truncated while another table
references them, and referencing or referenced columns cannot be dropped.
Parent and child column types must compare: exact numbers with exact
numbers, DATE with TIMESTAMP, otherwise the same type. A referential
action cannot change a generated column. Constraints are stored with the
child table, appear in `information_schema.table_constraints`,
`key_column_usage` (with `position_in_unique_constraint`) and
`referential_constraints`, and are checked by `db_integrity_check`.
Finding child rows scans the child table once per constraint and
generation, with the removed parent keys in a hash map; parent lookups
use the primary-key or UNIQUE maps.

### SIMILAR TO and more string functions

```sql
SELECT code FROM parts WHERE code SIMILAR TO '[A-Z]{2}-[0-9]{3,4}(-X)?';
SELECT name SIMILAR TO '(Mc|Mac)%' , note NOT SIMILAR TO '%!%%' ESCAPE '!' FROM people;
SELECT INITCAP('hello wORLD'), TRANSLATE('2026-12-10', '-', '/'), ASCII('A'), CHR(233),
       WIDTH_BUCKET(price, 0, 100, 10), LOCALTIMESTAMP;
```

`SIMILAR TO` (SQL:2023 T141) matches the whole string against an SQL
regular expression: `%`, `_`, `|`, `*`, `+`, `?`, `{m}`, `{m,}`, `{m,n}`,
parentheses and bracket classes with ranges, `^` negation and
`[:ALPHA:]`, `[:DIGIT:]`, `[:ALNUM:]`, `[:UPPER:]`, `[:LOWER:]`,
`[:SPACE:]`; `ESCAPE` makes the next character literal. Like `LIKE`, it
matches bytes. Patterns compile to a Thompson automaton simulated with a
set of active states, so nested repetitions such as `(a|aa)*b` stay linear
in the input. `INITCAP`, `TRANSLATE` (by UTF-8 character), `ASCII`, `CHR`,
`WIDTH_BUCKET` and `LOCALTIME`/`LOCALTIMESTAMP` (the statement clock, as
the engine has no time zones) round out the string and numeric functions.

### Generated columns

```sql
CREATE TABLE line(
  id INTEGER PRIMARY KEY, price DECIMAL(8,2), qty INTEGER,
  total DECIMAL(12,2) GENERATED ALWAYS AS (price * qty) STORED,
  sku TEXT GENERATED ALWAYS AS ('L-' || CAST(id AS TEXT)) CHECK (sku <> 'L-0'));
INSERT INTO line (id, price, qty) VALUES (1, 2.50, 4);     -- total 10.00, sku 'L-1'
UPDATE line SET qty = 6;                                    -- total 15.00
```

A stored generated column (SQL:2023 T175) is computed from the other
columns of its row by every INSERT, UPDATE, upsert and MERGE, before CHECK
constraints run. Its expression follows the CHECK rules (no subqueries,
parameters, aggregates, clock, sequences or ROW_ID) and cannot read
generated columns. Writes may give it only `DEFAULT`. The expression
source is stored with the table; columns it reads cannot be dropped or
renamed, and the generated column itself cannot be dropped, be the primary
key, or take a DEFAULT.

### Sequences and identity columns

```sql
CREATE SEQUENCE invoice_no AS INTEGER START WITH 1000 INCREMENT BY 1 NO CYCLE;
SELECT NEXT VALUE FOR invoice_no, nextval('invoice_no'), currval('invoice_no');
SELECT setval('invoice_no', 5000);              -- the next value is 5001
ALTER SEQUENCE invoice_no RESTART WITH 1 INCREMENT BY 10;

CREATE TABLE orders(
  id BIGINT GENERATED ALWAYS AS IDENTITY (START WITH 100) PRIMARY KEY,
  note TEXT);
INSERT INTO orders (note) VALUES ('a'), ('b');          -- ids 100, 101
INSERT INTO orders VALUES (DEFAULT, 'c');
INSERT INTO orders OVERRIDING SYSTEM VALUE VALUES (7, 'imported');
ALTER TABLE orders ALTER COLUMN id SET GENERATED BY DEFAULT RESTART WITH 500;
TRUNCATE orders RESTART IDENTITY;
```

Sequence generators (SQL:2023 T176) are SMALLINT, INTEGER or BIGINT (the
default) with START, INCREMENT, MINVALUE/MAXVALUE (or NO ...) and CYCLE.
`NEXT VALUE FOR` and PostgreSQL's `nextval`, `currval` and `setval` read
and advance them; a sequence that passes its bound without CYCLE fails
with `DB_RANGE`. CREATE, ALTER and DROP SEQUENCE are transactional, but
values handed out are not returned by ROLLBACK. Sequences are listed in
`information_schema.sequences`; they cannot be read as tables or used in
CHECK constraints, and a prepared statement whose sequence is dropped
reports `DB_STATE`.

An identity column (T174) is an integer column with its own generator:
`GENERATED ALWAYS AS IDENTITY` accepts only `DEFAULT` unless an INSERT says
`OVERRIDING SYSTEM VALUE`, `GENERATED BY DEFAULT` takes explicit values,
and `OVERRIDING USER VALUE` replaces supplied values. INSERT, INSERT ...
SELECT, DEFAULT VALUES, upserts and MERGE fill omitted identity values;
`UPDATE ... SET id = DEFAULT` draws a new one. `ALTER COLUMN ... RESTART
[WITH n]`, `SET GENERATED ...` and `SET <sequence option>` change it, and
`TRUNCATE ... RESTART IDENTITY` restarts it with the transaction.

Live databases log a reservation 32 values ahead of the values handed
out, so after a crash numbering resumes past every value already used; a
clean close records the exact position, so reopening leaves no gap.

### LATERAL

```sql
-- The two largest orders of each customer, and customers with none.
SELECT c.name, t.id, t.amount
FROM customers AS c
LEFT JOIN LATERAL (SELECT o.id, o.amount FROM orders AS o WHERE o.customer = c.id
                   ORDER BY o.amount DESC LIMIT 2) AS t ON TRUE;
SELECT c.id, g.value FROM customers AS c, LATERAL (SELECT value FROM generate_series(1, c.visits)) AS g;
```

A derived table marked `LATERAL` (feature T491) may read columns of the
FROM items before it, after a comma or in `[INNER|LEFT|CROSS] JOIN`. It runs
again only when those values change, and its correlated equalities use the
same transient sorted index as correlated subqueries, so the top-3 query
above over 2,000 customers and 20,000 orders takes about 25 ms. A lateral
item cannot follow RIGHT, FULL or NATURAL JOIN or read later FROM items.

Subqueries in expressions can now return values computed from outer
references, such as `(SELECT t.a + 1)`: their result types are settled when
the enclosing query is typed, where a CAST used to be required.

### COUNT(DISTINCT) by radix sort, and sorts of 64-bit keys

COUNT(DISTINCT x) of integers (INTEGER, BIGINT, DECIMAL of scale 0) or of
DOUBLEs keeps 64-bit keys, eight bytes a value, and counts the distinct
ones of an LSD radix sort at the group's end: no hash set, no comparison.
Values of another type, or keys past half of `sort_memory`, go on to the
hash set and the sort as before. Sorts (ORDER BY, DISTINCT, the sorted
runs of grouping and window functions) radix-sort BIGINT, DECIMAL of scale
0 and DOUBLE keys too, as they did INTEGERs and short strings, and a
BIGINT hashes from its digits without unpacking them. A million distinct
BIGINTs (best of three, embedded): COUNT(DISTINCT) 1,040 ms before, 80 ms
now (SQLite 1,201 ms); `SELECT DISTINCT` of them 1,290 ms, 331 ms; in 16
groups 669 ms, 472 ms (SQLite 542 ms).

### approx_count_distinct: HyperLogLog from DSA

```sql
SELECT country, approx_count_distinct(user_id) FROM visits GROUP BY country;
SET hll_precision = 14;    -- 4 to 16; 16 KiB per group, about 0.8% error
```

COUNT(DISTINCT x) keeps every distinct value (in a hash set, or a sort
past `sort_memory`); `approx_count_distinct(x)` keeps a HyperLogLog sketch
from DSA instead: 2^`hll_precision` one-byte registers per group (12, the
default: 4 KiB), whatever the number of values, its estimate within about
1.04 / sqrt(2^p) of the count (1.6% at 12; at small counts it counts
almost exactly, by linear counting). The registers sit in the group's
state beside its slot, as AVG's sums do, so hash grouping that spills
keeps them as it keeps those. NULLs count nothing, DISTINCT changes
nothing, FILTER and GROUP BY (with ROLLUP, CUBE, GROUPING SETS and HAVING)
work as for COUNT; it is not a window function. Equal values count once
whatever their type (1 and 1.0, as COUNT(DISTINCT) compares them). As
DuckDB, Snowflake, BigQuery and Spark have it; a statement keeps the
precision it was prepared with. Over a million distinct BIGINTs (best of
five, embedded): 67 ms against COUNT(DISTINCT)'s 1,049 ms (SQLite's
1,201 ms), estimating 1,031,398; in 16 groups, 83 ms against 621 ms
(SQLite's 542 ms), each group within 1.2%.

### Ordered aggregates

```sql
SELECT dept,
       LISTAGG(name, ', ') WITHIN GROUP (ORDER BY hired, name),
       STRING_AGG(DISTINCT city, '/' ORDER BY city),
       PERCENTILE_CONT(0.5) WITHIN GROUP (ORDER BY salary),
       PERCENTILE_DISC(0.9) WITHIN GROUP (ORDER BY salary DESC),
       MODE() WITHIN GROUP (ORDER BY grade), MEDIAN(age)
FROM staff GROUP BY dept;
```

`LISTAGG` (T625, with `DISTINCT` and the `ON OVERFLOW` clause) and
`STRING_AGG` concatenate non-NULL strings in the given order, with the
separator taken from each row; `PERCENTILE_CONT` interpolates,
`PERCENTILE_DISC` returns the first value whose cumulative distribution
reaches the fraction, `MODE` returns the most frequent value (the first in
sort order on a tie) and `MEDIAN(x)` is `PERCENTILE_CONT(0.5)`. Each group's
inputs are sorted, spilling to disk under the sort memory limit. A
percentile fraction must not read the group's rows. These functions take
`FILTER` but are not window functions.

### Regression and correlation

```sql
SELECT region,
       CORR(revenue, ad_spend), REGR_SLOPE(revenue, ad_spend), REGR_INTERCEPT(revenue, ad_spend),
       REGR_R2(revenue, ad_spend), REGR_COUNT(revenue, ad_spend), COVAR_SAMP(revenue, ad_spend)
FROM campaigns GROUP BY region;
SELECT day, CORR(price, volume) OVER (ORDER BY day ROWS BETWEEN 29 PRECEDING AND CURRENT ROW)
FROM ticks;
```

The SQL:2023 binary set functions (feature T621) take the dependent value
first: `CORR`, `COVAR_POP`, `COVAR_SAMP`, `REGR_SLOPE`, `REGR_INTERCEPT`,
`REGR_COUNT`, `REGR_R2`, `REGR_AVGX`, `REGR_AVGY`, `REGR_SXX`, `REGR_SYY`
and `REGR_SXY`. Only rows where both arguments are non-NULL contribute.
They accept any numeric inputs, return DOUBLE PRECISION (`REGR_COUNT`
returns INTEGER and is 0 for no rows), and return NULL when the result is
undefined: no rows, one row for `COVAR_SAMP`, or zero spread for the
ratios. A two-variable Welford update keeps them stable. They work with
`FILTER`, `GROUP BY`, grouping sets and as window functions; they take no
`DISTINCT`.

### SQL:2023 literals

```sql
SELECT 0xFF, 0o755, 0b1010, 1_000_000, 0x7FFF_FFFF_FFFF_FFFF, 1_000.000_5;
SELECT 'multi-line '
       'string', U&'caf\00e9 \+01F600', U&'x!0041' UESCAPE '!', N'national';
```

Hexadecimal, octal and binary integers (T661) and underscores between
digits (T662) are numeric literals; a letter or underscore directly after
a numeric literal is a syntax error rather than an implicit alias, so
`SELECT 123abc` fails. String literals separated by white space that
includes a newline are one literal. `U&'…'` (F393) accepts `\XXXX` and
`\+XXXXXX` escapes and an optional `UESCAPE` character. Casting or
assigning an exact value with a fraction to INTEGER, SMALLINT or BIGINT
rounds half away from zero, as DECIMAL already did.

`CREATE OR REPLACE VIEW` replaces a view's query and columns in one
statement, journaled as a drop and a create; a view cannot be replaced by
a definition that reads it, directly or through other views.

### MERGE

```sql
MERGE INTO stock AS t
USING (SELECT sku, qty FROM delivery WHERE qty IS NOT NULL) AS d
   ON t.sku = d.sku
WHEN MATCHED AND t.qty + d.qty <= 0 THEN DELETE
WHEN MATCHED THEN UPDATE SET qty = t.qty + d.qty
WHEN NOT MATCHED AND d.qty > 0 THEN INSERT (sku, qty) VALUES (d.sku, d.qty)
WHEN NOT MATCHED THEN DO NOTHING;
```

`MERGE INTO target [[AS] alias] USING source ON condition` takes up to 16
`WHEN [NOT] MATCHED [AND condition] THEN` clauses. A matched row can be
updated, deleted or left alone (`DO NOTHING`); an unmatched source row can
be inserted, with or without a column list, or left alone. The first
clause whose condition is TRUE applies. The source may be a table, view,
derived table or join, and parameters bind in text order.

MERGE is one `source LEFT JOIN target` query, so the planner's hash and
primary-key joins apply. Every action is staged first: a target row that
two source rows would change fails with `DB_CONSTRAINT` (a cardinality
violation), as do primary-key, UNIQUE, NOT NULL and CHECK violations, and
the table is left unchanged. Deletes apply before updates and inserts, so
the statement may reuse a deleted key; constraints hold at the end of the
statement. Omitted columns take their defaults, and an omitted integer
primary key is generated. `db_changes()` counts inserted, updated and
deleted rows. Merging 100,000 source rows into a 100,000-row table takes
about 0.1 s on a laptop core.

### UNIQUE constraints

```sql
CREATE TABLE users(
  id INTEGER PRIMARY KEY,
  email TEXT UNIQUE,
  region TEXT, handle TEXT,
  badge INTEGER UNIQUE NULLS NOT DISTINCT,           -- SQL:2023 F292
  CONSTRAINT handle_per_region UNIQUE (region, handle)
);
INSERT INTO users VALUES (1, 'a@x', 'eu', 'ann', NULL) ON CONFLICT DO NOTHING;
UPDATE users SET email = CASE id WHEN 1 THEN 'b@x' WHEN 2 THEN 'a@x' END WHERE id IN (1, 2);
```

Column and table UNIQUE constraints, optionally named, accept up to 64
columns each and 16 per table; unnamed ones are named like PostgreSQL
(`users_email_key`). By default NULLs are distinct, so keys containing NULL
never conflict; `NULLS NOT DISTINCT` treats NULLs as equal. Uniqueness is
checked when a statement finishes, so one UPDATE may swap values. A
violation fails with `DB_CONSTRAINT` and names the constraint, and `ON
CONFLICT DO NOTHING` skips rows that would violate any UNIQUE constraint as
well as the primary key. Each constraint is a DSA Swiss map from the key to
the row position, maintained through inserts, updates, deletes, upserts,
undo, TRUNCATE, VACUUM and column changes, rebuilt when a database opens,
and listed in `information_schema.table_constraints` and
`key_column_usage`. Columns in a UNIQUE constraint cannot be dropped.

### Changing columns

```sql
ALTER TABLE orders ADD COLUMN note VARCHAR(40) DEFAULT 'none';
ALTER TABLE orders ADD IF NOT EXISTS created DATE NOT NULL DEFAULT CURRENT_DATE;
ALTER TABLE orders DROP COLUMN IF EXISTS legacy_code;
ALTER TABLE orders ALTER COLUMN status SET DEFAULT 'new';
ALTER TABLE orders ALTER status DROP DEFAULT;
ALTER TABLE orders ALTER COLUMN customer SET NOT NULL;
ALTER TABLE orders ALTER COLUMN customer DROP NOT NULL;
```

`ADD COLUMN` appends a column of any type with optional DEFAULT and NOT
NULL; existing rows get the default (a clock default is evaluated once),
and NOT NULL without a DEFAULT is refused if the table has rows. `DROP
COLUMN` refuses the primary key, the last column and columns a CHECK
constraint mentions. `SET NOT NULL` checks the existing rows. Each change is
atomic and journaled: it rolls back with its transaction or savepoint, is
written to the WAL and replays on open. Within a transaction, change a
table's columns before any other change to that table. Statements prepared
before a column change report `DB_STATE` and must be prepared again; views
over the table report a mismatch if a column they read is gone.

### Views

```sql
CREATE VIEW payroll (dept, headcount, total) AS
  SELECT dept, COUNT(*), SUM(salary) FROM emp GROUP BY dept;
CREATE VIEW IF NOT EXISTS big_depts AS SELECT dept FROM payroll WHERE headcount > 10;
SELECT e.name, p.total FROM emp e JOIN payroll p ON p.dept = e.dept;
SELECT table_name, view_definition FROM information_schema.views;
DROP VIEW big_depts;
```

A view stores its query text, plus the column names and types it had when
created. Wherever a view is read (FROM, joins, `TABLE v`, subqueries and
other views) the query is parsed as a derived table of the reading
statement, so it sees current data, and names in it resolve in the catalog
rather than in the reader's WITH clause. A view cannot contain parameters.
TRUNCATE and RENAME COLUMN on a view are refused, while `ALTER TABLE v
RENAME TO w` works. If a base table is dropped or its column types change,
reading the view reports the problem. Views and tables share one
namespace; `DROP TABLE` refuses a view and `DROP VIEW` refuses a table.
Views are journaled like tables, so they roll back with transactions, and
they persist in snapshots and the WAL. `information_schema.tables` reports
`VIEW` as their type. The view's query is evaluated in full whenever it is
read; predicates of the reading query are not pushed into it yet.

#### Updatable views and WITH CHECK OPTION

```sql
CREATE VIEW dev (id, name, dept, pay, yearly) AS
  SELECT id, name, dept, salary, salary * 12 FROM emp WHERE dept = 'dev'
  WITH CHECK OPTION;
INSERT INTO dev (id, name, dept, pay) VALUES (7, 'ann', 'dev', 10);
INSERT INTO dev (id, name, dept, pay) VALUES (8, 'bo', 'ops', 10);  -- fails the check
UPDATE dev SET pay = pay + 1 WHERE yearly < 200 RETURNING *;
DELETE FROM dev WHERE name = 'ann';
SELECT table_name, check_option, is_updatable FROM information_schema.views;
```

INSERT, UPDATE and DELETE work through a view whose query is `SELECT [ALL]`
of columns or expressions `FROM` one table or updatable view, with an
optional alias and WHERE, and no DISTINCT, grouping, aggregate, window
function, subquery, join, set operation, ORDER BY or FETCH (SQL:2023's
simply updatable views). The change goes to the base table: names in the
statement are the view's columns, each standing for the expression it
shows; the view's conditions, at every level of nesting, join the WHERE of
UPDATE and DELETE; INSERT without a column list fills the view's columns;
base columns the view does not show take their defaults. A column that
shows an expression is read-only ("column x of view v is not updatable"),
and a view of another shape is refused as "view v is not updatable". The
base table's constraints, defaults, identity and generated columns and
triggers apply as usual; ON CONFLICT and MERGE through a view and ROW_ID
of a view row are not supported. INSTEAD OF triggers (see Triggers) make
any view take changes.

`WITH [CASCADED | LOCAL] CHECK OPTION` makes every inserted or updated row
satisfy the view's condition (CASCADED is the default): a row for which it
is FALSE or unknown fails with "new row violates WITH CHECK OPTION of view
v", naming the innermost view whose condition fails. CASCADED also checks
the conditions of every view below; LOCAL checks its own condition and
the check options of the views below. A view without the option still
applies the options of the views it is built on. The option is kept after
the query text, so `view_definition` omits it and `check_option` reports
`CASCADED`, `LOCAL` or `NONE`; `is_updatable` and `is_insertable_into`
say whether the view takes changes. A statement prepared through a view
fails with `DB_STATE` after that view or one below it is replaced.

### Grouping sets

```sql
SELECT region, product, SUM(amount) AS total, GROUPING(region, product) AS level
FROM sales GROUP BY ROLLUP (region, product) ORDER BY level, region, product;
SELECT region, channel, COUNT(*) FROM sales GROUP BY CUBE (region, channel);
SELECT region, SUM(amount) FROM sales GROUP BY GROUPING SETS ((region), ());
SELECT region FROM sales GROUP BY DISTINCT region, ROLLUP (region);    -- SQL:2023 T434
```

`ROLLUP`, `CUBE`, `GROUPING SETS`, `()` and parenthesized composite
elements can be mixed in one GROUP BY, whose sets are the cross product of
its elements; `GROUP BY DISTINCT` removes repeated sets. Grouping elements
may be any expressions, and a select-list expression that matches one is
NULL in rows of sets that leave it out. `GROUPING(a, ...)` returns a bit mask
with 1 for each argument left out of the row's set, the last argument
being the lowest bit. A set that leaves out every expression aggregates all
rows into one row, even for empty input, just like a query without GROUP
BY. Each set runs as an arm of a UNION ALL parsed from the same text, so
HAVING applies per set and ORDER BY, LIMIT and OFFSET apply to the whole
result; parameters are bound once. Up to 64 sets and 31 grouping
expressions are allowed. Window functions and SELECT DISTINCT cannot be
combined with grouping sets, and an operand of a set operation that uses
them must be parenthesized.

### Generated primary keys and ANY_VALUE

```sql
CREATE TABLE notes(id INTEGER PRIMARY KEY, body TEXT NOT NULL);
INSERT INTO notes(body) VALUES ('first'), ('second') RETURNING id;   -- 1, 2
INSERT INTO notes DEFAULT VALUES;                                    -- body is NOT NULL: error
SELECT category, ANY_VALUE(title) FROM posts GROUP BY category;
```

An INSERT that omits an INTEGER or BIGINT primary key without a DEFAULT
(including `DEFAULT VALUES` and `INSERT ... SELECT`) numbers the new rows
after the largest key the table has ever stored, starting at 1. Like a
sequence, the mark only grows: deleting the largest row or rolling back
does not hand its key out again in the same session, and a reopened
database continues after the largest stored key. Running out of INTEGER
or BIGINT range raises `DB_RANGE`. `ANY_VALUE(x)` (SQL:2023) returns one of
the group's non-NULL values; this engine returns the smallest.

### Correlated subqueries

```sql
SELECT c.name,
       (SELECT COUNT(*) FROM orders o WHERE o.customer = c.id) AS orders,
       (SELECT item FROM orders o WHERE o.customer = c.id ORDER BY total DESC LIMIT 1) AS top
FROM customers c
WHERE EXISTS (SELECT 1 FROM orders o WHERE o.customer = c.id AND o.total > c.credit);
UPDATE customers SET credit = (SELECT SUM(total) FROM orders WHERE orders.customer = customers.id)
WHERE id IN (SELECT customer FROM orders WHERE total > 100);
```

Scalar subqueries, `EXISTS`, `IN`, `ANY`/`SOME` and `ALL` may refer to
columns of the enclosing query, at any depth: a name the subquery cannot
bind is looked up in the next enclosing query, and so on outward. They work
in select lists, WHERE, HAVING, ORDER BY, grouped queries (through grouping
columns), joins, UPDATE and DELETE conditions, SET expressions and
RETURNING. The subquery runs again only when its outer values change. When
its WHERE compares a column of its first table with an outer value, the
first run builds a transient sorted index of that column (stable DSA merge
sort) and later runs binary-search it instead of scanning, like SQLite's
automatic indexes; EXPLAIN shows `SEARCH USING AUTOMATIC INDEX`. The index
is dropped when the enclosing statement finishes.

Primary-key lookups now also accept computed keys that are constant for one
execution, such as `id = ? + 1` or `u.k = t.id * 3` inside a subquery.

Limits: a derived table in FROM and the arms of a set operation cannot read
outer columns (there is no LATERAL yet), and a subquery whose result column
is only an outer reference, such as `(SELECT t.a)`, needs a CAST because the
type is not known when the subquery is compiled.

Run `nix run . < examples/correlated.sql` for a customer report.

### RETURNING

```sql
INSERT INTO orders(id, item, qty) VALUES (7, 'tea', 2), (8, 'cup', 1)
RETURNING id, ROW_ID() AS row, upper(item) AS label;
UPDATE orders SET qty = qty + 1 WHERE item = 'tea' RETURNING *;
DELETE FROM orders WHERE qty > 5 RETURNING id, item;
INSERT INTO orders(id, item, qty) VALUES (7, 'tea', 1)
ON CONFLICT (id) DO UPDATE SET qty = orders.qty + excluded.qty RETURNING id, qty;
```

`INSERT`, `UPDATE`, `DELETE` and upserts accept a `RETURNING` list with
`*`, `table.*`, star modifiers, expressions, aliases, `ROW_ID()`,
parameters and uncorrelated subqueries. INSERT and UPDATE return the new
rows, DELETE returns the removed rows, and an upsert returns each inserted
or updated row (`DO NOTHING` returns none). The list is evaluated before the
change is published, so an error in it aborts the whole statement, and
subqueries read the tables as they were before the statement. After
`db_execute` the statement has result columns like a query: fetch the rows
with `db_next`. `db_changes` still reports the count. Aggregates and window
functions are rejected in RETURNING.

### CHECK constraints

```sql
CREATE TABLE stock(
  id INTEGER PRIMARY KEY,
  sku TEXT NOT NULL CHECK (CHAR_LENGTH(sku) BETWEEN 3 AND 12),
  qty INTEGER CONSTRAINT qty_nonnegative CHECK (qty >= 0),
  low INTEGER, high INTEGER,
  CHECK (low IS NULL OR high IS NULL OR low <= high)
);
SELECT * FROM information_schema.check_constraints;
```

Column and table CHECK constraints may be named with `CONSTRAINT name`;
others are named like PostgreSQL (`stock_sku_check`, `stock_check`,
then a counter). A row violates a constraint only when the expression is
FALSE: NULL passes. INSERT checks every proposed row, including rows that
`ON CONFLICT` then skips or turns into an update; UPDATE and `DO UPDATE`
check the new row. The error is `DB_CONSTRAINT` with
`CHECK constraint failed: name`. The expression must be BOOLEAN and may use
the table's unqualified columns, literals and deterministic functions, but
no subqueries, parameters, aggregates, window functions, clock functions or
`ROW_ID()`. The source text is stored in snapshots and the WAL and is
compiled again by each statement that writes the table. Renaming a column
that a CHECK mentions is refused; renaming the table keeps its constraints.
`information_schema.table_constraints` lists them with type `CHECK`. A
column may also be declared `NULL` explicitly.

Run `nix run . < examples/constraints.sql` for both features together.

### Approximate numbers

```sql
CREATE TABLE readings(id INTEGER PRIMARY KEY, sensor TEXT, value DOUBLE PRECISION);
SELECT sensor, AVG(value), STDDEV(value), MAX(value) - MIN(value) AS spread
FROM readings GROUP BY sensor;
SELECT SQRT(2), LN(10), ATAN2(1, 1), POWER(2, 0.5), 6.02214076e23 / 1e20;
```

`DOUBLE PRECISION`, `DOUBLE`, `FLOAT`, `FLOAT(p)` with p from 1 to 53,
`FLOAT8`, `FLOAT4` and `REAL` declare an IEEE 754 binary64 column. A
numeric literal with an exponent, such as `1e3` or `2.5E-4`, is a DOUBLE;
`1.5` remains an exact DECIMAL. Arithmetic with a DOUBLE operand returns a
DOUBLE and comparisons with INTEGER, BIGINT and DECIMAL convert the exact
operand. Values are always finite: an overflow, a division by zero, NaN or
infinity raises `DB_RANGE`, and negative zero becomes zero.

| Function | Result |
| --- | --- |
| `SQRT`, `CBRT`, `EXP`, `LN`, `LOG10`, `LOG(x)`, `LOG(base, x)` | Roots, exponential and logarithms |
| `SIN`, `COS`, `TAN`, `COT`, `ASIN`, `ACOS`, `ATAN`, `ATAN2(y, x)` | Trigonometry in radians |
| `DEGREES`, `RADIANS`, `PI()` | Angle conversion |
| `POWER(x, y)` | DOUBLE unless an exact base meets an INTEGER exponent |
| `STDDEV`/`STDDEV_SAMP`, `STDDEV_POP`, `VARIANCE`/`VAR_SAMP`, `VAR_POP` | Aggregates over any numeric input, with DISTINCT and FILTER |

`SUM`, `MIN`, `MAX` and `AVG` of a DOUBLE return a DOUBLE. `ROUND`, `TRUNC`,
`FLOOR`, `CEIL`, `ABS`, `SIGN` and `MOD` accept DOUBLE. `PERCENT_RANK` and
`CUME_DIST` now return DOUBLE. CAST between DOUBLE and the exact types
rounds half away from zero and checks the target range. `CAST(x AS TEXT)`
and result vectors use the shortest decimal that converts back to the same
binary value, independent of the C locale. Bind with `db_bind_double`.
The statistical aggregates use Welford's algorithm. Storage writes the eight
IEEE 754 bytes in little-endian order; reading such a schema requires 0.45.0.
A table with CHECK constraints requires 0.46.0.

### Recursive queries

```sql
WITH RECURSIVE chain(id, path, depth) AS (
  SELECT id, name, 0 FROM staff WHERE boss IS NULL
  UNION ALL
  SELECT s.id, c.path || ' > ' || s.name, c.depth + 1
  FROM staff s, chain c WHERE s.boss = c.id
)
SELECT path, depth FROM chain ORDER BY path;
```

Run `nix run . < examples/recursive.sql` for a reporting chain, graph
reachability through a cycle and a bounded series.

`WITH RECURSIVE` lets a definition read itself. The first union arm runs
once and fixes the column names and types; every later arm reads the rows
that the previous round added (the working table) and the engine repeats
until a round adds nothing. `UNION ALL` keeps every row. `UNION` also
drops any row equal to an earlier one, so walks over cyclic graphs
terminate. Several recursive arms may follow the first, all joined with the
same kind of `UNION`. A definition that never refers to itself behaves like
an ordinary `WITH` query, so `RECURSIVE` may precede a mixed list.

Use `CAST` in the first arm when a later arm would widen a column or when the
first arm produces NULL or a parameter. A `LIMIT` inside the definition
stops the recursion after that many rows and `OFFSET` drops a prefix of the
result; skipped rows still feed the next round. `ORDER BY` inside a
recursive definition is rejected. The whole result is materialized before
the outer query reads it, so an outer `LIMIT` does not stop the recursion:
put the bound inside the definition or in a `WHERE` condition. Runaway
recursion ends with `DB_LIMIT` at the connection memory budget, and a
progress handler can cancel it.

The recursive arms may join, filter, use subqueries and refer to the
working table more than once. `EXPLAIN` labels the definition
`RECURSIVE SET QUERY`.

### Comma-separated FROM lists

`SELECT ... FROM a, b, c WHERE ...` joins the listed relations as `CROSS
JOIN`s from left to right. Explicit joins may follow the list.

### Window functions

```sql
SELECT region, day, amount,
       SUM(amount) OVER (PARTITION BY region ORDER BY day) AS running,
       amount - LAG(amount, 1, 0) OVER (PARTITION BY region ORDER BY day) AS change,
       AVG(amount) OVER w AS moving_avg
FROM sales
WINDOW w AS (PARTITION BY region ORDER BY day RANGE BETWEEN 1 PRECEDING AND CURRENT ROW)
QUALIFY RANK() OVER (ORDER BY amount DESC) <= 5
ORDER BY region, day;
```

Run `nix run . < examples/windows.sql` for running totals, a calendar-day
moving average and the best row per group.

| Function | Result |
| --- | --- |
| `ROW_NUMBER()`, `RANK()`, `DENSE_RANK()` | BIGINT position, rank with gaps, rank without gaps |
| `PERCENT_RANK()`, `CUME_DIST()` | Relative rank and cumulative distribution as DOUBLE |
| `NTILE(n)` | BIGINT bucket number from 1 to n |
| `LAG(x [, offset [, default]])`, `LEAD(...)` | Value from an earlier or later row of the partition |
| `FIRST_VALUE(x)`, `LAST_VALUE(x)`, `NTH_VALUE(x, n)` | Value from the window frame |
| `COUNT`, `COUNT_IF`, `SUM`, `AVG`, `MIN`, `MAX`, `BOOL_AND`/`EVERY`, `BOOL_OR`, `BIT_AND`, `BIT_OR`, `BIT_XOR` | Aggregate over the window frame, with optional `FILTER (WHERE …)` |

`OVER` accepts `PARTITION BY`, `ORDER BY` with direction and NULL placement,
and a frame: `ROWS`, `RANGE` or `GROUPS`, `BETWEEN` any of `UNBOUNDED
PRECEDING`, `n PRECEDING`, `CURRENT ROW`, `n FOLLOWING` and `UNBOUNDED
FOLLOWING`, plus `EXCLUDE CURRENT ROW`, `GROUP`, `TIES` or `NO OTHERS`.
Without a frame, an ordered window ends at the last peer of the current row
and an unordered window covers the whole partition. Offsets are literals or
parameters. `RANGE` offsets need one numeric or DATE ordering key; a DATE
offset counts days. A NULL key's offset frame is its NULL peer group, and
non-NULL keys never reach NULL rows through an offset.

`WINDOW name AS (...)` defines reusable windows. `OVER name` uses one as is,
and `OVER (name ORDER BY ...)` may add ordering and a frame to a definition
that has neither. `LAG`, `LEAD`, `FIRST_VALUE`, `LAST_VALUE` and `NTH_VALUE`
accept `IGNORE NULLS` or `RESPECT NULLS` after the argument list. `QUALIFY`
filters rows after window evaluation and may use output aliases that are not
input column names. Window calls are allowed in the select list, `ORDER BY`
and `QUALIFY`, can take aggregates as arguments in grouped queries, and may
not be nested or appear in `WHERE`, `GROUP BY` or `HAVING`.

Rows are numbered in a stable order. Peers in the window ordering keep the
order in which the input produced them, so add a unique key for repeatable
`ROW_NUMBER`, `NTILE`, `LAG` or `ROWS` frames. Without a final `ORDER BY`,
rows come out in the order of the last evaluated window.

Each window query buffers one tuple per input row, including the operands
of its window calls, within the connection memory budget. Calls with the
same `PARTITION BY` and `ORDER BY` share one stable DSA merge sort. Frames
that only grow extend a running state; `COUNT` uses prefix sums for any
frame; sliding `MIN` and `MAX` use a DSA monotonic queue; other sliding
aggregates recompute their frame. `EXPLAIN` shows `WINDOW` or `WINDOW SORT`
and `QUALIFY`. Ordering, `DISTINCT`, `LIMIT` and `OFFSET` apply afterwards.
Operands of a window expression outside the window call are evaluated for
every input row, before `CASE` decides whether it needs them.

### Combine query results

```sql
WITH incoming(k) AS (VALUES (1), (1), (2), (3)),
     processed(k) AS (VALUES (1), (3))
TABLE incoming EXCEPT ALL TABLE processed ORDER BY k;
```

This returns one copy of 1 and one copy of 2. UNION, INTERSECT and EXCEPT
remove duplicates by default. ALL preserves the sum, minimum or positive
difference of the two input counts respectively. NULLs compare equal for
duplicate counting. Inputs need equal widths and compatible column types.

INTERSECT binds more tightly than UNION and EXCEPT. Equal precedences group
from the left. Parenthesize an input to change precedence or give it its own
ordering and limit. Final ORDER BY accepts first-input names or ordinals.
Use an explicit ORDER BY when output order matters.

UNION ALL streams inputs in turn. A final UNION can use the existing
external DISTINCT sorter when the sort budget is positive. Other duplicate
and multiplicity maps use the connection memory budget. EXPLAIN shows
the input plans. Nested queries share the statement clock and parameter order.

### Benchmark indexed subqueries

```sh
nix run .#benchmark-subqueries
```

This creates a temporary snapshot with identical indexed and unindexed
data, checks the returned keys and prints the path to an HTML chart.
Raw profiles are saved alongside it. To change the workload, pass
`-- --rows 50000 --keys 25 --repeat 7`. Add `--baseline /path/to/old/dsadb`
to compare a previous binary that supports subqueries on the same snapshot.

Positive IN, equality ANY and scalar equality on the primary key or ROW_ID
can probe candidate slots directly. Paged databases can narrow the scan
to candidate ranges when the key is ordered. Duplicate probes share a
candidate. The engine can fall back to a scan when the result contains
more distinct keys than live rows or the candidate array exceeds the budget.

### Subqueries in expressions

```sql
SELECT region, amount
FROM sales
WHERE amount > (SELECT AVG(amount) FROM sales)
  AND region IN (SELECT region FROM goals);

DELETE FROM goals WHERE NOT EXISTS (SELECT 1 FROM sales);
```

The DELETE example clears all goals if sales is empty. Each inner query
runs independently and its result is reused within the statement. A scalar
subquery returns NULL for zero rows and raises a constraint error for more
than one. CASE and COALESCE can skip a subquery entirely. EXISTS can stop
after its first qualifying row on a simple scan.

Single-column IN, NOT IN and comparison ANY, SOME or ALL accept SELECT,
TABLE and WITH queries. The engine sorts the inner values once and uses
binary search for each comparison. NULLs and empty inputs follow SQL
three-valued logic. These expressions also work in INSERT values, UPDATE
and DELETE. Outer row references and subqueries inside ON CONFLICT actions
are unsupported. Use a semi or anti join for matching rows by key.

### Named queries and derived tables

```sql
WITH sales(region, amount) AS (
  VALUES ('north', 10.25), ('south', 4.50), ('north', 5.00)
), totals AS (
  SELECT region, SUM(amount) AS revenue FROM sales GROUP BY region
)
SELECT t.region, t.revenue, goal.target
FROM totals AS t
JOIN (VALUES ('north', 12), ('south', 8)) AS goal(region, target)
  ON t.region = goal.region
ORDER BY t.revenue DESC;
```

Use a nonrecursive `WITH` before SELECT, TABLE or VALUES. This also works
in `CREATE TABLE name AS WITH … SELECT …` and `INSERT INTO name WITH … SELECT …`.
Definitions can use earlier names. Nested queries can shadow them.
Qualify a stored table with `public.` to bypass a name in scope.

Parenthesized queries in FROM and JOIN require a table alias. Column aliases
are optional. Output names must be unique. Parameters keep their left-to-right
SQL order across nested queries. Cast a parameter in a derived output when
its type depends on the binding. Project a stored ROW_ID explicitly inside
the query if you need it outside.

The engine materializes each referenced definition once per execution and
shares it across aliases. Unused definitions are checked without fetching rows.
Intermediate tables must fit the connection memory budget. Put selective
filters and limits inside the query to reduce that cost. EXPLAIN shows nested
plans. Page counters include nested reads. A statement supports 64 child
queries in total and 32 levels of nesting.

### Create a table from a query

```sql
CREATE TABLE sales(region, amount) AS VALUES ('north', 10.25), ('south', 4.50);
CREATE TABLE totals AS
  SELECT region, SUM(amount) AS revenue FROM sales GROUP BY region;
CREATE TABLE empty_sales AS TABLE sales WITH NO DATA;
```

The entire statement commits together. A failed copy leaves no table behind.
You can also roll it back to a savepoint. The C API reports the number of
copied rows through `db_changes`. The destination is independent of its
source. Writes stage rows in memory like `INSERT … SELECT`.

Use unique query labels or supply a complete column name list. All new
columns allow NULL and start without keys or defaults. Direct columns retain
their declared widths and precision. A bare NULL becomes TEXT. Computed
decimals use precision 38 and a common scale that preserves the returned
values. Incompatible magnitudes fail the statement. Use an explicit
`CAST(... AS DECIMAL(p,s))` on a SELECT output for a predictable schema,
especially with empty results or `WITH NO DATA`, where an unknown scale
defaults to zero. Schema-only copies still resolve names and binding types.

### Join filtering and profiling

Simple WHERE predicates can run as soon as the referenced inputs are
available. EXPLAIN shows `FILTER LEFT INPUT` or `FILTER JOIN OUTPUT`.
Terms referring to a LEFT join output run after ON matching and null
extension. Queries containing RIGHT or FULL joins retain their final filter.

In `EXPLAIN ANALYZE`, `join_candidates` and `join_matches` sum the per-stage
counters, `filtered_prefixes` counts rows rejected by staged WHERE filters,
and `join_stream_scans` counts right-input streaming scans.

Run the selective-join benchmark with
`nix run .#benchmark-quick -- --workload filtered_join`.

### Grouping by a primary key

A stored primary key or ROW_ID in GROUP BY determines the other columns
of that input. Use them directly in SELECT, HAVING and ORDER BY. For example:

```sql
SELECT c.id, c.name, COUNT(o.id) AS orders
FROM customers c LEFT JOIN orders o ON o.customer_id = c.id
GROUP BY c.id
HAVING c.id BETWEEN 100 AND 120 AND COUNT(o.id) > 0
ORDER BY c.name;
```

The planner can use the customer key range before grouping and still
checks the entire HAVING expression. Each table alias needs its own
grouped key to expose its other columns. Dependent columns consume slots
in the internal 64-column grouping tuple.

### Streaming groups

GROUP BY a stored left primary key or ROW_ID can use the order in which the
join executor visits each left row. EXPLAIN shows `SINGLE ROW GROUP` when
there is at most one row per group, or `STREAM LEFT GROUP` when several
join matches for the same left row must be aggregated. The latter requires
the other grouping keys to depend only on the left input. A filtered
aggregate, HAVING, or a NULL-extended LEFT join still follows SQL semantics.

```sql
SELECT ROW_ID() AS rid, SUM(v) AS total
FROM g GROUP BY ROW_ID() ORDER BY rid DESC LIMIT 5;
```

With a direct grouped left ROW_ID as its leading order key, this query
can read backwards and stop after five groups. Other final orderings may
still require a sort. Use `--scan-stats --sort-stats` to see the work done.

### Ordered joins

For a join driven by a stored table, ordering on the left ROW_ID can stream
in either direction. A LIMIT can stop after its final row. FETCH WITH TIES
finishes the matching left-ID group when multiple right rows qualify.
Trailing sort keys from the right still require ordering inside a repeated
left ID. An INNER or LEFT join on the right primary key preserves left-key
uniqueness, which can also eliminate redundant DISTINCT work.

### Indexed tuple predicates

For a table with `id BIGINT PRIMARY KEY`, these queries can use the existing
primary-key index even when the key is the second tuple component:

```sql
SELECT * FROM orders WHERE (tenant_id, id) IN ((7, 42), (8, 13));
UPDATE orders SET status = 'paid' WHERE (tenant_id, id) = (7, 42);
```

The index selects candidates and the full SQL predicate checks the other
fields. A tuple comparison or BETWEEN starting with ROW_ID or a primary key
can also narrow a range. Both boundary keys remain candidates so a later
field can decide the match. Row equality in JOIN ON can supply multiple
hash-join keys, including NULL-safe keys for IS NOT DISTINCT FROM.

### Ordered VALUES and composite predicates

```sql
VALUES (2, 'pear'), (1, 'plum'), (1, 'apple')
ORDER BY column1, column2 FETCH FIRST 2 ROWS ONLY;

SELECT tenant_id, id FROM orders
WHERE (tenant_id, id) IN (VALUES (7, 42), (8, 13));

SELECT tenant_id, id FROM orders
WHERE ROW(tenant_id, id) BETWEEN ROW(7, 10) AND ROW(7, 90)
ORDER BY ALL;
```

Standalone VALUES supports output-column names, one-based ordinals, and ALL
as ordering keys, with direction, NULL placement, OFFSET and FETCH WITH TIES.
Row predicates accept IN, NOT IN, BETWEEN, NOT BETWEEN and quantified
comparisons such as `(a,b) > ALL (VALUES (1,2), (3,4))`. Ordering compares
fields from left to right. For equality, a definite mismatch overrides an
unknown component. SYMMETRIC ranges accept either endpoint order.

### Querying for matches and missing matches

```sql
SELECT c.* FROM customers c SEMI JOIN orders o ON o.customer_id = c.id;
SELECT c.* FROM customers c ANTI JOIN orders o ON o.customer_id = c.id;
```

A semi join returns each left input row once if any right row satisfies
the condition. An anti join returns each left input row with zero matches.
Duplicate left rows keep their multiplicity. For nullable keys, use
`IS NOT DISTINCT FROM` in the ON clause if two NULLs should match.

Both joins accept `ON`, `USING` and `NATURAL`, and the spellings
`LEFT SEMI JOIN` and `LEFT ANTI JOIN`. Right-side columns are in scope
while evaluating the join condition. The output contains only the left
columns, including for wildcard expansion and subsequent joins.

### Selecting, grouping and sorting projected columns

```sql
SELECT * EXCLUDE (internal_id) REPLACE (ROUND(amount, 2) AS amount)
FROM payments;

SELECT region, category, COUNT(*) AS payments, SUM(amount) AS total
FROM payments
GROUP BY ALL
ORDER BY ALL ASC NULLS LAST;
```

Use `RENAME` to label wildcard output columns. A replacement and a rename
can target the same original column in either order. For example:

```sql
SELECT p.* REPLACE (ROUND(amount, 2) AS amount)
           RENAME (amount AS total, id AS payment_id)
FROM payments p ORDER BY total DESC;
```

For one rename, `SELECT * RENAME id AS payment_id FROM payments` also works.

Wildcard exclusions and replacements also work on qualified stars such as
`p.*`. Use `EXCEPT (name, ...)` as an alternative spelling for `EXCLUDE`.
Replacement expressions read the input row and retain the target's output
name and position. Unknown targets are errors.

`GROUP BY ALL` groups by projected expressions that depend on input rows
and contain no aggregate. `GROUP BY ()` requests one global group, including
on empty input. `ORDER BY ALL` sorts left to right across the final output
columns, applying the specified direction and NULL placement to each key.

### Run the benchmarks on NixOS

```sh
nix run .#benchmark-quick
```

This runs seven verified SQL read workloads on DSADB, SQLite, PostgreSQL and
MariaDB. The flake starts private servers, supplies their connection settings
and prints the path to an HTML report with charts and CSV summaries. Run
`nix run .#bench` for the native and four-engine read suites, or
`nix run .#benchmark-durable` for committed write batches.

### Prepared integer point reads

Prepare a resident query such as `SELECT balance FROM accounts WHERE id=?`
with an INTEGER result column and an INTEGER or BIGINT primary key.
`db_lookup_integer` reads one result. `db_lookup_integers` accepts a caller's
array of INTEGER keys and writes one result per input position, including
duplicates. Both also accept `WHERE ROW_ID()=?`.

```c
long keys[] = {17, 200, 17};
db_integer_hit_t hits[3];
db_status_t status = db_lookup_integers(stmt, keys, 3, hits);
```

On `DB_OK`, `hits[i].found` indicates that a row matched. Read
`hits[i].value` when `hits[i].valid` is set. A matching row with a SQL NULL
has `found` set and `valid` clear. The statement retains the last key for
ordinary re-execution.

Resident SELECT, UPDATE and DELETE can probe the DSA primary-key map for
short INTEGER and BIGINT ranges. The bounds can be inclusive or exclusive.
The executor considers the bound values and table size and probes at most
64 consecutive keys. Additional predicates still apply to each candidate.

### Measure and interrupt a query

```sh
nix run . -- --paged --database demo.db -e 'EXPLAIN ANALYZE SELECT COUNT(*) FROM accounts WHERE id BETWEEN 1 AND 100;'
```

The result includes the plan, output rows, batches, page reads, decoded rows
and rows counted from block metadata. The first eleven columns retain their
positions. Four additional columns describe timing and the outer access path.

- `setup_us` measures execution setup, including materializing FROM inputs.
- `total_us` combines setup and `fetch_us` before rounding to microseconds.
  SQL preparation, client output and time between API calls are excluded.
- `subquery_access` reports `row slots`, `page ranges`, `scan`, `skipped`
  or `none` for the outer query's adaptive subquery lookup.
- `subquery_candidates` counts unique slots or ranges selected for probing.
  It is zero when no probe list was used.

Use `--timeout-ms 250` to interrupt long statements at execution checkpoints.
C applications can install a callback with `db_set_progress_handler`.
A cancelled staged write discards that statement's changes. Earlier statements
in the same open transaction retain their effects. Timeouts are cooperative
and a blocking system call can run past the deadline.

### Page-backed SQL reads

```sh
nix run . -- --paged --database demo.db --memory-stats --scan-stats -e 'SELECT name, balance FROM accounts WHERE id=1;'
```

Use `--paged --load FILE` for an exported snapshot. The paged reader supports
joins, sparse ROW_ID access and aggregation. Open scans and validates the
history. Writes use the resident open.

The left input streams. Equality joins on an ordered right primary key can
probe candidate blocks, including for RIGHT and FULL joins. Other joins keep
projected right rows in memory when they fit and can rescan the right input
when memory is tight. Repeated scans trade elapsed time for memory. RIGHT and
FULL joins also need a bitmap to track matches. Use `--join-stats` to see the
number of streaming scans and `--scan-stats` to see page work on both sides.

For supported row-ID and primary-key predicates, a paged count can add the
live-row count of a fully covered block and inspect rows at the boundaries.
`EXPLAIN ANALYZE` reports how many rows were counted from metadata.
Primary-key MIN and MAX can skip blocks whose bounds cannot improve the result.

```sh
nix run . -- --paged --load accounts.snap --integrity-check
```

The check validates catalog entries, row IDs, live counts and primary keys.
A resident check verifies index positions. A paged check reads current rows
and checks uniqueness one block at a time for ordered, disjoint key ranges.
Overlapping ranges require a table-wide key set.
The CLI checks after an optional SQL script and before saving a snapshot.
The C entry point is `db_integrity_check(db)`.

Use `EXPLAIN` to see which lookups use sparse bookmarks. For example:

```sql
EXPLAIN SELECT id FROM accounts WHERE ROW_ID() IN (1, 257, 2049);
SELECT COUNT(*), MIN(ROW_ID()), MAX(ROW_ID()) FROM accounts;
```

With `--scan-stats`, the first query's execution reports the distinct candidate
blocks visited, and the second can report zero base rows decoded after open.

Paged reads also track INTEGER and BIGINT primary-key minima and maxima per
block. For `WHERE id = ?` and bounded key ranges, the engine binary-searches
ascending, non-overlapping block intervals. When intervals overlap, it checks
their bounds individually. A primary-key update can widen its original
block's interval. Candidate rows still pass through the full SQL predicate.

For `ORDER BY ROW_ID() DESC LIMIT 10`, the paged reader starts at the last
candidate block. It builds a temporary directory of up to 256 row locations
and streams the results in reverse order. Unfiltered OFFSET can jump whole
blocks in either direction using their live-row counts.

### Grouping wide and computed strings

Group runs store counted TEXT bytes, including embedded NULs and the CHAR
padding flag. Each sorter owns its current run, and the group operator retains
the active key, text extrema and output batch as long as each is needed.
Computed strings can therefore spill within the connection heap budget.

### Measure memory on your machine

Use `--memory-limit BYTES` to set the connection's engine heap budget at
open, including during live recovery and snapshot loading. `--memory-stats`
prints the current, peak and configured bytes to stderr after the operation.
The counters cover allocations charged to the engine. OS file cache, process
RSS and the CLI input buffer are outside that accounting.

```sh
nix run . -- --memory-limit 65536 --memory-stats --scan-snapshot accounts.snap accounts
nix run . -- --database demo.db --memory-stats -e 'SELECT count(*) FROM accounts;'
```

### Transactional schema changes and catalog queries

Run `nix run . < examples/catalog.sql` for a schema change, a rolled-back
truncate and a catalog query that joins column and primary-key metadata.

- `ALTER TABLE jobs RENAME TO tasks` and `ALTER TABLE tasks RENAME COLUMN label TO status`
  update the catalog. Stored rows, stable IDs and primary-key indexes survive.
- `DROP TABLE [IF EXISTS] name` releases the table at commit. A savepoint or
  transaction rollback can restore it, even if its name was reused.
- `TRUNCATE [TABLE] name [CONTINUE IDENTITY | RESTART IDENTITY]` swaps out the
  row slots and primary-key map. The default continues the current ID sequence.
  An explicit restart allows the next inserted row to receive ID 1. Undo
  restores the complete previous contents and sequence.
- Query `information_schema.tables`, `columns`, `table_constraints` and
  `key_column_usage` by their schema-qualified names. The views report user
  tables in the `public` schema. The two constraint views describe declared
  primary keys. Column metadata includes the declared type, size/precision,
  nullability and default as SQL text. The SQL catalog name is `dsadb`.
  Each execution sees the current transaction's schema. Filters, joins, grouping,
  ordering, TABLE queries and INSERT SELECT use the regular executor.

The three schema edits and both truncate modes participate in transactions,
savepoints, WAL replay, checkpoint and VACUUM. Prepared data statements bind
to the original table and column slots through a rename. Their output labels
remain those seen at prepare. Executing a plan for a dropped table returns
DB_STATE, including after a new table takes the same name. A rollback that
reattaches the original table makes that plan usable again.

### Generating rows and dates

`GENERATE_SERIES(start, stop[, step])` and `GENERATE_DATES(start, stop[, days])`
stream a single INTEGER or DATE column named `value` as the first FROM source.
The stop is inclusive. A negative step walks backwards, NULL produces an empty
series, and zero raises a range error. Bounds can contain arguments bound with
the C API. Add `WITH ORDINALITY` for a one-based BIGINT column. An alias can
rename either column.

```sql
SELECT day, n
FROM generate_dates(DATE '2024-02-28', DATE '2024-03-01')
WITH ORDINALITY AS calendar(day, n);
```

Standalone VALUES accepts LIMIT, OFFSET and FETCH FIRST/NEXT. Copy rows
between compatible tables with `INSERT INTO target TABLE source`, including
ORDER BY and row limits on the source.

Run `nix run .#benchmark-all` to collect native and four-engine comparisons
under `bench/results/`. [Benchmark commands and output](bench/README.md)

### Stable row IDs and snapshot scans

Use `ROW_ID()` to identify a stored row independently of its primary key.
Each table assigns IDs in insertion order, starting at one. Updates, primary
key changes, committed deletes, VACUUM, checkpoint and reopen preserve the
IDs of surviving rows. RESTART IDENTITY explicitly resets the sequence. A rolled-back insert releases its ID. SQL returns a
BIGINT. Each sequence runs through 4,294,967,295.

```sh
nix run . -- --sort-memory 1 < examples/row-ids.sql
nix run . -- --save accounts.snap < examples/demo.sql
nix run . -- --list-snapshot accounts.snap
nix run . -- --scan-snapshot accounts.snap accounts
```

Equality, inequality ranges and asymmetric BETWEEN on the first input's row
ID can seek by binary search when the comparison uses a literal or parameter.
EXPLAIN reports `SEARCH USING ROW ID` or `RANGE USING ROW ID`.
Single-table, ungrouped reads can walk slots forward or backward for a single
`ORDER BY ROW_ID()` key, including LIMIT, OFFSET and FETCH WITH TIES.
In a join, identify the input with `ROW_ID(alias)`. An outer join produces
NULL for an absent input. ROW_ID is a dsadb extension.

The two snapshot commands read an exported snapshot sequentially through
DSA's pager. The C API `db_visit_snapshot` supplies table metadata, stable
IDs and typed one-row batches. Engine heap use depends on the schemas and
the largest decoded row. Each statement issued with `--load` or `--database`
continues to use the resident SQL engine. Sparse table images require a
0.16.0 reader. Dense legacy snapshots acquire IDs in stored order.

### Bitwise SQL

Use `BITAND(a,b)`, `BITOR(a,b)`, `BITXOR(a,b)`, `BITNOT(a)` and
`BIT_COUNT(a)` with INTEGER or BIGINT. A BIGINT operand widens a binary
operation to 64 bits. INTEGER uses 32 bits. BIT_COUNT returns an INTEGER
and counts the bits of a negative value in its declared width.

`BIT_AND`, `BIT_OR` and `BIT_XOR` are aggregate extensions. They ignore
NULLs, return NULL on empty input, and support DISTINCT and FILTER through
the memory and spill paths. `ANY` and `SOME` are boolean aggregate spellings
for `BOOL_OR`.

### Dates, times and timestamps

The calendar uses Gregorian years 0001 through 9999. Declare `DATE`,
`TIME(p)` or `TIMESTAMP(p)`. Fractional precision defaults to 6 and
ranges from 0 to 6. Values use wall-clock time without a time zone. Clock
expressions use UTC. On NixOS, run the event-duration report with

    nix run . -- --sort-memory 1 < examples/event-report.sql

- Write typed literals such as `DATE '2024-02-29'`, `TIME '10:15:00.25'`
  and `TIMESTAMP '2024-02-29 10:15:00.25'`. Input accepts up to six
  fractional digits and a space or uppercase T between date and time.
  CAST also accepts text. Assignment and casts round to declared precision,
  with half a quantum rounding forward. TIME wraps at midnight. A TIMESTAMP
  advances to the following day. Results omit trailing fractional zeros.
- `CURRENT_DATE`, `CURRENT_TIME` and `CURRENT_TIMESTAMP` share one instant
  per execution. A column can declare its matching clock as a default.
  Omitted insert columns and explicit DEFAULT then use the write's instant.
- Add an INTEGER day count to a DATE, subtract days, or subtract two dates
  to obtain an INTEGER day count. Adding a DATE and a TIME makes a TIMESTAMP.
  DATE compares with TIMESTAMP at midnight, including in hash joins and
  named joins. A DATE can also be stored in a TIMESTAMP column.
- `EXTRACT(field FROM value)` supports YEAR, QUARTER, MONTH, DAY, DOY, WEEK,
  ISOYEAR, ISODOW, HOUR, MINUTE, SECOND and MICROSECOND. WEEK and ISOYEAR
  follow ISO week dates. ISODOW counts Monday as 1. SECOND returns exact
  DECIMAL seconds with six fractional places. MICROSECOND includes the
  whole seconds within the minute.
- `MAKE_DATE(year,month,day)`, `MAKE_TIME(hour,minute,second[,microsecond])`
  and `MAKE_TIMESTAMP(date,time)` construct typed values. MAKE_TIME takes
  INTEGER components. CAST extracts the date or time from a timestamp.
- `DATE_TRUNC('unit', value)` preserves the input type and clears smaller
  fields. `TIMESTAMPADD(unit, count, value)` shifts a DATE or TIMESTAMP
  by an INTEGER count. A sub-day unit promotes a DATE to TIMESTAMP.
  Year, quarter and month shifts clamp the day to the destination month's
  last day. `TIMESTAMPDIFF(unit, start, end)` returns signed whole units
  as BIGINT. Calendar differences count completed, month-end-clamped
  anniversaries. Fixed-duration differences truncate toward zero.
  Supported units are YEAR, QUARTER, MONTH, WEEK, DAY, HOUR, MINUTE,
  SECOND, MILLISECOND and MICROSECOND. Week truncation begins on Monday.
- `BETWEEN SYMMETRIC` accepts its inclusive bounds in either order.
  `BETWEEN ASYMMETRIC` spells out the usual ordered-bounds behavior.
- C callers bind ISO strings with `db_bind_date`, `db_bind_time` and
  `db_bind_timestamp`. Results carry their temporal type tag and expose
  NUL-terminated ISO strings in the vector's counted `texts` array.
  Schemas using these types require a 0.15.0 reader.

### Defaults, averages and scalar functions

- Declare a literal column default, for example `price DECIMAL(12,2) DEFAULT 1.25`.
  Omitted insert columns and explicit `DEFAULT` in VALUES, UPDATE and conflict
  assignments use the declared value. `DEFAULT VALUES` fills every column.
  Numeric, text, boolean and NULL literals are supported. Defaults are
  converted to their column type at table creation and persisted in snapshots
  and WAL. An explicit NULL is subject to the column's nullability.
- `AVG(expr)` returns DECIMAL and accepts `DISTINCT` and `FILTER (WHERE …)`.
  NULL inputs are skipped. Empty input yields NULL. Each group uses a widened
  exact sum. Division rounds halfway away from zero at the greater of six
  fractional places and the largest input scale, reducing scale to fit 38
  digits. DISTINCT uses the shortest exact scale of each distinct value.
- `ROUND(n[,places])` rounds halfway away from zero. `TRUNC(n[,places])`
  discards fractional digits toward zero. Negative places round to tens,
  hundreds and higher powers of ten. Both preserve the input numeric type.
  `FLOOR` and `CEILING` round toward negative and positive infinity.
- `LEFT` and `RIGHT` count UTF-8 scalar values. A negative count drops
  that many characters from the opposite end. `STARTS_WITH` and `ENDS_WITH`
  compare counted bytes. `BIT_LENGTH` returns the byte length times eight.
  `TRIM(LEADING 'x' FROM s)` accepts one UTF-8 trim character, plus the
  directions TRAILING and BOTH.
- `USING` and `NATURAL` accept mixed INTEGER, BIGINT and DECIMAL keys.
  Their shared output column uses the wider numeric type. Table-qualified
  references preserve the type of the original input column.

Version 0.13.0 supports composite hash keys, JOIN USING and NATURAL JOIN.
Run `nix run . -- --join-stats < examples/join-keys.sql` to reconcile two
tables by batch and item and inspect the join counters.

Version 0.12.0 adds spillable COUNT(DISTINCT) and SUM(DISTINCT) and streams
completed groups into result batches. To exercise temporary runs and inspect
the group, aggregate and output sort counters on NixOS:

```sh
nix run . -- --sort-memory 1 --sort-stats < examples/group-memory.sql
```

The numeric branch adds signed 64-bit BIGINT, including indexed primary keys, and
exact DECIMAL(p,s) with up to 38 digits. NUMERIC is an alias. DECIMAL(p)
uses scale zero and bare DECIMAL means DECIMAL(38,0). Larger integer
literals select BIGINT, and a decimal point selects DECIMAL. Numeric CAST
accepts numeric values and base-ten text. Ordinary INTEGER arithmetic
retains its checked 32-bit behavior.

For example, `SELECT CAST(0.10 + 0.20 AS DECIMAL(8,2));` returns `0.30`.
Assignment to DECIMAL rounds halfway away from zero before checking
precision; assignment and casts to INTEGER, SMALLINT and BIGINT round the
same way (`CAST(2.5 AS INT)` is 3), as SQL:2023 permits. Decimal
division rounds to the larger operand scale with a minimum of six places.
Other arithmetic preserves exact results or reports DB_RANGE when the
result exceeds the supported precision. BIGINT division truncates toward
zero. Wide numeric C vectors use exact base-ten strings in `texts`.
Bind them with `db_bind_bigint` and `db_bind_decimal`.


### Character and numeric columns

| Declaration | Assignment and retrieval |
| --- | --- |
| `TEXT` | Counted bytes, including NUL. |
| `VARCHAR(n)`, `CHARACTER VARYING(n)`, `CHAR VARYING(n)` | Valid UTF-8 with up to n Unicode scalar values. Omit the bound for unbounded VARCHAR. Excess characters cause a constraint error. |
| `CHAR(n)`, `CHARACTER(n)` | Exactly n Unicode scalar values. Short values acquire trailing ASCII spaces. Excess characters must all be ASCII spaces to fit. The default width is one. |
| `BIGINT` | Signed 64-bit integer, including either endpoint. |
| `DECIMAL(p,s)` | Exact decimal with 1–38 digits and scale 0–p. |
| `DOUBLE PRECISION`, `FLOAT`, `REAL` | Finite IEEE 754 binary64. |
| `SMALLINT` | Signed integers from −32768 to 32767, stored in two bytes in snapshots and WAL. Arithmetic uses the engine's checked 32-bit INTEGER operations. |

Character widths range from 1 through 2147483647, subject to the connection's
memory budget. Text columns all use the public `DB_TEXT` vector type.
`CHAR_LENGTH` counts Unicode scalar values, including embedded NUL and CHAR
padding. `OCTET_LENGTH` counts bytes. Comparisons, grouping, DISTINCT and
hash joins ignore trailing ASCII spaces in each CHAR operand. Literal,
VARCHAR and TEXT operands retain their trailing spaces. Thus a CHAR(3) value
containing `'A  '` compares equal to the literal `'A'`. Selecting a CHAR
column returns its padded value. The C API exposes SMALLINT through
`DB_INTEGER`, including for primary keys and parameter binding.

`SUBSTRING(text FROM start FOR count)` uses one-based character positions.
Omit FOR to take the suffix or omit FROM to take the prefix. Positions before
one consume part of the requested count. A negative count reports DB_RANGE.
The comma form `SUBSTRING(text,start[,count])` uses the same rules.
`POSITION(needle IN text)` returns the one-based character position of the
first occurrence, zero for a miss and one for the empty needle. Both
functions validate UTF-8 and propagate NULL.

### Import upserts

```sql
INSERT INTO stock(id, quantity, revision) VALUES (7, 3, 12)
ON CONFLICT(id) DO UPDATE
SET quantity = stock.quantity + excluded.quantity, revision = excluded.revision
WHERE excluded.revision > stock.revision;
```

Unqualified and target-qualified names read the stored row. `excluded`
reads the proposed row. Each assignment sees the same pair of rows, and
the predicate runs before assignments. FALSE and NULL skip the conflict
and contribute zero to the change count. Primary-key assignments update
the index and enforce uniqueness. A later input row sees the results of
earlier inputs. An error rolls back the full statement. With INSERT SELECT,
source placeholders precede conflict placeholders in the C binding API.

Version 0.11.0 reads earlier snapshots and WAL. Opening schemas with CHAR
or SMALLINT requires 0.11.0 or later. VARCHAR requires 0.10.0 or later.
[Storage format](docs/snapshot-format.md)

## Build on NixOS

From this directory, with Nix flakes enabled:

```sh
nix build
nix flake check
nix run -- -e "SELECT 1 + 2 * 3 AS result;"
```

Or run the supplied example:

```sh
nix run < examples/demo.sql
nix develop
make -j4 test test-differential
make bench
```

The flake builds the engine, static and shared libraries, and CLI. The lock
file pins nixpkgs and DSA. The build targets x86_64-linux and aarch64-linux.
Release validation details are recorded in [the handoff](docs/HANDOFF.md).

Try the joins and aggregation example in a fresh in-memory session.

```sh
nix run . < examples/sales.sql
```

It totals each customer's orders, includes customers with no orders, then
shows the plan and result for the two largest orders.

### Open the supplied demo

The checkpoint includes three accounts. Ada's balance in this copy is 140.
From the extracted repository, query it and run the external DISTINCT example:

```sh
nix run . -- --database "$PWD/demo.db" -e 'SELECT name,balance FROM accounts WHERE id=1;'
nix run . -- --sort-memory 1 --sort-stats < examples/spill.sql
```

To create a separate demo populated from SQL, choose a fresh directory name
and run `nix run . -- --database new-demo.db < examples/demo.sql`.
The SQL seed gives Ada a balance of 120.

### Import a 0.2.0 demo and commit a change

Run this once with the `demo.snap` produced by `examples/demo.sql`. Pick a
fresh directory for `imported-demo.db`. The freshly opened database shows Ada's balance
as 120.

```sh
nix run . -- --database imported-demo.db --load demo.snap -e "SELECT name,balance FROM accounts WHERE id=1"
nix run . -- --database imported-demo.db -e "
  START TRANSACTION;
  UPDATE accounts SET balance=balance+10 WHERE id=1;
  SAVEPOINT keep_accounts;
  DELETE FROM accounts WHERE id=1;
  ROLLBACK TO SAVEPOINT keep_accounts;
  COMMIT;"
nix run . -- --database imported-demo.db -e "SELECT name,balance FROM accounts WHERE id=1"
```

The last process reads `Ada` and `130`. The import copies the snapshot into
the live database. Later runs use only `--database imported-demo.db`. To start with
an empty live database, omit `--load`. Export a standalone snapshot with
`nix run . -- --database imported-demo.db --save backup.snap </dev/null`.

Each live handle takes an exclusive directory lock. Successful writes outside
an explicit transaction commit individually. A script that reaches EOF with
an open transaction reports an error and discards that transaction.
[Live storage, transaction semantics and recovery](docs/live-storage.md)

### Use standalone snapshots

Run these commands from the extracted source directory. Use a fresh path for
the example. A successful save replaces any existing file at that path.

```sh
nix run . -- --save accounts.snap -e "
  CREATE TABLE accounts(id INTEGER PRIMARY KEY, label TEXT, active BOOLEAN);
  INSERT INTO accounts(label,id) VALUES ('Ada',7),('Linus',8);"
nix run . -- --load accounts.snap -e "SELECT * FROM accounts WHERE id=7;"
```

The second process returns `7`, `Ada`, and `NULL`. To publish further edits,
supply both `--load accounts.snap` and `--save accounts.snap`. The CLI saves
only after the whole SQL script succeeds. Every opened snapshot is a separate
in-memory database. Coordinate writers externally when they share a destination.
The format, API and failure behavior are specified in
[docs/snapshot-format.md](docs/snapshot-format.md).

If putting the sources in a new Git repository, add the source files before
running Nix: flakes ignore files that Git does not track.

## Build with Make

Requires a modern GCC-compatible compiler, GNU Make 4.3+, Git for fetching DSA,
and Python 3 with sqlite3 for the differential tests. No SQL runtime dependency
on SQLite exists; it is only a test oracle.

```sh
make deps                  # Fetch and build the pinned DSA revision
make -j4
make test test-differential
./build/dsadb < examples/demo.sql
make bench
```

With an existing checkout of the pinned DSA revision:

```sh
make -C ../dsa -j4
make -j4 DSA_DIR=../dsa test test-differential
```

For an installed DSA library, set `DSA_CFLAGS` and `DSA_LIBS`. Use a fresh
`BUILD_DIR` when changing compiler flags, dependencies, or instrumentation.
`make install PREFIX=/desired/prefix` installs the CLI, header, and libraries.

All new C sources, including tests and examples, compile with:

```text
-std=c89 -pedantic-errors -Wall -Wextra -Werror
-Wdeclaration-after-statement -Wstrict-prototypes -Wmissing-prototypes
```

All DBMS implementation sources, the snapshot codec, the CLI, examples, and
C tests use C89. The file adapter uses POSIX.1-2008 interfaces on Linux.
Python and SQLite are used by the external test harness.

The public header includes only C89 `<stddef.h>`. The pinned upstream DSA also
builds in C89 mode, but its headers use `<stdbool.h>` and parts of its full
library rely on newer system facilities. This is a C89 source-language target
on a modern toolchain; an ISO-C89-only historical standard library is not a
validated target. No C11 atomics, compiler TLS, variable-length arrays, or
`long long` are used in the new engine.

## SQL supported now

| Area | Implemented subset |
| --- | --- |
| Schema | `INTERVAL YEAR TO MONTH`/`INTERVAL DAY TO SECOND` with qualifiers, `CREATE SEQUENCE`/`ALTER SEQUENCE`/`DROP SEQUENCE`, identity columns, `FOREIGN KEY`/`REFERENCES` with referential actions, `ALTER TABLE ... ADD/DROP CONSTRAINT`, `CREATE [UNIQUE] INDEX`/`DROP INDEX`, `CREATE TABLE`, `CREATE TABLE AS` from SELECT, TABLE or VALUES with optional `WITH [NO] DATA`, up to 64 columns, `INTEGER`/`INT`, `SMALLINT`, `BIGINT`, `DECIMAL`/`NUMERIC`, `TEXT`, `VARCHAR`, `CHAR`, `BOOLEAN`, `NOT NULL`, a `PRIMARY KEY` of any columns declared inline or as a table constraint, `PERIOD FOR` application-time periods, `WITHOUT OVERLAPS` keys, `WITH SYSTEM VERSIONING` with `ROW START`/`ROW END` columns, `IF NOT EXISTS` |
| Writes | `INSERT INTO table [(col, ...)] VALUES (...)`, multiple rows, `INSERT … SELECT`, `DEFAULT VALUES`, `ON CONFLICT` with `DO NOTHING` or `DO UPDATE SET … [WHERE …]`, anonymous `?` bindings |
| Mutations | `UPDATE table [FOR PORTION OF period FROM x TO y] [[AS] name] SET col=expr [, ...] [WHERE predicate]`, `DELETE FROM table [FOR PORTION OF period FROM x TO y] [[AS] name] [WHERE predicate]`, `MERGE INTO … USING … ON … WHEN [NOT] MATCHED …`, `RETURNING` |
| Transactions | `START TRANSACTION`, `BEGIN`, `SET TRANSACTION` (isolation level, `READ ONLY`/`READ WRITE`), `COMMIT`, `ROLLBACK`, `SAVEPOINT`, `ROLLBACK TO`, `RELEASE` |
| Live storage | Durable autocommit, explicit grouped commit, DSA WAL recovery, automatic and explicit `CHECKPOINT` |
| Reads | WITH and WITH RECURSIVE, derived tables in FROM and JOIN, `FOR SYSTEM_TIME` versions of system-versioned tables, expression projections, `*`, `alias.*`, qualified names, table and column aliases, `WHERE`, `SELECT DISTINCT`, literal or bound `LIMIT`/`OFFSET`, `LIMIT ALL`, `OFFSET … ROWS FETCH FIRST/NEXT … ROWS ONLY/WITH TIES` |
| Joins | Chained `[INNER] JOIN ... ON`, left, right and full outer joins with `ON`, `CROSS JOIN`, comma-separated FROM lists, `LATERAL` derived tables, and self-joins |
| Aggregation | `GROUP BY` expressions, aliases or ordinals, `HAVING`, `COUNT(*)`, `COUNT(expr)`, `APPROX_COUNT_DISTINCT`, `SUM`, `AVG`, `MIN`, `MAX`, `EVERY`/`BOOL_AND`, `BOOL_OR`, `VAR_POP`/`VAR_SAMP`/`STDDEV_POP`/`STDDEV_SAMP`, `CORR`, `COVAR_POP`/`COVAR_SAMP`, the `REGR_` functions, `LISTAGG`/`STRING_AGG`, `PERCENTILE_CONT`/`PERCENTILE_DISC`/`MEDIAN`/`MODE`, including `DISTINCT` arguments, `FILTER (WHERE ...)` and arithmetic on aggregate results |
| Ordering | Multi-key `ORDER BY` with expressions, output names or one-based ordinals, `ASC`/`DESC`, `NULLS FIRST`/`NULLS LAST` |
| Windows | Ranking, offset, value and aggregate window functions, `PARTITION BY`, `ROWS`/`RANGE`/`GROUPS` frames with `EXCLUDE`, named `WINDOW` definitions, `QUALIFY` |
| Expressions | Parentheses, unary `+`/`-`, `+ - * /`, `= <> != < <= > >=`, `AND OR NOT`, `IS [NOT] NULL` |
| Predicates | period predicates (`OVERLAPS`, `EQUALS`, `CONTAINS`, `[IMMEDIATELY] PRECEDES`, `[IMMEDIATELY] SUCCEEDS`), `[NOT] BETWEEN`, `[NOT] IN` with a nonempty expression list, `[NOT] LIKE` with optional `ESCAPE`, `[NOT] SIMILAR TO`, `[NOT] LIKE_REGEX` with `FLAG` |
| Conditional expressions | Searched and simple `CASE`, `COALESCE`, `NULLIF`, `GREATEST`, `LEAST` |
| Scalar functions | `ABS`, `SIGN`, `MOD`, remainder operator `%`, `TRIM`, `LTRIM`, `RTRIM`, `OCTET_LENGTH`, `CHAR_LENGTH`/`CHARACTER_LENGTH`, `SUBSTRING`, `POSITION`, `OCCURRENCES_REGEX`, `POSITION_REGEX`, `SUBSTRING_REGEX`, `TRANSLATE_REGEX` and the `REGEXP_` forms |
| Literals | Integers with `0x`/`0o`/`0b` prefixes and `_` separators, decimals, `1e3` approximate numbers, `TRUE`, `FALSE`, `NULL`, single-quoted text with doubled quotes and newline continuation, `U&'…'` with `UESCAPE`, `N'…'`, `DATE`/`TIME`/`TIMESTAMP` literals |
| Names | ASCII unquoted identifiers folded to lowercase; double-quoted identifiers preserved; 1–63 bytes |
| Plans | `EXPLAIN SELECT ...` and `db_explain()` |
| Input | Whitespace, `--` comments, nonnested `/* ... */` comments; one statement per prepare |

`INTEGER` has fixed signed 32-bit semantics on both 32-bit and 64-bit `long`
hosts. Overflow and division by zero return `DB_RANGE`; division truncates
toward zero. `BOOLEAN` is distinct from `INTEGER`: there are no implicit casts.
Text comparison is binary and length-aware, including embedded NULs supplied
through bindings. There is no Unicode collation. SQL input itself is a
NUL-terminated string.

SQL three-valued logic is implemented. A WHERE predicate retains only TRUE.
CASE evaluates its first matching result and COALESCE stops at its first
non-NULL input. Type checking covers every branch. Other scalar operators
evaluate their operands eagerly. GREATEST and LEAST ignore NULL operands
and return NULL if all are NULL. LIKE uses binary, case-sensitive matching.
An underscore matches one byte and a percent matches any byte sequence.
ESCAPE takes a single byte. The trim functions remove ASCII spaces. Only an explicit ORDER BY guarantees ordering.
Include a unique tie-breaker when paginating. Ordering defaults to NULLs first
for ascending keys and NULLs last for descending keys. LIMIT and OFFSET apply
after grouping, HAVING, DISTINCT and ordering. FETCH accepts nonnegative
integer counts and defaults to one row. Parameters for LIMIT, OFFSET and
FETCH are checked on each execution and must be nonnegative INTEGERs. WITH TIES requires ORDER BY and
extends the page through the last row sharing all the boundary ordering keys.
`IS [NOT] DISTINCT FROM` compares NULLs as values. Boolean expressions also
support `IS [NOT] TRUE`, `IS [NOT] FALSE` and `IS [NOT] UNKNOWN`.

Primary-key filters and join equality keys may appear inside AND conditions.
The planner prefers the right primary key when a join also offers a hashable
column equality. Remaining WHERE and ON conditions still filter candidates.
A hash join using `IS NOT DISTINCT FROM` can match multiple NULL-key rows.

An ON predicate matches only TRUE. LEFT JOIN supplies NULLs for every column
of an unmatched right input, before WHERE runs. RIGHT and FULL joins record
ON matches using one bit per physical right row slot and pass each unmatched
right row through the rest of the join chain. WHERE runs after null extension. Table aliases replace the
original qualifier. Ambiguous column references raise a prepare error.
A query supports up to 64 table references and 64 result columns.

GROUP BY accepts scalar expressions, one-based select-list positions and
output aliases. For a bare name, an input column takes precedence over an
output alias. A projected, sorted or HAVING expression can use a complete
grouping expression or build on it. For example, grouping by `amount/10`
allows `(amount/10)*10` in the output. Each aggregate can have its own
`FILTER (WHERE predicate)`. Only TRUE rows contribute, and the engine
evaluates the argument and applies DISTINCT after the filter. COUNT(*) counts
rows. Aggregates with an argument skip NULL. Empty global input gives
one row with COUNT zero and the other aggregates NULL. Empty grouped input produces
zero rows. SUM uses checked addition in the argument type and reports DB_RANGE on a running-total overflow. MIN and MAX also accept binary text and booleans.
With SELECT DISTINCT, ORDER BY keys must identify projected expressions.
Correlated subqueries and window functions are described above.

INSERT SELECT copies each batch into statement-owned rows before publishing any
of them. A table can read its own original rows as the source. The copied rows
must fit the database memory budget. A failure discards the complete statement.
DO NOTHING skips duplicate primary keys within the batch and against the target,
while type and NOT NULL errors still abort the statement. DEFAULT VALUES applies every column default. Columns without a declared default receive NULL subject to their constraints.

## Embed it

The complete example is [examples/embedded.c](examples/embedded.c).
The API is in [include/db.h](include/db.h). The basic lifecycle is:

1. `db_config_init()`, then `db_open()` for an in-memory database or `db_open_live()` for a live directory.
2. `db_prepare()` once; bind parameters by one-based position.
3. `db_execute()` to run a write or open a read cursor.
4. `db_next()` until `DB_DONE`; each `DB_ROW` contains a bounded column batch.
5. Rebind and execute again, or `db_finalize()`; finally `db_close()`.

`db_set_clock()` fixes the UTC clock that CURRENT_TIMESTAMP and system
versioning read, or with NULL returns to the system's.
`db_set_setting()`/`db_get_setting()` change and read the engine's
settings (`synchronous_commit`, ...); `db_sync()` makes every commit
durable and `db_set_group_commit()` leaves the syncs owed to it. One
handle serves several connections in turn with `db_session_new()`,
`db_session_use()` and `db_session_free()`. A program that receives text
with no type of its own binds it with `db_bind_untyped()`, read as the
type `db_parameter_type()` reports for the parameter's use;
`db_describe()` types the results under the values bound.

```c
db_stmt_t *stmt;
const db_batch_t *batch;
db_status_t status;

status = db_prepare(db, "SELECT balance FROM accounts WHERE id = ?", &stmt);
/* Check each status; the complete example demonstrates error cleanup. */
if (status == DB_OK) {
    status = db_bind_integer(stmt, 1, 7);
    if (status == DB_OK) status = db_execute(stmt);
    while (status == DB_OK || status == DB_ROW) {
        status = db_next(stmt, &batch);
        if (status == DB_ROW) {
            /* Consume batch->columns[c], checking valid[r] before the value. */
        }
    }
    db_finalize(stmt);
}
```

The static archive contains the engine objects; consumers must also link DSA:

```sh
cc -std=c89 -pedantic-errors -Iinclude examples/embedded.c \
  build/libdsadb.a deps/dsa/build/libdsa.a -lm -o embedded
```

The shared library incorporates its required DSA objects. The API does not
expose DSA types. Text bindings are copied, and prepared statements retain
their own SQL data. Result batches and their text views are borrowed until
the next fetch, execute, reset, or finalize on that statement. Check validity
before reading a vector element; the unused data pointer can be NULL.
DOUBLE columns come as shortest round-trip text unless the statement is set
with `db_raw_doubles(stmt, 1)`: then `reals` holds the binary64 values and
nothing is formatted (the Python module reads them that way).
`db_version()` returns the library's version; a program compares it with
the `DB_VERSION` of the header it was built with, since a structure such
as `db_vector_t` can change between versions.

Calls on one database require external serialization. Multiple read cursors
may coexist. An active cursor blocks all writes with `DB_BUSY` until consumed
to `DB_DONE`, reset, cancelled and fetched, or finalized. Cancellation is a
same-thread cooperative operation between fetches, not a cross-thread flag.
It does not interrupt an individual long scan. Closing with unfinalized
statements returns `DB_BUSY` and keeps the database alive.

Every engine/DSA allocation is charged to a per-database budget, including
allocation headers, statement scratch space, retained data, and result
buffers. The default is 16 MiB, configurable without recompilation.
Allocator-internal overhead, C stack, and CLI input/output buffers are outside
that budget. Reallocation charges the temporary overlap of old and new
blocks. SQL size, AST nodes, nesting, output columns, and batch size are also
bounded. `DB_LIMIT` and `DB_NOMEM` are distinct.

Names in an INSERT target list determine the assignment order. Omitted columns use their declared default or NULL. Omitting a required column without a default, naming a column twice, or
supplying the wrong number of values raises an error. Without an explicit
target list, each row must supply a value for every column in schema order.

UPDATE assignments evaluate against the original row. Mutations validate the
whole statement, including uniqueness of the final keys. A statement error
preserves earlier successful statements in the active transaction. Commit and
rollback apply to DDL and data. A prepared plan bound to a table whose CREATE
was rolled back returns `DB_STATE` when executed again.

## DSA integration

| DSA component | Engine use |
| --- | --- |
| `ds_context_t` | Custom allocation, memory accounting, hard budget |
| `ds_arena_t` | Statement SQL data, syntax tree, compilation objects |
| `ds_vec_t` | Schema, row directory, instructions, parameters, projections, staged rows |
| `ds_swiss_map_t` | Catalog, temporary equality join indexes, grouped aggregate states and DISTINCT keys |
| `ds_min_max_heap_t`, `ds_vec_sort` | Bounded top-N selection and sorted runs for ORDER BY |
| `ds_pager_t`, POSIX page store, `ds_crc32` | Stream snapshot pages through two frames, sync the file and verify page checksums |
| DSA WAL and fault store | Durable commit, automatic and manual checkpoints, replay, and simulated storage crashes |
| `ds_rh_map_t` | Integer primary-key index and pending INSERT duplicate detection |

Expressions compile to bytecode at prepare. Scans and joins evaluate the
bytecode per row and return column batches. Simple primary-key equality in
WHERE can select a point lookup. A join equality between an earlier input
column and the next table's primary key can select an indexed nested loop.
For a direct equality with an unindexed right column, the join builds
a temporary DSA Swiss map from each key to its matching row slots. If the
build exceeds the memory budget, the executor releases the partial index
and scans that input. Other join predicates use a nested loop. Ordinary prepared scans and point reads
reuse compatible result buffers across executions.

Full ORDER BY and SELECT DISTINCT can write sorted runs and merge them with
up to four anonymous temporary files per sorter. With DISTINCT, the sort
compares the explicit ordering keys first and then the whole projected tuple.
Equal tuples collapse within runs and during merges. An unordered DISTINCT
with a small finite window can stream through a bounded hash set. An ordinary
small ordered limit uses the DSA min-max heap when its window fits.

The default run target is one eighth of the configured database memory limit,
capped at 64 MiB (2 MiB for the default 16 MiB limit). It counts packed cells, including hidden order keys, and owned TEXT bytes. A single record can exceed the run target. With a
positive target, GROUP BY hashes groups while they fit the target (`HYBRID
HASH GROUP`) and sorts the input rows of the groups that do not; queries
with ordered or DISTINCT aggregates sort evaluated input keys and aggregate
arguments. Unordered GROUP BY without SELECT DISTINCT returns each
completed group directly to the caller. HAVING filters the groups before
OFFSET and LIMIT. The first fetch still scans the input. A sorted DISTINCT
first drops repeats found in a set kept within half the target, and skips
its sort when that set held every row and no ORDER BY applies.

COUNT(DISTINCT) removes duplicates within and across sorted runs.
SUM(DISTINCT) retains the earliest occurrence of each value and adds the
unique values in input order. This preserves checked integer overflow
behavior. Both support FILTER, NULL arguments, global aggregation and
multiple aggregates in the same query. Each active sorter has its own run
target. Base tables, active runs, merge buffers and batches share the
database memory limit. A zero sort target selects memory-only execution.

Use `db_set_sort_memory` and `db_set_temp_directory` before preparing a
statement. The CLI accepts `--sort-memory BYTES` and `--temp-dir DIR`.
`--sort-stats` writes runtime counters to stderr. `db_sort_stats` exposes
the output sort counters to C callers until the next reset or execution.
`db_group_sort_stats` reports the group input sort. `db_distinct_sort_stats`
reports totals for aggregate argument sorts, including SUM replay runs. A
temporary I/O failure returns DB_IO and releases the cursor's read guard.
`db_execute` can restart the same prepared query after the cause is resolved.

A live database with a long write history rewrites itself (see
`compact_ratio` in [Settings](#settings-set-show-and-reset-of-what-the-engine-trades-off));
`VACUUM` between transactions does it at once. It writes one compact
catalog image through the DSA WAL, packs deleted slots and checkpoints
the new image. See
[the storage guide](docs/live-storage.md) and [the handoff](docs/HANDOFF.md).

[TPCAS](https://github.com/hydrastro/tpcas) is not a build dependency. The
inspected revision is a C11 logic parser, not a SQL parser. Meeting the C89
requirement currently means using a small native SQL lexer and Pratt parser;
a future TPCAS port can be assessed behind the frontend boundary.

## Tests and measurements

The x86_64 Linux suites cover statement rollback, savepoint reuse, prepared
plans across schema rollback, 0.2.0 snapshot import, checkpoint/reopen,
exclusive locking and multi-page commits. Test results and platform details
are recorded in [docs/validation-0.12.0.txt](docs/validation-0.12.0.txt).

Run the sanitizer suite on your machine:

```sh
make deps
./scripts/sanitize.sh
# Existing source checkout:
DSA_DIR=../dsa ./scripts/sanitize.sh
```

The script enables leak detection by default and respects `ASAN_OPTIONS` and
`UBSAN_OPTIONS` overrides. It needs a writable DSA source tree, including
inside a Nix shell; the store-installed archive is not an instrumented build.

`make bench` runs a checked index-versus-scan microbenchmark, not a DBMS
performance ranking. [bench/reference/baseline.json](bench/reference/baseline.json) records three
0.1.0 build-host runs and their conditions. It measures process CPU time for
prepared bind/execute/consume cycles, excluding setup and prepare. It has no
disk, durability, concurrency, or network costs. Use
`./build/bench 10000 10000` to repeat that configuration.

[bench/README.md](bench/README.md) shows how to run the shared warm read
workload against DSADB, SQLite, PostgreSQL and MariaDB on NixOS.

`tests/server.py` checks `dsadb --serve` with psycopg, psql and pgbench
when they are installed (without psycopg it runs the psql checks alone);
pgbench against PostgreSQL is in [A server](#a-server-postgresqls-protocol-dsadb---serve).

See [docs/architecture.md](docs/architecture.md) for the module boundaries
and [docs/roadmap.md](docs/roadmap.md) for the gaps still open and their
order: concurrent transactions in the server, `pg_catalog`, statistics and
join order, then a buffer pool for data larger than memory.
