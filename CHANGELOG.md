# 1.17.0 — Buffer pool: data larger than memory

- A buffer pool (`src/heap.c`, `src/evict.c`): with `buffer_pool_size`
  (`--buffer-pool`, `db_config_t.buffer_pool_size`, `buffer_pool=` in
  Python), rows leave memory for a heap file once memory passes
  `row_eviction_threshold` percent of `memory_limit` (80), down to
  `row_eviction_target` (60), and come back when read.
  - The heap file: evicted rows as records on slotted pages (8 KiB,
    `-DDSADB_HEAP_PAGE_BYTES`), larger ones in runs of pages, a stack of
    pages with room again; cached by DSA's pager, whose frames are the
    pool, under `buffer_replacement` (DSA's lru, fifo, clock, sieve;
    clock by default, settable at any time). Unlinked at creation, beside
    a live store or in the temporary directory.
  - An evicted row's slot holds a handle (odd, top bit set); the keys
    stay in their maps. Readers bring a row back into its slot
    (`db_row_get`, `db_row_load`) or decode it into a holder that lasts
    until their next row (`db_row_peek`): scans, constraint checks,
    integrity checks, compaction and index builds read in place; writes,
    lookups and joins' hash builds bring rows back.
  - Safe points: a top-level statement's start with no read cursor, and
    every 1,024 rows of a store being opened. Rows named by the open
    transaction's, a parked transaction's or the snapshot history's
    journals stay; a clock per table spares rows read by key or brought
    back once. A pass that cannot reach the target waits for memory to
    grow by a sixteenth of the limit.
  - Headroom: since rows leave only between statements, a safe point
    also keeps free what the largest recent statement added at its peak
    (decaying by an eighth a statement, at most half the limit), so a
    load in batches larger than the room above the threshold succeeds.
  - UNIQUE maps keep their key cells' strings, so those strings stay
    allocated with an evicted row and return with it.
  - Records carry their table's column layout mark; statements that
    change it (ADD, DROP, ALTER COLUMN TYPE) bring every row back first.
  - A failed bring-back fails its statement (`db_row_fault_check`), before
    a commit or any row goes out.
  - `dsadb_buffer_pool` (frames, policy, heap pages, evicted rows and
    bytes, hits, reads, writes, rows evicted, restored and read in place);
    `pg_statio_user_tables.heap_blks_read`/`heap_blks_hit` and
    `pg_stat_database.blks_read`/`blks_hit` count the pool; `SHOW
    buffer_pool_size` and `shared_buffers` (SET: 55P02).
  - `--memory-limit` and `--buffer-pool` take kB, MB, GB and TB.
- `db_config_t` grew (`buffer_pool_size`) without breaking programs built
  against 1.16 or earlier: the calls that take a config now pass the size
  of the caller's struct (`db_config_init_sized`, `db_open_sized`,
  `db_open_live_sized` and the rest, which the header's macros of the
  same names call), and the plain symbols read only the eight 1.0
  fields. Foreign-function mirrors of the 1.0 struct (the tests' ctypes
  `Config`) call the plain symbols and keep working; with the struct
  simply grown they had `db_config_init` write past their end, which a
  test of 1.17's first build caught as a crash at the interpreter's exit.
- `DSADB_EVICT_TORTURE=1`: every database pools and evicts every row it
  may at every safe point; `make test-torture` runs the suites so, which
  found and fixed two latent faults of transient rows (also a paged
  table's): DISTINCT aggregates' sets kept strings of rows that did not
  outlast them, and rows a key range or leading test passed skipped the
  hash grouping's copy.
- Larger than memory against SQLite (`bench/buffer_pool.py`, 400,000 rows
  of 300 bytes, DSA DB limited to 64 MB with a 16 MB pool, SQLite with a
  16 MB cache): random point lookups 3.9 µs (3.8), a hot 1% 1.0 µs (2.1),
  durable updates 54 µs (51), a full scan 0.18 s (0.13), the load 1.5 s
  (0.5).
- Resident data, against 1.16: alternating embedded runs within their
  spread; pgbench 0.97x (TPC-B) and 1.00x (select-only) over six paired
  rounds. Against SQLite: 44 comparisons, no losses in one run, one
  within noise in another (pk_join 1.4 µs against 1.3; 0.62 against 1.25
  rerun); a durable one-row commit 43 µs (SQLite WAL 106).

# 1.16.0 — Two-phase commit, parallel scans, logical replication

- Two-phase commit (`src/twophase.c`): `PREPARE TRANSACTION`, `COMMIT
  PREPARED`, `ROLLBACK PREPARED`, `pg_prepared_xacts`,
  `--max-prepared-transactions` (`db_set_max_prepared_transactions`; 0
  by default, as in PostgreSQL).
  - PREPARE checks what COMMIT checks and dooms parked writers of the
    same rows. It keeps the commit's segment (`db_delta_capture`) in
    `dsadb.prepared/`, synced, and undoes the transaction in the session.
  - The tables written and their foreign-key neighbours refuse other
    changes (55P03), including those of triggers and cascades. VACUUM
    and compaction wait.
  - COMMIT PREPARED replays the segment and appends it with a marker
    record (tag 17) before removing the file, so a store opening after a
    crash drops a committed file. A restart restores the rest.
  - PostgreSQL's errors and SQLSTATEs throughout. psycopg's `tpc_*` API
    is tested against restarts.
  - Server sessions refuse PREPARE after NOTIFY (`db_set_notifies_pending`).
- Parallel scans (`src/parallel.c`): POSIX worker threads decide a large
  resident table's WHERE into a mark per slot before the scan, for
  SELECT scans, COUNT(*), INTEGER and grouped aggregates. The marks are
  read in slot order, so results are unchanged.
  - Workers run only the fast filters' side-effect-free part
    (`db_fast_pure`, `db_fast_decide`). Marks hold within one top-level
    statement and while the table's write serial holds.
  - Settings: `max_parallel_workers_per_gather` (2; capped at the
    processors less one) and `min_parallel_rows` (100,000).
  - Builds link `-pthread` (`THREAD_LIBS`).
  - 2.2–2.7x on filter-heavy scans with two cores; a deciding leading
    comparison stays serial.
- Logical replication (`src/logical.c`): CREATE, ALTER and DROP
  PUBLICATION and SUBSCRIPTION, kept in hidden tables, with
  `pg_publication`, `pg_publication_tables` and `pg_subscription`.
  - While a publication exists, commits begin with a logical record (tag
    18): rows as text with column names, and UPDATE's and DELETE's
    before rows.
  - Walsenders answer `START_REPLICATION LOGICAL pub SERIAL n`, filtering
    streamed and archived commits; serial 0 sends a first copy.
  - The server applies each subscription's records in a transaction
    with the serial reached (`db_logical_apply`), by the subscriber's
    primary key or all columns, matching columns by name. Errors are
    retried every five seconds.
  - Clients start logical streams with `upstream_start_logical`.
- Cost: pgbench against 1.15 (one client, six interleaved rounds) gave
  TPC-B 1.05x and select-only 1.01x, within the rounds' spread; the
  embedded benchmark had no losses in 44 comparisons with SQLite (a
  durable one-row commit: 51 µs, SQLite WAL 107 µs).
- Stores written with tags 17 or 18 need 1.16 to open.

# 1.15.0 — Monitoring views, rewinding an old primary, incremental base backups

- Monitoring (`src/monitor.c`): the counters behind PostgreSQL 16's
  statistics views, kept by the engine and the server.
  - `pg_stat_database` (28 columns): commits and rollbacks (autocommit
    statements count; an error while fetching makes it a rollback), rows
    returned, fetched, inserted, updated and deleted, deadlocks, conflicts,
    temporary files and bytes, sessions and how they ended (the session
    times read 0). `pg_stat_database_conflicts` counts a replica's
    cancellations as snapshot conflicts.
  - `pg_stat_user_tables`, `pg_stat_all_tables` and `pg_stat_sys_tables`
    with all 26 columns: sequential, index and primary-key scans with
    their last times, changes since ANALYZE, inserts since VACUUM, and
    VACUUM/ANALYZE counts and times (compaction counts as autovacuum).
  - `pg_stat_user_indexes`/`_all_indexes` (scans and rows fetched per
    index, the primary key included), `pg_statio_user_tables`,
    `_all_tables`, `pg_statio_user_indexes`, `_all_indexes`.
  - `pg_stat_wal` (records, bytes, writes, syncs, sync time) and
    `pg_stat_bgwriter` (checkpoints, their time and pages).
  - Empty `pg_replication_slots`, `pg_prepared_xacts`,
    `pg_stat_user_functions`.
  - Functions: `pg_database_size`, `pg_postmaster_start_time`,
    `pg_conf_load_time`, `txid_current`, `pg_current_xact_id`,
    `txid_current_if_assigned`, `pg_current_xact_id_if_assigned`,
    `pg_stat_reset`, `pg_stat_reset_shared`,
    `pg_stat_reset_single_table_counters` (the owner's), `pg_ls_waldir()`.
  - Embedded: `db_note_event` (`DB_EVENT_DEADLOCK`, `_CONFLICT`,
    `_SESSION`, `_KILLED`, `_FATAL`, `_ABANDONED`) for a host that runs
    sessions.
  - Reads are counted once a statement has run, so a plan found stale
    (an index dropped since it was prepared) touches nothing freed.
  - Cost: pgbench against 1.14 (one client, twelve interleaved rounds)
    gave TPC-B 1.01x and select-only 0.98x, within the rounds' spread;
    the embedded benchmark had no losses in 44 comparisons with SQLite.
- PostgreSQL's fourteen predefined roles, made in every role catalog:
  `pg_monitor` holds `pg_read_all_settings`, `pg_read_all_stats` and
  `pg_stat_scan_tables`. `pg_read_all_data` and `pg_write_all_data` grant
  their privileges on every table and schema, inherited as PostgreSQL
  does. They cannot be dropped (42939), and `pg_` names are reserved.
  `pg_stat_activity` hides other roles' queries from those without
  `pg_read_all_stats` or membership. postgres_exporter's default queries
  all run (tested as a `pg_monitor` member).
- `dsadb --database DIR --rewind-from CONNINFO` (`db_open_live_rewound`):
  an old primary is cut back to the serial where the promoted server's
  history left it and takes that history, then follows it as a replica.
  `IDENTIFY_SYSTEM` alone (`upstream_identify`) gives the history. The
  log is cut in place: one page rewritten shorter, the rest truncated
  through the WAL store, one sync. Refused for a store compacted after
  the fork or of an unrelated history; the replica's refusal names it.
- Incremental base backups: `--base-backup DIR --incremental`, from a
  server or a local directory (`db_backup_refresh`).
  - A store a base backup reads or writes gets an instance name
    (`dsadb.instance`, `db_store_instance`), renewed by a compaction, a
    rewind, or a copy or refresh into it.
  - `backup_label` gains `source`, `store` and `first`
    (`db_backup_label_read`, `db_backup_label_write`).
  - While both instances hold, and page 0 and the last page kept are
    alike, only the pages from the label's last on are copied
    (`BASE_BACKUP INCREMENTAL instance page check kept`; the reply's
    `first` column), and the copy is cut to the source's length
    (`db_store_truncate`). Otherwise the whole store is copied again.
  - A refresh opens the backup without reading its rows
    (`db_open_live_store`, `db_store_refresh_begin`); an interrupted one
    leaves it marked, under a new instance.
- LIKE and ILIKE without ESCAPE escape with a backslash in the server's
  sessions, as PostgreSQL's do (`db_session_set_like_backslash`; the
  embedded default stays the standard's, with no escape). `ESCAPE ''`
  turns escaping off there, and a pattern ending in its escape fails
  with 22025. Patterns holding a backslash leave the fast LIKE filters
  for the interpreter, and index ranges read the session's escape.
- Time zones: TIMESTAMP WITH TIME ZONE compared with or subtracted from
  TIMESTAMP or DATE reads the other in the session's zone (an interval
  for subtraction), as PostgreSQL does; date-only TIMESTAMP literals, with
  or without a zone (`'1970-01-01Z'`).
- `PREPARE TRANSACTION` fails with 55000 (`prepared transactions are
  disabled`), `COMMIT PREPARED`/`ROLLBACK PREPARED` with 42704, and
  `max_prepared_transactions` reads 0: PostgreSQL's default configuration.
  A prepared statement may still be named `transaction`.

# 1.14.0 — Streaming replication, synchronous standbys, archiving and point-in-time recovery

- The change stream (`src/stream.c`): every commit, sequence state and
  compaction of a live store is a numbered record, captured as written and
  handed out once the log is synced. The serial travels in compaction
  images (record tag 16), so a store, a copy and a replica count alike.
  Embedded: `db_set_change_stream`, `db_stream_serial`, `db_stream_apply`.
- Archiving: `--archive DIR` (`db_set_archive`) appends records to 16 MiB
  files (CRC per record) in a directory per history, `DIR/<identity>/`.
  Files are synced at most a second after a record and at `pg_switch_wal()`;
  a torn tail is cut off on resume. One writer per history (a `.lock`).
  `pg_stat_archiver` reports it. `db_archive_read` reads it back.
- Base backups: `--base-backup DIR` from a server (`--replica-of`) or a
  local directory (`--database`); `db_backup` embedded. They copy the
  pages, identity file and `backup_label`. A server's `BASE_BACKUP` streams
  pages while it keeps serving; a compaction meanwhile fails it, and a
  half-written copy refuses to open (`dsadb.restoring`).
- Point-in-time recovery: `--recover-from ARCHIVE` with
  `--recovery-target-time`, `--recovery-target-serial` and
  `--recovery-target-exclusive` (`db_recover`). One sync at the end. A
  recovery that stops short of the archive's end takes a new identity: a
  new history, as PostgreSQL's new timeline.
- Streaming replication: `--replica-of CONNINFO` makes a hot standby. It
  takes a base backup when its directory is missing, then streams over
  the PostgreSQL protocol (`replication=dsadb`: `IDENTIFY_SYSTEM`,
  `BASE_BACKUP`, `START_REPLICATION SERIAL n | X/Y`, CopyBoth, status
  updates), with trust, password or SCRAM (`db_scram_client_*`) as the
  owner role.
  - The primary keeps recent records in memory (`--wal-keep-size`, 64 MiB)
    and reads older ones from its archive.
  - The standby refuses writes, DDL, `nextval`, `FOR UPDATE`, `LISTEN` and
    `NOTIFY` (25006) but keeps temporary tables. It applies changes
    between its clients' transactions and ends a transaction that holds
    them back past `--max-standby-streaming-delay` (40001). VACUUM
    replicates as VACUUM.
  - Views: `pg_stat_replication` and `pg_stat_wal_receiver` with
    PostgreSQL's columns.
  - Functions: `pg_is_in_recovery`, `pg_current_wal_lsn` (and its flush
    and insert forms), `pg_last_wal_receive_lsn`, `pg_last_wal_replay_lsn`,
    `pg_last_xact_replay_timestamp`, `pg_wal_lsn_diff`.
- Synchronous replication: `--synchronous-standby-names` takes
  `FIRST n (...)`, `ANY n (...)`, a list, and `*`. `synchronous_commit`
  takes `remote_write` (received), `on` and `remote_apply` (applied and
  synced on the standby), and `local`/`off` (no wait), with PostgreSQL's
  boolean spellings as before. pg_stat_replication shows
  `sync_state`/`sync_priority`; a cancel ends a wait with PostgreSQL's
  warning, and the commit stands.
- Failover: `pg_promote()` (the owner's) applies what was received and
  makes the replica a primary with a new identity; its archive continues
  in a new history directory.
  - `dsadb.history` (`db_identity_history`, `db_adopt_history`,
    `db_history_find`) records each ancestor identity and the serial where
    the history left it. Base backups copy it, `IDENTIFY_SYSTEM` and
    `BASE_BACKUP` carry it, and the timeline counts it.
  - Other replicas follow the promoted server: cascaded ones (their
    walsenders ended at the promotion) when they reconnect, peers once
    pointed at it (`ALTER SYSTEM SET primary_conninfo` reconnects at once).
    They catch up through archives across the fork. A replica with changes
    past the fork is refused.
  - Standbys report `in_hot_standby`,
  `transaction_read_only` and `default_transaction_read_only` (at login,
  in SHOW, and as ParameterStatus on promotion), so libpq's
  `target_session_attrs` picks the primary or a standby from a host list.
- Cascading replicas (a replica serves base backups and streams on), archiving on a replica,
  delayed replicas (`--recovery-min-apply-delay`), and
  `pg_wal_replay_pause`, `pg_wal_replay_resume`, `pg_is_wal_replay_paused`,
  `pg_get_wal_replay_pause_state`.
- Timeouts: `--wal-sender-timeout` (60 s; a keepalive asks for a reply
  halfway), `--wal-receiver-timeout` (60 s), `connect_timeout` in the
  replica's conninfo (10 s). A full replica queue (64 MiB) holds the
  reading, and the primary's sending with it.
- `ALTER SYSTEM SET | RESET` for the server's settings
  (`synchronous_standby_names`, `wal_sender_timeout`, `wal_receiver_timeout`,
  `max_standby_streaming_delay`, `recovery_min_apply_delay`,
  `wal_keep_size`, and a replica's `primary_conninfo`). Values take PostgreSQL's units, apply at once, and are
  kept in `dsadb.auto.conf`; the command line wins at start. `SHOW` and
  `current_setting` read them (`db_set_report_source`), and
  `pg_reload_conf()` answers true.
- `pg_stat_activity.backend_type` is `walsender` for replication
  connections.
- Fixes: `pg_promote` was allowed to any role; it is the owner's (42501).
- Tests:
  - `tests/replication.py`: random workloads (blocks, savepoints, DDL,
    sequences, VACUUM, roles, reopenings) streamed record by record to a
    replica compared after every batch, with standby writes refused. A
    base backup is brought forward by point-in-time recovery to sampled
    serials and times, each compared with the primary's state then.
  - `tests/server.py`: three server-level tests. One covers bootstrap,
    SCRAM, DDL, the views, the conflict delay, restart from the archive,
    the backup tool, recovery to a time, identity checks and promotion.
    The other covers synchronous replication at each level and form,
    ALTER SYSTEM persistence, target_session_attrs, cascading, delayed
    and paused replay, both timeouts, the archive lock and archiving
    after promotion. The third is a failover: the cascaded replica and a
    lagging peer follow the promoted one (the peer through the archive
    across the fork), and a replica past the fork is refused.
- Measured: pgbench against 1.13 (one client, six interleaved rounds,
  alternating order): TPC-B 0.99x, select-only 1.01x, within noise. A
  synchronous commit to a local standby took 0.44 ms. The embedded
  benchmark against SQLite: 44 comparisons, no losses (a durable one-row
  commit 45.5 µs against SQLite WAL's 100.3).

# 1.13.0 — Row locks, advisory locks, named time zones, and operations (pg_stat_activity, cancel, terminate, statement logs)

- `SELECT ... FOR UPDATE | NO KEY UPDATE | SHARE | KEY SHARE [OF table,
  ...] [NOWAIT | SKIP LOCKED]` lock the rows they return, with
  PostgreSQL's conflict table (two modes conflict when their strengths add
  up past four; a written row counts as FOR UPDATE, an UPDATE that keeps
  the key as NO KEY UPDATE). Conflicts wait as writes do, NOWAIT fails
  with 55P03, and SKIP LOCKED passes rows over before ORDER BY and LIMIT.
  Locks go with the transaction, or with ROLLBACK TO SAVEPOINT. REPEATABLE
  READ locking a row a later commit changed fails with 40001. MySQL's
  `LOCK IN SHARE MODE` is FOR SHARE. PostgreSQL's errors for GROUP BY,
  DISTINCT, windows, set operations, outer joins' nullable sides and
  unknown OF names are the same. Point lookups lock too.
- `WITH ... INSERT | UPDATE | DELETE | MERGE`: a data change after common
  table expressions.
- Advisory locks: `pg_advisory_lock`, `pg_try_advisory_lock`,
  `pg_advisory_unlock` and their `_shared` forms, `pg_advisory_unlock_all`,
  `pg_advisory_xact_lock`, `pg_try_advisory_xact_lock`. Keys are a bigint
  or two integers. Locks stack per session; a wait for another session's
  lock is detected in deadlock cycles. Session-level locks outlive
  ROLLBACK; transaction-level ones go at its end or with ROLLBACK TO
  SAVEPOINT. A statement that waits takes back the locks it took or let go
  before the wait, as it runs again from the start. `pg_locks` lists them.
  `hashtext` gives PostgreSQL's exact values, for
  `pg_advisory_lock(hashtext('name'))`.
- Operations in the server:
  - `pg_stat_activity` with PostgreSQL's columns (state, wait events,
    client address, backend, transaction and query start, query).
  - Query cancellation: libpq's CancelRequest (psql's Ctrl-C, drivers'
    `cancel()`) stops a running statement (checked every 16384 steps) or
    a lock wait with 57014. Cancel keys come from `/dev/urandom`.
  - `pg_cancel_backend` and `pg_terminate_backend`, with PostgreSQL's
    permission rules (42501).
  - `log_min_duration_statement` and `log_statement` (none, ddl, mod,
    all), logged in PostgreSQL's default line format.
  - `pg_backend_pid()` is the connection's pid.
- Named time zones from the IANA tz database (`src/zones.c`):
  - `SET TIME ZONE 'Europe/Rome'`, `SET timezone TO`,
    `set_config('TimeZone', ...)`, `RESET timezone`, literals ending in a
    zone's name, and `AT TIME ZONE` all accept names.
  - TZif files (v1 to v4) come from `$TZDIR`, a build's `DSADB_TZDIR`
    (the flake passes tzdata's), `/usr/share/zoneinfo` or
    `/etc/zoneinfo`. Their POSIX footer rule covers the years past the
    last transition. Names match without regard to case; POSIX TZ
    strings work; names leaving the directory are refused.
  - In a DST gap or overlap a local time takes PostgreSQL's choice.
  - The server reports `TimeZone` to drivers at login and after each
    change (pgjdbc's startup `TimeZone` now takes effect).
  - `at_time_zone = postgresql` gives `AT TIME ZONE` PostgreSQL's meaning
    (timestamptz to z's local timestamp, timestamp to the instant);
    `standard` stays SQL's. AT TIME ZONE now chains left to right.
- Time literals may omit seconds (`'12:00'`). SET takes negative numbers.
- Fixes:
  - After `UPDATE ... RETURNING` whose WHERE probed a subquery, fetching
    ran the subquery a second time (a `FOR UPDATE SKIP LOCKED` subquery
    locked one row more than it returned).
  - `pg_try_advisory_xact_lock` outside a transaction block no longer
    leaves a session-level lock.
- Tests:
  - `tests/row_locks.py`: fixed cases, then random rounds against a model
    of who holds what.
  - `tests/advisory_locks.py`: fixed cases, then random rounds whose
    `pg_locks` must equal the model's holds after every step.
  - `tests/named_zones.py`: 32 zones against Python's zoneinfo over
    instants from 1970 to 2150 and local times around every transition
    of four years, in both AT TIME ZONE modes.
  - Server tests: counters under row and advisory locks, SKIP LOCKED
    workers, an advisory deadlock, `pg_stat_activity`, cancels (libpq's,
    a wrong key, a lock wait, `pg_cancel_backend`), terminations,
    permissions and both logs.
  - A row-lock fault mode in `test_db.c`.

# 1.12.0 — SERIALIZABLE beside other sessions (serializable snapshot isolation), bitmap OR scans

- SERIALIZABLE no longer keeps the database: it reads the snapshot
  REPEATABLE READ reads, and its reads and writes are watched for
  read-write antidependencies (`src/ssi.c`, serializable snapshot
  isolation as in PostgreSQL). Reads hold keys (a primary-key, unique-key
  or index lookup, also of a missing key; each key of an IN list over the
  primary key; each row a primary-key join probed) or whole tables (any
  other read); writes hold each row's keys before and after under the
  primary key, unique keys and indexes; past `max_pred_locks_per_relation`
  (256) keys of one table, the table. COMMIT fails a pivot (an edge in,
  and an edge out to a transaction that committed first) with 40001; a
  read that would make a committed transaction a pivot dooms the reader.
  Write skew fails one of its two transactions. Holds of committed
  transactions stay while transactions that ran beside them do; rolled
  back ones' go at once. Only serializable transactions take part;
  autocommit statements do under `default_transaction_isolation =
  serializable`.
- Settings: `serializable_isolation` (`ssi`, or `exclusive`: 1.11's way,
  the transaction keeps the database), `max_pred_locks_per_relation`,
  `predicate_lock_map` (any of DSA's seven maps), and
  `default_transaction_isolation`, now a setting: `SET SESSION
  CHARACTERISTICS AS TRANSACTION ISOLATION LEVEL` sets it, BEGIN without
  a level uses it. `SET TRANSACTION ISOLATION LEVEL` outside a
  transaction sets the next one's level; inside, it must come before the
  first statement that reads or writes a table (25001); AND CHAIN keeps
  the level. `SHOW TRANSACTION ISOLATION LEVEL` and `transaction_isolation`
  report the level in force (read committed by default; 1.11 answered
  serializable whatever ran). Settings now include an enumerated kind
  (pg_settings' vartype `enum`).
- Transaction modes may be separated by spaces, as PostgreSQL allows
  (`BEGIN ISOLATION LEVEL SERIALIZABLE READ ONLY`).
- The server SETs the settings a connection names at startup: libpq's
  `options` (`-c name=value`, `--name=value`; an error ends the
  connection) and other startup parameters (as asyncpg's
  `server_settings` send them; an error is passed over).
- Bitmap OR scans: a WHERE, or a conjunct of it, that is a disjunction of
  terms indexes answer (`=`, `IN`, `<`, `<=`, `>`, `>=`, `BETWEEN` on the
  first FROM item's columns, up to 64 terms) reads each term's rows from
  its index (the INTEGER primary key's keymap or key order, a one-column
  UNIQUE map, an index's chains or ordered view) into a DSA roaring
  bitmap, and the union in slot order, the WHERE checked again; EXPLAIN
  says BITMAP OR USING .... A term an index cannot answer for its values,
  or a union past half the rows, keeps the scan. `a = 5 OR b = 7` on a
  million rows: 29.9 ms to 0.004 ms (SQLite 0.005).
- Tests: `tests/serializable.py` (the anomalies, precision, escalation,
  autocommit statements, the exclusive way, then random rounds whose
  committed transactions' dependency graph must have no cycle),
  `tests/bitmaps.py`, a serializable scenario in `test_db.c`'s allocation
  failures, and server tests of write skew, threads keeping an invariant
  under retries, and startup options.

# 1.11.0 — REPEATABLE READ beside other sessions (snapshot isolation)

- REPEATABLE READ no longer keeps the database: it reads a snapshot (the
  commits when it began) beside the other sessions. While snapshots are
  open, commits keep their journals with their undo in a history; the
  commits after a running transaction's snapshot leave the tables while it
  runs and come back when it yields. First updater wins (40001 for a row
  a later commit wrote); COMMIT rebases its changes onto the latest rows
  or fails with 40001 and rolls back; writes to tables foreign keys
  involve after such commits fail with 40001; a commit history cannot
  take out, or history past a million rows, ends the open snapshots.
  SERIALIZABLE still keeps the database.
- `tests/snapshots.py` (fixed cases, then random rounds checking
  repeatable, consistent reads), a server test through psycopg, and a
  snapshot scenario in `test_db.c`'s allocation failures.
- The join order also moves the inner and comma joins before LEFT JOINs,
  which keep their place after them (`tests/optimizer.py` adds LEFT JOINs,
  and conditions on them, to its random queries).
- `pg_is_in_recovery()` (false), as pg_dump asks.

# 1.10.0 — Statistics and the cost-based join order, TLS, faster DISTINCT

- `ANALYZE [table, ...]` keeps PostgreSQL's statistics per column from a
  sample (300 x `default_statistics_target` rows, a reservoir past that):
  NULL fraction, average width, distinct values (exact, or Duj1), the
  most common values and frequencies, an equi-depth histogram, and the
  correlation with the rows' order; `pg_stats` shows them. The planner
  analyzes a table of 1,000 rows or more itself when it has none, when a
  tenth of it changed since (and 50 rows), or when its columns changed.
- The join order: a SELECT of 2 to `join_collapse_limit` (8) base tables
  joined by inner and comma joins takes the order that costs least, by a
  dynamic program over the subsets of tables (up to 12; greedy past
  that) and a cost model of the executor's left-deep joins (key probes,
  hash tables built once, scans for each row), when that costs under half
  the written order and at least 10,000 row operations. ON conditions go
  to the first join where their tables are; SELECT * keeps the written
  column order; EXPLAIN says JOIN ORDER BY COST (...). A cross join
  written first: 339 ms to 0.4 ms; a filter on the last of three tables
  with indexes: 173 ms to 41 ms. `tests/optimizer.py`: statistics against
  known data, then random queries of three to six tables, answers equal
  with and without reordering.
- TLS in the server: `--tls-cert`, `--tls-key` (PEM; TLS 1.2 or later,
  OpenSSL, `make TLS=1`, on where pkg-config finds it and in the flake),
  `--require-tls` (TCP in the clear refused, 28000; the Unix socket
  exempt). Non-blocking reads, writes and handshakes in the server's loop.
- Each server connection's temporary tables are its own (`pg_temp_<n>`,
  searched first, `pg_temp.name`), and go with it; before, connections
  shared one namespace and the tables stayed.
- COUNT(DISTINCT) of integers or DOUBLEs: 64-bit keys, radix-sorted and
  counted at the group's end (a million distinct BIGINTs: 1,040 ms to
  80 ms); sorts radix-sort BIGINT, DECIMAL of scale 0 and DOUBLE keys
  (SELECT DISTINCT of them: 1,290 ms to 331 ms); a BIGINT hashes from its
  digit pairs.
- pgbench against PostgreSQL 16 (both freshly initialized), 1 / 4 / 16
  clients: TPC-B 2,772 / 5,585 / 4,089 against 1,952 / 3,512 / 2,398;
  select-only 27,290 / 92,123 / 139,401 against 17,941 / 97,146 / 79,311.

# 1.9.0 — Choose your scheduler, approx_count_distinct, lock_timeout

- `concurrency_control`, per session: `pessimistic` (the default, as
  before: a parked transaction locks the rows it wrote and holds their
  keys, others wait), `optimistic` (no locks or holds: the first to
  commit a row wins, its commit dooms the parked transactions that wrote
  it, 40001; a transaction coming back checks that its rows are the
  versions it replaced and locked by no one), `adaptive(hot, window)`
  (locks the rows that met `hot` conflicts within `window` × 256
  commits, their heat a count-min sketch from DSA halved every window;
  optimistic on the others: Wang and Kimura's MOCC). Locks are honoured
  whatever the scheduler, so sessions can mix them.
- `deadlock_policy`, per session: `detect` (as before: a wait that closes
  a cycle fails with 40P01), `no_wait` (55P03 at once), `wait_die` and
  `wound_wait` (by the transactions' ages: a younger one fails, 40P01, or
  an older one dooms the younger holder, 40001, and goes on).
  `db_transaction_stamp`, `db_session_wound`, `db_deadlock_policy`.
- `lock_timeout` (PostgreSQL's setting): a statement that waits in the
  server for a locked row longer fails with 55P03 ("canceling statement
  due to lock timeout"); the server's poll wakes for the deadline.
- `approx_count_distinct(x)`: a HyperLogLog sketch from DSA per group,
  2^`hll_precision` registers (4 to 16, 12 by default: 4 KiB, 1.6%
  error) kept in the group's state beside the slot; NULLs, DISTINCT,
  FILTER, GROUP BY, ROLLUP and HAVING as for COUNT. Its estimates over
  random sets stay within five standard errors of COUNT(DISTINCT), their
  mean error near zero (tests/structures.py). A million distinct BIGINTs:
  67 ms against COUNT(DISTINCT)'s 1,049 ms.
- pgbench against PostgreSQL 16, 1 / 4 / 16 clients: TPC-B 3,112 / 5,821
  / 4,624 against 2,352 / 3,868 / 2,707; select-only 28,369 / 90,266 /
  133,758 against 19,394 / 109,954 / 79,101 (four clients still
  PostgreSQL's: one thread serves every connection). Under adaptive TPC-B
  ran 3,238 / 5,603 / 4,707, under optimistic 3,158 / 3,006 / 1,418.
- The pessimistic check of a statement's rows against the key holds of
  parked transactions looks the keys up by hash when both are many: four
  sessions inserting 50 rows a statement beside 200 parked rows each,
  1,860 statements a second before, 8,639 now (optimistic 13,491).
- dsadb_structures lists the schedulers and deadlock policies; SHOW,
  `pg_settings` (category Lock Management) and `--set` take them.
- `tests/shapes.py` skips without psycopg, as `tests/server.py` does: the
  Nix build's checks (no psycopg there) failed on it since 1.6.0.
- `tests/schedulers.py`: fixed cases of each scheduler, then random
  sessions with random schedulers moving amounts and counting commits:
  the committed sum stays zero, no increment is lost, reopening gives the
  same rows; `tests/server.py`: each deadlock policy, and concurrent
  transfers under four scheduler and policy pairs; `test_db.c`: parks,
  commits and returns under allocation failures. The concurrency tests
  read text values by their length.

# 1.8.0 — Choose your structures

- Every hash map the engine builds is one of DSA's seven, with its own
  parameters, chosen by a spec (`kind(name=value, ...)`): `swiss`,
  `robin_hood`, `cuckoo(ways, slots, stash)`, `open(probe, discipline)`,
  `coalesced(insertion, address)`, `linear(split, bucket, load)`,
  `extendible(bucket)`. Settings `join_map`, `group_map` and
  `distinct_map` (hash joins; GROUP BY; DISTINCT, set operations and
  DISTINCT aggregates) take any; `unique_map` (UNIQUE keys and primary
  keys made from now on) and `index_map` take the three whose reserved
  room is a promise (`swiss`, `robin_hood`, `open`). A cuckoo or
  extendible map that meets more keys with one full hash than it can hold
  moves its entries to a Swiss table and goes on.
- An index's ordered view, which ranges, IN lists, LIKE prefixes, ORDER
  BY and MIN/MAX read, is a sorted array or one of DSA's trees with
  subtree counts: `ab(a, b)`, `weight_balanced(delta, gamma)`,
  `randomized`, `treap`, `avl`, `chromatic(deferred, routers)`, or `none`.
  Readers take the writes noted since the last read into a tree in
  O(log n) each, where the array merged them in a pass over the whole
  view. Setting `index_order`; the default `auto` keeps the array while
  reads dominate and turns it into an `ab(a=16,b=64)` tree once writes
  keep coming between reads of a view of 4,096 pairs or more: an insert
  followed by an `ORDER BY ... LIMIT 10` on 50,000 rows ran 148,674 times
  a second, against 1,331 with the array.
- `CREATE INDEX ... [USING method] (...) WITH (map = '...', order =
  '...')`, the specs quoted or not; `USING hash` keeps no ordered view;
  `ALTER INDEX name SET (...)`, `RESET (...)`, `RENAME TO` (an index
  rebuilt in the transaction; expression indexes keep their definition),
  and `SET TABLESPACE` and `ALTER COLUMN ... SET STATISTICS` read and
  ignored. The store, the log and dumps keep each index's method and
  structures (a database whose indexes all have the defaults still opens
  in 1.7); `pg_indexes`, `pg_get_indexdef`, psql's `\d` and
  `pg_class.relam` show them; `pg_am` has `hnsw` and `ivfflat`.
  `pg_indexes` gives an expression index's expression, not its hidden
  column.
- `dsadb_indexes` (each index's kind, method, map and its entries,
  ordered view, the structure holding it now, its pairs, pending notes
  and height) and `dsadb_structures` (every kind, its parameters, the
  settings that take it).
- `SET`, `SHOW`, `current_setting`, `set_config`, `--set` and
  `pg_settings` (`vartype` string) take and give the specs; a build
  changes a default with `-DDSADB_DEFAULT_<NAME>='"spec"'`. `pg_settings`
  gives each setting its category.
- INTEGER keys hash apart from their negations' neighbours: -1 hashed as
  0 and -2 as 1, so every map probed twice as far on signed keys; NULL no
  longer hashes as 0.
- `bench/structures.py`: each structure on the same data (churn, ranges,
  equality, GROUP BY, joins, DISTINCT, UNIQUE inserts).
- pgbench against PostgreSQL 16: TPC-B 2,901 / 5,262 / 3,564 with 1 / 4 /
  16 clients (PostgreSQL 2,147 / 3,350 / 2,515), prepared 2,970 / 5,242 /
  3,972 (2,632 / 4,147 / 3,136), simple update 3,529 / 7,331 / 9,579
  (2,949 / 7,823 / 7,772), select-only 27,619 / 85,499 / 122,358 (17,463
  / 92,139 / 71,968); the embedded benchmark against SQLite: 44
  comparisons, none lost.
- `tests/structures.py`: random workloads over random specs against a
  twin with the defaults, transactions and savepoints, ALTER INDEX,
  `auto`'s conversion, the specs' text, reopening, snapshots and dumps;
  `test_db.c`: every structure under allocation failures, the conversion
  included.

# 1.7.0 — Passwords, psql's \d, and pg_stat_statements

- The server asks for passwords: `--auth scram-sha-256` (PostgreSQL's
  default since 14: RFC 5802 and 7677, channel binding off), `password`
  (in the clear), `md5` (SCRAM, as PostgreSQL's does with SCRAM
  verifiers), `trust` (the default); `--auth-local` for the Unix socket.
  A connection that authenticates is its role: privileges apply, `SET
  SESSION AUTHORIZATION` to another user needs the owner's login (42501),
  `RESET SESSION AUTHORIZATION` returns to the login. Failures are alike
  (28P01) for a wrong password, no password, an expired one or no such
  role (made-up keys and a name-derived salt, as PostgreSQL's); NOLOGIN
  roles are refused (28000); connections that do not authenticate within
  a minute close. A warning when trust listens beyond the loopback.
- Roles keep their logins in a hidden table ".logins": `PASSWORD 'x'`,
  `PASSWORD NULL`, `LOGIN`, `NOLOGIN`, `VALID UNTIL`, MySQL's
  `IDENTIFIED BY`, on CREATE and ALTER ROLE or USER (`CURRENT_USER`,
  `SESSION_USER`, `CURRENT_ROLE` too) and on the owner `dsadb`. Only the
  owner sets them, but for a role's own password. The password is kept as
  PostgreSQL's SCRAM-SHA-256 verifier (4,096 iterations, SASLprep for
  non-ASCII passwords); a verifier or md5 hash given as the password is
  kept as it is, so pg_authid's verifiers log in unchanged. Dumps write
  `ALTER ROLE ... WITH LOGIN PASSWORD 'SCRAM-SHA-256$...'`.
- `db_session_login`, `db_login_start`, `db_login_scram`,
  `db_login_password`, `db_login_free`: the same checks for other servers.
- `RESET ROLE` and `RESET SESSION AUTHORIZATION`.
- pg_catalog for psql's `\d` family and drivers' introspection:
  `pg_class`, `pg_attribute`, `pg_type`, `pg_index`, `pg_constraint`,
  `pg_attrdef`, `pg_am`, `pg_roles`, `pg_authid`, `pg_user`, `pg_shadow`,
  `pg_auth_members`, `pg_description`, `pg_proc`, `pg_collation`,
  `pg_sequence`, `pg_tablespace`, `pg_language`, `pg_enum`, `pg_indexes`,
  `pg_matviews`, `pg_sequences`, and empty `pg_inherits`, `pg_policy`,
  `pg_trigger`, `pg_statistic_ext`, `pg_publication*`, `pg_depend`,
  `pg_rewrite`, `pg_extension`; `pg_database` and `pg_namespace` with
  PostgreSQL 16's columns. Functions: `format_type`, `pg_get_expr`,
  `pg_get_indexdef`, `pg_get_constraintdef`, `pg_get_viewdef`,
  `pg_get_function_result`, `pg_get_function_arguments`,
  `pg_encoding_to_char`, `obj_description`, `col_description`,
  `pg_get_userbyid`, `pg_table_is_visible`, `pg_*_is_visible`,
  `pg_table_size`, `pg_relation_size`, `pg_total_relation_size`,
  `pg_indexes_size`, `pg_size_pretty`, `pg_get_serial_sequence`,
  `quote_ident`, `current_schemas`, `has_*_privilege`. Casts to
  `regclass`, `regtype`, `regnamespace`, `regrole`, `regproc`, `oid`,
  `name` and `pg_catalog.`-qualified types; `OPERATOR(schema.op)`; bare
  `pg_*` names; `pg_catalog.f(...)` in FROM; a function in FROM as a row
  (`WITH ORDINALITY`); a one-column function's alias as its value; an
  untyped `'{...}'` compared with an array.
- `pg_stat_statements` and `pg_stat_statements_reset()`: executions, rows
  and times (min, max, mean, standard deviation, total) per statement
  text an application prepares, the server's simple queries by shape;
  failures and the engine's own statements are not counted. Setting
  `track_statements`: off embedded, on in `dsadb --serve`.
- pgbench against PostgreSQL 16 (pg_stat_statements on): TPC-B 2,715 /
  4,962 / 3,763 with 1 / 4 / 16 clients (PostgreSQL 2,120 / 3,042 /
  2,260), simple update 3,374 / 7,290 / 10,277 (2,769 / 6,631 / 7,087),
  select-only 26,455 / 81,553 / 105,586 (16,864 / 88,799 / 69,302).
- `pg_table_is_visible` of an oid that names nothing is NULL, as
  PostgreSQL's.
- `tests/logins.py`: a SCRAM client written from the RFCs against the
  library, random roles, passwords (SASLprep cases), verifiers, md5
  hashes, VALID UNTIL, rollbacks, malformed messages, reopening and dumps;
  `tests/server.py`: SCRAM and password logins through libpq and psycopg,
  privileges of logged-in roles, the catalog through queries and psql's
  `\d` commands, pg_stat_statements.

# 1.6.0 — Simple queries at prepared speed; stores that compact themselves

- The server prepares a simple query once per shape: integer and string
  literals where a parameter means the same (compared, assigned by SET or
  VALUES, listed by IN, LIMIT and OFFSET, integers in arithmetic) become
  parameters of a statement each connection keeps (64, least recently
  used out), bound from the literals of every query of that shape.
  Literals a parameter would change stay in the text, and a statement the
  shape cannot run runs from its text. `--no-shapes` turns it off.
  pgbench's select-only: 24,303 / 87,490 / 121,213 transactions per
  second with 1 / 4 / 16 clients (21,471 / 58,897 / 75,854 without).
- `compact_ratio` (default 2; 0 turns it off): a live database whose log
  holds more than that many changes per live row, plus 65,536, rewrites
  its store as VACUUM does, after the commit that crosses the line; the
  server waits for a moment with no transaction open (new ones held back
  for at most two seconds, then later). `db_compaction_due`, `db_compact`.
- A server's `--set` values reach every connection: a new session starts
  from the settings of the session that created it.
- The server's start message names what it serves (`--no-tcp` printed an
  empty address).
- pgbench against PostgreSQL 16, scale 1, durable, a pgbench thread per
  client: TPC-B 2,491 / 4,393 / 3,380 (PostgreSQL 1,963 / 2,965 /
  2,163), prepared 2,695 / 4,659 / 3,119 (2,503 / 3,835 / 2,772), simple
  update 3,238 / 6,697 / 7,871 (2,790 / 6,867 / 7,335), select-only
  24,303 / 87,490 / 121,213 (17,104 / 89,320 / 70,816); with two pgbench
  threads DSA DB leads every cell.
- `tests/shapes.py`: random queries and changes with literals of every
  type and place against two servers, one with `--no-shapes`, comparing
  results, row counts and errors; `tests/settings.py`: automatic
  compaction and `compact_ratio = 0`; `tests/server.py`: `--set` in every
  connection, a store rewritten under two writers, and its rows after a
  restart.

# 1.5.0 — Transactions side by side

- Sessions run their transactions side by side, READ COMMITTED: while
  another session runs, an open transaction parks (its row changes leave
  the tables, its inserted rows' slots stay as holes with their ids) and
  returns, in order, when its session runs again.
- What a parked transaction wrote stays its own: a statement that updates
  or deletes one of its rows, or adds a key one of its rows holds, is
  undone and fails with DB_BUSY (55P03); `db_lock_holder` names the
  session to wait for. `db_session_pinned`, `db_session_in_transaction`.
- REPEATABLE READ and SERIALIZABLE (now told apart from READ COMMITTED),
  schema changes, `LOCK TABLE`, tables with foreign keys or WITHOUT
  OVERLAPS keys, more than 1,024 rows, open cursors and assertions keep
  the database for their transaction; while transactions are parked,
  schema changes wait for them. A transaction whose changes cannot come
  back is doomed (40001).
- The live store's commits of overlapping transactions log the slots
  another still holds as holes, filled by its commit; replay gives the
  same slot order. A rolled back insert followed by others' rows leaves
  holes instead of reusing ids.
- The server: blocks run side by side; a statement that waits leaves its
  message unread until the holder's block ends (a simple query resumes at
  the statement that waited); deadlocks fail with 40P01; NOTIFY in any
  block waits for its COMMIT; the idle-in-transaction timeout covers
  every open block. A query of one statement skips the SQL splitter.
- pgbench against PostgreSQL 16, scale 1, durable: TPC-B 2,464 / 4,338 /
  3,027 transactions per second with 1 / 4 / 16 clients (PostgreSQL
  2,119 / 3,338 / 2,483; 1.4.1's server 2,490 / 2,658 / 2,670); with
  four clients and no hot row PostgreSQL's processes use both cores and
  lead (simple update 6,477 against 7,111, select-only 60,497 against
  93,928).
- Undoing rows of the user's tables no longer invalidates the privilege
  cache and stored-text statements (only grants' and schema changes'
  undo does).
- `tests/concurrency.py`: three sessions' random statements against a
  model of READ COMMITTED with row locks and key holds, savepoints,
  upserts, deadlocks, and reopening; `tests/server.py`: blocks side by
  side, deadlocks, resumed queries, concurrent transfers and a restart.

# 1.4.1 — A test that waited for a slow machine

- The killed-process check of `tests/settings.py` killed its child after
  0.2 to 0.8 seconds and required more than ten acknowledged commits by
  then; in a loaded build sandbox, on a disk whose syncs take
  milliseconds, the child had not made them, and `nix build` (and `nix
  run .#benchmark-*`, which build the package) failed in its check phase.
  The child is now killed after a random number of acknowledged commits
  (12 to 80), at a random point of those that follow. No change to the
  library.

# 1.4.0 — Column mirrors, and a benchmark of random keys

- Column mirrors: aggregate queries over one table (`COUNT`, `SUM`,
  `MIN`, `MAX`, `AVG` of INTEGER columns, a WHERE of comparisons joined
  by AND, `GROUP BY` one column or a column modulo a constant) read
  arrays of the columns, built on the first such query and kept until a
  write; the same results and group order as the row path. At 1,000,000
  rows a SUM took 0.79 ms against 18.5 on rows, a GROUP BY of 100 groups
  8.4 against 47.9; at 10,000 rows, 9.5 µs against 29 and 38 against
  272.
- `SET columnar_scans = on | off` (default on;
  `-DDSADB_DEFAULT_COLUMNAR_SCANS`). Writes between every two aggregate
  queries send a table back to rows until queries meet with no write
  between them; mirrors are freed when an allocation would pass the
  memory limit, and the progress handler and `statement_timeout`
  interrupt their passes.
- `ROLLBACK` and `ROLLBACK TO SAVEPOINT` run at the memory limit (a
  256 KB reserve past it while they are read and run).
- Memory checks no longer wrap when use stands above the limit.
- The complete benchmark draws its keys at random: every read operation
  binds fresh parameters, writes insert and update random ids, the
  native harness looks up random keys. 264 comparisons against SQLite,
  PostgreSQL and MariaDB, all faster, every result agreeing; geometric
  means against SQLite 4.9x for reads, 1.75x for writes, 2.25x for
  durable commits (61 µs for one row, against 107). The randomized run
  found a mirror read from a derived table its query fills again (a
  window function's subquery): mirrors are now kept for tables of the
  catalog only.

# 1.3.0 — What PostgreSQL's drivers and tools ask for

- PostgreSQL's regular expression operators: `~`, `~*`, `!~`, `!~*`.
- `pg_catalog` views, read-only: `pg_settings` (the engine's settings,
  their defaults and whether the session changed them), `pg_cursors`,
  `pg_database`, `pg_namespace`, `pg_tables`, `pg_views`,
  `pg_stat_user_tables` and `pg_stat_all_tables`.
- Per-table statistics: reads by scan and by index, rows read by scans,
  committed inserts, updates and deletes (rolled back ones not counted),
  live and dead rows.
- `SHOW` and `current_setting` of PostgreSQL's reports (`server_version_num`,
  `TimeZone` with the session's zone, `SHOW TIME ZONE`, `DateStyle`,
  `standard_conforming_strings`, `transaction_isolation`, ...);
  `current_database()`, `current_catalog`, `pg_backend_pid()`,
  `pg_table_is_visible()`, `pg_get_userbyid()`.
- `statement_timeout` (milliseconds of processor time; 57014 when a
  statement exceeds it). Interrupt checks run for it without a progress
  handler.
- The server: `LISTEN`, `UNLISTEN`, `NOTIFY` with transactional delivery
  (NotificationResponse at COMMIT, none after ROLLBACK); server-side
  cursors as psycopg's named cursors use them (`DECLARE` opens the cursor,
  a cursor is described as a portal, `$n` parameters in its query, text
  or binary); new connections start while another holds the database.
- Benchmark against SQLite (key, scan, write and durable sections, 27
  comparisons, all faster): one-row autocommit insert 0.58 µs (SQLite
  1.56), 100-row transaction 43 µs (52), durable one-row commit 61 µs
  (110). A check of the timeout's clock on every statement, a system
  call, was caught by it before the release and is made only while a
  timeout is set.

# 1.2.0 — A server, settings, group commit, small commits that share pages

- `dsadb --serve`: PostgreSQL's frontend/backend protocol over TCP and a
  Unix socket, so psql, libpq, psycopg, pgbench, JDBC and other drivers
  connect. Simple and extended queries (Parse, Bind, Describe, Execute,
  Sync, Close, Flush, pipelines), `$n` parameters and results in text or
  binary for every type, command tags with row counts, errors with their
  SQLSTATE, failed transaction blocks (until ROLLBACK; COMMIT of one rolls
  it back), multi-statement queries as one transaction, `COPY ... FROM
  STDIN` and `TO STDOUT`. One thread; a session per connection; a
  transaction block or a suspended result holds the database while the
  other connections wait (`--idle-transaction-timeout`); commits of a
  round share one sync (group commit). Against PostgreSQL 16 with pgbench
  on a 2-core VM: select-only 20,818/47,599/73,803 transactions per second
  at 1/4/16 clients (PostgreSQL 11,749/46,763/49,786), durable one-row
  updates 6,062/13,341/17,136 (4,721/11,876/16,214), TPC-B 1,857/2,176/
  2,152 (1,569/3,105/1,688): TPC-B at four clients is the one loss.
- Sessions: `db_session_new`, `db_session_use`, `db_session_free` keep a
  connection's SETs, time zone, schema, user and role, PREPAREd statements
  and cursors.
- Settings: `SET`, `SET LOCAL`, `RESET name | ALL`, `SHOW name | ALL`,
  `current_setting(name [, missing_ok])`, `set_config(name, value,
  is_local)` (it now changes engine settings), `db_set_setting`,
  `db_get_setting`, the CLI's `--set name=value`, compile-time defaults
  (`-DDSADB_DEFAULT_<NAME>`). A rollback undoes a SET made in its
  transaction. `synchronous_commit` (off: a commit returns once its log is
  written, synced at the next checkpoint, synchronous commit or close or
  once the last sync is `wal_writer_delay` milliseconds old),
  `wal_writer_delay` and `checkpoint_pages` (the engine now runs the
  checkpoints after its commits, syncing a lazily written log first).
  One-row commits through the Python module: 15 µs at the median with
  synchronous_commit off, 53 to 64 µs on.
- `db_sync` makes every commit durable; `db_set_group_commit` leaves the
  syncs of commits owed to one `db_sync` (`db_sync_owed`).
- Small commits share pages: a commit continues the live store's last
  page while it has room (live page format 2). 3,000 one-row commits take
  86 KB instead of 10.5 MB, a checkpoint copies the few shared pages home
  (the longest commit, the checkpoint's, from 12.8 ms to under 4 ms) and
  the mean lazy commit fell from 45 to 20 µs. 1.1 directories open and
  take the new commits; 1.1 cannot open a directory 1.2 has written.
- Page checksums eight bytes a step (slicing-by-8 CRC-32, identical
  values): 2 µs a 4 KB page against 10.
- Parameters typed by their use: `db_parameter_type` reports the type a
  parameter's column, comparison, arithmetic, IN list, BETWEEN or LIMIT
  asks for, and `db_bind_untyped` reads text as that type the way a quoted
  string there would be (PostgreSQL's unknown parameters). `db_describe`
  types a statement's results under its bound values without running it.
  `db_command_tag` names a statement's PostgreSQL command tag.
- `TRUNCATE [TABLE] [ONLY] a, b, ...` (pgbench's), and `TRUNCATE ...
  RESTRICT | CASCADE` accepted.
- `db_close` reports DB_IO_UNCERTAIN when lazily written commits failed to
  sync at close; the Python module no longer reads a closed handle then.
- Benchmark (`bench/complete.py --rows 10000`): faster in all 264
  comparisons; geometric means against SQLite 4.3x reads, 1.9x writes,
  7.0x native, against PostgreSQL 14.1x and 192x, against MariaDB 22.9x
  and 128x. Durable commits (that section alone): one row 48 µs (SQLite
  WAL 101, PostgreSQL 148, MariaDB 128), 100 rows 116 µs (179, 4,710,
  715).

# 1.1.0 — More queries through indexes, inverted text indexes

- Text searches through indexes. An index on `to_tsvector(...)` (or
  `setweight`/`strip` of one), on a generated column of tsvectors or on a
  TSVECTOR column (`CREATE INDEX ... USING GIN (...)`) answers `vector @@
  query` (`TEXT SEARCH USING INDEX`): the first search builds an inverted
  index over the rows' tsvectors with DSA's ds_inverted_index_t (its
  dictionary ordered, for prefixes), writes are folded in at the next
  search, and the query's lexemes name the candidate rows (AND
  intersects, OR unites, NOT complements). Queries of lexemes, prefixes,
  AND, OR and NOT are answered exactly from the index, `count(*)` without
  reading rows; phrases and weights are judged per candidate from a
  forward index of the rows' lexemes, positions and weights, built when
  first wanted. Built in INTEGER primary key order, `ORDER BY` the key
  `LIMIT n` stops at the first n matches while rows come in ascending
  keys. A search that cannot use the index, as under OR, reads an
  expression index's stored tsvector instead of splitting each document
  again (about 4× less per row). A TSVECTOR column holding a value that
  is no tsvector makes the index give up until the next write, as @@
  splits such a value as a document.
- `col IN (values)` reads each value's rows through an index's ordered
  view (`IN-LIST RANGE USING INDEX`); before, it read the table.
- `col LIKE pattern [ESCAPE e]` reads the rows whose text begins with the
  pattern's literal prefix (`PREFIX RANGE USING INDEX`), the pattern a
  value, a parameter or computed (`? || '%'`); one that opens with `%` or
  `_` reads the table as before.
- MIN and MAX of an indexed column or expression, alone in an aggregate
  over the table or over a range of the same column, come from the ends
  of the ordered view (`MIN/MAX FROM INDEX`): `max(k)` over 100,000 rows
  in 0.5 µs instead of a scan.
- Range bounds, IN values and LIKE patterns may be computed, as
  `CAST(? AS DATE)`, `? + 1` or `lower(?)`: worked out once per execution,
  unless they change from row to row (random(), uuid(), user functions),
  when the WHERE reads every row as before. Parameters for DATE and
  TIMESTAMP columns, which take a CAST, now reach their indexes.
- EXPLAIN names the new paths; integrity_check verifies the inverted and
  forward indexes against the rows.
- Benchmark: a text search section (8 cases over 10,000 documents of
  Zipf-distributed words: a rare and a common word, AND, OR, NOT, a
  phrase, a prefix and the first matching ids), each engine with its own
  index: DSADB's and PostgreSQL's GIN on `to_tsvector('simple', body)`,
  SQLite's FTS5 and MariaDB's FULLTEXT. The engines return the same rows.
- tests/text_indexes.py (new): searches through four kinds of text index
  against an unindexed copy under random writes, transactions, VACUUM and
  snapshot reloads; tests/ordered_indexes.py covers IN lists, LIKE
  prefixes, MIN/MAX and computed bounds.
- Benchmark (10,000 rows, quiet machine): 264 of 264 median-latency
  comparisons won, the 8 text searches included (1.15× to 2.65× SQLite's
  FTS5, 4.8× to 709× PostgreSQL's GIN); durable commits 64.6 µs for one
  row against SQLite WAL's 146.1 (2.26×), 180.5 µs for a hundred against
  314.7.

# 1.0.0

- The relational core this project set out to build is complete: tables,
  views and materialized views, constraints of every kind, sequences and
  identities, domains, enumerated types, arrays and multisets, system
  versioning and application-time periods, triggers, SQL/PSM functions
  and procedures, cursors, roles, privileges and row-level security,
  schemas and modules, window functions, grouping sets, recursive queries,
  MERGE, MATCH_RECOGNIZE, delta tables, partitions, foreign tables,
  secondary indexes for equality, ranges and ORDER BY, indexes on
  expressions, text search and spatial functions, with PostgreSQL's and
  MySQL's dialects and dumps. JSON, SQL/PGQ graphs, XML, embedded SQL,
  OLB, JRT, DATALINK, MDA and replication are left out by design.
- `db_version()` returns the library's version at run time, to compare
  with the `DB_VERSION` a program was built with (db_vector_t changed in
  0.99.17).
- README: opens with what the library is, a quick start in the shell and
  in Python, and the current performance figures.
- Hardening for this release: 40 rounds of tests/ordered_indexes.py (6,254
  checks), 60 of tests/expression_indexes.py (14,552), four more seeds of
  the SQLite differential test (3,376 comparisons each), ordered views
  under memory budgets from 0.5 to 8 MB (no wrong answer; a query out of
  budget fails with "memory budget exceeded"), and the whole suite under
  AddressSanitizer and UndefinedBehaviorSanitizer.
- Benchmark (10,000 rows, quiet machine): 240 of 240 median-latency
  comparisons won; durable commits 84.0 µs for one row against SQLite
  WAL's 107.3 (1.28×), 155.1 µs for a hundred against 180.3. SQLite ran
  about 20% faster than in the previous runs on this machine, DSADB
  within 4%.

# 0.99.18 — PostgreSQL's text search parser

- Text is split for text search by a port of PostgreSQL 16's default
  parser (src/tsparser.c): its states, actions and 23 token types, with
  letters and spaces classified as glibc's C.UTF-8 locale classifies them
  and PostgreSQL's zero-width characters. to_tsvector, plainto_tsquery,
  phraseto_tsquery, the words of to_tsquery and ts_headline now split
  every text as PostgreSQL does: scientific notation (`1e5`, `1e5x` is
  `1e5` and `x`), URLs and paths with their trailing dots, `..`, tags with
  attributes, comments, `<script>` and `<style>` content, numeric
  entities, hosts with ports, other scripts and combining marks. Before,
  about one random string in six of letters, digits and punctuation split
  otherwise.
- websearch_to_tsquery reads its input as PostgreSQL does
  (gettoken_query_websearch, makepol): `! & | ( ) <` separate words and
  are skipped, a colon ends a word, OR is an operator only between
  operands and not inside a word, an operator left without an operand
  takes a stop word placeholder, NOT binds tighter than AND and AND than
  OR, and more than 32 pending operators are "tsquery is too complex"
  (54000).
- to_tsquery: a quote inside an unquoted word is part of the word (`e'+`
  is 'e', as in PostgreSQL), not a syntax error.
- Against PostgreSQL 16: 11,000 random strings give the same token
  streams, 8,000 the same to_tsvector (english and simple), 12,000 the
  same plainto_tsquery, phraseto_tsquery, websearch_to_tsquery and
  to_tsquery (or its error), and 4,000 cases the same ts_headline.
  tests/fts.py checks 1,000 strings' vectors and 700 strings' queries
  (tests/fts_parser_postgres16.txt) and 1,452 headlines, none left out
  now (tests/headline_postgres16.txt).
- to_tsvector of a 1.4 MB document takes 104 ms with simple and 133 ms
  with english; PostgreSQL 16 takes 139 and 157 ms on the same machine.
  The earlier tokenizer was faster (61 and 111 ms) but not exact.
- MATCH ... AGAINST keeps its own word splitting.
- Benchmark (10,000 rows, quiet machine): 240 of 240 median-latency
  comparisons won; durable commits 62.6 µs for one row against SQLite
  WAL's 169.5 (2.71×), 178.4 µs for a hundred against 288.2.

# 0.99.17 — Ranges and ORDER BY through indexes, ts_headline

- Secondary indexes answer ranges and ORDER BY ... LIMIT. The first
  statement that needs it builds an index's ordered view: a (value, row)
  pair per row of its first column, NULLs first, ties in table order.
  Later writes only note the rows they link (a slot number each, nothing
  copied), the next reader pairs them with their values and merges them
  in, and a pair whose row has since changed is skipped where it is
  read, so a write costs the same with or without views. VACUUM, a layout
  change, TRUNCATE or too many stale pairs rebuild the view when next
  wanted; `integrity_check` verifies it.
- WHERE bounds on an index's first column (`<`, `<=`, `>`, `>=`,
  `BETWEEN`, constants, parameters or outer references) read just the rows
  between them: `RANGE USING INDEX`. `=` on the first column of a longer
  index is a range too. When the bounds are the whole WHERE and compare
  as the column does, the rows need no other test and `count(*)` counts
  them. A range holding more than a third of the table scans it. UPDATE
  and DELETE use ranges as SELECT does.
- ORDER BY an index's first column under a LIMIT reads rows in that
  order and stops once no later row can enter the result: `ORDER USING
  INDEX ... | TOP-N IN INDEX ORDER`, also after a range on the same column
  (`RANGE IN ORDER`), with DESC, NULLS FIRST/LAST, OFFSET and further
  ORDER BY keys. A range on one index with an order on another, or on the
  primary key, picks the cheaper at execution from the range's size.
- Indexes on an expression serve ranges and ORDER BY on the expression
  (`WHERE lower(name) > 'm'`, `ORDER BY abs(v) LIMIT 5`).
- On 100,000 rows (Python module): `count(*) WHERE price BETWEEN x AND
  x + 0.1` takes 2.0 µs instead of 8.1 ms (SQLite 2.2 µs); `ORDER BY price
  LIMIT 10` 1.2 µs instead of 1.45 ms (SQLite 3.3 µs); `WHERE price > x
  ORDER BY price LIMIT 10` 3.9 µs (SQLite 4.3 µs); 50 rows of a range 12.9
  µs (SQLite 14.8 µs).
- `ts_headline([config,] document, query [, options])`, PostgreSQL's
  headlines: the best cover of the query stretched to MaxWords (35) and
  MinWords (15) words without ending on short words (ShortWord, 3),
  numbers or punctuation, or with MaxFragments the best fragments apart
  by FragmentDelimiter (" ... "); matched words between StartSel and
  StopSel (`<b>`, `</b>`), tags shown as spaces unless HighlightAll. The
  option list reads as PostgreSQL reads it (quotes, `E''`, bare words,
  integers such as 010), with its errors and SQLSTATEs. tests/fts.py checks
  965 headlines PostgreSQL 16 made, over documents with tags, entities,
  URLs, numbers and hyphenated words and queries with phrases, prefixes,
  negation and weights.
- Text search drops tokens longer than 2047 bytes, as PostgreSQL does.
- C API: `db_raw_doubles(stmt, 1)` makes a statement's DOUBLE result
  columns come as `reals`, a new member of `db_vector_t` holding the
  binary64 values, instead of shortest round-trip text; other statements
  are unchanged. The Python module uses it: a DOUBLE cell no longer goes
  through formatting and strtod, which cost more than the rest of a small
  query (`SELECT id, price ... LIMIT 10` 4.2 µs to 1.2 µs). Code compiled
  against the old `db_vector_t` must be compiled again (the ctypes
  harnesses in tests/ and bench/ are updated).
- Two DOUBLE values compare without the mixed-type path.
- Fix: an index on an expression under a collation (`(name COLLATE
  NOCASE)`) answered equalities from raw values, so `name COLLATE NOCASE
  = 'apple'` missed 'Apple'. The hidden column now carries the collation:
  the WHERE decides such lookups, and a UNIQUE one compares under it.
- CREATE INDEX makes prepared statements on the table prepare again, as
  DROP INDEX did, so they can use the index.
- Tests: tests/ordered_indexes.py (plans, NULLs, ties, mixed-type bounds,
  writes and rollbacks between reads, VACUUM, expression indexes, raw
  doubles, correlated subqueries, and random rounds against an unindexed
  copy).
- Benchmark (10,000 rows, quiet machine): 240 of 240 median-latency
  comparisons won; durable commits 83.7 µs for one row against SQLite
  WAL's 150.2 (1.80×), 141.3 µs for a hundred against 223.8.

# 0.99.16 — Indexes on expressions

- `CREATE [UNIQUE] INDEX ... ON t (a, lower(b))`: one expression among an
  index's parts is built. A hidden generated column (named `.ix<n>`,
  which no statement can name) holds the expression's value, so every
  write keeps it and the index current; the planner reads an equality on
  the same expression over the same columns as one on the column (EXPLAIN
  shows SEARCH USING INDEX or UNIQUE KEY), and a UNIQUE index enforces
  uniqueness of the values, case-insensitive emails for one. SELECT *,
  INSERT and MERGE without a column list, views over the table,
  partitions, CREATE TABLE AS, LIKE, NATURAL JOIN, information_schema and
  dumps leave the column out; SHOW CREATE TABLE and dumps write the index
  as it was made, and information_schema.indexes lists the expression part
  with a NULL column name, as MySQL's SHOW INDEX does. DROP INDEX drops
  the column. Ordinary indexes on more than one expression, or on an
  expression of a type a column could round, are accepted on their plain
  columns as before.
- `CREATE UNIQUE INDEX ... WHERE condition`: rows the condition leaves out
  are not constrained (a hidden column of the condition joins the key).
- `ALTER TABLE ... ADD COLUMN c type GENERATED ALWAYS AS (expr) [STORED]`
  (and MySQL's `AS (expr) [STORED | VIRTUAL]`) computes the column for
  the rows already there, logged so a reopened database computes it
  again; `ALTER TABLE ... DROP COLUMN` drops a generated column, and undo
  restores it.
- Negative number literals (`a = -5`) are literals, so key and index
  lookups use them.
- Fixes: a prepared primary-key lookup (the Python module caches them)
  read the table's old layout after ADD or DROP COLUMN, and could crash;
  a prepared SHOW CREATE TABLE showed the table as it was when prepared.
- tests/expression_indexes.py: generated columns added and dropped,
  expression and partial unique indexes, the hidden column's invisibility,
  20 random rounds comparing indexed lookups with an unindexed copy while
  rows change, and the database reopened from its log, a checkpoint, a
  snapshot and its own dump.
- README: the MySQL paragraph no longer says indexes on expressions and
  partial indexes index nothing.
- Removes two scratch databases an interrupted tests/live_io.c run left in
  the tree, committed by accident in 0.99.13; `.gitignore` keeps them out.
- Benchmark (10,000 rows, quiet machine): 240 of 240 median-latency
  comparisons won; durable commits 77.0 µs for one row against SQLite
  WAL's 167.1 (2.17×), 131.5 µs for a hundred against 261.4.

# 0.99.15 — PostgreSQL dumps load

- pg_dump's plain format loads through the command line tool: psql
  meta-commands are skipped (`\restrict`, `\unrestrict`, `\connect`),
  `COPY ... FROM stdin` takes the lines after it up to `\.`,
  `pg_catalog.f(...)` calls the built-in `f`, and `set_config` returns
  its value. tests/pg_compat.py loads tests/pg_dump_sample.sql, written by
  PostgreSQL 16.15's pg_dump from tests/pg_dump_source.sql (two schemas,
  serial, bigserial and identity columns, an enumerated type, a domain,
  arrays, bytea, uuid, intervals, times with zones, CHECK, UNIQUE and
  foreign keys with actions, views, comments), checks every row and how
  the sequences, identities, defaults and constraints carry on, and
  checks that the loaded database's own dump makes the same text again.
- Sequence defaults: `DEFAULT NEXT VALUE FOR s`, PostgreSQL's
  `DEFAULT nextval('s'::regclass)` and MariaDB's `DEFAULT NEXTVAL(s)`, for
  INSERT (columns left out, `DEFAULT`, `DEFAULT VALUES`, queries), MERGE,
  upserts and `UPDATE ... SET c = DEFAULT`; taking a number needs USAGE
  on the sequence. `ALTER COLUMN ... SET DEFAULT nextval(...)`, a type
  change to another number type, and ADD COLUMN on an empty table work;
  `DROP SEQUENCE` refuses a sequence a default draws from, and CASCADE
  drops those defaults. Snapshots, the live log, SHOW CREATE TABLE,
  information_schema and dumps keep them.
- `ALTER SEQUENCE s OWNED BY t.c | NONE`: dropping the column or the
  table drops the sequence (other tables' defaults refuse it, or CASCADE
  drops them); renames carry the link. The links live in a hidden table.
- `ALTER TABLE t ALTER COLUMN c ADD GENERATED {ALWAYS | BY DEFAULT} AS
  IDENTITY [(options)]` makes a NOT NULL integer column the identity.
  PostgreSQL's name for an identity's sequence, the `SEQUENCE NAME` given
  or `table_column_seq`, reaches the identity through `nextval`,
  `currval` and `setval`.
- Defaults may be constant expressions, computed once when the table is
  made (`'x'::character varying`, `(0)::numeric`, `1 + 1`, `'a' || 'b'`,
  `abs(-4)`); a column, subquery, sequence, clock or random value in an
  expression is refused. `DEFAULT now()` and `transaction_timestamp()`
  are CURRENT_TIMESTAMP, and MySQL's `CURRENT_TIMESTAMP()` is read.
- Array literals: `'{a,"b c",NULL}'::text[]`, `CAST('{1,2}' AS INTEGER
  ARRAY)`, and such a string assigned or defaulted to an array column, as
  PostgreSQL reads them. Array defaults print as `CAST(ARRAY[...] AS
  type)`.
- `x op ANY (array)` and `x op ALL (array)` (PostgreSQL's), with their
  three-valued results; pg_dump writes `IN` lists in CHECK constraints
  that way.
- `ALTER {TABLE | VIEW | MATERIALIZED VIEW | SEQUENCE | FOREIGN TABLE |
  FUNCTION | PROCEDURE | DOMAIN | TYPE} ... OWNER TO role` is accepted:
  an object belongs to its schema's owner, so the statement checks that
  the session could change the object and keeps it as it is. `ALTER
  SCHEMA s OWNER TO role` makes role the schema's owner. `ALTER TABLE
  ONLY` is read as ALTER TABLE.
- Fix: a string assigned to an interval column lost its seconds
  ('1 day 02:03:04' became 1 02:03:00); intervals that mix months with
  days now say so.
- SHOW CREATE TABLE and dumps print the primary key first and leave out
  NOT NULL on its columns, so a table made from its text prints the same
  text whether the key came with CREATE TABLE or ALTER TABLE.

# 0.99.14 — Spatial functions

- Geometries (SQL/MM Part 3 and OGC Simple Features, in PostGIS's and
  MySQL's names): POINT, LINESTRING, POLYGON (with holes), MULTIPOINT,
  MULTILINESTRING, MULTIPOLYGON and GEOMETRYCOLLECTION, kept as their
  well-known text with PostGIS's `SRID=n;` in front when they have one.
  Constructors `ST_GeomFromText` (and the typed `ST_PointFromText` ...
  `ST_GeomCollFromText`), `ST_Point`, `ST_MakePoint`, MySQL's `POINT`,
  `ST_MakeEnvelope`, `ST_MakeLine`, `ST_SetSRID`; accessors
  `ST_AsText`, `ST_AsEWKT`, `ST_X`, `ST_Y`, `ST_XMin` ... `ST_YMax`,
  `ST_SRID`, `ST_GeometryType`, `GeometryType`, `ST_NumPoints`,
  `ST_NPoints`, `ST_PointN`, `ST_StartPoint`, `ST_EndPoint`,
  `ST_NumGeometries`, `ST_GeometryN`, `ST_ExteriorRing`,
  `ST_NumInteriorRings`, `ST_InteriorRingN`, `ST_IsEmpty`, `ST_IsClosed`,
  `ST_Dimension`, `ST_Envelope`; measures `ST_Area`, `ST_Length`,
  `ST_Perimeter`, `ST_Distance`, `ST_Centroid`, PostGIS's
  `ST_DistanceSphere` and MySQL's `ST_Distance_Sphere`; relations
  `ST_Intersects`, `ST_Disjoint`, `ST_Contains`, `ST_Within`,
  `ST_Covers`, `ST_CoveredBy`, `ST_Equals`, `ST_Touches`, `ST_DWithin`
  and MySQL's `MBRContains`, `MBRWithin`, `MBRIntersects`,
  `MBRDisjoint` and `MBREquals`. The relations follow DE-9IM on
  boundaries, as PostGIS and MySQL 8 do, with exact orientation tests.
  Columns of the types GEOMETRY, GEOGRAPHY, POINT ... GEOMETRYCOLLECTION
  (PostGIS's `geometry(Point, 4326)`, MySQL's `POINT SRID 4326`) hold
  the text. tests/spatial.py compares 400 random geometries with MariaDB
  10.11's answers (tests/spatial_mariadb.txt) and boundary cases with
  DE-9IM.

# 0.99.13 — Dumps

- `dsadb --dump` (and `db_dump()` in C, `Connection.dump()` in Python):
  the database as SQL that makes it again. Roles and their memberships,
  schemas, collations, foreign-data wrappers, servers and user mappings
  come first; then domains, enumerated types, sequences, tables,
  partitions, routines, modules, views and materialized views, each after
  the objects its definition names; then every table's rows as INSERT
  statements (generated columns left to be computed, identity columns
  with OVERRIDING SYSTEM VALUE); then indexes, foreign keys, materialized
  views refreshed, the sequences' and identity columns' next values,
  triggers in their firing order, assertions, row-level security and its
  policies, privileges and comments. Each INSERT stays within the
  engine's default limits (64 KiB, 1024 expression nodes), so any
  embedding can load a dump statement by statement; temporary tables,
  hidden tables and a system-versioned table's history are left out.
  tests/dump.py loads random databases' dumps with the command-line tool
  and checks that the new database's rows, and its own dump, are the
  same.
- Durable commits sync the log with fdatasync instead of fsync. The
  log's blocks are allocated and zeroed ahead of the commits, so a commit
  changes no metadata but the inode's times, which fdatasync leaves
  alone: on ext4 and XFS a commit then costs one device flush instead of
  a data flush and a journal commit.
- The command-line tool reads MySQL's `DELIMITER` command (`DELIMITER ;;`
  ... `END ;;` ... `DELIMITER ;`), takes statements up to 1 MiB, and
  opens databases with the engine's largest statement and expression
  limits.
- SHOW CREATE TABLE lists a MySQL-partitioned table's partitions with
  their bounds, and prints an identity column's START WITH and INCREMENT
  BY as they are (it printed other numbers).
- CREATE TABLE AS, and so a materialized view made over empty tables,
  types SUM, MIN, MAX and AVG of a decimal column with its scale when
  there are no rows (later rows were rounded to whole numbers).

# 0.99.12 — Partitioned tables, foreign tables

- Partitioned tables, PostgreSQL's: `CREATE TABLE t (...) PARTITION BY
  {RANGE | LIST | HASH} (columns)`, `CREATE TABLE p PARTITION OF t FOR
  VALUES FROM (...) TO (...)` (MINVALUE and MAXVALUE, several columns),
  `FOR VALUES IN (..., NULL)`, `FOR VALUES WITH (MODULUS m, REMAINDER
  r)` and `DEFAULT`; `ALTER TABLE t ATTACH PARTITION p FOR VALUES ...`
  and `DETACH PARTITION p`; DROP TABLE and TRUNCATE of a partition. The
  partitioned table holds every partition's rows and a partition is a
  view of them within its bound, so a query reads either; rows written
  to the table must fall in a partition (23514, "no partition of
  relation ... found for row") unless a DEFAULT partition takes the rest,
  and rows written through a partition must stay within its bound (an
  UPDATE through the table moves rows between partitions). Overlapping
  bounds, empty ranges, a second DEFAULT and hash moduli that do not
  divide one another are refused (42P17). DETACH makes the partition a
  table of its own with its rows; ATTACH checks a table's rows against
  the bound and moves them in. A column added to the partitioned table
  appears in its partitions; RENAME carries them; DROP TABLE drops them.
  MySQL's `PARTITION BY RANGE [COLUMNS] (expression) (PARTITION p VALUES
  LESS THAN (...) | LESS THAN MAXVALUE, ...)`, `LIST [COLUMNS]` with
  `VALUES IN`, `HASH` and `KEY ... PARTITIONS n` load as written (their
  bounds are kept; their partitions are not views), with `ALTER TABLE t
  {DROP | TRUNCATE} PARTITION p`. SHOW CREATE TABLE shows a partitioned
  table's PARTITION BY and a partition's PARTITION OF.
  tests/partitions.py compares random partitions and writes with a
  model.
- SQL/MED foreign tables over files, PostgreSQL's file_fdw: `CREATE
  EXTENSION file_fdw` (or `CREATE FOREIGN DATA WRAPPER file_fdw`),
  `CREATE SERVER s FOREIGN DATA WRAPPER file_fdw`, `CREATE FOREIGN TABLE
  t (columns) SERVER s OPTIONS (filename '...', format 'csv', header
  'true', delimiter, quote, escape, null, encoding, on_error)`. A foreign
  table reads its file, with COPY's reader, each time a statement reads
  it, so a query, a join, a view or an `INSERT ... SELECT` sees the
  file as it is then; writes are refused (0A000). The options are
  checked when the table is made (HV002, HV00D, 22023); `ALTER FOREIGN
  TABLE t OPTIONS (ADD | SET | DROP ...)` changes them, and `ALTER
  SERVER` and `ALTER USER MAPPING` theirs. `CREATE USER MAPPING`, `DROP
  ... [CASCADE]` of wrappers, servers, mappings and foreign tables
  (2BP01 without CASCADE when something depends on it), SHOW CREATE TABLE
  (`CREATE FOREIGN TABLE ... SERVER ... OPTIONS (...)`) and
  information_schema.tables (`FOREIGN`). Only the database owner makes
  wrappers, servers and foreign tables; a user granted SELECT on one
  reads it. Tables of another wrapper's servers are kept but not read
  (55000). `CREATE EXTENSION` of extensions whose features are built in
  (pgcrypto, uuid-ossp, vector, citext, pg_trgm, ...) does nothing.
  tests/foreign_tables.py compares random files and options with a
  model.
- `DROP TABLE a, b, ...` (and VIEW, SEQUENCE, FOREIGN TABLE): each name
  in turn, all or nothing.
- Typed literals `TIMESTAMP WITH TIME ZONE '...'`, `TIME WITH TIME ZONE
  '...'`, `TIMESTAMP WITHOUT TIME ZONE '...'`, and PostgreSQL's
  `TIMESTAMPTZ '...'` and `TIMETZ '...'`.
- A statement prepared inside a transaction that is rolled back is
  prepared again when it reads policies or partitions the rollback took
  back.

# 0.99.11 — Row-level security, SQLite and MySQL triggers, newer compilers

- Builds with newer GCC (14 and 15, as NixOS has them): TO_DATE read a
  variable a two-digit year had not set when the year did not parse,
  which they refuse under -Werror. That and every other variable a
  compiler could see as possibly read before being set are initialized,
  and the code builds without warnings at -O2 with Nix's hardening flags
  (_FORTIFY_SOURCE=3, stack protector), at -O3 and at -Os; error
  messages are copied without strncpy.
- Row-level security, PostgreSQL's: `ALTER TABLE t {ENABLE | DISABLE |
  FORCE | NO FORCE} ROW LEVEL SECURITY`, `CREATE POLICY name ON t [AS
  {PERMISSIVE | RESTRICTIVE}] [FOR {ALL | SELECT | INSERT | UPDATE |
  DELETE}] [TO role, ...] [USING (condition)] [WITH CHECK (condition)]`,
  `ALTER POLICY` (RENAME TO, TO, USING, WITH CHECK) and `DROP POLICY [IF
  EXISTS]`. For a user who neither owns the table (unless FORCE) nor is
  the database owner, a SELECT, and every other statement's reads of the
  table (joins, subqueries, views, INSERT ... SELECT, COPY), see only the
  rows the policies of the command and the user's roles let through: any
  permissive policy's USING, and every restrictive one's; none at all
  without a permissive policy. UPDATE and DELETE change only such rows
  (with SELECT's policies too when the statement has a WHERE), and the
  new rows of INSERT, UPDATE and COPY must pass the policies' WITH CHECK
  (USING where a policy has none), else 42501. Policies are rows of
  hidden tables: transactions, snapshots and the live store keep them;
  DROP TABLE drops them and RENAME carries them. Statements are prepared
  again when the session's user or the policies change.
  tests/row_security.py compares random policies and statements by four
  users with a model of PostgreSQL's rules.
- Triggers as SQLite and MySQL write them: `BEGIN ... END` without
  ATOMIC, no FOR EACH clause (a row trigger when its body reads NEW.x or
  OLD.x, as SQLite's always are), and `WHEN condition` without
  parentheses.
- `SET SESSION AUTHORIZATION DEFAULT` returns to the database owner;
  `GRANT ALL ON ...` without PRIVILEGES.

# 0.99.10 — COPY and LOAD DATA, MySQL dumps, full-text search, faster recursion and grouping

- PostgreSQL's COPY: `COPY table [(columns)] FROM 'file' [WITH] (options)
  [WHERE condition]` and `COPY {table [(columns)] | (query)} TO 'file'`,
  in the text and CSV formats, with DELIMITER, NULL, HEADER [MATCH],
  QUOTE, ESCAPE, FORCE_QUOTE, FORCE_NOT_NULL, FORCE_NULL, ON_ERROR
  {stop | ignore} and ENCODING 'UTF8', and the options' spelling before
  PostgreSQL 9.0 (`WITH CSV HEADER DELIMITER ';'`). MySQL's LOAD DATA
  [LOCAL] INFILE ... [REPLACE | IGNORE] INTO TABLE with FIELDS
  TERMINATED BY, [OPTIONALLY] ENCLOSED BY, ESCAPED BY, LINES STARTING BY
  and TERMINATED BY, IGNORE n LINES and a column list, and SELECT ...
  INTO OUTFILE and INTO DUMPFILE. COPY ... FROM is an INSERT: defaults,
  generated and identity columns, checks, keys and triggers apply, a bad
  row fails the whole file with its line and column named (or is
  skipped with ON_ERROR ignore), and ROLLBACK takes it back. Files are
  the database owner's to read and write. tests/copy_files.py round-trips
  random tables through every format with random options and reads the
  files with Python's csv module and models of the formats.
- MySQL's DELETE t FROM t JOIN u ON ... [WHERE ...] and DELETE FROM t
  USING t JOIN u ON ...: the rows of t that the join returns (LEFT JOIN
  ... WHERE u.k IS NULL included), as DELETE FROM t WHERE ROW_ID() IN
  (SELECT ROW_ID(t) FROM ...). One target table; LOW_PRIORITY and QUICK
  accepted. tests/joined_writes.py compares them with SQLite.
- WITH RECURSIVE arms that join the working table to tables (`FROM edges
  e JOIN reach r ON e.src = r.n`, either way round, comma joins, LEFT
  JOIN and further joins) read the working table as it grows and hash
  each table once, instead of joining every iteration's rows afresh:
  a tree walk over 2,047 nodes went from 340 to 30 microseconds. An arm
  that names its WITH query in a subquery too still iterates.
- GROUP BY one INTEGER key groups through an open-addressed table of
  the key words, groups in the order they first appear: 10,000 groups
  of 10,000 rows in half the time.
- CAST of a character string to a number, datetime, interval or boolean
  ignores leading and trailing spaces (SQL:2023 6.13); CAST('unknown' AS
  BOOLEAN) is NULL.
- GENERATE_SERIES after other FROM items reads them, as in PostgreSQL
  (`FROM t, GENERATE_SERIES(1, t.n) AS g`): a LATERAL item underneath.
- Quoted strings with no type of their own, as PostgreSQL reads them: a
  string compared with a number, BOOLEAN, datetime or interval (`WHERE
  created > '2024-01-01'`, `n IN ('1', '2')`, `d BETWEEN '2024-01-01'
  AND '2024-12-31'`), added to or multiplied by a number, beside one in
  COALESCE, NULLIF, GREATEST or LEAST, or assigned to such a column
  (INSERT ... VALUES, UPDATE ... SET, ON CONFLICT and ON DUPLICATE KEY
  UPDATE, DEFAULT) takes that type. A number keeps its exactness ('1.50'
  is DECIMAL), a date-only string beside a TIMESTAMP is its midnight, and
  BOOLEAN reads t, yes, on, 1 and their opposites; a string that is not
  one is 22P02 or the datetime's error. A typed string (a column, a CAST,
  a concatenation) still compares only with strings.
- Full-text search, PostgreSQL's and MySQL's. to_tsvector with the
  english (Snowball stemmer and PostgreSQL's stop words) and simple
  configurations, and PostgreSQL's default parser's tokens (URLs, hosts,
  e-mail addresses, file paths, versions, signed and decimal numbers,
  hyphenated words with their parts; tags and entities skipped);
  to_tsquery (& | ! <-> <n> prefixes :* and weights), plainto_tsquery,
  phraseto_tsquery and websearch_to_tsquery; the @@ operator, ts_rank
  and ts_rank_cd with normalizations, setweight, strip, and the tsvector
  and tsquery types (as text, with casts). tests/fts.py compares 85
  documents and 120 queries with PostgreSQL 16's results
  (tests/fts_postgres16.txt): vectors, queries and matches are equal,
  ranks to 2e-5. MySQL's MATCH (columns) AGAINST ('words' [IN NATURAL
  LANGUAGE MODE | IN BOOLEAN MODE]) with + - * "phrases" ( ) > < ~, as a
  score or a condition; FULLTEXT indexes are accepted, and the search
  reads every row.
- MySQL's dumps load as mysqldump writes them, through the command line
  tool or the API:
  - executable comments (`/*!40101 ... */` up to version 5.7.99; newer
    ones and MariaDB's `/*M!...*/` stay comments), and a statement of
    nothing but comments is an empty statement, as in PostgreSQL;
  - `SET sql_mode = '...'` turns on MySQL's strings (backslash escapes,
    "double-quoted" strings unless ANSI_QUOTES, none of it with
    NO_BACKSLASH_ESCAPES), `#` comments, the `_binary` and `_utf8mb4`
    introducers, `0x41` and `b'101'`; `SET sql_mode = @saved` or DEFAULT
    turns them off. They are rewritten into standard SQL before parsing,
    so a view stored meanwhile reads the same afterwards. PostgreSQL's
    `SET standard_conforming_strings = off` reads backslash escapes;
  - `SET FOREIGN_KEY_CHECKS = 0`: the foreign keys of tables created
    meanwhile wait, as ALTER TABLE ... ADD statements, for the tables
    they reference (dumps create tables in name order) and are added,
    checking the rows, when the checks are turned back on;
  - column types: DATETIME (whole seconds unless DATETIME(n)),
    TINYTEXT to LONGTEXT, TINYBLOB to LONGBLOB, JSON (text), YEAR, BIT(n)
    (a BIGINT; mysqldump's `_binary '\1'` bit values convert), SET(...)
    (text), display widths (INT(11), FLOAT(7,4)), UNSIGNED (an unsigned
    INT takes BIGINT), SIGNED and ZEROFILL, CHARACTER SET latin1, ascii
    and MySQL's other sets (stored as UTF-8) and MySQL's collation names
    by suffix (_bin, _cs, _as_ci, _ci);
  - ON UPDATE CURRENT_TIMESTAMP: a BEFORE UPDATE trigger, named
    table_column_on_update, sets the column when an UPDATE changes
    another column and leaves it unchanged;
  - KEY name (columns) beside CONSTRAINT name FOREIGN KEY: an index and a
    constraint may share a name; ALTER TABLE ... DISABLE KEYS and ENABLE
    KEYS; CREATE ALGORITHM = ... DEFINER = ... SQL SECURITY ... VIEW;
    SET @variables, @@system variables and several assignments in one
    SET; SET time_zone = @saved.
  tests/mysql_compat.py loads a mysqldump file through the command line
  tool and checks each piece, ON UPDATE against a model of MySQL's rule.
- SHOW CREATE TABLE t and SHOW CREATE VIEW v (MySQL): the name and the
  SQL that makes it again: columns with their types, collations,
  defaults, identity and generated columns and NOT NULL; PRIMARY KEY,
  UNIQUE, CHECK (NOT ENFORCED kept) and FOREIGN KEY constraints with
  their actions and deferrability; periods, WITHOUT OVERLAPS and system
  versioning; then CREATE INDEX for the table's indexes.
  tests/show_create.py makes 150 random databases again from the text
  and compares the texts and information_schema.
- MySQL's index syntax: KEY and INDEX (with FULLTEXT and SPATIAL) inside
  CREATE TABLE, UNIQUE KEY and UNIQUE INDEX, prefix lengths (`name(20)`,
  indexed whole), USING BTREE or HASH before or after the columns, ALTER
  TABLE ... ADD {INDEX | KEY | UNIQUE INDEX | FULLTEXT} and DROP {INDEX |
  KEY}; backquoted identifiers. Indexes on expressions and partial
  indexes (`CREATE INDEX ... WHERE ...`) are accepted and index nothing:
  the queries read the table. A UNIQUE one of either kind is 0A000.

# 0.99.9 — DISTINCT ON, UPDATE ... FROM, vectors, other engines' functions and syntax

- PostgreSQL's SELECT DISTINCT ON (expressions): the first row of each
  group by the ORDER BY (which need not begin with the expressions;
  positions and output names allowed), as a window query underneath.
  tests/distinct_on.py compares random queries with a model.
- UPDATE ... FROM items and DELETE ... USING items (PostgreSQL), and
  MySQL's UPDATE t JOIN u ON ... SET ... and UPDATE t, u SET ...: a
  target row changes when a row of the items joins it (an UPDATE takes
  the first such row's values); parameters, RETURNING, triggers and
  views as for any UPDATE or DELETE. SET targets may name their table or
  its alias (`SET t.a = 1`), in UPDATE, MERGE and ON CONFLICT.
  tests/joined_writes.py compares 1,200 random statements with SQLite.
- A correlated subquery whose column type waits on its parameters
  (`SET a = (SELECT x + ? FROM u WHERE u.k = t.id)`) settles the type at
  its first run instead of failing with "derived column type changed".
- Other engines' functions: LOG2, DIV, LEN, LOCATE, CHARINDEX, UCASE,
  LCASE, SPACE, CHAR, DATABASE, SCHEMA, VERSION, CURDATE, CURTIME,
  GETDATE, SYSDATETIME, SYSDATE, NEWID, ISNULL (one and two arguments),
  PG_TYPEOF, EOMONTH, UNIX_TIMESTAMP, UNIXEPOCH, FROM_UNIXTIME,
  TO_TIMESTAMP(seconds), STATEMENT_TIMESTAMP, TRANSACTION_TIMESTAMP,
  SHA1, SHA2 (256), CRC32, QUOTE_LITERAL, QUOTE_NULLABLE, and MySQL's
  DATE_FORMAT and STR_TO_DATE with their % formats.
- PostgreSQL's E'...' strings (backslash escapes) and dollar-quoted
  strings ($$...$$, $tag$...$tag$); CREATE FUNCTION ... AS $$ query $$
  LANGUAGE SQL [IMMUTABLE | STABLE | VOLATILE] [STRICT] ..., with $n
  for the n-th parameter.
- SET search_path TO ..., SET timezone TO ..., and other engines'
  session settings (SET name TO | = value, SET NAMES, SET CHARACTER SET)
  accepted; CREATE UNLOGGED TABLE and table options (WITH (...),
  TABLESPACE, WITHOUT OIDS, ENGINE=, [DEFAULT] CHARSET=, COLLATE=,
  AUTO_INCREMENT=, COMMENT=, WITHOUT ROWID, STRICT); WITH name AS [NOT]
  MATERIALIZED (...).
- UNNEST, GENERATE_SERIES and STRING_TO_TABLE as select-list items: each
  row of the FROM items repeats for each value (a LATERAL item
  underneath). tests/dialects.py.
- Vectors as pgvector has them: VECTOR(n) columns (DOUBLE PRECISION
  ARRAY[n]) that take '[1, 2, 3]' strings, arrays and lists; <-> (L2),
  <=> (cosine), <#> (negative inner product) and <+> (L1) distances, also
  as L2_DISTANCE, COSINE_DISTANCE, INNER_PRODUCT and L1_DISTANCE;
  VECTOR_DIMS, VECTOR_NORM, L2_NORMALIZE; CREATE INDEX ... USING hnsw |
  ivfflat (column opclass) WITH (...) accepted, the search staying exact.
  The 10 nearest of 10,000 128-dimensional vectors in 1.5 ms. Between
  operands that are no arrays, <=> is MySQL's NULL-safe equality.
  tests/vectors.py compares the distances with Python's math.

# 0.99.8 — CONNECT BY, enumerated types, joins written in WHERE, memoized subqueries, faster filtered scans

- Oracle's hierarchical queries: START WITH, CONNECT BY [NOCYCLE] with
  PRIOR, LEVEL, ORDER SIBLINGS BY (ASC/DESC, NULLS FIRST/LAST),
  SYS_CONNECT_BY_PATH, CONNECT_BY_ROOT, CONNECT_BY_ISLEAF,
  CONNECT_BY_ISCYCLE and the loop error (22000). A recursive WITH query
  with SEARCH DEPTH FIRST and CYCLE underneath. tests/hierarchical.py
  compares 300 random forests with a model of Oracle's rules.
- Enumerated types: CREATE TYPE ... AS ENUM, labels ordered as
  declared in comparisons, sorts, MIN/MAX, grouping, BETWEEN, IN and
  GREATEST/LEAST; ALTER TYPE ... ADD VALUE [BEFORE | AFTER]; DROP TYPE;
  MySQL's inline ENUM(...) column type. tests/enums.py.
- DUAL, when no table has the name.
- SEARCH DEPTH/BREADTH FIRST BY columns take ASC or DESC and NULLS FIRST
  or LAST.
- Equalities in WHERE over comma, CROSS and INNER joins become join
  keys (hash joins and primary-key probes instead of nested loops):
  `FROM a, b WHERE a.id = b.parent` over 10,000 rows 1,265 ms to 0.8 ms.
- Correlated scalar and EXISTS subqueries of a query remember their
  results by outer values within one execution when they are
  deterministic and the values repeat.
- Automatic indexes of correlated subqueries key on every equality with
  the outer row (up to four), radix-sorted when they are INTEGERs.
- Filtered scans: when a WHERE (or the filter of a join's left input)
  must pass a comparison or BETWEEN of a column with INTEGER parameters
  or literals, the scan applies it to the cells itself and skips the
  rows it rejects, for plain scans, COUNT(*), aggregates without groups
  and joins. `COUNT(*) WHERE day = ?` over 20,000 rows 184 µs to 82 µs,
  `SELECT id ... WHERE day = ?` 214 µs to 73 µs.
- A WHERE with subqueries tests its conjuncts without one first, and an
  AND or OR with a subquery operand evaluates the other operand first
  and stops when it decides: `WHERE o.day = ? AND EXISTS (...)` runs
  the subquery for the matching rows only (3.7 ms to 0.12 ms; SQLite
  takes 0.24 ms). tests/scans.py compares random predicates, joins,
  aggregates and subqueries over tables with NULLs, holes and INTEGER
  extremes with SQLite.
- `EXPLAIN (ANALYZE, VERBOSE, BUFFERS, FORMAT TEXT, ...)` and `EXPLAIN
  VERBOSE`; `VACUUM [FULL] [ANALYZE] [(options)] [table [(columns)], ...]`.

# 0.99.7 — collations, statements from other engines

- Collations (SQL:2023 F690): `COLLATE name` on columns, domains, ALTER
  COLUMN TYPE, ADD COLUMN and expressions, with UCS_BASIC (the default),
  NOCASE, NOACCENT, RTRIM and UNICODE, and other engines' names for them
  (`"C"`, `POSIX`, `BINARY`, `utf8mb4_general_ci`, `und-u-ks-level2`,
  `case_insensitive`, ...). A comparison takes an explicit collation,
  else its left operand's, else its right operand's; string functions
  keep their argument's. Comparisons, ORDER BY, DISTINCT, GROUP BY, MIN
  and MAX, hash and nested-loop joins, IN, ANY, ALL and EXISTS,
  correlated subqueries and their automatic indexes, set operations,
  window partitions, CASE, LIKE (folded under NOCASE and NOACCENT),
  UNIQUE constraints, primary keys, ON CONFLICT and foreign keys all
  follow it; sorts that spill keep it. `CREATE COLLATION name FROM
  collation` and PostgreSQL's `(provider = icu, locale = ...,
  deterministic = ...)`, `DROP COLLATION [IF EXISTS]`;
  information_schema.collations, character_sets,
  collation_character_set_applicability and columns.collation_name.
  Live databases, snapshots and the paged reader keep columns'
  collations. tests/collations.py compares ASCII text under NOCASE,
  RTRIM and BINARY with SQLite (2,100 rows, 47 query shapes) and Unicode
  text under NOCASE, NOACCENT and UNICODE with Python models.
- `x::type`; the type names int2, int4, int8, tinyint, mediumint,
  timestamptz and timetz.
- `SELECT TOP n [PERCENT] [WITH TIES]`; `DIV` and `MOD` operators.
- Oracle's DECODE (NULL matches NULL), ADD_MONTHS and MONTHS_BETWEEN;
  SQL Server's DATEADD and DATEDIFF (boundaries crossed); MySQL's
  DATEDIFF(a, b), DATE_ADD, DATE_SUB, ADDDATE, SUBDATE, DAYOFWEEK,
  WEEKDAY, DAYOFMONTH, WEEKOFYEAR, DAYNAME and MONTHNAME; TO_HEX.
- CONCAT and CONCAT_WS of values of any type, and `||` with one string
  side.
- GENERATE_SERIES of dates and timestamps by an interval.
- PostgreSQL's STRING_TO_ARRAY, ARRAY_TO_STRING, ARRAY_POSITION,
  ARRAY_LENGTH, ARRAY_UPPER, ARRAY_LOWER, ARRAY_APPEND, ARRAY_PREPEND and
  ARRAY_CAT.
- CREATE USER, DROP USER, ALTER USER and ALTER ROLE (`'name'@'host'`,
  IF [NOT] EXISTS, login options accepted); ANALYZE, CLUSTER and OPTIMIZE
  TABLE; CREATE INDEX CONCURRENTLY ... INCLUDE (...) WITH (...).
- tests/compat.py compares DATEDIFF, ADD_MONTHS, MONTHS_BETWEEN, TO_HEX
  and TOP with Python models.

# 0.99.6 — format models, UUIDs, branch-free CASE, faster grouping

- Format models (Oracle's and PostgreSQL's): `TO_CHAR(datetime, fmt)`
  with YYYY, YYY, YY, Y, IYYY, MM, MONTH/Month/month, MON/Mon/mon, DD,
  DDD, D, ID, DAY/Day/day, DY/Dy/dy, IW, WW, Q, J, CC, HH24, HH12, HH, MI,
  SS, SSSS, MS, US, FF1-FF6, AM/PM and A.M./P.M., TZH, TZM and OF, the FM
  prefix, the TH/th suffix and "quoted text"; `TO_CHAR(number, fmt)` with
  9, 0, . and D, , and G, S, MI, PL, SG, PR and FM (too wide a number is
  #s); `TO_DATE` and `TO_TIMESTAMP(text, fmt)` reading those fields
  (22007 when the text does not match, 22008 for an impossible date);
  `TO_NUMBER(text, fmt)`. tests/formats.py compares 4,500 values with
  Python's datetime and decimal.
- `DEFAULT GEN_RANDOM_UUID()` (or `UUID()`, `UUID_GENERATE_V4()`) on a
  character column of 36 or more: each row gets a UUID of its own,
  whether an INSERT leaves the column out, writes DEFAULT, or comes
  through INSERT ... SELECT, MERGE or an upsert; ALTER TABLE ADD COLUMN
  gives every existing row its own, and ALTER COLUMN SET DEFAULT and
  domains take it too. information_schema shows `GEN_RANDOM_UUID()`;
  snapshots and live databases keep it.
- `UUID` as a type name (PostgreSQL's), in columns and CAST: VARCHAR(36),
  so `id UUID PRIMARY KEY DEFAULT gen_random_uuid()` works as written.
- Register programs read every operand at an offset from one of four
  bases (the registers, the row, the code's literals, the parameters)
  instead of branching on its kind; other leaves load into a register
  where they occur. A comparison that decides a WHEN has an opcode per
  operator, and a CASE or COALESCE whose values are already computed no
  longer checks their type again. A CASE whose tests past the first and
  whose values need no code of their own, and a COALESCE whose later
  arguments need none, run without data-dependent jumps: every test
  runs and the result takes the first TRUE one's value with a
  branch-free select. `SUM(CASE ...)` over 10,000 rows: 364
  instructions a row to 326 and steady medians (SQLite 703);
  `SUM(COALESCE(NULLIF(...)))` 334 to 278 (SQLite 676).
- `db_eval` keeps its frame small for lone leaves, the usual program,
  and hands other programs to `db_eval_compound`.
- Hash grouping: equal INTEGER keys compare directly, and while most
  rows find an existing group a lookup comes before the emplace (which
  stages a copy of the key): GROUP BY a 100-value column 740
  instructions a row to 524.
- tests/expressions.py: random CASE, simple CASE, COALESCE and NULLIF
  expressions compared with SQLite row by row, aggregated and as filters
  (9,000 statements), and near the INTEGER edges, where DSADB must agree
  unless it reports the overflow the standard requires.
- bench/complete.py runs each read case in turns (`--rounds`, 3 by
  default), the engines alternating, and each write workload with the
  engines taking turns over its statements, so that background work on
  the machine falls on every engine alike; bench/servers.sh finds
  MariaDB's base directory from mariadbd when `MARIADB_BASE` is unset.
  With the four engines at 10,000 rows DSADB was faster in all 225
  comparisons.

# 0.99.5 — PIVOT and UNPIVOT, materialized views, COMMENT ON, statements from other engines, primary key runs

- PIVOT and UNPIVOT after the FROM items they read (Oracle's and SQL
  Server's syntax): `FROM t PIVOT (SUM(x) [AS name], ... FOR c IN (v [AS
  name], ...))` groups by the columns the clause does not name, one
  column per value (value_aggregate with several aggregates), an
  aggregate's FILTER kept; `FOR (c1, c2) IN ((v1, v2) AS n, ...)` pivots
  on a row of columns, and SQL Server's bare and bracketed names are
  values. `UNPIVOT [INCLUDE | EXCLUDE NULLS] (v FOR name IN (c1 [AS
  'lit'], ...))` turns columns into rows, several value columns at
  once with `(v1, v2) FOR n IN ((a, b), ...)`. The clause becomes a
  derived table: a single table is read as written, other inputs once.
  tests/pivot.py compares 2,606 queries with SQLite's GROUP BY and UNION
  ALL spellings.
- Materialized views: `CREATE MATERIALIZED VIEW [IF NOT EXISTS] name
  [(columns)] AS query [WITH [NO] DATA]`, `REFRESH MATERIALIZED VIEW
  [CONCURRENTLY] name [WITH [NO] DATA]`, `DROP MATERIALIZED VIEW [IF
  EXISTS] name [CASCADE | RESTRICT]`. The rows are a table's (indexes
  allowed); only these statements change it (42809 otherwise), each all
  or nothing, the query read in the view's schema with the session's
  privileges. information_schema.tables reports `MATERIALIZED VIEW`.
  tests/matviews.py checks random changes, refreshes, rollbacks and
  reopened snapshots against a model.
- `COMMENT ON {TABLE | VIEW | MATERIALIZED VIEW | COLUMN | SCHEMA |
  SEQUENCE | FUNCTION | PROCEDURE | ROUTINE | TRIGGER | DOMAIN | INDEX}
  name IS 'text' | NULL`, by the object's schema owner; comments follow
  renames, go with drops, and are listed by `information_schema.comments`
  (not the standard's), `SHOW TABLES` and `DESCRIBE`.
- What users of other engines type: `SHOW TABLES [FROM schema] [LIKE
  p]`, `SHOW [FULL] COLUMNS FROM t`, `DESCRIBE t`, `SHOW INDEXES FROM t`,
  `SHOW SCHEMAS`/`DATABASES`, `SHOW search_path`, `SHOW TRANSACTION
  ISOLATION LEVEL`, `SHOW server_version` (queries of information_schema);
  `CREATE DATABASE`, `DROP DATABASE` (CASCADE) and `USE` for schemas;
  `AUTO_INCREMENT`/`AUTOINCREMENT` on an INTEGER PRIMARY KEY; `SERIAL`,
  `BIGSERIAL`, `SMALLSERIAL` (identity BY DEFAULT); `INSERT IGNORE`,
  `INSERT OR IGNORE`, `REPLACE INTO`, `INSERT OR REPLACE` and `ON
  DUPLICATE KEY UPDATE ... VALUES(c)`; `LOCK TABLE ... IN mode MODE
  [NOWAIT]` (in a transaction, 25P01 outside), `LOCK TABLES`/`UNLOCK
  TABLES`; `FOR UPDATE | NO KEY UPDATE | SHARE | KEY SHARE [OF t]
  [NOWAIT | SKIP LOCKED]` and `LOCK IN SHARE MODE` on queries. One writer
  runs at a time, so a transaction already holds every lock: these wait
  for nothing. tests/compat.py compares 3,600 OR IGNORE/OR REPLACE
  writes with SQLite.
- Functions: `MD5(s)` (hex text) and `SHA256(s)` (a binary string), of
  a character or binary string's bytes; `RANDOM()`/`RAND()` (a DOUBLE in
  [0, 1), 53 random bits from xoshiro128**, seeded per database);
  `GEN_RANDOM_UUID()`, `UUID()` and `UUID_GENERATE_V4()` (a version 4
  UUID as text); `NOW()` (CURRENT_TIMESTAMP); `STRPOS(s, t)` and
  `INSTR(s, t)` (POSITION(t IN s)); `DATE_PART('field', x)` (EXTRACT).
  CHECK refuses random values (42804).
- `DEFAULT` for an INTEGER primary key in VALUES numbers the row as
  leaving the key out does, after any key an earlier row of the
  statement gave.
- Fixed: `LATERAL (VALUES (t.a), (t.b))` with bare outer columns failed
  with "derived column type changed"; their types now settle with the
  outer row's.
- INTEGER primary keys that arrive in order (numbered by the table,
  loaded in order, counted up by the application) are kept in runs:
  arrays of row positions read by subtraction, up to 16 of them, a key
  up to 64 past a run's end extending it. Other keys stay in the Robin
  Hood map. Appending and probing such keys touch memory in order: a
  100-row transaction into a 300,000-row table takes about half the time
  it did, and the index of 1,000,000 keys in order takes 8 MB instead of
  about 56 MB. Undo puts keys back without allocating. tests/keymap.py
  runs random inserts, deletes, key updates, upserts, savepoints and
  reopenings over keys that make runs, holes and gaps against a model.
- Python: `executemany` arms a connection's timeout once for the call
  rather than per row.

# 0.99.4 — subqueries in CHECK, overloading

- Overloading of functions and procedures (T341): functions of one name
  with different parameter types or counts, procedures with different
  parameter counts, and a function and a procedure of one name. A call
  compiles every function of the name that takes as many arguments, and
  typing it picks the one the arguments' types fit best (the same type,
  then a wider number, then another type an assignment accepts); none
  fitting is 42883. CALL picks the procedure by its argument count.
  CREATE of a routine with the same parameters as one of its name is
  42723 (or replaces it with OR REPLACE); otherwise it becomes a new
  overload, whose specific name is name#n (information_schema shows
  routine_name and specific_name). `DROP FUNCTION name (types)` and
  `DROP SPECIFIC FUNCTION "name#n"` drop one; DROP of an overloaded name
  without types is 42725. EXECUTE privileges are the routine's, for all
  its overloads.

- CHECK constraints may contain subqueries (F671): `CHECK (code IN
  (SELECT code FROM codes))`, `CHECK (parent IS NULL OR EXISTS (SELECT 1
  FROM tree AS t WHERE t.id = tree.parent))`. Such a CHECK is the
  statement's: when an INSERT, UPDATE, DELETE, MERGE or TRUNCATE ends, it
  holds for every row of its table if the statement changed a table the
  condition names, or for the rows the statement added when it only
  added rows to the table itself (so single-row inserts stay cheap); a
  violation (23514) undoes the statement. ALTER TABLE ADD CONSTRAINT
  checks the rows there are. The condition may name its own table to
  reach past the subquery's names; such a table cannot be renamed, and a
  table another table's CHECK reads cannot be dropped or renamed (2BP01).
  A CHECK on a table being created can read only tables that exist.
  tests/subquery_checks.py runs random changes against a model.

# 0.99.3 — SQL/CLI, table functions, result sets, correlated set operations, dynamic SQL in procedures, trigger order

- The Call-Level Interface (ISO/IEC 9075-3) over the C API, in its own
  library `libdsadb-cli.a` (header `sqlcli.h`; `make install` installs
  both): handles; SQLConnect to an in-memory database, a live directory
  (or a read-only reader of one) or a snapshot; prepared and direct
  execution; input parameters bound to C buffers, read at each
  execution and converted to the parameter's SQL type; result columns
  described, bound and fetched, SQLGetData in pieces; the standard's
  conversion SQLSTATEs; diagnostics records; autocommit off with
  SQLEndTran; SQLGetInfo, SQLGetFunctions; SQLTables, SQLColumns and
  SQLPrimaryKeys as queries of information_schema.
- `db_column_type`: a prepared statement's result column type.
- Named arguments in CALL (T521): `CALL p(1, c => NULL, b => 'z')`,
  positional ones first; an unknown name is 42704, a parameter given
  twice or a positional argument after a named one 42601.
- SQL-schema statements in procedures (T651): CREATE, DROP, ALTER, GRANT
  and REVOKE in a procedure's body; such a body's statements compile
  when they run, as the objects they name may not exist before. They
  need MODIFIES SQL DATA, and a function still cannot contain them.
- SQL-dynamic statements in routines (T652): `EXECUTE IMMEDIATE value`
  prepares the value's text in the routine's scope and runs it once; a
  query is 42601, transaction control 2D000, a NULL statement 22004, and
  the routine's data access indication applies.
- Cyclically dependent routines (T655): a compound body may call a
  function or procedure that does not exist yet; the call resolves when
  it runs (42883 or 42704 then if it still does not). Mutual recursion
  stops at the 32-level nesting limit (54001). Functions with a RETURN
  expression body still need what they call to exist.
- Triggers of one event and timing fire in the order they were created
  (T218), not by name: CREATE TRIGGER stores its creation order as a
  comment after TRIGGER in the stored text (one past the latest), which
  snapshots and live directories keep; triggers stored before have order
  0 and fire first, by name. information_schema.triggers.action_order
  gives each trigger's place among its table's triggers of the same
  event, timing and orientation.
- Table functions (T326): `CREATE FUNCTION f(...) RETURNS TABLE (name
  type, ...) RETURN TABLE (query)` (or `RETURN query`), read in FROM as
  `TABLE (f(args)) [AS] alias [(names)]` or `f(args)`. The arguments may
  read the FROM items before the call, as LATERAL does (after RIGHT,
  FULL or NATURAL JOIN only the queries around); the body runs again
  only when they change. Each argument is assigned to its parameter and
  each row to RETURNS TABLE, so types convert and lengths are checked;
  RETURNS NULL ON NULL INPUT makes a NULL argument an empty table. A
  table function called as a value is 42804. information_schema.routines
  gives data_type TABLE, and parameters lists the columns as OUT, as
  PostgreSQL does. A body is one query; an SQL/PSM body is refused.
- Result sets (T471): a procedure declared `DYNAMIC RESULT SETS n`
  returns the cursors declared `WITH RETURN [TO CALLER | TO CLIENT]`
  that are still open as it ends, what it has not fetched of each, in
  the order they opened and at most n of them. After db_execute of the
  CALL the first is the statement's result (after the OUT parameters'
  row, when there are OUT parameters); `db_next_result` moves to the
  next one, and DB_DONE says there is none. SQLMoreResults steps through
  them in SQL/CLI, the shell prints each, and the Python module's
  `results(sql, params)` returns every result as a list of row lists.
  A CALL inside a routine closes those it receives.
  information_schema.routines.max_dynamic_result_sets gives n.
- SQL-server modules (P001): `CREATE MODULE name [NAMES ARE ...]
  [SCHEMA ...] [PATH ...] {[DECLARE] PROCEDURE ...; | FUNCTION ...;}...
  END MODULE` creates its routines in the module's schema, all or
  nothing, each remembering its module; they are called as any routine,
  but are replaced or dropped only with the module. `DROP MODULE name
  [RESTRICT | CASCADE]` drops them with it (RESTRICT refuses while a view
  or routine still uses one). information_schema.modules lists modules,
  and routines gains module_catalog, module_schema and module_name. The
  shell keeps a module whole up to END MODULE. Module-level temporary
  tables are not supported.
- Enhanced seconds precision (F555): literal fractions past the sixth
  digit round to the microsecond (carrying into the seconds and the
  day), as precisions above 6 are not kept.
- Set operation inputs may read the queries around the compound: an
  `EXISTS (SELECT ... UNION SELECT ...)` or a scalar subquery over
  INTERSECT or EXCEPT now correlates, as do grouping-set queries and
  recursive arms; before, any outer name in an input was 42703.
- A derived table in a function's body reads the function's parameters,
  and one in a routine's statement the routine's variables (before,
  42703).
- sql_parts describes what of Part 3 there is; tests/sqlcli.c (also
  under the sanitizers) covers it, a live directory across connections
  included.

# 0.99.2 — latency

Every case of the complete benchmark at 10,000 rows now runs faster in
DSADB than in SQLite, PostgreSQL 16 and MariaDB 10.11
(`bench/complete.py --rows 10000`, median latencies through Python);
geometric means of the ratios: reads 3.4x, 8.4x and 12.6x; writes 1.9x,
98x and 69x; durable commits 1.4x, 8.9x and 5.8x.

- Filters: a WHERE, ON or HAVING condition that is one comparison of a
  column with a parameter or literal, a column BETWEEN two of them, a
  comparison of two leaves' INTEGER arithmetic with a third, column
  LIKE a literal pattern, or column IN an uncorrelated query's INTEGERs
  is decided in `db_test` from operands resolved once (`fast_simple`);
  conjunctions and disjunctions of comparisons, arithmetic on leaves and
  SUBSTRING, UPPER and LOWER of ASCII text run as fast terms; anything
  else, and every error, goes to the interpreter as before.
- Expressions: INTEGER programs compile to register operations, and a
  program of one operation, NULLIF, CASE and COALESCE run there.
- LIKE: a literal pattern is parsed once into exact, prefix/suffix and
  infix shapes. Fixed: `_` matched one byte rather than one character
  of non-binary strings.
- IN and = ANY over an uncorrelated query's INTEGERs: the values are
  sorted once and, when they span at most 65,536, also kept as bits; a
  lone column IN such a query is decided from the bits in db_test.
- Correlated EXISTS whose query filters one table by column = outer value
  and other fast comparisons is answered from the query's automatic index
  once it is built and exact, without running the query; such a query
  cannot raise an error, so AND and OR may skip it (NOT EXISTS over
  10,000 rows: 4.7 ms to 0.44 ms; PostgreSQL 1.15 ms).
- Fast terms compare BIGINTs that fit a long (ROW_NUMBER, COUNT).
- Aggregates: COUNT(*), and COUNT, SUM, MIN and MAX of INTEGER columns
  fold inline; a global aggregate over a resident table reads its slots
  in one loop; one aggregate of an INTEGER expression folds without the
  operator pipeline; high-cardinality grouping presizes its map.
- Joins: one INTEGER key probes an open-addressed table; a final
  nested-loop join over a resident table and a filtered left table run
  tight loops.
- Sorting: radix passes for INTEGER keys (window partitions too), a
  merge sort of pointers otherwise; top-N keeps a slot heap of pooled
  tuples and, when ORDER BY starts with a column, rejects rows before
  projecting them.
- Writes: single-row INSERT VALUES into a plain table takes a short path
  and joins the previous INSERT's journal change, in live databases too
  (autocommit commits or undoes as the general path does); UPDATE
  without triggers, checks, unique keys or indexes computes new values
  and then writes in place; journals grow geometrically; small blocks
  are reused; large blocks grow with realloc.
- Durable commits: `dsadb.wal` keeps its blocks. DSA's WAL restart after
  a checkpoint truncates it logically, and it grows in zeroed runs, so a
  commit's sync overwrites allocated blocks instead of growing the file
  (a one-row commit: about 145 us to 75 us here). An explicit CHECKPOINT
  or VACUUM shrinks it. tests/live_io.c injects faults into a store's
  first commit (the log's growth included) and into autocommit inserts.
- Windows: rows already in window order skip the sort; plain-column
  inputs are read directly; INTEGER programs read window, group, slot and
  output cells and aggregates (val - LAG(val), SUM(a) * 2).
- Derived tables, recursive queries and key-ordered scans stream rows
  into their consumers; derived rows are carved from blocks.
- Python module: executemany looks its statement up once.
- tests/fast_paths.py compares each path with SQLite or with the
  interpreter: random predicates, aggregates, joins, top-N, IN queries,
  insert, update and savepoint scripts, and errors.

# 0.99.1 — conformance metadata

- information_schema views of conformance (SQL:2023 Part 11):
  `sql_features` (feature and subfeature identifiers and names, whether
  supported, comments), `sql_parts`, `sql_implementation_info` (DBMS
  NAME, DBMS VERSION from DB_VERSION, IDENTIFIER CASE, TRANSACTION
  CAPABLE, DEFAULT TRANSACTION ISOLATION, NULL COLLATION, CATALOG NAME)
  and `sql_sizing` (the limits, the statement size from the database's
  configuration). The data is a table in information_schema.c.
- tests/conformance.py: the views' consistency, a probe statement for
  supported features, and statements that must fail for some unsupported
  ones.

# 0.99.0 — functions with SQL/PSM bodies

- `CREATE FUNCTION ... RETURNS type [characteristics] <SQL/PSM
  statement>`: a function body may be a compound statement (or any
  SQL/PSM statement) with `RETURN value` statements, besides the inlined
  `RETURN value` form. Calls run the routine interpreter with the
  arguments assigned to the parameters; the RETURN value is assigned to
  the result type; no RETURN fails with 2F005; CREATE FUNCTION compiles
  every statement and refuses a body without RETURN.
- Each call site keeps the compiled function until its statement resets
  (`db_call_t.cache`, freed by `db_reset`), so per-row calls cost a few
  microseconds; a busy cache (recursion) gets a fresh run.
- Functions change no data: CREATE FUNCTION refuses data change
  statements, and while one runs, data changes fail with 2F002 even in
  procedures it calls (`db->function_depth`, checked in
  check_execution). CALL is no longer blocked by open readers; what it
  runs is checked statement by statement.
- Fixed (from 0.97.0): when recording a privilege a nested query needs
  ran out of memory, only the outermost statement's failure was noticed,
  so the statement could run unchecked; every nested statement's is now.
  The C allocation sweeps found it.
- tests/routines.py runs every random program as a function too, alone
  and once per row of a query, and adds function rules (recursion,
  handlers, 2F005, 2F002, privileges, persistence, the CLI).

# 0.98.0 — procedures and SQL/PSM

- SQL-invoked procedures (SQL:2023 11.60, 11.62, 15.1): `CREATE [OR
  REPLACE] PROCEDURE` with IN, OUT and INOUT parameters and the routine
  characteristics, `DROP PROCEDURE`, `CALL`. CALL returns one row of the
  final OUT and INOUT values; it is one statement, atomic in autocommit
  and undone as a whole when it fails in a transaction. Calls nest 32
  deep and may recurse; triggers may CALL procedures.
- SQL/PSM bodies (Part 4): `BEGIN [[NOT] ATOMIC] ... END` with labels,
  variables with defaults, conditions, cursors and handlers; `SET` of one
  variable or a row, `SELECT ... INTO`, data change statements, `IF`,
  both `CASE` statements, `LOOP`, `WHILE`, `REPEAT`, `FOR`, `LEAVE`,
  `ITERATE`, `OPEN`, `FETCH`, `CLOSE`, `SIGNAL`, `RESIGNAL` and `GET
  [CURRENT | STACKED] DIAGNOSTICS`. CONTINUE, EXIT and UNDO handlers are
  chosen as the standard says: the innermost block with one, its most
  specific; they run in their block's context. New SQLSTATEs: 20000,
  0K000, 0Z002, 35000, 2F002, 2F004; 21000 and 24000 for INTO and cursors.
- Routine variables are a new leaf, `OP_VARIABLE`: a name no column
  binds in a routine's statement resolves to a frame slot (plan.c
  `routine_variable`), innermost scope first, so columns hide variables;
  the planner treats it as a value fixed for one execution, so index
  lookups and fast filters use it. Nested queries share the scope;
  function and view bodies do not.
- The interpreter is routine.c: a CALL reads the stored text again
  (sql.c parses it into `db_psm_t` nodes), compiles each statement when
  first reached, and reads FOR and cursor queries whole when they open.
  CREATE PROCEDURE compiles every statement first, so errors appear then.
- Data access characteristics are enforced when stated; the body runs
  with its schema owner's privileges; `GRANT EXECUTE ON PROCEDURE`.
- `information_schema.routines` reports `PROCEDURE`, and `parameters`
  each parameter's mode.
- The CLI keeps a procedure's, function's or trigger's `BEGIN ... END`
  together, with IF, LOOP, WHILE, REPEAT, FOR and CASE inside it.
- tests/routines.py: random procedures run against a Python interpreter
  of the same program (handlers, loops, shadowing, nested calls), plus
  133 rule checks; also under the sanitizers.

# 0.97.0 — roles and privileges

- Roles and privileges (SQL:2023 4.41, 12.1-12.7, 19.2-19.3): `CREATE
  ROLE [WITH ADMIN ...]`, `DROP ROLE`, `GRANT`/`REVOKE` of roles (ADMIN
  OPTION) and of privileges (GRANT OPTION) with `GRANTED BY
  CURRENT_USER | CURRENT_ROLE` and `RESTRICT | CASCADE`; SELECT, INSERT,
  UPDATE and REFERENCES on tables, views or listed columns, DELETE and
  TRIGGER on tables and views, USAGE on sequences and domains, EXECUTE
  on functions, ALL PRIVILEGES. Grants must rest on a chain of grant
  options from the object's owner: REVOKE RESTRICT refuses to strand
  any (2BP01), CASCADE and DROP ROLE revoke the stranded ones.
- Who holds what: `dsadb`, the session's first user, holds everything;
  a schema's AUTHORIZATION owns it and its objects, and alone creates,
  changes and drops objects in it; `public` is `dsadb`'s. A session has
  its user's, PUBLIC's and its current role's privileges (with the roles
  that role contains). `SET ROLE` checks the role is applicable to the
  user (0P000); `SET SESSION AUTHORIZATION` drops the role.
- Every statement records what it needs while it is compiled
  (`db_require`; columns read, columns written, DELETE, REFERENCES,
  TRIGGER, USAGE, EXECUTE) and is checked when it runs, once per change
  of grants or session (`auth_serial`). Stored definitions — views,
  function bodies, triggers, assertions, domain constraints — are
  checked as their schema's owner (definer's rights).
- New status `DB_DENIED` (-16, SQLSTATE 42501); 0L000 invalid grantor,
  0LP01 invalid grant operation, 42939 reserved role names.
- Roles, role authorizations and grants are three hidden tables
  (`.roles`, `.members`, `.grants`) that only internal SQL may name, so
  they are transactional and persist in snapshots, live logs and paged
  reads with no format change. Dropping an object revokes its
  privileges; renaming it or a column carries them along, atomically
  with the change.
- information_schema: `table_privileges`, `column_privileges`,
  `usage_privileges`, `routine_privileges`, `role_table_grants`,
  `applicable_roles`, `enabled_roles`,
  `administrable_role_authorizations`; the other views list only what
  the session owns or holds a privilege on.
- `CREATE SCHEMA` takes GRANT schema elements.
- tests/privileges.py: a model of grants, roles and sessions checked
  against random workloads (every probe denied or allowed as the model
  says, every privilege view equal to the model's), plus 261 rule
  checks; it runs under the sanitizers too.

# 0.96.0 — arrays and multisets

- Collection types (4.10): `type ARRAY[n]` and `type MULTISET` for
  columns, domains, CAST targets, function parameters and results. A
  value's type is `DB_ARRAY` or `DB_MULTISET` plus its element type; the
  value is a portable encoding in `u.basic.text` (count, then a tag and
  bytes per element; multisets kept sorted), so it is stored, spilled,
  logged, snapshotted and paged like a string (`collection.c`). Columns
  record their maximum cardinality (`db_column_t.cardinality`); the
  snapshot and live formats gain it after the column type.
- Constructors `ARRAY[...]`, `MULTISET[...]`, `ARRAY(query)`,
  `MULTISET(query)`; `a[i]`, `CARDINALITY`, `ARRAY_MAX_CARDINALITY` (the
  declared maximum, NULL or not), `TRIM_ARRAY`, array `||`, element-wise
  CAST; `MULTISET UNION/INTERSECT/EXCEPT [ALL|DISTINCT]`, `SET`, `ELEMENT`,
  `MEMBER OF`, `SUBMULTISET OF`, `IS A SET`, `IS EMPTY`.
- Three-valued `=` and `<>`: arrays by position, multisets by any pairing
  of their elements (`MULTISET[1, NULL] = MULTISET[1, 2]` is unknown);
  ordering comparisons refused; grouping, DISTINCT, set operations, keys,
  indexes and ORDER BY compare collections as values.
- Store assignment converts each element and checks the maximum
  (2202F); `SET a[i] = v` in UPDATE and ON CONFLICT DO UPDATE (2200E for
  a NULL array or position, 2202E outside 1 to the maximum); MERGE
  refuses it. `ALTER COLUMN ... SET DATA TYPE` keeps the new maximum.
- `UNNEST(c, ...) [WITH ORDINALITY]` in FROM, read as a derived table
  over `generate_series` that evaluates each operand once; lateral after
  a comma, CROSS, INNER or LEFT JOIN, and reading only enclosing queries
  after RIGHT, FULL or NATURAL JOIN. Errors point into the operands as
  written.
- Derived tables in FROM read the columns of enclosing queries (7.6);
  they reported an unknown column before. The first FROM item's
  references (`left_refs`) are evaluated when the statement starts, a
  later item's as LATERAL references that skip the FROM clause
  (`join.enclosing`). Types that depend on outer references now reach
  FROM items nested two or more queries deep (`retype_nested`,
  `db_slot_type`); a nested LATERAL reading two levels out returned
  untyped columns, which crashed the Python module.
- Aggregates `ARRAY_AGG(v [ORDER BY ...])`, which keeps NULL elements,
  `COLLECT`, `FUSION` and `INTERSECTION`, with FILTER.
- information_schema: `data_type` `ARRAY` or `MULTISET`;
  `columns.maximum_cardinality` and `columns.dtd_identifier` (two new
  columns at the end); the `element_types` view.
- C API: `db_bind_collection`, `db_collection_size`,
  `db_collection_next`; DB_ARRAY and DB_MULTISET in `db_type_t`. Python:
  lists bind as arrays (they raised TypeError before) and
  `collections.Counter` as multisets; collections come back as lists.
- Fixed: spilled sorts could not read back a collection value; TYPEOF
  read past its name table for zoned types.
- SQLSTATEs 2202E, 2200E, 2202F, 21000 for the collection errors.
- `tests/collection_types.py`: 200 random rounds against a Python model,
  spilled sorts and reopened databases included, and the rules;
  `tests/correlated.py` and `test_db.c` now expect derived tables to read
  enclosing queries.

# 0.95.0 — schemas

- Schemas: `CREATE SCHEMA [IF NOT EXISTS] {name [AUTHORIZATION user] |
  AUTHORIZATION user} [DEFAULT CHARACTER SET set] [element ...]` (11.1),
  whose CREATE elements run in the new schema in one transaction with it;
  `DROP SCHEMA [IF EXISTS] name [RESTRICT | CASCADE]` (11.2); `SET SCHEMA`
  (19.6) and `CURRENT_SCHEMA`; `information_schema.schemata`.
- Catalog keys: an object of schema s is keyed `s.name`, one of public by
  its bare name, schema s itself is the entry `s.` (`SCHEMA owner`), so
  the journal, snapshots, the live log and the paged reader keep schemas
  without a format change (`schema.c`).
- Qualified names everywhere a schema object is named (`qualified_name`,
  `relation_name`, `object_name` in sql.c), columns `s.t.c` and
  `dsadb.s.t.c`, `s.t.*`, calls `s.f(...)`, domains `s.d`, `NEXT VALUE FOR
  s.q` and `nextval('s.q')`, triggers `ON s.t`; default aliases, implicit
  constraint names and result column names use bare names.
- Unqualified names resolve in the default schema, then public: the
  session's (SET SCHEMA), or a stored definition's own schema, through
  `db_scope_enter` at every place a definition is read again (views,
  function bodies and signatures, triggers, assertions, domains, CHECK
  and generation expressions, rule statements). WITH queries and
  transition tables still come first.
- Statements whose names were resolved through the default schema, or
  that name a schema, are prepared again after SET SCHEMA or a catalog
  change in a schema (`resolution_serial`); so are statements reading
  CURRENT_SCHEMA, CURRENT_USER and kin after SET SCHEMA, SET SESSION
  AUTHORIZATION or SET ROLE (they returned the old value before).
- New names cannot contain `.`, which now separates a schema from its
  object in catalog keys (tests/catalog.py renamed its `"T.1"` table). A
  table named with a `.` by an earlier version still works, but
  information_schema reads the part before the `.` as its schema.
- Cursor tables live in MODULE, so cursors work under any default schema.
- SQLSTATEs 3F000 (unknown schema), 3D000 (unknown catalog), 42P06
  (schema exists), 2BP01 (schema not empty).
- `tests/schemas.py`: 200 random rounds against SQLite with one attached
  database per schema, reopened from the live log, snapshots and the
  paged reader; and the rules.

# 0.94.0 — session statements

- `SET TRANSACTION` with no transaction open sets the next transaction's
  access mode (`db->next_access_mode`), used by the next BEGIN or the
  next autocommit statement, then forgotten. It was an error.
- `SET SESSION AUTHORIZATION 'user' | name`, `SET ROLE name | NONE`:
  CURRENT_USER, SESSION_USER and CURRENT_ROLE report them.
- `DECLARE c CURSOR FOR stmt` over a PREPAREd statement (dynamic cursors).
- A READ ONLY transaction may create, change and drop temporary tables
  (SQL:2023 14.11 and kin: the access mode guards persistent data), so
  OPEN works in one; it failed with 25006. Only statements that start a
  transaction use up a mode set by SET TRANSACTION.
- Tests in `ddl_extras.py` and `cursors.py`.

# 0.93.0 — cursors

- `DECLARE CURSOR` (SENSITIVE/INSENSITIVE/ASENSITIVE, [NO] SCROLL, WITH[OUT]
  HOLD, WITH[OUT] RETURN, FOR READ ONLY / FOR UPDATE [OF ...]), `OPEN`,
  `FETCH` (NEXT, PRIOR, FIRST, LAST, ABSOLUTE n, RELATIVE n, FORWARD
  [n|ALL], BACKWARD [n|ALL], n, ALL; FROM or IN), `MOVE`, `CLOSE name |
  ALL`, `UPDATE`/`DELETE ... WHERE CURRENT OF`.
- OPEN materializes the query into a hidden local temporary table ("dsadb
  cursor <name>", left out of information_schema) whose ROW_IDs are row
  positions, with the base table's ROW_ID first for updatable queries
  (`SELECT ROW_ID(), ...` when that prepares over one stored table).
  FETCH is prepared as a query over that table with two hidden
  parameters bound per execution (`bind_cursor`); a FETCH that does not
  run keeps the position. WHERE CURRENT OF parses as `ROW_ID() = ?` with
  a hidden parameter.
- COMMIT closes cursors without HOLD, ROLLBACK all (`db_close_cursors`).
  SQLSTATEs 34000, 24000, 42P03.
- Tests: `tests/cursors.py` (random walks with every orientation against
  a model of the standard's positions, positioned UPDATE and DELETE,
  states, scrolling, COMMIT/ROLLBACK, WITH HOLD, updatability, cached
  FETCH statements).

# 0.92.0 — time zones

- `DB_TIME_TZ` and `DB_TIMESTAMP_TZ`: TIME/TIMESTAMP [(p)] WITH TIME ZONE,
  TIMETZ, TIMESTAMPTZ. u.temporal holds the UTC instant; the displacement
  in minutes is `db_value_t.zone`, in the padding beside the type (the
  value stays 32 bytes). Snapshots and the live log write the instant and
  two bytes of displacement; spill files write the displacement after the
  instant.
- Literals and bindings with a displacement are zoned (`db_temporal_zoned`);
  parsing, formatting (`+HH:MM`), precision and EXTRACT (local fields,
  TIMEZONE_HOUR, TIMEZONE_MINUTE, EPOCH of the instant).
- `AT TIME ZONE interval | 'text'` and `AT LOCAL` (OP_AT_ZONE, binding
  tighter than arithmetic); `SET TIME ZONE LOCAL | interval | 'text'`
  (`db->session_zone`).
- Conversions through the session's zone: CAST, store assignment
  (`db_copy_cell`), clock defaults (`db_clock_value`); `db_can_assign_type`
  accepts them, `db_comparable_types` keeps comparisons and unification
  to one kind. Interval arithmetic keeps zones; differences use instants.
- Keys, hashing and sorting by instant; information_schema reports `time
  with time zone` and `timestamp with time zone`.
- Tests: `tests/time_zones.py` (random instants in random zones against
  Python's datetime: ordering, cross-zone equality, AT TIME ZONE, EXTRACT,
  session zones, arithmetic, grouping, TIME WITH TIME ZONE, spills, live
  log, snapshots, paged reader; rules and errors).

# 0.91.0 — binary strings, dynamic SQL

- `DB_BINARY`: BINARY(n), BINARY VARYING(n), VARBINARY(n), BINARY LARGE
  OBJECT / BLOB [(n K|M|G)], BYTEA; `X'...'` literals. Stored like TEXT
  (`db_is_string`) in rows, snapshots (cell tag unchanged, width flags
  reused), the live log, spill files and result vectors; compared octet
  by octet; hashed for joins, grouping and keys. Store assignment pads
  BINARY(n) with X'00' and cuts only excess X'00' octets (22001
  otherwise); CAST cuts to the length.
- Binary operations: ||, CONCAT, OCTET_LENGTH, CHAR_LENGTH, BIT_LENGTH,
  SUBSTRING, LEFT, RIGHT, POSITION, OVERLAY, TRIM (X'00' or one octet),
  LTRIM/RTRIM/BTRIM with octet sets, HEX, `ENCODE(binary, 'hex' |
  'base64')`, `DECODE(text, 'hex' | 'base64')`, CAST to and from text as
  UTF-8 (22021 for invalid UTF-8), TYPEOF 'binary'.
- C API: `db_bind_blob`. Python: bytes, bytearray and memoryview bind as
  binary strings and binary results are bytes. CLI: `X'...'`.
  information_schema: binary, binary varying, binary large object, with
  X'...' defaults.
- `PREPARE name FROM 'text'` / `PREPARE name [(types)] AS statement`,
  `EXECUTE name [USING values]`, `EXECUTE IMMEDIATE 'text'`, `DEALLOCATE
  [PREPARE] name | ALL`. EXECUTE prepares the named text in place
  (`prepare_dynamic`), binds USING's values (evaluated as one VALUES row),
  and records `db->prepared_serial`; a later PREPARE or DEALLOCATE makes
  it stale ("prepare again"). SQLSTATEs 26000 and 07001. The Python
  module prepares a cached statement again when its parameter count no
  longer matches.
- Tests: `tests/binary.py` (random BLOB tables against SQLite, a binary
  primary key with upserts through the live log, snapshots and the paged
  reader, the standard's rules, ENCODE/DECODE against Python's codecs),
  `tests/dynamic.py` (statements run directly, through EXECUTE ... USING
  and EXECUTE IMMEDIATE against SQLite; naming, staleness, nesting,
  transactions, readers), and a C test of `db_bind_blob` with allocation
  failures.

# 0.90.0 — temporary tables, column type changes, paged probes

- Temporary tables: `CREATE {GLOBAL | LOCAL} TEMPORARY TABLE`, `CREATE
  TEMP[ORARY] TABLE`, `DECLARE LOCAL TEMPORARY TABLE [MODULE.]name`, with
  `ON COMMIT {DELETE | PRESERVE} ROWS` (defaults: DELETE for GLOBAL and
  LOCAL, PRESERVE for TEMP). Never persisted (snapshot, live log,
  checkpoint and identity values skip them); a commit that changed only
  temporary tables writes nothing. DELETE ROWS tables are emptied at
  COMMIT and after autocommit statements (`db_clear_table`). Views,
  triggers and assertions cannot read them (`db->defining` during
  definition), triggers cannot be defined on them, foreign keys cannot
  join them to permanent tables. `information_schema.tables.table_type`
  reports GLOBAL or LOCAL TEMPORARY.
- `ALTER COLUMN ... SET DATA TYPE` (also `TYPE`): values and the default
  converted by assignment, CAST between kinds (`db_convert_value`,
  `db_convert_allowed`); CHECK constraints and generated columns
  recompiled and checked; key, index, foreign key, identity, generated,
  period and domain columns refused. Journaled (rollback swaps the row
  versions back) and logged (tag 11, action 5, with the new column
  definition).
- `ALTER COLUMN ... DROP EXPRESSION [IF EXISTS]` (action 6).
- `DROP COLUMN ... RESTRICT | CASCADE`: views and triggers that no longer
  compile are refused or dropped (a view's `*` depends on every column);
  CASCADE first drops the CHECK and UNIQUE constraints, indexes and
  foreign keys using the column. Column changes may now follow dropped
  constraints and indexes of the same table in a transaction.
- `CHECK (...) [NOT] ENFORCED` (F492): a NOT ENFORCED condition is stored
  after the comment `/* NOT ENFORCED */`, parsed but never checked;
  `information_schema.table_constraints.enforced`. FOREIGN KEY, UNIQUE
  and PRIMARY KEY accept ENFORCED only.
- `SET SESSION CHARACTERISTICS AS TRANSACTION ...`: the access mode of
  later transactions and autocommit statements.
- Character type spellings: NCHAR, NATIONAL CHAR[ACTER] [VARYING],
  NVARCHAR, CHAR VARYING, CLOB, NCLOB, CHAR[ACTER] LARGE OBJECT with
  `(n [K|M|G|T|P] [CHARACTERS|OCTETS])`, `CHARACTERS` widths, `CHARACTER
  SET` (Unicode sets only).
- VARCHAR store assignment cuts excess trailing spaces (9.2) instead of
  failing, like CHAR.
- `information_schema.columns`: is_identity, identity_generation,
  is_generated, generation_expression.
- Paged snapshot reader: primary key join probes through the decoded block
  cache (`db_disk_probe`), IN lists restricted to their blocks and rows
  (`block_window`), automatic indexes for correlated subqueries over a
  copy of the needed columns (`db_disk_copy_rows`), and the ascending
  top-N stop before a block past the limit (`db_top_n_settled`).
- Tests: `tests/paged_probes.py` (paged readers with 64 MB and 300 KB
  budgets against resident copies, three key layouts),
  `tests/temporary.py` (TEMP tables against SQLite, a model of DELETE
  ROWS, persistence, restrictions), `tests/ddl_extras.py` (the schema
  statements above; SET DATA TYPE randomized against CAST).

# 0.89.0 — the complete benchmark, primary key order, faster expressions

- `bench/complete.py` (`nix run .#benchmark-complete`, `make
  bench-complete`): every workload against DSADB in memory, DSADB as a
  paged snapshot reader, SQLite in memory and on a read-only file,
  PostgreSQL and MariaDB, in one run with verified results: load, key
  access, scans, grouping, DISTINCT, sorting, joins, subqueries, windows,
  set operations, strings, writes, durable commits, concurrent readers,
  opening, the native harness. Writes `report.html`, `summary.md`,
  `summary.csv` and `results.jsonl`. `bench/complete.sh` starts private
  servers (`servers.sh` mode `complete`) and falls back to the embedded
  engines when they cannot start.
- Ordered key view of INTEGER and BIGINT primary keys (`keyorder.c`):
  built on first use, extended by `db_note_key`, merged and rebuilt
  lazily, dropped on TRUNCATE and layout changes, checked by the
  integrity check. Key ranges of any length and one-sided ranges read
  their rows through it (SELECT, UPDATE, DELETE), and ORDER BY the key
  under a row limit stops after the limit (`TOP-N IN PRIMARY KEY ORDER`).
- INTEGER programs (value.c): arithmetic, comparisons, logic, IS tests,
  ABS, MOD, NULLIF, CASE and COALESCE over INTEGER and BOOLEAN values run
  on machine integers; other values fall back to the interpreter.
- Computed join keys: `right_column = expression of earlier columns`
  probes a hash join or the right primary key with the expression's
  value, computed once per prefix into a hidden joined-row slot.
- Sorts skip input that is already in order.
- Python module: `Connection.save(path)`, `timeout` (connect argument and
  attribute; CANCELLED with SQLSTATE 57014) and `integrity_check()`.
- Tests: `tests/key_order.py` (random workloads with out-of-order keys,
  deletes, key updates, rollbacks, savepoints and TRUNCATE against SQLite),
  `tests/evaluation.py` (INTEGER programs against the interpreter and
  SQLite; computed-key joins of every kind against SQLite), a C test with
  allocation failures throughout the key view, and module tests.

# 0.88.0 — SQLSTATE codes, hybrid hash grouping

- SQLSTATE for every failure (SQL:2023 24.1): `db_error_t.sqlstate`,
  `db_status_sqlstate`, `dsadb.Error.sqlstate` and the CLI's error line.
  Codes come from the status and the failure's message (`sqlstate.c`);
  `SIGNAL SQLSTATE` in triggers reports its own code (`db_fail_state`).
- Hybrid hash aggregation: GROUP BY without ordered or DISTINCT aggregates
  hashes groups within the sort memory target and sorts only the rows of
  groups that do not fit (`hybrid_build`, `hybrid_next`), streaming groups
  when no ORDER BY or DISTINCT applies. EXPLAIN shows `HYBRID HASH GROUP`.
- A sorted DISTINCT drops repeats in a bounded set first (counted in the
  sort statistics as removed duplicates) and skips its sort when the set
  held every row and no ORDER BY applies.
- The default sort target is capped at 64 MiB instead of 1 MiB.
- The Python module raises its own failures (parameter counts, a closed
  connection) as `dsadb.Error` with `code`, `status` and `sqlstate`.
- Tests: `tests/sqlstate.py`, `tests/grouping_budget.py` (GROUP BY and
  DISTINCT against SQLite under budgets from one byte to unbounded, on
  resident tables, joins and paged snapshots) and allocation-failure
  sweeps of the new paths.

# 0.87.0 — extended CASE, row values, hypothetical set functions

- Extended simple CASE (F262, F263): WHEN operands that are predicates on
  the CASE operand (`WHEN < 5`, `WHEN BETWEEN 1 AND 3`, `WHEN IS NULL`,
  `WHEN NOT LIKE 'a%'`, `WHEN IN (SELECT ...)`, `WHEN > ANY (...)`) and
  comma lists of operands. The operand is evaluated once: new
  `OP_EXTENDED_CASE`, whose predicates read it through `OP_CASE_VALUE`
  (an operand stack in the statement; GROUP BY rewriting and window
  phases keep the reference).
- Row values: `(a, b) IS [NOT] NULL`; comparisons with a row subquery
  (`SOURCE_SCALAR` with a row width); `= ANY | SOME` and `<> ALL` with a
  row subquery. Fixed the correlation operands of row subqueries.
- Multiple column assignment (T641) in UPDATE, MERGE and ON CONFLICT DO
  UPDATE: row value constructors, `ROW (...)` and row subqueries
  (`db_derived_t.field`; per-field copies bind the first copy's
  parameters through `clone_of`).
- Hypothetical set functions (T612): RANK, DENSE_RANK, PERCENT_RANK and
  CUME_DIST (args) WITHIN GROUP (ORDER BY ...), with FILTER, as ordered
  aggregates whose group run also sorts the hypothetical row.
- CREATE [OR REPLACE] RECURSIVE VIEW; `JOIN ... USING (...) AS name`
  (F404); NTH_VALUE ... FROM LAST; SUBSTRING ... SIMILAR ... ESCAPE (T581);
  USING CHARACTERS | OCTETS in CHAR_LENGTH, POSITION, SUBSTRING and
  OVERLAY; SINH, COSH, TANH; CURRENT_TIMESTAMP (p) and kin; nested
  bracketed comments (also in the CLI); the UNKNOWN literal and DEFAULT
  UNKNOWN; U& identifiers with UESCAPE; delta tables without a
  correlation name.
- SIMILAR TO compiles a pattern once and can run it over many texts.
- The Python module prepares a stale cached statement again after a
  schema change instead of raising "prepare again".
- Test the new syntax against SQLite and Python models
  (`tests/syntax_extras.py`, part of `make test-python`) and every new path
  under allocation failure (`test_syntax_extras`).

# 0.86.0 — lower latency: Python module, fast filters, cached page blocks

- Add the `dsadb` CPython extension (`make python`, `nix build
  .#dsadb-python`): `connect()` in memory, on a paged snapshot, a loaded
  snapshot or a live directory (optionally as a paged reader);
  `execute`, `executemany`, `changes`, `in_transaction`, `set_clock`,
  `close`; prepared statements cached by SQL text; Python types both
  ways. The benchmark adapters use it, or ctypes with
  `DSADB_ADAPTER=ctypes`.
- Filters that are conjunctions of up to four INTEGER comparisons,
  BETWEEN [SYMMETRIC] and IS [NOT] NULL skip the expression interpreter
  (`db_test`), in SELECT, UPDATE, DELETE and INSTEAD OF collection.
  Comparisons and arithmetic of two INTEGERs skip the type dispatch.
- One INTEGER aggregate (COUNT, SUM, MIN, MAX) or COUNT(*) over one
  resident table reads the candidate rows directly under a WHERE, key
  ranges, point lookups and index probes.
- Sorting, grouping and DISTINCT order rows by up to eight INTEGER keys
  with stable radix passes (`radix_run`) and by other keys with a merge
  sort of pointers (`db_sort_records`), then move each row once, instead
  of a byte-wise heap sort of the rows: GROUP BY over 1,000 rows went
  from 655 to 104 µs.
- A single INTEGER aggregate over a paged table reads rows straight from
  the page cursor.
- Key range probes keep ascending slots unsorted instead of sorting them.
- Paged readers keep decoded blocks: key lookups confined to two blocks
  at once, and whole-table scans from a block's second read when the
  table fits a quarter of the memory limit. Unpinned blocks leave above
  that quarter or when a query needs the memory. A paged point read went
  from 41 µs to 0.37 µs.
- Test the fast paths against SQLite and against the interpreter, the
  module's types, errors and sources, and paged reads under three memory
  limits with ordered, shuffled, keyless and text-heavy blocks, reverse
  scans and live edits (tests/fast_paths.py, tests/python_module.py); the
  sanitizer runs both. C sweeps fail every allocation of cached reads,
  hold a block pinned while others load, trim and release, and exhaust
  the budget mid-decode; fallbacks must leave no error behind.

# 0.85.0 — DROP ... RESTRICT and CASCADE, DEFAULT in MERGE

- `DROP TABLE` and `DROP VIEW ... RESTRICT | CASCADE`: RESTRICT refuses
  while a view or a trigger that no longer compiles without the object, a
  trigger of a dropped view, an assertion or another table's foreign key
  needs it; CASCADE drops them (foreign keys as constraints) in the same
  statement. A drop without behavior keeps the earlier rules.
- DEFAULT in MERGE's UPDATE SET and INSERT VALUES: the column default,
  identity or generated value.
- Fix: an assertion scan that ran out of memory reported that a table was
  used by an assertion; it now reports the memory error.
- Test the drops, chains of views, triggers, persistence and allocation
  failures (tests/drop_behavior.py, C sweeps) and mutation-test them.

# 0.84.0 — system-versioned tables

- Add system-versioned tables (SQL:2011 T180): `GENERATED ALWAYS AS ROW
  START` and `ROW END` TIMESTAMP columns, `PERIOD FOR SYSTEM_TIME (start,
  end)` and `WITH SYSTEM VERSIONING`. INSERT, UPDATE, DELETE, MERGE,
  upserts, FOR PORTION OF and referential actions keep the versions they
  replace, ending at the transaction's time, in a hidden table
  `name$history`; a version that began in the same transaction is not
  kept, and one that began later than the transaction is an error.
- Add `FOR SYSTEM_TIME AS OF`, `FROM ... TO`, `BETWEEN [ASYMMETRIC |
  SYMMETRIC] ... AND` and `ALL` after a table in FROM and JOIN; bounds
  are constant dates or timestamps, parameters included.
- The history follows its table through RENAME and DROP, is read-only,
  and is hidden from the information schema; names ending in `$history`
  are reserved. A versioned table's columns cannot change, it cannot be
  truncated, and its name has at most 55 bytes. CREATE TABLE LIKE copies
  row start and row end as plain columns. `information_schema.periods`
  lists SYSTEM_TIME.
- Add `db_set_clock()` to fix the UTC clock that CURRENT_TIMESTAMP and
  system versioning read.
- Fix: upserts (`ON CONFLICT ... DO UPDATE`) did not check WITHOUT
  OVERLAPS keys.
- Fix: DEFAULT for a NOT NULL generated column in INSERT, UPDATE and
  MERGE failed with a NOT NULL error.
- Storage: no format change. Row start and row end are generated columns
  stored with the texts `ROW START` and `ROW END`; the history is an
  ordinary table. Older readers load such databases but cannot prepare
  writes to versioned tables.
- Compare random changes and transactions at set times, and random
  FOR SYSTEM_TIME queries, with a Python model of every version
  (tests/versioning.py); test persistence, allocation failures in C and
  mutation-test the new code.

# 0.83.0 — UPDATE and DELETE FOR PORTION OF, correlation names

- Add `UPDATE t FOR PORTION OF period FROM start TO end SET ...` and
  `DELETE FROM t FOR PORTION OF period FROM start TO end` (SQL:2011 T181):
  rows meeting the WHERE clause whose period overlaps [start, end) are
  narrowed to it and updated, or deleted, and the parts of their periods
  outside the bounds are inserted back with the old values.
- Leftovers go through BEFORE INSERT triggers, generated columns, CHECK
  constraints, keys, foreign keys and AFTER INSERT triggers; the statement
  fires INSERT statement triggers and UPDATE OF triggers on the period's
  columns. Counts, RETURNING and delta tables report the changed rows
  only.
- Bounds are constant expressions (parameters allowed) of the period's
  type, read once per execution; NULL or start >= end is DB_RANGE. SET
  cannot assign the period's columns; views are refused.
- Add correlation names to UPDATE and DELETE: `UPDATE t [AS] x SET ...`,
  `DELETE FROM t [AS] x ...`, through views and INSTEAD OF triggers too.
- Compare random FOR PORTION OF statements, with and without a WITHOUT
  OVERLAPS key, with a Python model (tests/portions.py), and test
  triggers, keys, rollback, parameters and persistence, allocation
  failures in C and mutation testing.

# 0.82.0 — application-time periods and WITHOUT OVERLAPS

- Add `PERIOD FOR name (start, end)` to CREATE TABLE (SQL:2011 T181): two
  DATE columns or two TIMESTAMP columns of one precision, made NOT NULL,
  with start < end checked on every insert and update. At most one per
  table; its columns cannot be dropped or made nullable, and DROP COLUMN of
  other columns keeps it (and its undo puts it back).
- Add `WITHOUT OVERLAPS` as the last part of a PRIMARY KEY or UNIQUE
  constraint, in CREATE TABLE and ALTER TABLE ADD CONSTRAINT: rows with
  equal key columns must have periods that do not overlap. Each INSERT,
  UPDATE and MERGE is checked when complete, referential actions included;
  ADD CONSTRAINT checks the rows already there. Foreign keys and ON
  CONFLICT targets cannot use such keys.
- Add the period predicates (T502): OVERLAPS, EQUALS, CONTAINS (a period
  or a point), PRECEDES, SUCCEEDS, IMMEDIATELY PRECEDES and IMMEDIATELY
  SUCCEEDS between a period name, `alias.name`, or `PERIOD (start, end)`,
  with half-open semantics and UNKNOWN for NULL bounds. `PERIOD (a, b)`
  with a >= b is a range error.
- Add `information_schema.periods`.
- Storage: bit 29 of the constraint word announces the period (its name,
  start and end column numbers) after the INTEGER key's name, and bit 3 of
  a UNIQUE entry's flag byte marks WITHOUT OVERLAPS (table images and WAL
  tag 13). Older readers reject both.
- Behaviour change: `contains`, `equals`, `precedes`, `succeeds`,
  `immediately` and `overlaps` after a column name now start a period
  predicate; a column named like a period predicate keyword needs quotes
  in that position.
- Test the predicates against a Python model and WITHOUT OVERLAPS keys
  against a model of random inserts, updates and deletes
  (tests/periods.py), with persistence, stored-image checks, allocation
  failures in C and mutation tests of the new code.

# 0.81.0 — primary keys of any type, upserts on any key

- PRIMARY KEY accepts any columns of any types, as a column or table
  constraint (E141-03): a key other than one INTEGER or BIGINT column is a
  UNIQUE map flagged as the primary key, and its columns are NOT NULL.
  `CONSTRAINT name` names the key, INTEGER keys included.
- Add `ALTER TABLE ... ADD [CONSTRAINT name] PRIMARY KEY (columns)`, which
  makes the columns NOT NULL (undone on rollback), and DROP CONSTRAINT of
  such keys; DROP NOT NULL refuses key columns.
- `REFERENCES table` without columns references any primary key.
- `ON CONFLICT (columns)` takes a column list naming the integer key or any
  UNIQUE constraint or index; DO UPDATE without a target needs a primary
  key. PRIMARY KEY violations name the constraint.
- Storage: bit 2 of a UNIQUE entry's flag byte marks the primary key, and
  bit 28 of the constraint word announces the INTEGER key's name after the
  indexes (table images and WAL tag 13). Older readers reject both.
- Compare random statements on composite and TEXT keys, upserts and a
  cascading composite foreign key with SQLite (tests/primary_keys.py),
  test persistence and stored-image checks, sweep allocation failures in
  C, and mutation-test the new code.

# 0.80.0 — data change delta tables

- Add `{OLD | NEW | FINAL} TABLE (INSERT | UPDATE | DELETE | MERGE ...)
  AS name [(columns)]` in the FROM clause of a SELECT statement's
  outermost query (SQL:2023 7.6, <data change delta table>): the rows the
  change wrote (NEW), wrote and still holds once its AFTER triggers and
  referential actions are done (FINAL), or the rows as they were before
  it (OLD). OLD TABLE takes UPDATE, DELETE and MERGE; NEW and FINAL TABLE
  INSERT (upserts included), UPDATE and MERGE.
- The change and the query are one statement: the query's whole result is
  computed when it executes, in a transaction of its own in autocommit,
  and read back by db_next; any failure undoes the change. FINAL TABLE
  fails with DB_STATE when a returned row was changed or removed after the
  change.
- MERGE can return the rows it inserts, updates and deletes (for delta
  tables only); the upsert parse (`ON CONFLICT ...`) is shared.
- Fix: referential actions marked every column as set, so `UPDATE OF
  column` triggers fired for any action; they now fire only for the
  referencing columns.
- Paged databases refuse queries with delta tables.
- Compare random changes inside random queries with sqlite3's RETURNING,
  check MERGE against the rows before and after, and cover placement,
  prepared statements, persistence and memory limits
  (tests/delta_tables.py); sweep allocation failures in C;
  mutation-test the new code.

# 0.79.0 — LIKE, chained transactions and session values

- Add `LIKE source [{INCLUDING | EXCLUDING} {DEFAULTS | CONSTRAINTS |
  GENERATED | ALL}] ...` in CREATE TABLE (T171, T173): the columns of a
  table or view with types, domains and NOT NULL, and optionally own
  defaults, CHECK constraints and generation expressions.
- Add `COMMIT AND [NO] CHAIN` and `ROLLBACK AND [NO] CHAIN` (T261).
- Add CURRENT_USER, SESSION_USER, SYSTEM_USER, CURRENT_ROLE,
  CURRENT_SCHEMA and CURRENT_CATALOG.
- DROP TABLE, VIEW, SEQUENCE, FUNCTION, TRIGGER, DOMAIN and ASSERTION
  accept RESTRICT; CASCADE fails with DB_SYNTAX.
- CREATE TABLE no longer takes a domain's default for its columns when it
  is parsed: it borrows it when it runs, as before.
- Test copies of random column definitions through the information schema
  and the new statements (tests/table_like.py); mutation-test the code.

# 0.78.0 — Unicode normalization

- Add `NORMALIZE(text [, NFC | NFD | NFKC | NFKD])` and `text IS [NOT]
  [form] NORMALIZED` (SQL:2023 T061, UAX #15). Decompositions are stored
  in full as UTF-8 pools, combining classes as runs and primary
  composites as sorted pairs (src/unicode_norm.c, generated from Unicode
  15.1.0 by scripts/unicode_norm.py); Hangul is algorithmic.
- Compare every code point in all four forms, and random strings mixing
  starters, combining marks, Hangul and compatibility characters, with
  Python's unicodedata (tests/normalize.py); mutation-test the new code
  and sweep allocation failures in C.

# 0.77.0 — assertions

- Add `CREATE ASSERTION name CHECK (condition) [[NOT] DEFERRABLE]
  [INITIALLY {IMMEDIATE | DEFERRED}]` and `DROP ASSERTION [IF EXISTS]`
  (SQL:2023 F521): database-wide conditions that may read any tables,
  views and functions. The condition must hold at creation.
- A data change that wrote rows of a table an assertion reads (by name,
  directly or through views and functions) checks it when the outermost
  statement ends, in a transaction of its own in autocommit; a violation
  undoes the statement. Deferred assertions are checked at COMMIT, which
  rolls back on a violation; SET CONSTRAINTS takes assertions, ALL
  included, and checks what becomes immediate.
- DROP TABLE, DROP VIEW and ALTER TABLE ... RENAME refuse tables an
  assertion names. Assertions are stored like views (text `ASSERTION
  {NOT DEFERRABLE | DEFERRABLE INITIALLY IMMEDIATE | DEFERRABLE INITIALLY
  DEFERRED} CHECK (condition)`); readers check the form.
- Add `information_schema.assertions`; `check_constraints` lists
  assertions' conditions.
- Compare random assertions, statements, transactions and SET
  CONSTRAINTS with SQLite (tests/assertions.py), mutation-test the new
  code, and sweep allocation failures in C.

# 0.76.0 — the MATCH predicate

- Add `row MATCH [UNIQUE] [SIMPLE | PARTIAL | FULL] (query)` (SQL:2023
  F741, 8.13): referential matching of a row or value against a query's
  rows, never unknown. It reuses the row membership machinery: the query's
  rows are materialized and hashed once (again when correlated values
  change); matches without UNIQUE and without NULLs in the row are hash
  lookups, the others scan.
- Fix: `(a, b) IN (query)`, `UNIQUE (query)` and other predicate
  subqueries failed with "duplicate derived column name" when their select
  list repeated a name, as in `SELECT 1, 2`; their columns are now named
  by position.
- Compare random MATCH predicates, literal and correlated, with a Python
  model of 8.13 and with SQLite (tests/match_predicate.py), and
  mutation-test the new code.

# 0.75.0 — domains

- Add `CREATE DOMAIN name [AS] type [DEFAULT literal] [[CONSTRAINT name]
  {NOT NULL | NULL | CHECK (condition)}] ...` (SQL:2023 F251), where
  `VALUE` is the checked value. Domains type table columns, CAST targets
  and SQL-invoked function parameters and results; writes (INSERT,
  UPDATE, MERGE, ON CONFLICT, referential actions), casts, arguments and
  results are checked against the domain's constraints.
- Columns without a DEFAULT of their own take their domain's default,
  borrowed from the domain's catalog entry, so `ALTER DOMAIN ... SET
  DEFAULT` reaches them at once and ROLLBACK restores it.
- Add `ALTER DOMAIN` (F711): SET/DROP DEFAULT, SET/DROP NOT NULL, ADD
  [CONSTRAINT] CHECK (validated against every column of the domain), DROP
  CONSTRAINT [IF EXISTS] and RENAME CONSTRAINT. `DROP DOMAIN [IF EXISTS]
  name [RESTRICT]` refuses while a column or function uses the domain.
- `information_schema.domains` and `information_schema.domain_constraints`
  are new; `check_constraints` lists domain constraints;
  `information_schema.columns` gains `domain_catalog`, `domain_schema` and
  `domain_name`, and its `column_default` omits defaults a column takes
  from its domain.
- Storage: a column's type byte may carry bit 7, followed by the domain's
  name and whether its default is the domain's; a domain is stored like a
  view whose text starts with `DOMAIN `. Older readers reject both.
- Fix: an allocation failure while reading a stored function's signature
  was reported as a corrupt function.
- Compare random domains, writes, ALTER DOMAIN and casts with SQLite and
  across log replay, checkpoints and reopening (tests/domains.py),
  mutation-test the new code, and sweep allocation failures in C.

# 0.74.0 — MATCH_RECOGNIZE

- Add row pattern recognition in FROM (SQL:2016 R010): `MATCH_RECOGNIZE
  (PARTITION BY ... ORDER BY ... MEASURES ... {ONE ROW | ALL ROWS} PER
  MATCH ... AFTER MATCH SKIP ... PATTERN (...) SUBSET ... DEFINE ...)`.
  Patterns compile to a backtracking program (src/match.c) with
  alternation, grouping, greedy and reluctant quantifiers, anchors,
  PERMUTE and exclusions, matched in the standard's preference order; an
  empty iteration of an unbounded repetition is not repeated.
- DEFINE and MEASURES read pattern variables through FIRST, LAST, PREV,
  NEXT (also compound), CLASSIFIER, MATCH_NUMBER and COUNT, SUM, AVG, MIN
  and MAX, with RUNNING and FINAL semantics. They are rewritten into
  operand-less operators that locate rows of the match being built.
- ALL ROWS PER MATCH with SHOW or OMIT EMPTY MATCHES or WITH UNMATCHED
  ROWS; every AFTER MATCH SKIP option. The output is a derived table that
  joins, groups and can be used in views; EXPLAIN names it.
- Conditions that read only the tested row and its neighbours are cached
  per row and variable, which makes failing patterns several times faster.
- Fix: operators without operands inside CASE and COALESCE got a bogus
  child link in lazily evaluated programs.
- Compare random patterns, conditions and measures with an independent
  Python model (tests/match.py), mutation-test the matcher and parser, and
  sweep allocation failures in C.

# 0.73.0 — INSTEAD OF triggers

- Add `CREATE TRIGGER ... INSTEAD OF {INSERT | UPDATE | DELETE} ON view`
  (SQL:2023 T213): row triggers that replace a change to a view, so any
  view, grouped or joined, can take INSERT, UPDATE and DELETE. UPDATE and
  DELETE read the view as the statement's derived table and fire for each
  row their WHERE accepts, with OLD the row and UPDATE's NEW the row with
  the SET list applied; INSERT builds NEW rows of the view from VALUES or
  a query. All rows are computed before any trigger fires. RETURNING and
  the changed-row count work; the statement and its triggers are atomic.
- A trigger for the event takes precedence over automatic updating. Column
  lists, FOR EACH STATEMENT and transition tables are refused for INSTEAD
  OF triggers, and BEFORE and AFTER triggers stay on base tables.
- DROP VIEW drops a view's triggers; renaming keeps them. Statements
  prepared through a view fail with `DB_STATE` when an INSTEAD OF trigger
  for their event appears or goes.
- `information_schema.triggers` reports `INSTEAD OF`; `information_schema.
  views` gains `is_trigger_updatable`, `is_trigger_deletable` and
  `is_trigger_insertable_into`.
- Fix: a trigger definition whose parse failed before it began (out of
  memory) was freed with an uninitialized step count.
- Compare random INSTEAD OF triggers on filtered, grouped and joined views
  with SQLite (tests/instead.py), mutation-test the new code, and sweep
  allocation failures, prepared statements and log replay in C.

# 0.72.0 — updatable views and WITH CHECK OPTION

- INSERT, UPDATE and DELETE (with RETURNING) work through views that
  select columns or expressions from one table or updatable view, with an
  optional WHERE (SQL:2023 simply updatable views). Names map to the view's base
  expressions before binding, so index lookups and other plans see base
  columns; each level's condition joins the WHERE; INSERT without a column
  list fills the view's columns and others take their defaults; computed
  columns are read-only. Views over views compose.
- Add `WITH [CASCADED | LOCAL] CHECK OPTION` (F311-04, F751): new rows
  must satisfy the conditions the option covers, checked innermost view
  first as PostgreSQL does, or the statement fails naming the view.
  The option is stored after the query text, so no format change.
- `information_schema.views` reports `check_option`, `is_updatable` and a
  new `is_insertable_into`; `information_schema.tables` gains
  `is_insertable_into`, and `view_definition` omits the check option.
- Statements prepared through a view record every view they expanded and
  fail with `DB_STATE` when one is replaced or dropped.
- Compare random chains of updatable views, with LOCAL and CASCADED
  options, against SQLite running the equivalent base-table statements
  (tests/views.py), mutation-test the view code, and sweep allocation
  failures and log replay in C.

# 0.71.0 — OVERLAPS and UNIQUE predicates

- Add `(start, end) OVERLAPS (start, end)` for DATE, TIME and TIMESTAMP
  periods whose ends may be intervals (SQL:2023 8.14, F053), evaluated by
  the standard's formula under three-valued logic.
- Add the `UNIQUE (query)` predicate (8.11, F291), plain or correlated:
  rows without NULLs are sorted on all columns and compared.
- `ABS` accepts year-month and day-time intervals.
- Compare OVERLAPS with a Python model and UNIQUE with Python over random
  tables (tests/predicates.py), and mutation-test both.

# 0.70.0 — triggers

- Add `CREATE TRIGGER` and `DROP TRIGGER [IF EXISTS]` (SQL:2023 T211–T217
  without INSTEAD OF): BEFORE and AFTER, INSERT, DELETE and UPDATE [OF
  columns] events joined with OR, FOR EACH ROW or STATEMENT, WHEN,
  REFERENCING OLD/NEW ROW and TABLE, and actions of one statement or
  `BEGIN ATOMIC ... END`: data change statements in AFTER triggers,
  `SET new.column = ...` in BEFORE row triggers, and `SIGNAL SQLSTATE`.
- Triggers are view-like catalog entries (text starting with `TRIGGER `,
  one column named after the table), so they are journaled, logged and
  checkpointed with no format change. Their statements are prepared when
  they first fire in a statement, with row variables rewritten as typed
  parameters and transition tables in a name scope of their own.
- AFTER row triggers fire from the statement's journal entries, which
  covers MERGE, upserts and referential actions; BEFORE row triggers run in
  INSERT, UPDATE, DELETE, MERGE and upsert row construction. A data change
  that fires triggers outside a transaction runs in an implicit one.
- Add `information_schema.triggers`; DROP TABLE drops a table's triggers
  and RENAME TABLE carries them. The CLI no longer splits `BEGIN ATOMIC ...
  END` at its semicolons.
- Compare random AFTER row triggers with SQLite and statement triggers'
  transition tables with SQLite's changed rows (tests/triggers.py),
  mutation-test the trigger code, and sweep allocation failures and log
  replay in C.

# 0.69.0 — SQL-invoked functions

- Add `CREATE [OR REPLACE] FUNCTION ... RETURNS type [characteristics]
  RETURN expression` and `DROP FUNCTION [IF EXISTS]` (SQL:2023 T321
  without SQL/PSM): parameters of any column type, `[NOT] DETERMINISTIC`,
  SQL data access, `{RETURNS NULL | CALLED} ON NULL INPUT`. Functions are
  view-like catalog entries whose text starts with `FUNCTION `, so they are
  journaled, logged and checkpointed as views are.
- Each call site compiles the body as a nested statement whose parameters
  are the function's, typed as declared; the call assigns its arguments
  and evaluates the body's expression directly, with the body's
  subqueries correlating on the parameters. Calls match in GROUP BY by
  function and arguments, name their result column, keep the return
  type's length, precision and scale, and show as `CALL name` in EXPLAIN.
- Statements remember the views and functions they compiled and fail with
  DB_STATE ("prepare again") once one is replaced or dropped. Before,
  prepared statements kept using a replaced view's old query.
- Add `information_schema.routines` and `information_schema.parameters`.
- Compare random functions — nested calls, subqueries, NULL input, every
  type — with their inline expansion (tests/functions.py), mutation-test
  the checks, and sweep allocation failures and log replay in C.

# 0.68.0 — intervals

- Add the types `INTERVAL YEAR TO MONTH` (DB_INTERVAL_YM) and `INTERVAL DAY
  TO SECOND` (DB_INTERVAL_DT) with every SQL qualifier and precision, for
  columns, CASTs, literals in the qualifier's format or with units, and
  defaults (SQL:2023 F052).
- Interval arithmetic with intervals, numbers and datetimes; TIMESTAMP and
  TIME differences; comparisons, sorting (including external sorts),
  grouping, UNIQUE and indexes; SUM, AVG, MIN and MAX, also as window
  aggregates; EXTRACT; RANGE frames with interval offsets (T614).
- Store interval columns in table records and the log (column type 10 or
  11 with the qualifier and seconds precision in the precision and scale
  bytes; cells as a sign byte and 5 or 10 base-100 pairs).
- Compare with an exact Python model (tests/intervals.py) and sweep
  allocation failures.

# 0.67.0 — Unicode case mapping and character-set trims

- `UPPER`, `LOWER` and `INITCAP` use Unicode simple case mappings for
  UTF-8 text (INITCAP treats letters, marks and numbers as word
  characters). The generator now derives the simple mappings Python's
  full mappings hide (Greek with ypogegrammeni, U+0130).
- Add `BTRIM` and the two-argument `LTRIM` and `RTRIM` with sets of
  characters (SQL:2023 T056).
- Compare with Python on random multi-script strings (tests/unicode_text.py).

# 0.66.0 — TABLESAMPLE, FETCH PERCENT and CORRESPONDING

- Add `TABLESAMPLE {BERNOULLI | SYSTEM} (p) [REPEATABLE (seed)]` on base
  tables in FROM, as a predicate hashing ROW_ID with the seed (T613).
- Add `FETCH FIRST p PERCENT ROWS {ONLY | WITH TIES}` (F866), counting the
  ordered result and rounding up exactly; p may be a literal or parameter.
- Add `CORRESPONDING [BY (...)]` to UNION, INTERSECT and EXCEPT (F301,
  F302) through per-operand column maps.
- Compare CORRESPONDING and PERCENT with SQLite, check sampling
  properties statistically (tests/query_extras.py), and sweep allocation
  failures.

# 0.65.0 — SEARCH and CYCLE

- Add `SEARCH {DEPTH | BREADTH} FIRST BY ... SET ...` and `CYCLE ... SET ...
  [TO ... DEFAULT ...] USING ...` to WITH RECURSIVE (SQL:2023 T131, T133).
  Each arm returns its parent's sequence, mark and path; materialization
  derives the row's own and leaves rows that close a cycle unexpanded.
- Compare walks of random graphs, with integer and text labels and NULLs,
  under UNION and UNION ALL, with a Python model of the standard
  (tests/search_cycle.py), and sweep allocation failures.

# 0.64.0 — regular expressions

- Add `LIKE_REGEX`, `OCCURRENCES_REGEX`, `POSITION_REGEX`,
  `SUBSTRING_REGEX` and `TRANSLATE_REGEX` with XQuery syntax (SQL:2023
  F841–F847): classes with subtraction, Unicode categories, groups,
  reluctant quantifiers, anchors and back-references; the flags s, m, i,
  x and q; FROM, USING CHARACTERS/OCTETS, OCCURRENCE, GROUP, START/AFTER
  and WITH with `$N` replacements. Add the `REGEXP_LIKE`, `REGEXP_COUNT`,
  `REGEXP_INSTR`, `REGEXP_SUBSTR` and `REGEXP_REPLACE` forms.
- Match with a Pike VM, linear in the subject; patterns with
  back-references use a backtracking executor with a step budget.
  Compiled patterns are cached per database.
- Add `src/unicode_data.c`, Unicode 15.1 general categories and simple
  case mappings generated by `scripts/unicode_tables.py`.
- Compare with Python's re module on random patterns and subjects
  (tests/regex.py, 28507 results), and sweep allocation failures.

# 0.63.0 — deferred constraints

- Add `[NOT] DEFERRABLE [INITIALLY DEFERRED | INITIALLY IMMEDIATE]` for
  foreign keys (CREATE TABLE and ALTER TABLE ADD) and `SET CONSTRAINTS
  {ALL | name, ...} {DEFERRED | IMMEDIATE}` (SQL:2023 F271). Deferred
  checks run at COMMIT over the whole transaction journal; a violation
  rolls back. SET CONSTRAINTS ... IMMEDIATE checks pending changes first.
- Store deferral in bit 7 of a foreign key's action byte, followed by an
  INITIALLY DEFERRED byte, in table records and WAL tag 13.
- Add `is_deferrable` and `initially_deferred` to
  `information_schema.table_constraints`.
- Compare deferred constraints with SQLite: 24 COMMITs refused alike.

# 0.62.0 — row membership, aliases and transaction modes

- Add row-valued IN and NOT IN subqueries, `(a, b) IN (SELECT x, y ...)`
  (SQL:2023 T051/F641), plain or correlated, under three-valued logic; the
  subquery's rows are hashed through a transient index.
- Accept a column name list after a table, view, WITH query or
  information_schema view alias in FROM (`FROM t AS x(c, d)`), read as the
  derived table `SELECT * FROM t`.
- Add EXTRACT fields DOW, DECADE, CENTURY, MILLENNIUM, MILLISECOND(S) and
  EPOCH (exact DECIMAL seconds).
- Add CAST to VARCHAR, VARCHAR(n), CHAR(n) and CHARACTER [VARYING] (n):
  the first n characters are kept, CHAR pads; CREATE TABLE AS keeps the
  declared length.
- Add transaction modes: `START TRANSACTION`/`BEGIN` and `SET TRANSACTION`
  with `ISOLATION LEVEL` (all serializable), `READ ONLY`, `READ WRITE` and
  `[NOT] DEFERRABLE`. A READ ONLY transaction refuses writes and DDL.
- Compare 1,200 row membership queries with SQLite, and EXTRACT and
  character casts with Python; check 103 allocation failures.

# 0.61.0 — indexes

- Add `CREATE [UNIQUE] INDEX [IF NOT EXISTS] [name] ON table (columns)` and
  `DROP INDEX [IF EXISTS] name` (src/index.c). A secondary index maps the
  hash of its key cells to a doubly linked chain of row slots, maintained
  through the same paths as the UNIQUE maps; a unique index is a UNIQUE
  map flagged as an index.
- Plan equality lookups through UNIQUE maps and secondary indexes when
  WHERE equalities with constants, parameters or outer references cover
  their columns (EXPLAIN: `SEARCH USING INDEX name` / `UNIQUE KEY name`).
- A prepared text lookup over 100,000 rows takes about 1 microsecond
  through an index instead of about 5 milliseconds for the scan.
- Find referencing rows for foreign key actions and checks through an
  index or UNIQUE map on the referencing columns: 300 cascaded parent
  deletes over a 200,000-row child take 0.16 s instead of 2.0 s.
- Store index definitions in the constraint section (bit 27; bit 1 of a
  UNIQUE entry's flags marks a unique index) and log them with tags 13/14
  (kind 3). A plain index on a table created in the same transaction is
  carried by the table's CREATE record instead.
- Add `information_schema.indexes`. `db_integrity_check` now verifies every
  index chain and UNIQUE map against the stored rows.
- Fix COMMIT after TRUNCATE followed, in the same transaction, by a change
  in the number of UNIQUE constraints (or indexes): the saved maps were
  freed by the current count, reading past the saved array.
- Compare 3,400 writes and 15,800 queries with SQLite, 8,400 of them
  through indexes, with the integrity check after every statement; check
  282 allocation failures, autocommit undo, logging and reloading.

# 0.60.0 — changing constraints

- Add `ALTER TABLE ... ADD [CONSTRAINT name] CHECK (...) | UNIQUE [NULLS
  [NOT] DISTINCT] (...) | FOREIGN KEY (...) REFERENCES ...` (SQL:2023
  F381) and `ALTER TABLE ... DROP CONSTRAINT [IF EXISTS] name [RESTRICT]`
  (src/constraint.c). ADD checks the existing rows first; DROP refuses the
  primary key and UNIQUE constraints that foreign keys reference. Both are
  journaled, undone by ROLLBACK, and logged as WAL tags 13 and 14.
- Fix log records of CREATE TABLE with a foreign key followed, in the same
  transaction, by DROP COLUMN on the parent: they stored the parent's
  column positions as of COMMIT, so reopening could fail or bind the wrong
  column. Records now carry positions as of the statement, like parent
  names.
- Add a randomized live-database test: schema histories with constraint
  changes, renames and column changes in transactions, closed and reopened
  (sometimes after CHECKPOINT); catalogs, rows, the integrity check and
  foreign key enforcement must survive unchanged.

# 0.59.0 — foreign keys

- Add referential constraints: column `REFERENCES parent [(columns)]` and
  table `[CONSTRAINT name] FOREIGN KEY (columns) REFERENCES ...`, against a
  primary key or the columns of a UNIQUE constraint (in any order), with
  `MATCH SIMPLE|FULL` and `ON DELETE`/`ON UPDATE` `NO ACTION`, `RESTRICT`,
  `CASCADE`, `SET NULL` and `SET DEFAULT` (src/reference.c).
- Enforce them per statement for INSERT, INSERT ... SELECT, UPDATE,
  DELETE, upserts and MERGE: actions run generation by generation over
  the journal, then child rows and NO ACTION parent keys are checked
  against the final state. Statements on tables with constraints are
  journaled even in autocommit, so a failure undoes them with their
  actions. Rows changed by actions recompute generated columns and meet
  CHECK, NOT NULL and UNIQUE.
- Refuse dropping or truncating a referenced table and dropping
  referencing or referenced columns; DROP COLUMN renumbers constraint
  columns, transactionally.
- Store constraints in the constraint section (bit 26 of the count word).
  A log record of CREATE TABLE names the parent as it was then, so later
  renames in the same transaction replay; snapshots and compacted
  segments bind parents after the last table is read.
- Add `information_schema.referential_constraints`, FOREIGN KEY rows in
  `table_constraints` and `key_column_usage.position_in_unique_constraint`.
- Fix `db_integrity_check` rejecting DOUBLE PRECISION columns and
  sequences; it now also validates identity generators and checks every
  stored child row against its parent.
- Keep default UNIQUE constraint names within 63 bytes (long column names
  could overflow the name buffer).
- Grow table row vectors geometrically: INSERT and MERGE reserved the
  exact size, so N single-row INSERTs copied the vector N times (100,000
  prepared single-row INSERTs: 4.9 s before, 0.07 s now).
- Compare 6,400 statements with SQLite (`PRAGMA foreign_keys=ON`),
  including cascades through two levels, self-referencing trees, composite
  keys and transactions ending in COMMIT or ROLLBACK; check 346
  allocation failures, autocommit undo, WAL replay with renames, DROP
  COLUMN undo and checkpoints.

# 0.58.0 — SIMILAR TO and string functions

- Add [NOT] SIMILAR TO ... [ESCAPE c] (T141): the pattern is parsed and
  compiled into a Thompson automaton (src/similar.c) and simulated over
  the input bytes, so matching stays linear for any nesting.
- Add INITCAP, TRANSLATE, ASCII, CHR, WIDTH_BUCKET, LOCALTIME and
  LOCALTIMESTAMP.
- Compare 5,200 SIMILAR TO cases with Python's re module, including
  random alternations, repetitions, classes and escapes.

# 0.57.0 — generated columns

- Add stored generated columns, `GENERATED ALWAYS AS (expression) [STORED]`
  (T175), computed by INSERT, INSERT ... SELECT, UPDATE, upserts and MERGE
  before CHECK constraints. Expressions are validated at CREATE TABLE,
  stored as source text and compiled by each write statement with the
  CHECK programs.
- Refuse non-DEFAULT writes to generated columns, dropping or renaming the
  columns their expressions read, dropping them, and DEFAULT, PRIMARY KEY
  or identity on them. DROP COLUMN of other columns shifts them.
- Store them after the identity entry in the constraint section (bit 25 of
  the count word).
- Check 154 allocation failures, WAL replay, checkpoints and snapshots.

# 0.56.0 — sequences and identity columns

- Add CREATE SEQUENCE [IF NOT EXISTS] with AS, START, INCREMENT, MINVALUE,
  MAXVALUE, CYCLE and their NO forms, ALTER SEQUENCE (with RESTART) and
  DROP SEQUENCE (T176), plus NEXT VALUE FOR and nextval, currval and
  setval. Values are exact BIGINT arithmetic on every host and are not
  returned by ROLLBACK; definitions are transactional.
- Add GENERATED ALWAYS / BY DEFAULT AS IDENTITY columns (T174) with
  sequence options, INSERT ... OVERRIDING SYSTEM / USER VALUE, DEFAULT,
  ALTER COLUMN ... RESTART / SET GENERATED / SET options, and TRUNCATE ...
  RESTART IDENTITY; MERGE and upserts fill identity values too.
- Store sequences as zero-width, zero-column table records and identity
  state in the constraint section (bit 24 of the count word). WAL tag 12
  carries sequence states: ALTERs at commit, and reservations 32 values
  ahead written as their own segments, so a crash never reuses a value.
  A clean close logs exact positions.
- Add information_schema.sequences.
- Check 95 allocation failures, WAL replay, checkpoints, snapshots and six
  crash or close rounds in a child process.

# 0.55.0 — ordered aggregates and LATERAL

- Add LISTAGG (with DISTINCT and ON OVERFLOW) and STRING_AGG, PERCENTILE_CONT,
  PERCENTILE_DISC, MODE and MEDIAN (T612, T625). Each group's inputs are
  sorted in a per-aggregate run that spills like other sorts; groups are
  folded one at a time, and the results own their text.
- Add LATERAL derived tables after a comma or in INNER, LEFT and CROSS JOIN
  (T491). Their outer references are evaluated on each joined prefix and the
  query re-runs only when they change.
- Settle result types of correlated subqueries that depend on outer
  references when the enclosing query is typed, so `(SELECT t.a + 1)` no
  longer needs a CAST.
- Compare 600 ordered aggregate queries with SQLite and 350 LATERAL queries
  with SQLite rewrites in both grouping modes; sweep 712 and 246
  allocation failures.

# 0.54.0 — SQL:2023 literals, binary set functions, CREATE OR REPLACE VIEW

- Lex hexadecimal, octal and binary integer literals (T661) and digit
  separators (T662), rejecting malformed separators and trailing letters;
  previously `SELECT 0xFF` silently meant `SELECT 0 AS xFF`.
- Join string literals separated by white space or comments containing a
  newline; add `U&'…'` Unicode escapes with UESCAPE (F393) and `N'…'`.
- Round exact values with a fraction when they are cast or assigned to
  INTEGER, SMALLINT and BIGINT (half away from zero) instead of failing.
- Add CORR, COVAR_POP, COVAR_SAMP and the nine REGR_ functions (T621) as
  aggregates and window functions, over an internal pair value that the
  sort spill format also carries.
- Add CREATE OR REPLACE VIEW, refusing definitions that read the view
  being replaced.
- Compare 8,466 binary set function results with two-pass formulas in both
  grouping modes and sweep view replacement allocation failures.

# 0.53.0 — MERGE

- Add MERGE INTO target [[AS] alias] USING source ON condition with WHEN
  MATCHED [AND condition] THEN UPDATE SET, DELETE or DO NOTHING and WHEN NOT
  MATCHED [AND condition] THEN INSERT [(columns)] VALUES or DO NOTHING.
- Compile the statement as one query, source LEFT JOIN target, whose first
  column is the target ROW_ID and whose other columns hold every WHEN
  condition and SET/VALUES expression, so joins, correlated subqueries and
  parameters work unchanged.
- Stage every action, then apply deletes, updates and inserts as journal
  entries under one mark. Report a cardinality violation when a target row
  would change twice; check the primary key, UNIQUE, NOT NULL and CHECK at
  the end of the statement, and generate omitted integer keys.
- Compare 1,800 random MERGE statements with a model evaluated by SQLite,
  cover WAL replay and parameters, and sweep 120 allocation failures.

# 0.52.0 — UNIQUE constraints

- Add column and table UNIQUE constraints with optional names and SQL:2023
  NULLS [NOT] DISTINCT. Each is a DSA Swiss map from the key tuple to the
  row position (src/unique.c).
- Check staged INSERT rows against stored keys and each other, reserve map
  capacity before publishing, and let ON CONFLICT DO NOTHING skip UNIQUE
  violations. UPDATE and DELETE remove every old key before adding new
  ones, so statement-level swaps work; undo, upserts, TRUNCATE (with
  rollback), VACUUM and DROP COLUMN keep the maps in step.
- Store the definitions in the constraint section of table records (the
  count word now holds CHECK and UNIQUE counts) and rebuild the maps from
  stored rows; duplicates there are reported as corruption.
- Compare 2,000 random writes with SQLite and sweep 57 allocation failures.

# 0.51.0 — ALTER TABLE column changes

- Add ALTER TABLE ADD [COLUMN] [IF NOT EXISTS], DROP [COLUMN] [IF EXISTS]
  and ALTER [COLUMN] SET/DROP DEFAULT and SET/DROP NOT NULL.
- ADD and DROP rebuild every row before swapping the new columns and rows
  in; the journal keeps the other version until commit or undo, and the
  version that stays in the table owns the shared cells. The primary-key
  map keeps its row positions.
- Give each table a layout version: prepared statements compiled before a
  column change report DB_STATE.
- Write WAL tags 9 to 11; ADD stores the value a clock default gave
  existing rows so replay matches. Refuse a column change on a table that
  an earlier entry of the same transaction touched.

# 0.50.0 — views

- Add CREATE VIEW [IF NOT EXISTS] name [(columns)] AS query and DROP VIEW
  [IF EXISTS]. A view is a catalog entry with no rows that keeps its query
  text and the column names and types it was created with; readers parse
  the text as a derived table in the catalog's scope and check that the
  columns still match.
- Refuse writes, TRUNCATE and RENAME COLUMN on views, DROP TABLE on a view
  and DROP VIEW on a table. Journal views like tables.
- Store a view as a zero-width table record in snapshots and WAL images,
  which older readers reject. Add information_schema.views and report
  VIEW in information_schema.tables.
- Cover rollback, WAL replay, checkpoints, snapshots, paged readers, base
  table changes and 89 allocation failures.

# 0.49.0 — grouping sets

- Add ROLLUP, CUBE, GROUPING SETS, empty and composite grouping elements,
  GROUP BY DISTINCT (SQL:2023) and the GROUPING function. The parser
  expands the clause into one UNION ALL arm per set, re-parsing the query
  block with the set's keys marked as nulled; nulled keys still match
  select-list expressions but store NULL. Later arms mirror the first
  arm's parameter values.
- Aggregate an arm that nulls every key as one global group, so a grand
  total appears even for empty input.
- Fix a stack overrun when a global group evaluates DISTINCT aggregates
  with grouping keys present.
- Compare 500 random grouping-set queries (both sort modes) with SQLite
  running the equivalent UNION ALL expansion and sweep 431 allocation
  failures.

# 0.48.0 — generated primary keys and ANY_VALUE

- Generate an omitted INTEGER or BIGINT primary key from a per-table high
  mark, noted wherever a key enters the primary index and rebuilt when
  snapshots or the WAL load. Report exhausted key space as DB_RANGE.
- Add the SQL:2023 ANY_VALUE aggregate.
- Cover rollback, upserts, BIGINT keys beyond 32 bits, WAL replay,
  checkpoints and allocation failures.

# 0.47.0 — correlated subqueries

- Let scalar, EXISTS, IN, ANY and ALL subqueries read columns of enclosing
  queries at any depth. Names a subquery cannot bind become outer
  references, which the parser turns into operands of the subquery node, so
  the enclosing query binds and evaluates them in its own scope (including
  grouping columns) and types them for the subquery.
- Re-execute a correlated subquery only when its outer values change, copy
  its TEXT results into the enclosing statement's text arena and refresh
  subqueries in upsert RETURNING after each row.
- Build a transient sorted index (DSA merge sort, binary search) for an
  equality between a subquery's first-table column and an outer value, once
  per enclosing execution: 2,000 outer rows over 20,000 inner rows run in
  13 ms instead of 2.5 s (SQLite: 1.1 s).
- Plan primary-key lookups for computed keys that are constant for one
  execution, such as `id = ? + 1` or a key computed from an outer value.
- Compare 104 queries and writes with SQLite and sweep 255 allocation
  failures through correlated execution.

# 0.46.0 — RETURNING and CHECK constraints

- Add RETURNING to INSERT, INSERT ... SELECT, UPDATE, DELETE and upserts.
  The list is evaluated over each written row before the change is
  published, then served through `db_next` from owned copies; errors in
  it abort the statement. Output vectors are allocated before the write.
- Add column and table CHECK constraints with optional CONSTRAINT names,
  PostgreSQL-style generated names and SQL three-valued semantics. Writers
  reparse the stored source and compile it against their row layout.
  Validate definitions at CREATE TABLE and refuse renaming a referenced
  column. Accept an explicit NULL column constraint.
- Persist CHECK sources in snapshots and WAL table images, and list them in
  information_schema.table_constraints and the new check_constraints view.
- Allow subqueries in RETURNING after ON CONFLICT DO UPDATE.
- Compare 1,500 random writes with SQLite (827 accepted, 673 rejected) and
  sweep 261 allocation failures through RETURNING and CHECK.

# 0.45.0 — DOUBLE PRECISION and math functions

- Add DOUBLE PRECISION (also DOUBLE, FLOAT, FLOAT(p), FLOAT4, FLOAT8 and
  REAL) with exponent literals, mixed comparisons and arithmetic, finite
  results only, CAST in both directions and `db_bind_double`.
- Add SQRT, CBRT, EXP, LN, LOG10, LOG, the trigonometric functions,
  DEGREES, RADIANS, PI and DOUBLE POWER, plus STDDEV, STDDEV_SAMP,
  STDDEV_POP, VARIANCE, VAR_SAMP and VAR_POP with DISTINCT and FILTER.
- Return DOUBLE from AVG and SUM of DOUBLE and from PERCENT_RANK and
  CUME_DIST. Hash DOUBLE values like equal exact values.
- Store eight little-endian IEEE 754 bytes in snapshots, WAL and sort
  runs. Format results as the shortest round-trip decimal in any locale.
- Compare 21 query groups with SQLite and a Python statistics oracle, and
  cover WAL replay, checkpoints, snapshots, paged reads and external sorts.

# 0.44.0 — recursive queries and comma joins

- Add WITH RECURSIVE: the first union arm seeds a working table and later
  arms run until a round adds no rows. UNION removes rows equal to earlier
  ones through a DSA Swiss map; UNION ALL keeps all of them. Support several
  recursive arms, joins and subqueries in arms, body LIMIT and OFFSET,
  parameters and recursive definitions in CREATE TABLE AS and INSERT.
- Reject mixed UNION kinds, ORDER BY in a recursive body, untyped first arms
  and arms that change a column type. Label recursive plans in EXPLAIN.
- Parse comma-separated FROM items as left-deep CROSS JOINs.
- Compare 144 queries with SQLite, including random cyclic graphs, and sweep
  allocation failures through recursive evaluation.

# 0.43.0 — window functions

- Add ROW_NUMBER, RANK, DENSE_RANK, PERCENT_RANK, CUME_DIST, NTILE, LAG,
  LEAD, FIRST_VALUE, LAST_VALUE and NTH_VALUE, and every aggregate as a
  window call with FILTER. LAG, LEAD and the value functions accept
  IGNORE NULLS and RESPECT NULLS.
- Support PARTITION BY, ordered windows, ROWS, RANGE and GROUPS frames with
  every bound form, RANGE offsets on numeric and DATE keys, EXCLUDE, named
  WINDOW definitions and refinements, and QUALIFY with output aliases.
- Buffer phase-one operands per row, share one stable DSA merge sort per
  distinct key list, grow running frames incrementally, count any frame with
  prefix sums and slide MIN and MAX with the DSA monotonic queue.
- Keep LIMIT, OFFSET, DISTINCT, row-ID streaming and paged block skipping
  after window evaluation. Show WINDOW, WINDOW SORT and QUALIFY in EXPLAIN.
- Compare 839 window queries with SQLite per sort mode, including random
  frames, and sweep allocation failures through window execution.

# 0.42.0 — SQL set operations

- Support UNION, INTERSECT and EXCEPT with ALL or DISTINCT, SQL precedence,
  parenthesized inputs and final ordering, offsets and limits.
- Stream UNION ALL, reuse the spill sorter for final UNION and count
  duplicate tuples using the DSA Swiss map for the other operations.
- Support compound inputs in CTEs, derived tables, subqueries and writes.
  Include nested reads in page statistics.

# 0.41.0 — indexed subquery lookups and execution timing

- Probe resident primary keys, row IDs and eligible page ranges from
  positive membership or scalar equality. Reuse sorted candidates for
  reads, eligible identity-group HAVING predicates and staged writes.
- Append setup and total time, actual subquery access and candidate count
  to EXPLAIN ANALYZE. Existing column positions are unchanged.
- Add `nix run .#benchmark-subqueries` with automatic fixtures, result
  checks, an HTML comparison and raw JSONL profiles.

# 0.40.0 — subqueries in expressions

- Add uncorrelated scalar subqueries, EXISTS and NOT EXISTS, membership
  and quantified comparisons in reads and ordinary writes.
- Cache results lazily. Use binary searches over sorted single-column
  query results and short-circuit simple existence scans.
- Delay catalog publication in CREATE TABLE AS until its source finishes.

# 0.39.0 — common table expressions and derived tables

- Add nonrecursive WITH, chained definitions, nested scopes and query
  inputs in FROM and JOIN. Support SELECT, TABLE and VALUES as sources.
- Share each referenced definition across aliases within an execution.
  Release intermediate rows at cursor completion or reset.
- Preserve positional binding order, include child plans in EXPLAIN and
  count nested page reads. Support the same queries in INSERT and CREATE AS.
- Distinguish WITH NO DATA from WITH ORDINALITY after a series generator.

# 0.38.0 — transactional CREATE TABLE AS

- Materialize SELECT, TABLE and VALUES with optional column names,
  IF NOT EXISTS and WITH [NO] DATA. Report the copied row count.
- Keep source type modifiers on direct projections, infer bound types on
  each execution and preserve fractional computed decimals.
- Reuse the CREATE and INSERT journal records for atomic recovery and
  savepoint rollback. The snapshot and WAL formats are unchanged.

# 0.37.0 — primary-key dependencies and indexed HAVING

- Use dependent columns from a table grouped by its primary key or ROW_ID
  in SELECT, HAVING and ORDER BY. Resolve dependencies per input alias.
- Use eligible HAVING equality, membership, tuple and interval predicates
  to narrow the left source for streaming groups. Retain the complete
  post-aggregation condition and any independent WHERE filters.

# 0.36.0 — streaming aggregation by row identity

- Stream singleton GROUP BY keys and reuse one aggregate state. Eliminate
  the group sort or hash table and avoid collecting DISTINCT arguments
  when a group can contain at most one input row.
- Aggregate contiguous matches of a left row across one-to-many joins,
  including NULL-extended rows. Copy group keys and text extrema before
  advancing. Keep the general aggregation paths for interleaved groups.
- Stream grouped ROW_ID order in either direction when trailing order keys
  allow it. LIMIT and OFFSET apply after HAVING.
- Expose the selected group operator in EXPLAIN and EXPLAIN ANALYZE.

# 0.35.0 — streaming ordered joins and scaling reports

- Stream left ROW_ID ordering across eligible INNER, LEFT and CROSS joins
  on resident tables, live paged readers and snapshots. Stop after a bounded
  result or the last tied left-row group. Recognize uniqueness through joins
  on a right primary key for DISTINCT, distinct aggregates and FETCH.
- Add a Nix scaling runner that provisions private PostgreSQL and MariaDB
  alongside DSADB and SQLite. Add offline throughput and p95 plots, median
  summaries, single-worker speedup, and partial reports on measurement errors.
- Run the durable update, rollback and mixed workloads on DSADB live
  databases with one worker. Check the final counter after reopening the
  database. Use shared snapshots for parallel DSADB reads.
- Compute benchmark reference sums and ordered results from the generated
  data pattern, avoiding row-sized setup arrays and full sorts.

# 0.34.0 — staged join filters and runtime counters

- Move eligible WHERE conjuncts to the earliest completed join prefix,
  including tuple tests, membership, NULL tests and boolean combinations.
  Retain outer-join null extension. Keep right-preserving queries and
  potentially throwing expressions on the original filter path.
- Use primary-key or row-ID lists and short resident primary-key ranges on
  the first join input. Recheck tuple and residual conditions on candidates.
- Show filter placement in EXPLAIN and aggregate candidate, match, rejection
  and streaming counts in EXPLAIN ANALYZE.
- Add a selectively filtered cross join to the four-engine read benchmark.

# 0.33.1 — process scaling and shared-table TCP benchmarks

Eight verified read workloads and three transaction workloads, per-process connections, a start barrier, CSV/JSONL, Compose services and configurable local server readiness timeouts.

# 0.33.0 — wildcard output aliases

- Add RENAME to qualified and unqualified star projections, individually
  or as a parenthesized list. Match original input names, preserve output
  positions, and support REPLACE plus RENAME on the same column.
- Expose the resulting aliases to ORDER BY and prepared result metadata.

# 0.32.0 — indexed tuple predicates and uniqueness-aware queries

- Recognize key components in tuple equality, NULL-safe equality and
  positive tuple membership lists. Probe resident keys or ordered page
  intervals and retain the full predicate. OR branches can contribute
  separate indexed candidate lists even when they have additional filters.
- Use inclusive leading-key bounds for lexicographic row comparisons and
  row BETWEEN, including SYMMETRIC. Join row equality can use the existing
  primary-key and composite hash-join paths.
- Skip redundant DISTINCT work for unique output keys and COUNT, AVG or
  BIT_XOR of distinct primary keys or row IDs. Recognize tie-free ordering
  on a unique key and stream ROW_ID ordering with simple trailing keys.
  Uniqueness deductions apply to single stored inputs and existence joins.

# 0.31.0 — ordered VALUES and composite predicates

- Route ordered VALUES through the existing sort, spill, top-N and FETCH
  WITH TIES operators. Preserve streaming for unordered rows and unify
  each output column's type on prepared statement execution.
- Add row IN/NOT IN, quantified ANY/SOME/ALL comparisons over VALUES,
  and row BETWEEN/NOT BETWEEN with symmetric and asymmetric bounds.
  Support explicit ROW constructors in these predicates.
- Accept one-column VALUES lists inside scalar IN and NOT IN predicates.

# 0.30.0 — semi and anti joins

- Add SEMI and ANTI joins to resident and paged query execution, including
  LEFT SEMI/ANTI, NATURAL and USING. Stop after the first qualifying match.
- Reuse primary-key probes, hash joins and streaming scans. Hash existence
  tests on a single equality or named keys need one representative per key.
  Conditions with residual predicates retain duplicate candidates.
- Preserve left ROW_ID order through sequences of semi/anti joins, allowing
  ordered LIMIT queries on that ID to stream directly.

# 0.29.0 — projection, grouping and ordering shorthand

- Add SELECT * EXCLUDE (names), EXCEPT (names) and REPLACE (expr AS name).
  Expand modifiers per wildcard, including qualified stars and merged USING
  columns. Preserve output order and reject unknown or conflicting targets.
- Add GROUP BY ALL for row-dependent, nonaggregate projections and GROUP BY ()
  for an explicit global group.
- Add ORDER BY ALL, with shared ASC/DESC and NULLS FIRST/LAST options, over
  the final select-list positions after wildcard expansion.

# 0.28.0 — low-memory joins and query profiling

- Stream paged right inputs when projected rows exceed the available memory.
  Extend ordered primary-key probes to RIGHT and FULL joins. Expose streaming
  scan counts through the C API and CLI.
- Count fully covered blocks using live-row metadata. Use block bounds for
  primary-key MIN and MAX. Limit integrity-check key sets to one block when
  ordered, disjoint bounds permit it.
- Probe short resident INTEGER and BIGINT primary-key ranges for SELECT,
  UPDATE and DELETE, including strict bounds and additional predicates.
- Add EXPLAIN ANALYZE for SELECT, TABLE and VALUES with measured fetch time,
  output rows, batches, page reads, decoded rows and metadata-counted rows.
- Add a cooperative C progress handler and per-statement CLI timeouts.
  Cancelled staged mutations preserve earlier transaction work.

# 0.27.0 — page-backed joins and adaptive primary-key ranges

- Run INNER, LEFT, RIGHT, FULL, CROSS, NATURAL and USING joins on snapshot
  and live paged readers. Eligible right primary-key lookups cache one block.
  Other right inputs materialize projected rows within the connection budget.
  EXPLAIN identifies the access path and page counters include right inputs.
- Probe short resident primary-key BETWEEN ranges through the DSA map.
  Exact range and membership matches can supply COUNT and ROW_ID extrema.
- Add a logical integrity check to the C API and CLI, including primary-key
  uniqueness across page-backed rows and resident index position checks.
- Add the quick four-engine Nix benchmark and an embedded adapter runner.
  Reports include an offline HTML index, workload plots and per-engine status.
  Add indexed joins and range counts to the read suite, and plot durable
  commit latency and rows per second.

# 0.26.0 — prepared scalar and bulk point reads

- Add db_lookup_integers for resident primary-key or ROW_ID probes. Preserve
  input order and repeated keys, report missing rows separately from NULLs,
  and retain the final binding for regular SQL execution.
- Read single INTEGER results directly from stored rows in db_lookup_integer.
  Reuse fixed projection buffers and shorten restart and cleanup for repeated
  regular point cursors. Include ROW_ID() in direct point projections.
- Compute integer ROW_ID positions directly when the row directory is dense.
  Sparse IDs continue using exact numeric comparisons and binary search.
- Extend the native Nix benchmark with separate DSADB cursor, scalar and
  bulk hit/miss series and a throughput SVG alongside the block JSONL files.

# 0.25.0 — primary-key pruning and reverse paged reads

- Build primary-key zone maps during the existing paged open. Prune blocks
  for equality, inequalities and BETWEEN, including symmetric parameter bounds.
  Search ordered block intervals by binary search and use them for IN, equality
  OR and ANY/SOME probes. Handle unordered inserts and key-changing live edits.
- Stream descending ROW_ID order on paged files with a bounded block-local
  directory. LIMIT can finish before reading earlier blocks.
- Keep live counts for each block. Skip fully deleted blocks and skip whole
  blocks for unfiltered OFFSET. Dense resident scans and exact resident
  membership lists can jump directly to their offset.
- Decode only columns referenced by a paged SQL statement. Read past
  unused variable-length payloads without allocating their text buffers.
  These indexes live in memory and require no migration of stored files.

# 0.24.0 — row-ID probes and table aggregates

- Use sparse bookmarks for paged ROW_ID membership. Read each candidate
  block once and apply the SQL predicate to rows, including live edits.
- Probe resident primary keys and row IDs for IN, equality OR chains and
  equality ANY/SOME over VALUES. Use these paths for SELECT, UPDATE and
  DELETE, including lists combined with other conditions using AND.
- Project stored columns directly for a resident ROW_ID equality. The
  one-call integer lookup API now also accepts these prepared queries.
- Resolve ROW_ID BETWEEN SYMMETRIC bounds at execution for resident and
  page-backed tables, including reversed parameter values.
- Answer eligible unfiltered combinations of COUNT, MIN(ROW_ID()) and
  MAX(ROW_ID()) from table cardinality and live endpoints. Counts include
  non-null columns, distinct primary keys, row IDs and literals. Paged
  extrema fall back to a scan when the corresponding edge was deleted.

# 0.23.0 — indexed point and membership reads

- Directly project stored columns for exact, single-table, in-memory primary-key
  equality lookups. Allocate one output slot per projected column on this path.
- Add db_lookup_integer for one-call nullable scalar reads with an INTEGER key
  binding. The DSADB Python point adapter uses it for hit and miss queries.
- Resolve positive IN lists and OR chains of primary-key equalities or IN lists
  through the DSA Robin Hood index. Accept literals and bound parameters,
  deduplicate physical slots, and honor ROW_ID scan direction. EXPLAIN shows
  PRIMARY KEY MULTI-PROBE. Paged files keep their existing scan paths.
- Add point misses to the native and adapter benchmarks; report block-timed
  native throughput for hits and misses separately from per-query percentiles.

# 0.22.0 — page-backed single-table SQL

Read live directories and snapshots with two pager frames per cursor, sparse ROW_ID bookmarks and a committed edit overlay. The CLI exposes page-scan counters.

# 0.21.0 — self-contained external group records

Group spills serialize counted TEXT bytes. In-memory runs own their text,
including arguments to aggregate-local DISTINCT. The run target counts text
payload bytes. Group keys, extrema, projected batches and grouped top-N entries
retain independent copies. Grouped expressions reuse per-row working memory.

# 0.20.1 — measurable engine heap budgets

The CLI accepts an explicit engine heap budget and reports peak bytes for SQL, live opens and sequential snapshot visits. The C visitor can return the same statistics.

# 0.20.0 — transactional DDL and SQL catalog queries

- Add DROP TABLE IF EXISTS, ALTER TABLE RENAME TO and RENAME COLUMN.
  Commit, rollback, savepoints, snapshot export and live recovery preserve
  catalog and row identities through name reuse.
- Add read-only information_schema views for tables, columns, primary-key
  constraints and key columns. Accept public-qualified user relation names.
- Add TRUNCATE RESTART IDENTITY. Both modes retire the old row directory and
  primary-key index as one journal entry and one WAL operation.
- Add a four-engine durable insert benchmark, exact verification on reopen,
  throughput and commit latency percentiles by batch size. The native read
  harness checks individual values and ordering and reports p99 and rate.

# 0.19.0 — generated tables and reproducible benchmark runs

- Stream integer and date series, including aliases, prepared arguments and
  WITH ORDINALITY. Use them as the first FROM source in joins and reports.
- Support VALUES pagination and TABLE sources for INSERT.
- Add combined and per-server Nix runners, isolated output directories,
  CSV summaries, p50/p95 plots and Git ignores for local artifacts.
  Move historical benchmark data to bench/reference.

# 0.18.0 — row expressions, string processing and conversions

- Standalone VALUES streams rows in input order. Corresponding columns
  share a result type, including numeric widening and DATE to TIMESTAMP.
  Prepared bindings participate in type inference on each type change.
- Compare row constructors with =, <>, <, <=, >, >= and IS [NOT] DISTINCT
  FROM. Ordering compares fields lexicographically.
- TABLE name supports ORDER BY, LIMIT, OFFSET and FETCH. TRUNCATE [TABLE]
  name [CONTINUE IDENTITY] uses transactional deletion and preserves the
  row ID sequence.
- Add ||, CONCAT, CONCAT_WS, UPPER, LOWER, REPEAT, REVERSE, REPLACE,
  SPLIT_PART, HEX, UNHEX, LPAD, RPAD, OVERLAY and ILIKE. Casing and ILIKE
  fold ASCII. REVERSE, padding and OVERLAY count UTF-8 scalar values.
  CONCAT skips NULLs. The || operator propagates NULL. SPLIT_PART accepts
  negative field numbers counted from the end.
- Add TYPEOF and TEXT and BOOLEAN cast targets. TRY_CAST returns NULL on
  value conversion failure. Unsupported source/target pairs are type errors.
  BOOLEAN accepts TRUE/FALSE or 1/0 with ASCII case-insensitive spelling.
- Add GCD, LCM, integer FACTORIAL (0 through 12), and POWER with a
  nonnegative INTEGER exponent and an exact numeric base. Add LAST_DAY,
  DAYS_IN_MONTH and IS_LEAP_YEAR on DATE and TIMESTAMP.
- Computed strings share an execution arena. Simple scans release prior
  batch strings on the next fetch. Materialized operations can retain
  computed strings until restart, reset or finalization.

# 0.17.0 — aggregate scans and prepared queries

- Read unrestricted COUNT(*) from the table's slot and deletion counts. Use
  a single pass for standalone SUM, MIN, MAX and COUNT on INTEGER columns.
- Reuse bound expression types across executions until parameter types change.
  Skip expression interpretation for single leaves. Reject losing top-N rows
  before projection for a single sort column and plain column projections.
- Add COUNT_IF(boolean), IF/IIF, IFNULL/NVL, LENGTH, SUBSTR and calendar field
  functions YEAR, QUARTER, MONTH, DAY, DAYOFYEAR, HOUR, MINUTE and SECOND.
- Compare against one-column VALUES lists using ANY, SOME or ALL and the six
  ordinary comparison operators, for example `v >= ALL (VALUES (1),(2))`.
- Ship native embedded benchmarks, latency plots and a Nix runner for
  temporary PostgreSQL and MariaDB servers.

- Choose a bounded DSA heap at execution time for eligible prepared queries
  with parameterized LIMIT or OFFSET. Rebound windows that exceed the run
  target use the regular sorter. See `db_sort_stats()` for the executed method.
- Add a verified single-client read benchmark with DSADB, SQLite, PostgreSQL
  and MariaDB adapters and JSON Lines output.

# 0.16.0 — stable row IDs and page-backed snapshot reads

- Add table-local row identities across transactions, recovery and compaction.
  SQL supports qualified IDs, point and range seeks, and forward and reverse
  single-table ID ordering.
- Add a bounded-memory C snapshot visitor and CLI table listing and scanning.
  Readers assign implicit IDs to legacy images and verify explicit IDs in
  sparse images.
- Add scalar and aggregate bit operations on 32-bit and 64-bit integers,
  plus the ANY and SOME boolean aggregate spellings.

# 0.15.0 — temporal types and calendar arithmetic

- Add native DATE, TIME and TIMESTAMP, optional fractional precision, ISO
  typed literals, casts, constructors and C bindings.
- Support UTC statement clocks and clock defaults, including INSERT SELECT
  and conflict updates. Store temporal schemas, defaults and values in
  snapshots, WAL and checkpoints.
- Add EXTRACT, DATE_TRUNC, TIMESTAMPADD, TIMESTAMPDIFF, date arithmetic and
  ISO week calculations. Promote DATE to midnight in timestamp comparisons
  and named joins. Extend BETWEEN with SYMMETRIC and ASYMMETRIC bounds.

# 0.14.0 — schema defaults and exact reporting

- Integrate composite and named joins, streaming groups, spillable DISTINCT
  aggregates, BIGINT and DECIMAL. Promote mixed numeric keys in named joins.
- Store typed column defaults and apply them to omitted insert columns,
  DEFAULT VALUES and explicit DEFAULT in writes and conflict updates.
- Add exact AVG, AVG(DISTINCT), FILTER, ROUND, TRUNC, FLOOR and CEILING.
- Add Unicode LEFT and RIGHT, directional TRIM, BIT_LENGTH, STARTS_WITH
  and ENDS_WITH.

# 0.13.0 — named joins and composite hash keys

- Support USING lists and NATURAL joins for INNER, LEFT, RIGHT and FULL joins.
- Build DSA Swiss maps on multiple ON equalities, including NULL-safe keys.
- Show composite hash plans in EXPLAIN and expose per-stage join counters.

# 0.12.0 — streaming group output and spillable DISTINCT aggregates

- Stream unordered completed groups into column batches after the GROUP BY
  input sort. EXPLAIN shows SORT GROUP STREAM for this execution path.
- Use the existing DSA-backed sorter for global and grouped COUNT(DISTINCT)
  and SUM(DISTINCT). SUM replays first occurrences in source order.
- Expose aggregate sort diagnostics through db_distinct_sort_stats() and
  --sort-stats. Add constrained-memory, cancellation, overflow, SQLite
  differential, I/O failure and retry coverage.

# 0.12.0 — BIGINT and exact DECIMAL

- Support signed 64-bit integer keys, exact decimals up to 38 digits,
  numeric casts, checked arithmetic, comparisons and aggregates.
- Add exact string C bindings and result views, and encode both types in
  snapshots, WAL and temporary sort runs.

# 0.11.0 — typed columns and conditional upserts

- Add CHAR(n) and CHARACTER(n) with UTF-8 validation, space padding and
  consistent comparison keys for joins, ordering, DISTINCT and grouping.
- Add signed 16-bit SMALLINT columns and primary keys with compact
  snapshot/WAL encoding and assignment range checks.
- Add Unicode SUBSTRING and POSITION. POSITION calls DSA's two-way search.
- Extend ON CONFLICT DO UPDATE with simultaneous scalar assignments, access
  to both row versions, an optional WHERE and indexed primary-key changes.
- Bind INSERT SELECT and conflict parameters in SQL order. Verify statement
  rollback, reopen, compatibility and corruption rejection.

# 0.10.0 — VARCHAR and import upserts

- Persist optional VARCHAR character limits in the catalog, snapshots and WAL.
- Validate UTF-8 and enforce limits on assignments and persisted rows.
- Add CHAR_LENGTH and CHARACTER_LENGTH.
- Support atomic primary-key conflict updates from excluded columns.

# 0.9.0 — outer joins, conditional SQL and inserts from queries

- RIGHT and FULL OUTER JOIN support hash, integer primary-key and nested-loop
  plans. Unmatched rows flow through later joins before WHERE.
- INSERT SELECT, DEFAULT VALUES and ON CONFLICT DO NOTHING use the existing
  atomic write and recovery path. CREATE TABLE accepts IF NOT EXISTS and a
  single-column integer PRIMARY KEY table constraint.
- Add simple and searched CASE, COALESCE, NULLIF, GREATEST and LEAST.
- Add IN lists, BETWEEN and bytewise LIKE with optional ESCAPE, and their
  negated forms. Add ABS, SIGN, MOD, %, OCTET_LENGTH and space trimming.
- Add EVERY/BOOL_AND and BOOL_OR with FILTER and NULL handling.
- Accept parameters for LIMIT, OFFSET and FETCH, LIMIT ALL, END, and
  COMMIT TRANSACTION / ROLLBACK TRANSACTION.

# 0.8.0 — spillable GROUP BY input

- Nonzero sort budgets select external sort grouping; zero retains DSA hash grouping.
- Sort evaluated group keys and FILTER-qualified aggregate arguments, using
  source ordinals to preserve checked integer SUM order.
- Reuse DSA Swiss DISTINCT maps across groups instead of retaining every
  group’s keys simultaneously. A single large DISTINCT set remains resident.
- Separate group input diagnostics via db_group_sort_stats and --sort-stats.
- Preserve the C89 API, DSA pin, WAL and snapshot formats.

# 0.7.0 — external DISTINCT, row limiting and compaction

- SELECT DISTINCT shares the external ORDER BY sorter. It removes duplicate
  projected tuples within each run and again when merging pairs of runs.
- FETCH FIRST/NEXT supports ONLY and WITH TIES. Peer comparisons use the
  user-specified ORDER BY keys across batch and temporary-file boundaries.
- IS [NOT] DISTINCT FROM and Boolean truth tests work in expressions and
  predicates. Primary-key and hash joins can use equality conjuncts alongside
  residual ON or WHERE conditions. NULL-safe hash joins retain matching NULLs.
- Embedders can choose a temporary directory per prepared plan and inspect
  execution counters. The CLI exposes `--temp-dir` and `--sort-stats`.
- VACUUM compacts committed history and deleted row slots in the existing
  live format. The supplied demo includes its readiness marker in Git clones.
- Added real stdio fault injection, allocator sweeps, constrained-memory and
  text-lifetime checks, cross-version reads, crash trials and SQLite comparisons.

# 0.6.0 — disk-backed ORDER BY

Full ordering can spill to temporary runs using the existing SQL comparator.
The embedded API and CLI accept a run-size target. Oversized top-N windows
can use the external sort. Snapshot and WAL formats remain compatible.

# 0.5.0 — hash joins and grouped expressions

Unindexed column equality joins build a temporary hash table through DSA.
Repeated right-side keys retain all matching rows. NULL keys, deleted rows,
nested left joins and repeated execution are covered by the tests. A build
that hits the database memory budget falls back to a scan.

GROUP BY accepts expressions, output aliases and ordinals. Aggregates accept
FILTER predicates, including in HAVING and ORDER BY. Filtered-out rows skip
argument evaluation. Distinct arguments are tracked within each group after
filtering.

# 0.4.0 — relational queries

The query executor supports chained inner, left outer and cross joins,
including self-joins and qualified wildcards. Simple joins on the right
input's integer primary key use its DSA Robin Hood index.

GROUP BY and HAVING support grouped reporting with COUNT, SUM, MIN and MAX.
DSA Swiss maps hold groups and DISTINCT sets. Multi-key ORDER BY supports
direction, NULL placement, expressions, aliases and ordinals. With a finite
LIMIT, a DSA min-max heap bounds sorting space by LIMIT + OFFSET.
EXPLAIN identifies the access path, join method, grouping and sorting strategy.

The on-disk formats and DSA pin are compatible with 0.3.1. The source archive
contains the supplied demo database. Extract into a fresh directory when an
existing checkout also holds a working database.

# 0.3.1 — prepared-read buffer reuse

This update starts from the user-supplied `dsa-db-0.3.0.zip`, verified against
its SHA-256 manifest. SQL features, transactions, storage formats, and pinned
dependencies are preserved.

Previously, every `db_execute()` freed and allocated the result vectors even
when a prepared SELECT retained the same projection types and batch size.
The engine now restarts the cursor while keeping reusable vector capacity.
Binding-dependent type changes rebuild the affected data arrays. Allocation
failure releases the partial batch and permits a later retry.

`db_reset()` still frees the buffers and releases the read guard.
`db_finalize()` still frees all statement resources. Borrowed results expire
at the same API boundaries. Cached capacity remains charged to the database's
memory budget. After `DB_DONE`, bind and execute again directly to reuse it.

New tests verify 1,000 lookups without allocation after warmup, explicit reset
returning memory, restarting an active cursor, INTEGER/NULL/TEXT/BOOLEAN type
transitions, embedded-NUL text, allocation failure and retry, and cleanup.
This removes a concrete source of overhead; no throughput improvement or
comparison with another database is claimed.

## Updating

Extract into a new source directory, or apply the separate patch from the
root of an unmodified 0.3.0 checkout. Keep database and snapshot files outside
the source replacement. Existing 0.3.0 storage formats remain unchanged.
The supplied `flake.lock` is unchanged; the package version is now 0.3.1.

```sh
nix flake check
nix run -- --database demo.db -e "SELECT name,balance FROM accounts WHERE id=1;"
```

Current validation is in `docs/validation.txt`. The original supplied release
record is retained in `docs/validation-0.3.0.txt` as historical evidence.
Nix checks were not rerun on this update host because Nix is unavailable.
