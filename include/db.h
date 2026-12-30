#ifndef DSA_DB_H
#define DSA_DB_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Supported hosts must have a long covering the complete range below. */
#define DB_INTEGER_MIN (-2147483647L - 1L)
#define DB_INTEGER_MAX 2147483647L

typedef struct db db_t;
typedef struct db_stmt db_stmt_t;

typedef enum db_status {
    DB_OK = 0, DB_ROW = 1, DB_DONE = 2,
    DB_ERROR = -1, DB_NOMEM = -2, DB_LIMIT = -3, DB_SYNTAX = -4,
    DB_TYPE = -5, DB_RANGE = -6, DB_NOT_FOUND = -7, DB_CONSTRAINT = -8,
    DB_BUSY = -9, DB_STATE = -10, DB_CANCELLED = -11,
    DB_IO = -12, DB_CORRUPT = -13, DB_FORMAT = -14, DB_IO_UNCERTAIN = -15,
    DB_DENIED = -16,               /* A privilege is missing (SQLSTATE class 42, 0P, 0L). */
    DB_UNSUPPORTED = -17           /* Valid operation not implemented in the selected mode. */
} db_status_t;

typedef enum db_type {
    DB_NULL = 0, DB_INTEGER = 1, DB_BOOLEAN = 2, DB_TEXT = 3, DB_BIGINT = 4, DB_DECIMAL = 5,
    DB_DATE = 6, DB_TIME = 7, DB_TIMESTAMP = 8, DB_DOUBLE = 9,
    DB_INTERVAL_YM = 10, DB_INTERVAL_DT = 11,  /* INTERVAL YEAR TO MONTH, INTERVAL DAY TO SECOND */
    DB_BINARY = 12,                            /* BINARY, VARBINARY and BLOB: octet strings */
    DB_TIME_TZ = 13, DB_TIMESTAMP_TZ = 14,     /* TIME and TIMESTAMP WITH TIME ZONE */
    DB_JSONB = 15,                             /* JSONB: a document in binary form */
    DB_INTERVAL = 16,                          /* PostgreSQL's interval: months, days, microseconds */
    DB_RECORD = 17,                            /* A composite value: a composite type's, a row's */
    /* Collections: DB_ARRAY + t is an array of t, DB_MULTISET + t a
     * multiset of t (t is DB_NULL for an empty constructor's elements). */
    DB_ARRAY = 64, DB_MULTISET = 96
} db_type_t;

typedef struct db_text {
    const char *data;
    size_t size;
} db_text_t;

/* A column vector. NULL entries have valid[i] == 0. INTEGER and BOOLEAN
 * use integers. TEXT, BINARY, BIGINT, DECIMAL, DOUBLE and temporal types
 * use texts; a BIGINT (as COUNT and SUM of INTEGERs are) also uses
 * integers where a long holds 64 bits. A BINARY view holds the octets
 * themselves (size bytes, which may include NUL bytes). WITH TIME ZONE views are the local time in the
 * value's own zone followed by its displacement, +HH:MM or -HH:MM.
 * Temporal views are NUL-terminated ISO dates and/or local times. Wide numeric views
 * are exact, NUL-terminated base-ten strings with the reported scale. DOUBLE
 * views are the shortest base-ten strings that strtod converts back to the
 * same IEEE 754 binary64 value. Interval views are [-]Y-M for year-month and
 * [-][D ]HH:MM:SS[.ffffff] for day-time intervals. A collection's view is
 * an encoding read with db_collection_next. A JSONB view is the document
 * in its binary form, which db_jsonb_view_text writes as JSON text. An
 * unused pointer is NULL.
 * A statement set to db_raw_doubles reads DOUBLE columns as reals, the
 * binary64 values themselves, with texts NULL; otherwise reals is NULL. */
typedef struct db_vector {
    db_type_t type;
    const unsigned char *valid;
    const long *integers;
    const db_text_t *texts;
    const double *reals;
} db_vector_t;

/* A JSONB view as JSON text, as PostgreSQL prints jsonb: at most room
 * bytes of it written to out (which may be NULL); its whole length, or 0
 * for bytes that are no document. */
size_t db_jsonb_view_text(const db_text_t *view, char *out, size_t room);
/* An interval's text (DB_INTERVAL_YM's 1-2, DB_INTERVAL_DT's 1 02:00:00,
 * as a view holds it) as PostgreSQL prints it, its "postgres" style
 * ("1 year 2 mons", "1 day 02:00:00"): into out, its length. */
#define DB_INTERVAL_TEXT 128
size_t db_interval_pg_text(int type, const char *text, size_t n, char out[DB_INTERVAL_TEXT]);
/* A DB_INTERVAL's text (PostgreSQL's, as a view holds it) as months, days
 * and microseconds: 1 when it is one. */
int db_pgi_read(const char *text, size_t size, long *months, long *days, long *micros);

typedef struct db_batch {
    size_t row_count;
    size_t column_count;
    const db_vector_t *columns;
} db_batch_t;

typedef struct db_error {
    db_status_t code;
    size_t offset;                 /* Zero-based SQL byte offset. */
    char message[192];
    char sqlstate[6];              /* SQLSTATE: class and subclass, "00000" on success. */
} db_error_t;

/* allocate must provide malloc-compatible alignment. Set both callbacks
 * or neither. They and allocator_user must outlive the database.
 * Fields are only ever added at the end. The calls that take a config
 * pass the size of the struct the program was built with (the macros at
 * the end of this header do), so the library reads only the fields a
 * program has and gives the rest their defaults: a program built against
 * an older header, or a foreign-function mirror of the eight 1.0 fields
 * calling the plain symbols, keeps working. */
typedef struct db_config {
    size_t memory_limit;
    size_t max_sql_bytes;
    size_t max_expression_nodes;
    size_t max_expression_depth;
    size_t batch_rows;
    void *(*allocate)(size_t bytes, void *user);
    void (*release)(void *pointer, void *user);
    void *allocator_user;
    /* The buffer pool's frames, in bytes: with it, rows past
     * row_eviction_threshold percent of memory_limit leave memory for a
     * heap file it caches. 0 keeps every row in memory. At most half of
     * memory_limit. */
    size_t buffer_pool_size;
    /* Initial paged_secondary setting, including offline index builds.
     * -1 uses the build default (posting lists), 0 selects v1 (no
     * postings), 1 posting lists, 2 a tree entry for each posting (v2
     * and the versions before lists). Reading an index always uses its
     * header to determine the actual format. */
    int paged_secondary;
    /* An encrypted live store: the key, any bytes (a passphrase). A
     * directory made with a key is encrypted, each page sealed with
     * ChaCha20-Poly1305 under a random key of its own that dsadb.keys
     * keeps sealed by this one, and opens only with it; a directory
     * made without one is plain and refuses a key (DB_STATE). Opening
     * with the wrong key fails with DB_DENIED (SQLSTATE 28P01), without
     * one with DB_DENIED (28000). The passphrase goes through
     * encryption_iterations rounds of PBKDF2-HMAC-SHA-256 when a store
     * is made or rekeyed (0: 256,000). The bytes are read at the call. */
    const void *encryption_key;
    size_t encryption_key_size;
    unsigned long encryption_iterations;
    /* A live store made with page_compression 1 keeps its data file's
     * pages LZ4-compressed, packed into its blocks under a map written at
     * each checkpoint; 0 keeps them plain. An existing store keeps what it
     * was made with. */
    int page_compression;
} db_config_t;

typedef enum db_sort_method {
    DB_SORT_NONE, DB_SORT_MEMORY, DB_SORT_TOP_N, DB_SORT_EXTERNAL
} db_sort_method_t;

/* Search work in this execution of the outer statement. A zero count
 * alone cannot distinguish an empty probe from a scan. The used flags
 * record the candidate sources actually chosen. */
typedef struct db_search_stats {
    size_t text_candidates, range_candidates, candidates;
    size_t distance_calls, score_reuses;
    size_t spatial_candidates, spatial_builds, spatial_delta;
    /* Fixed top-N tuple pool, heap slots and sequence numbers. */
    size_t heap_bytes;
    int text_used, range_used, spatial_used, redacted;
    /* The first source that SET candidate_budget turned away (DB_SOURCE_*,
     * DB_SOURCE_NONE when none was) and how many rows it had; the
     * statement then read the table or a source within the budget. */
    int budget_source;
    size_t budget_rows;
    /* A period index (an interval tree over an index on a period's start
     * and end): rows it offered, trees built, changed slots carried. */
    size_t period_candidates, period_builds, period_delta;
    int period_used;
} db_search_stats_t;

enum { DB_SOURCE_NONE, DB_SOURCE_RANGE, DB_SOURCE_IN, DB_SOURCE_TEXT, DB_SOURCE_POINT, DB_SOURCE_PERIOD };

typedef struct db_sort_stats {
    db_sort_method_t method;
    size_t input_rows, initial_runs, merge_passes, duplicates_removed;
} db_sort_stats_t;

/* Runtime counters per FROM join in SQL order. Synthetic outer rows do
 * not count as candidates or matches. Counts reset at execute/reset. */
typedef struct db_join_stats {
    size_t key_columns, hash_builds, hash_probes, hash_fallbacks, candidates, matches;
} db_join_stats_t;

/* Per-execution page-source activity, excluding the initial catalog scan.
 * page_reads counts DSA pager misses across the left input and paged joins. */
typedef struct db_page_scan_stats {
    unsigned long ranges, base_rows, replacements, page_reads;
} db_page_scan_stats_t;
void db_page_scan_stats(const db_stmt_t *stmt, db_page_scan_stats_t *out);

typedef struct db_memory_stats {
    size_t used;
    size_t peak;
    size_t limit;
} db_memory_stats_t;

/* All calls on a database require external serialization.
 * One database may have multiple active read cursors; writes then return BUSY.
 * Config values are explicit: call db_config_init before changing defaults. */
void db_config_init(db_config_t *config);
db_status_t db_open(const db_config_t *config, db_t **out);
/* Open/create a live database directory, holding its exclusive lock until
 * close. Each successful autocommit write or explicit COMMIT is durable.
 * IO_UNCERTAIN during commit requires finalize/close/reopen before use. */
db_status_t db_open_live(const db_config_t *config, const char *directory, db_t **out);
/* Seed an empty live database from a format-1 snapshot in a single commit. */
db_status_t db_seed_live(const db_config_t *config, const char *directory,
                         const char *snapshot_path, db_t **out);
int db_in_transaction(const db_t *db);
/* Whether the session reads backslash escapes in '...' strings (after SET
 * sql_mode, as MySQL does, or SET standard_conforming_strings = off), and
 * "..." as strings: what a client splitting statements at ';' needs.
 * Bit 1: backslashes; bit 2: double-quoted strings. */
int db_string_escapes(const db_t *db);
db_status_t db_checkpoint(db_t *db);
/* Makes every commit durable: syncs the log of the commits SET
 * synchronous_commit = off left unsynced (one sync for many commits). */
db_status_t db_sync(db_t *db);
/* Group commit: with on, a commit that synchronous_commit would have
 * synced returns without the sync and leaves it owed (db_sync_owed);
 * the caller holds its acknowledgment until one db_sync pays for every
 * commit since, as a server does for the commits that arrive together. */
void db_set_group_commit(db_t *db, int on);
/* Write-behind: with on, a commit of a live store leaves its last log
 * page in memory, so that the commits that follow share its write: the
 * page's write and the log's commit (with a sync any of them wanted,
 * which is owed meanwhile, as with group commit) are owed until
 * db_write_behind_flush, or until anything else uses the store, which
 * writes them first. The caller says nothing about those commits to
 * anyone until it has flushed, as a server does with the replies of the
 * commits that arrive together. A flush that fails leaves the database
 * to open again (DB_IO_UNCERTAIN). Off by default. */
void db_set_write_behind(db_t *db, int on);
int db_write_behind_owed(const db_t *db);
db_status_t db_write_behind_flush(db_t *db);
int db_sync_owed(const db_t *db);
/* The owed sync on another thread, while db's own goes on: db_sync_begin
 * takes what db_sync would sync (a ticket, NULL when there was none, or
 * when the log syncs only in place and db_sync ran) and leaves nothing
 * owed; commits after it owe their own. db_sync_run syncs it on any
 * thread, touching nothing of db: 0, or the errno that failed. Back on
 * db's thread, db_sync_end frees the ticket: the change stream's records
 * of the commits before db_sync_begin go out (to the archive, replicas
 * and copies), or, when the sync failed, the commits' outcome is
 * uncertain (DB_IO_UNCERTAIN), as when db_sync fails. A later sync of the
 * log (db_sync, a checkpoint) syncs it again rather than count on one
 * under way. */
typedef struct db_sync_ticket db_sync_ticket_t;
db_status_t db_sync_begin(db_t *db, db_sync_ticket_t **ticket);
int db_sync_run(db_sync_ticket_t *ticket);
db_status_t db_sync_end(db_t *db, db_sync_ticket_t *ticket);
/* Repack committed rows and reclaim live database history. */
db_status_t db_vacuum(db_t *db);
/* An encrypted live store's new passphrase: its key sealed again under
 * it (dsadb.keys replaced atomically), no page rewritten. iterations 0
 * keeps the store's rounds. DB_STATE for a plain store. */
db_status_t db_rekey(db_t *db, const void *key, size_t size, unsigned long iterations);
/* 1 for an encrypted live store. */
int db_encrypted(const db_t *db);
/* Repack a live store and publish a derived, on-disk B+ tree over the
 * compacted generation. A failed publication can follow a committed
 * VACUUM. The live pages and WAL remain authoritative. */
db_status_t db_vacuum_indexed(db_t *db);
/* Offline rebuild over a previous VACUUM image. Keeps the generation,
 * stream serial and later commits. DB_STATE if no such base exists. */
db_status_t db_rebuild_live_index(const db_config_t *config, const char *directory);
/* Offline streaming compaction of a live directory. The old base
 * and its WAL history are checked before a new base is written. Pass
 * the archive directory to continue archiving, or NULL to disable it. */
typedef struct db_paged_compact_stats {
    db_memory_stats_t memory;
    unsigned long pages_before, pages_after, serial_before, serial_after;
    unsigned long segments, changed_slots; /* Meaningful when indexed_before is true. */
    int indexed_before;
} db_paged_compact_stats_t;
db_status_t db_compact_paged(const db_config_t *config, const char *directory, const char *archive,
                             db_paged_compact_stats_t *stats);
typedef struct db_live_index_stats {
    unsigned long base_serial, tail_segments, inserts, updates, deletes;
    unsigned long base_pages, changed_slots, changed_blocks;
} db_live_index_stats_t;
/* Nonzero if this paged live reader opened an indexed generation. */
int db_live_index_stats(db_t *db, db_live_index_stats_t *out);
/* The change tails of this connection's paged tables, summed: changed
 * slots in memory and on the private pages of paged_tail_rows, primary
 * keys on those pages, moves to them so far, and the pages they take;
 * the secondary keys kept for the changed slots' versions (codes), and
 * the tables that gave them up past a sixteenth of the memory budget
 * (codes_dropped: their secondary probes read every changed slot).
 * Nonzero if some table has a tail. */
/* runs: the store's durable runs the tails read (paged_runs); run_slots
 * their versions; flushes and merges this handle wrote, merging 1 while
 * a merge is spread over commits (paged_merge_pace), flushing 1 while a
 * run is written in the background (paged_flush_background), and the
 * flushes and merges that failed (their changes stayed in the tails). */
typedef struct db_live_tail_stats {
    unsigned long memory_slots, page_slots, page_keys, moves, pages;
    unsigned long codes, codes_dropped;
    unsigned long runs, run_slots, flushes, merges, merging, flushing, failures;
} db_live_tail_stats_t;
int db_live_tail_stats(db_t *db, db_live_tail_stats_t *out);
/* Validate the current catalog, row IDs, live counts and primary keys.
 * On paged readers this scans the logical rows and uses a temporary key set
 * per block for ordered, disjoint ranges, or per table otherwise. */
db_status_t db_integrity_check(db_t *db);
/* Save an independent snapshot, atomically replacing path on POSIX.
 * IO_UNCERTAIN means rename succeeded but directory sync failed.
 * Opening a snapshot creates an independent in-memory database. On error
 * *out is NULL. Later writes require another explicit save to persist. */
db_status_t db_save_snapshot(db_t *db, const char *path);
/* Immutable indexed snapshot. Existing snapshot opens recognize both
 * formats. Paged opens validate pages on demand. */
db_status_t db_save_indexed_snapshot(db_t *db, const char *path);
typedef struct db_indexed_stats {
    unsigned long data_pages, index_pages, entries, height;
    unsigned long data_reads, index_reads, key_probes, id_probes;
} db_indexed_stats_t;
/* Cumulative page-store reads since open, excluding the manifest.
 * All zero on handles without a paged index. */
void db_indexed_stats(db_t *db, db_indexed_stats_t *out);
/* The database as SQL that makes it again: roles, schemas, types,
 * sequences, tables and their rows, views, routines, triggers, policies,
 * privileges and comments, in an order a new database accepts (dsadb
 * --dump). write() gets the text in pieces; an error it returns stops
 * the dump and is returned. */
/* A complete logical dump is owner-only. A denied request never calls
 * the writer. Back up the result as private data, not a row-filtered view.
 * The writer must not make calls on the database handle it is dumping. */
typedef db_status_t (*db_dump_writer_t)(void *user, const char *text, size_t size);
db_status_t db_dump(db_t *db, db_dump_writer_t write, void *user);
db_status_t db_open_snapshot(const db_config_t *config, const char *path, db_t **out);

/* Read-only SQL on an immutable snapshot or an existing live directory.
 * Live readers pin the recovered generation until close. They may
 * coexist with each other and one paged writer. Opens can return DB_BUSY
 * during append or maintenance. Reopen for a newer committed view.
 * The left input streams pages. Eligible primary-key joins probe right
 * blocks. Other joins may materialize or rescan their right input.
 * RIGHT and FULL joins also track matched right slots.
 * Ordinary opens validate encoding and IDs while scanning. Indexed
 * generations check skipped pages on demand or during integrity_check.
 * Peak engine memory includes catalog, insert ranges, sparse changed-slot
 * locations, WAL metadata, active cursors and the current decoded rows. */
db_status_t db_open_snapshot_reader(const db_config_t *config, const char *path, db_t **out);
db_status_t db_open_live_reader(const db_config_t *config, const char *directory, db_t **out);
/* A single transactional paged writer over an existing indexed
 * generation. DML on supported tables only. No fallback to a resident
 * open. DB_STATE means a resident open or indexed vacuum is needed. */
db_status_t db_open_paged_writer(const db_config_t *config, const char *directory, db_t **out);
typedef struct db_paged_write_stats {
    unsigned long commits, records, inserts, updates, deletes;
    unsigned long pending_records;
    size_t pending_bytes;
} db_paged_write_stats_t;
int db_paged_write_stats(const db_t *db, db_paged_write_stats_t *out);
/* Current handle's committed view and WAL counters. A reader keeps its
 * serial and epoch until closed. Checkpoint needs all readers closed.
 * generation: of the store's files the handle has (an online compaction
 * makes the next); compactions: the online ones this writer ran, and
 * compaction_ms their milliseconds in all. */
typedef struct db_live_view_stats {
    int reader;
    unsigned long serial, epoch, wal_pages, mapped_pages, checkpoints, deferred;
    unsigned long generation, compactions;
    double compaction_ms;
} db_live_view_stats_t;
int db_live_view_stats(const db_t *db, db_live_view_stats_t *out);
/* A compaction in the background (compaction_background; VACUUM
 * (BACKGROUND)): a forked child writes the store's image while the
 * writer goes on committing, then the writer copies the commits since,
 * a slice after each commit, and switches to the new files. Without a
 * live store's writer (resident or paged) it is the ordinary one. */
db_status_t db_vacuum_background(db_t *db);
/* Whether the change stream's consumer (db_set_change_stream) follows a
 * background compaction: past it the records number the slots anew, and
 * a record 'R' at its serial says how (db_stream_apply applies it, as
 * replicas and copies in memory do). Off by default: a store with such a
 * stream then compacts the ordinary way, and turning it off gives up one
 * that runs (the server: as a base backup begins). An archive and the
 * history kept for replication slots always follow. */
void db_set_stream_renumbering(db_t *db, int on);
/* An exported snapshot of now, named as PostgreSQL's look: until it is
 * released, a REPEATABLE READ or SERIALIZABLE transaction that has read
 * nothing reads as of it after SET TRANSACTION SNAPSHOT 'name' (the
 * server exports a logical slot's, as CREATE_REPLICATION_SLOT does). */
db_status_t db_snapshot_export(db_t *db, char name[48]);
void db_snapshot_unexport(db_t *db, const char *name);
/* Whether no table keeps slots for deleted rows: a snapshot of the
 * database then numbers its rows as its store does (VACUUM packs them). */
int db_slots_packed(db_t *db);
/* Those started, finished and given up; running: 1 while the child
 * writes its image, 2 while the writer copies; the milliseconds the
 * writer took to start the last one (the fork); the last finished one's
 * from the fork to the switch, those the writer waited at the switch, and
 * the segments it copied; why the last one was given up. replayed: the
 * segments a paged writer's last switch replayed itself, 0 when the
 * shadow had replayed them as they were copied. */
typedef struct db_compaction_stats {
    unsigned long started, finished, abandoned, segments;
    int running;
    double start_ms, last_ms, stall_ms;
    char abandoned_why[128];
    unsigned long replayed;
} db_compaction_stats_t;
int db_compaction_stats(const db_t *db, db_compaction_stats_t *out);
/* Buffered private payload before spilling. 0 forces a temporary file,
 * (size_t)-1 disables spill. Configure before any pending changes. */
db_status_t db_set_paged_write_memory(db_t *db, size_t limit);
/* Maximum length of a private transaction file. Zero prohibits disk
 * spill. The default is (size_t)-1. In-memory changes are unaffected. */
db_status_t db_set_paged_spill_limit(db_t *db, size_t limit);
/* Undo records, saved block summaries and slot images: resident bytes
 * (excluding spare capacity of the record vector), current and peak
 * private pages. Batches spill past a thirty-second of the budget. */
typedef struct db_paged_spill_stats {
    size_t memory_threshold, file_limit, active_bytes, peak_bytes, bytes_read, bytes_written;
    unsigned long files;
    size_t undo_memory;
    unsigned long undo_pages, undo_peak_pages;
} db_paged_spill_stats_t;
int db_paged_spill_stats(const db_t *db, db_paged_spill_stats_t *out);

/* Sequential read of an immutable snapshot. The table callback precedes its
 * rows, including for an empty table. The row callback receives the stable
 * table-local ID and one-row batches with the same representation as db_next. All views are borrowed
 * for the duration of the callback. Return DB_OK to continue or any other
 * status to stop. Either callback may be NULL. A NULL table selects all
 * tables, otherwise the name must match the stored spelling exactly.
 * The scan validates page and cell encoding without constructing PK indexes.
 * A later error can occur after earlier rows have been delivered. */
typedef struct db_snapshot_column {
    const char *name;
    db_type_t type;
    int primary, not_null, smallint, fixed_char, has_default;
    long char_limit;
    unsigned char precision, scale;
} db_snapshot_column_t;

typedef db_status_t (*db_snapshot_table_fn)(void *user, const char *name,
    size_t width, const db_snapshot_column_t *columns, unsigned long rows);
typedef db_status_t (*db_snapshot_row_fn)(void *user, unsigned long row_id, const db_batch_t *row);
db_status_t db_visit_snapshot(const db_config_t *config, const char *path,
    const char *table, db_snapshot_table_fn on_table, db_snapshot_row_fn on_row,
    void *user);
/* As above. Reports engine heap usage after cleanup of the scan, before
 * closing the handle. Statistics are zero if the handle could not be opened. */
db_status_t db_visit_snapshot_stats(const db_config_t *config, const char *path,
    const char *table, db_snapshot_table_fn on_table, db_snapshot_row_fn on_row,
    void *user, db_memory_stats_t *memory);
/* Close discards an open transaction. BUSY leaves a handle with outstanding statements alive.
 * IO_UNCERTAIN: closed, but commits that synchronous_commit off left
 * unsynced failed to sync, so they may not survive a system crash. */
db_status_t db_close(db_t *db);
/* Elements of a collection's view (a vector of type DB_ARRAY + t or
 * DB_MULTISET + t), in order: start with *offset 0; each call reads the
 * element at *offset, advances it and returns 1, or returns 0 after the
 * last. The element is given as a vector of type t would give it: *valid,
 * then *integer (INTEGER and BOOLEAN) or *text, which points into the
 * view (TEXT, BINARY) or into buffer (other types). */
#define DB_ELEMENT_BUFFER 80
size_t db_collection_size(const db_text_t *view);
int db_collection_next(const db_text_t *view, db_type_t element_type, size_t *offset, int *valid,
                       long *integer, db_text_t *text, char buffer[DB_ELEMENT_BUFFER]);
/* A collection's text as PostgreSQL prints an array ({1,2}, {"a b",NULL},
 * {{1,2},{3,4}}): at most room bytes of it into out (which may be NULL);
 * its whole length. */
size_t db_array_pg_text(int type, const db_text_t *view, char *out, size_t room);
/* A record's view (a vector of type DB_RECORD: a composite type's value,
 * a row's) is an encoding of its fields: db_record_size counts them, and
 * db_record_next reads the field at *offset (from 0) as
 * db_collection_next reads an element, with its type in *type (that of a
 * NULL field 0), and advances *offset; 0 after the last field. */
size_t db_record_size(const db_text_t *view);
int db_record_next(const db_text_t *view, size_t *offset, int *type, int *valid, long *integer, db_text_t *text,
                   char buffer[DB_ELEMENT_BUFFER]);
/* A record's text as PostgreSQL prints it ((1,"a b",), a NULL field
 * empty): at most room bytes into out (which may be NULL); its length. */
size_t db_record_pg_text(const db_text_t *view, char *out, size_t room);

const db_error_t *db_last_error(const db_t *db);
/* PostgreSQL's fields of the last error, beside its message: 'n' the
 * constraint, 't' the table, 's' its schema, 'c' the column and 'D' the
 * detail (Key (id)=(1) already exists.); NULL where it has none. */
const char *db_last_error_field(const db_t *db, int field);
void db_memory_stats(const db_t *db, db_memory_stats_t *out);
/* Logical GROUP BY, ORDER BY and SELECT DISTINCT run size for future prepares. Zero keeps sorts in memory. */
void db_set_sort_memory(db_t *db, size_t bytes);
/* Copies the directory for future prepares. NULL restores the system default. */
db_status_t db_set_temp_directory(db_t *db, const char *path);
/* Counters survive exhaustion, cancellation, and fetch errors until reset/execute. */
void db_search_stats(const db_stmt_t *stmt, db_search_stats_t *out);
void db_sort_stats(const db_stmt_t *stmt, db_sort_stats_t *out);
/* Separate counters for the GROUP BY input sort (zero for hash/global aggregation). */
void db_group_sort_stats(const db_stmt_t *stmt, db_sort_stats_t *out);
/* Aggregate argument sort totals, including SUM replay passes. */
void db_distinct_sort_stats(const db_stmt_t *stmt, db_sort_stats_t *out);
/* The commit the library was built from (git's short hash, "-dirty" with
 * changes, "unknown" outside a checkout): the project has no version
 * numbers. A program is built against the header of that same commit. */
const char *db_version(void);
/* Engine settings, as SET and SHOW name them (synchronous_commit,
 * checkpoint_pages): DB_NOT_FOUND for an unknown name, DB_RANGE for a
 * value it does not take. out receives SHOW's text. */
db_status_t db_set_setting(db_t *db, const char *name, const char *value);
db_status_t db_get_setting(db_t *db, const char *name, char *out, size_t size);
/* Sessions: one database serving several connections. A session keeps
 * what SET, SET TIME ZONE, SET SCHEMA, SET SESSION AUTHORIZATION, SET
 * ROLE, PREPARE and DECLARE CURSOR leave for later statements, and its
 * open transaction: use parks the current session's transaction (READ
 * COMMITTED: its row changes leave the tables while others run, and the
 * rows it wrote stay locked) and brings the other session's back. A
 * transaction that cannot park (one that changed the schema or a table
 * with foreign keys, REPEATABLE READ or SERIALIZABLE, more than 1,024
 * rows, an open cursor) keeps the database: use fails with DB_BUSY. A
 * statement that would change a row a parked transaction locked, or add
 * a key one of its rows holds, is undone and fails with DB_BUSY (55P03):
 * db_lock_holder names the session to wait for, after whose COMMIT or
 * ROLLBACK the statement can run again. While transactions are parked,
 * schema changes wait for them the same way. NULL is the handle's own
 * session. Freeing a session rolls back its parked transaction. */
typedef struct db_session db_session_t;
db_status_t db_session_new(db_t *db, db_session_t **out);
/* max_prepared_transactions: how many transactions PREPARE TRANSACTION
 * may keep at once (0, the default as in PostgreSQL, disables two-phase
 * commit). Prepared transactions of a live directory survive a restart. */
void db_set_max_prepared_transactions(db_t *db, long count);
/* A host that queues NOTIFYs to send at commit (the server) says whether
 * the session in use has any: PREPARE TRANSACTION then refuses (0A000). */
void db_set_notifies_pending(db_t *db, int pending);
/* NOTIFY channel, 'payload' and pg_notify(channel, payload), in SQL,
 * functions and triggers: once a consumer is on (a server's LISTEN, or
 * the application's), each commit's notifications wait, in commit order,
 * for db_notification_take. It gives the oldest, its text valid until the
 * next call, its sender's pid (db_session_set_pid) and session (NULL: the
 * handle's own), and 1; or 0 when none waits. A transaction's same
 * channel and payload come once; a rollback's, those after a rolled back
 * savepoint and a failed statement's never. */
void db_notify_consumer(db_t *db, int on);
int db_notification_ready(const db_t *db);
int db_notification_take(db_t *db, const char **channel, const char **payload, long *pid, const void **session);
/* A host that watches rows (the server's WATCH of Redis keys): at each
 * COMMIT of db, while the watch is on, fn sees each changed row of the
 * tables in schema, by its first column's bytes (a TEXT's or a BINARY's)
 * before and after the change, the table's name without its schema; data
 * NULL for none (an insert's before, a delete's after). A change whose
 * rows it cannot name gives neither: TRUNCATE, DROP, a rename or a column
 * change of the table; and a commit of a paged writer, table NULL then.
 * fn runs inside the commit and must not use db. While the watch is on, a
 * write outside a transaction to a database without a live store runs in
 * one of its own, so that its rows are journaled for fn too. One watch
 * per handle, set or cleared (fn NULL) while no other thread uses db;
 * db_commit_watch_on may change at any time on db's own thread. */
typedef void (*db_commit_fn)(void *user, const char *table, const db_text_t *before, const db_text_t *after);
db_status_t db_set_commit_watch(db_t *db, const char *schema, db_commit_fn fn, void *user);
void db_commit_watch_on(db_t *db, int on);
/* Logical replication (logical.c): a walsender's changes of a publication
 * from a segment it streams (none: *out NULL), and the publication's rows
 * as they stand, both in logical form (malloc'd by the database's
 * allocator: db_free_bytes); a subscriber's one record applied in one
 * transaction with the serial it reached (copied: the first copy done). */
db_status_t db_logical_filter(db_t *db, const char *publication, const unsigned char *segment, size_t size,
                              unsigned char **out, size_t *out_size);
db_status_t db_logical_snapshot(db_t *db, const char *publication, unsigned char **out, size_t *out_size);
db_status_t db_logical_apply(db_t *db, const char *subscription, unsigned long serial, int copied,
                             const unsigned char *changes, size_t size);
void db_free_bytes(db_t *db, void *bytes);
/* PostgreSQL's logical replication slots, kept in a hidden table: a name,
 * its output plugin, and the serial its consumer has confirmed. While one
 * exists, the store keeps the records its slots have not confirmed (in
 * dsadb.slots, beside its pages), across restarts and crashes. */
db_status_t db_slot_create(db_t *db, const char *name, const char *plugin, unsigned long serial);
db_status_t db_slot_drop(db_t *db, const char *name);
db_status_t db_slot_confirm(db_t *db, const char *name, unsigned long serial);
/* 1 with the slot's plugin (64 bytes) and confirmed serial, else 0. */
int db_slot_find(db_t *db, const char *name, char plugin[64], unsigned long *confirmed);
typedef void (*db_slot_fn)(void *user, const char *name, const char *plugin, unsigned long confirmed);
db_status_t db_slots(db_t *db, db_slot_fn fn, void *user);
/* A segment's commit as pgoutput's messages (PostgreSQL's logical
 * replication protocol, text values) for the publications named (comma
 * separated): Begin, a Relation before each table's changes, Insert,
 * Update, Delete and Truncate, then Commit, its LSN the serial; each with
 * its length (4 bytes, big-endian) before it. None (*out NULL) when the
 * commit changes none of the publications' tables. */
/* The spans of 65,536 places a commit segment's pgoutput messages take
 * (1 for any other segment, or one written before spans were), and those
 * of a commit's change record (tag 18's bytes) as a writer counts them. */
size_t db_logical_spans(const unsigned char *segment, size_t size);
size_t db_logical_record_spans(const unsigned char *record, size_t length);
db_status_t db_logical_pgoutput(db_t *db, const char *publications, const unsigned char *segment, size_t size,
                                unsigned long serial, unsigned long seconds, unsigned long micros,
                                unsigned char **out, size_t *out_size);
typedef struct db_subscription {
    const char *name, *conninfo, *publication;
    int enabled, copy;              /* copy: the first copy of the tables is still to come. */
    unsigned long serial;           /* The last serial applied. */
} db_subscription_t;
typedef void (*db_subscription_fn)(void *user, const db_subscription_t *subscription);
db_status_t db_subscriptions(db_t *db, db_subscription_fn fn, void *user);
/* Changes when a subscription is created, altered or dropped. */
unsigned long db_subscriptions_serial(const db_t *db);
/* LIKE and ILIKE without ESCAPE take a backslash as their escape in this
 * session, as PostgreSQL's do (the standard has no default escape), and
 * ESCAPE '' turns escaping off: the server's sessions. */
void db_session_set_like_backslash(db_session_t *session, int on);
db_status_t db_session_use(db_t *db, db_session_t *session);
db_status_t db_session_free(db_t *db, db_session_t *session);
/* The pid a session shows in pg_backend_pid(), pg_stat_activity and
 * pg_locks: a server gives each connection's its own. */
db_status_t db_session_set_pid(db_session_t *session, long pid);
/* How many times an advisory lock was let go: a server wakes the
 * connections that waited for one when the count moves. */
unsigned long db_advisory_releases(db_t *db);
/* pg_stat_activity: a server's connections, given by source one at a time
 * (index from 0; 1 with *out filled, 0 past the last). Times are seconds
 * since 1970 (0: none); state is active, idle, idle in transaction or idle
 * in transaction (aborted). */
typedef struct db_activity {
    long pid;
    const char *user, *application, *client_addr, *state, *query, *wait_event_type, *wait_event;
    int client_port;
    double backend_start, xact_start, query_start, state_change;
    const char *backend_type;        /* NULL: client backend; walsender. */
} db_activity_t;
typedef int (*db_activity_fn)(void *user, size_t index, db_activity_t *out);
void db_set_activity_source(db_t *db, db_activity_fn source, void *user);
/* pg_cancel_backend's and pg_terminate_backend's requests, oldest first,
 * for a server to carry out: 1 with the pid (*terminate: end the
 * connection), 0 when none is left. */
int db_next_signal(db_t *db, long *pid, int *terminate);
/* pg_prepared_statements' rows of the protocol's prepared statements: a
 * server's running connection's, named ones, given by source one at a
 * time as db_activity_fn's are. The arrays are type oids, the source's
 * until its next call; prepared_at is seconds since 1970. */
typedef struct db_statement_info {
    const char *name, *text;
    double prepared_at;
    size_t params, results;
    const unsigned long *param_oids, *result_oids;
    unsigned long executions;
} db_statement_info_t;
typedef int (*db_statement_fn)(void *user, size_t index, db_statement_info_t *out);
void db_set_statement_source(db_t *db, db_statement_fn source, void *user);
/* log_min_duration_statement for the running session: milliseconds, -1 off. */
long db_log_min_duration(db_t *db);
/* log_statement for the running session: 0 none, 1 ddl, 2 mod, 3 all. */
int db_log_statement(db_t *db);
/* When pg_stat_reset() last ran (seconds since 1970; the open's time
 * before): a server resets its own counters with the engine's. */
double db_stats_reset_time(const db_t *db);

/* The change stream: every write of a live store, numbered, handed out
 * once the log is synced (kind 'S': a segment, its records in bytes; 'P':
 * a compaction, which a replica runs too; 'R': a background compaction's
 * renumbering of the slots, with db_set_stream_renumbering on). For
 * replicas and archives. */
typedef struct db_stream_record {
    int kind;
    unsigned long serial;
    unsigned long seconds, micros;   /* When it was written, UTC. */
    const unsigned char *bytes;
    size_t size;
} db_stream_record_t;
typedef void (*db_stream_fn)(void *user, const db_stream_record_t *record);
db_status_t db_set_change_stream(db_t *db, db_stream_fn fn, void *user);
/* Segments in the store's history: the serial of the last one. */
unsigned long db_stream_serial(db_t *db);
/* Positions shown as PostgreSQL's LSNs: serial S's commit spans
 * (S << 16, (S + 1) << 16], its pgoutput messages at S << 16 plus their
 * place in it from 1, the Commit's at the end; DB_LSN_END(S), the
 * position after it, is where everything up to S ends (what
 * pg_current_wal_lsn shows, and what a consumer confirms for S).
 * DB_LSN_SERIAL(lsn): the last serial wholly before lsn. A commit whose
 * messages need more places than a span's 65,535 takes n spans
 * (db_logical_spans): the n - 1 serials before it are empty segments,
 * and its messages count from DB_LSN_END(S - n), each at a place of its
 * own; the formulas above hold as they are. */
#define DB_LSN_SHIFT 16
#define DB_LSN_END(serial) (((unsigned long)(serial) + 1UL) << DB_LSN_SHIFT)
#define DB_LSN_SERIAL(lsn) (((unsigned long)(lsn) >> DB_LSN_SHIFT) ? ((unsigned long)(lsn) >> DB_LSN_SHIFT) - 1UL : 0UL)
#define DB_LSN_PLACES 0xFFFFUL
/* A replica's (or a recovery's) next record: applied to the tables and
 * appended to the store; one already applied does nothing. */
db_status_t db_stream_apply(db_t *db, const db_stream_record_t *record);
/* The identity of the store's history (16 hex digits): kept in its
 * directory, copied by base backups and replicas. */
const char *db_identity(db_t *db);
/* A new identity (a promotion's new history), or another store's (a
 * replica's, from its primary's base backup), written to the directory. */
db_status_t db_identity_renew(db_t *db);
db_status_t db_adopt_identity(db_t *db, const char *identity);
/* The histories this one began from, oldest first, as "identity:serial"
 * entries separated by spaces (the serial: the last record the two
 * share); "" for a first history. Kept in dsadb.history, copied by base
 * backups, extended by db_identity_renew. */
const char *db_identity_history(db_t *db);
db_status_t db_adopt_history(db_t *db, const char *history);
/* identity's entry in a history text: 1 with the serial where this
 * history left it. A replica of that identity at or before the serial can
 * follow this history. */
int db_history_find(const char *history, const char *identity, unsigned long *serial);
/* Archiving (point-in-time recovery): every synced write appended to files
 * in directory (NULL: stop), after the archive's last record. */
db_status_t db_set_archive(db_t *db, const char *directory);
db_status_t db_archive_switch(db_t *db);
void db_archive_close(db_t *db);
typedef struct db_archive_stats {
    unsigned long archived, failed, last_serial;
    const char *last_name, *failed_name, *error;
    double last_time, failed_time, reset_time;
} db_archive_stats_t;
int db_archive_stats(db_t *db, db_archive_stats_t *out);
/* An archive's records from serial from on, to fn until it answers
 * nonzero; *next is the serial after the last one read. */
db_status_t db_archive_read(db_t *db, const char *directory, unsigned long from,
                            int (*fn)(void *user, const db_stream_record_t *record), void *user,
                            unsigned long *next);
/* The same, files sealed under another store's keys opened with that
 * store's passphrase (pass_size bytes) and the key file the archive keeps. */
db_status_t db_archive_read_keyed(db_t *db, const char *directory, const void *pass, size_t pass_size,
                                  unsigned long from, int (*fn)(void *user, const db_stream_record_t *record),
                                  void *user, unsigned long *next);
/* The records a store keeps for its replication slots (db_slot_create):
 * the kept records from serial from on, in order, to fn until it answers
 * nonzero; *next: the serial after the last one read. An error when the
 * history begins after from. */
db_status_t db_slot_history_read(db_t *db, unsigned long from,
                                 int (*fn)(void *user, const db_stream_record_t *record), void *user,
                                 unsigned long *next);
/* 1 with the first serial kept, 0 when nothing is. */
int db_slot_history_first(db_t *db, unsigned long *first);
/* A standby's own log (dsadb.received, beside a resident live store): the
 * records it receives, appended, then synced once per round, so it may
 * confirm them as flushed before it applies them. db_received_open opens
 * it (create: made if missing; the records after the store's serial kept,
 * else it begins again); db_received_restart begins it again after a
 * serial;
 * db_received_last is the last one appended (0: none); db_received_read
 * hands out those from serial from on; db_received_prune lets go of the
 * files applied; db_received_close closes it (remove: and removes it). */
db_status_t db_received_open(db_t *db, int create);
int db_receiving(db_t *db);
db_status_t db_received_restart(db_t *db, unsigned long after);
db_status_t db_received_append(db_t *db, const db_stream_record_t *record);
db_status_t db_received_sync(db_t *db);
unsigned long db_received_last(db_t *db);
db_status_t db_received_read(db_t *db, unsigned long from,
                             int (*fn)(void *user, const db_stream_record_t *record), void *user,
                             unsigned long *next);
void db_received_prune(db_t *db, unsigned long applied);
void db_received_close(db_t *db, int remove);
/* A base backup into a new directory: the store as of now, its identity,
 * and backup_label (identity, serial, pages, time). An encrypted store's
 * backup is sealed with the same key (dsadb.keys copied): it opens with
 * the same passphrase. */
db_status_t db_backup(db_t *db, const char *directory);
/* A base backup sealed under a key of its own (a new random key, behind
 * this passphrase), or plain with key NULL: how a plain store becomes
 * encrypted, an encrypted one plain, or one gets a new store key. */
db_status_t db_backup_with_key(db_t *db, const char *directory, const void *key, size_t size,
                               unsigned long iterations);
/* A base backup made as target says: its encryption key (none: plain)
 * and page_compression, the source's whatever they are. */
db_status_t db_backup_as(db_t *db, const char *directory, const db_config_t *target);
/* 1 for a live store whose pages are compressed. */
int db_compressed(const db_t *db);
/* A base backup made before into directory brought up to now (dsadb
 * --base-backup DIR --incremental): when neither store was rewritten
 * since its label (their instances, page 0 alike), only the pages from
 * the label's last on are copied; else all of them, as a new one. A
 * directory without a backup_label gets a new base backup. first (may be
 * NULL): the first page copied (0: all). */
db_status_t db_backup_refresh(db_t *db, const char *directory, unsigned long *first);
/* backup_label: the history's identity, the serial and pages copied, the
 * source's instance and the backup's own (db_store_instance), the first
 * page the last refresh copied. */
typedef struct db_backup_label {
    char identity[17], source[17], store[17];
    unsigned long serial, pages, first;
} db_backup_label_t;
/* 1, or 0 when absent or unreadable. */
int db_backup_label_read(const char *directory, db_backup_label_t *label);
/* Written whole (a new file renamed over the old). 1, or 0. */
int db_backup_label_write(const char *directory, const db_backup_label_t *label);
/* The physical store's own name (dsadb.instance, 16 hexadecimal digits),
 * made the first time it is asked for (a base backup from or into the
 * store) and renewed whenever its pages are rewritten other than by
 * appending (a compaction, a rewind, a copy or refresh of a base backup),
 * so two stores of one instance hold the same pages to the shorter one's
 * last. "" for a database without a live directory. */
const char *db_store_instance(db_t *db);
db_status_t db_store_instance_renew(db_t *db);
/* A live directory opened as it was at serial (dsadb --rewind-from): its
 * store cut back to the end of that segment, durably, so an old primary
 * rejoins as a replica of the history that left it there. DB_STATE when a
 * compaction rewrote the store after serial (a base backup is needed);
 * error (room bytes, may be NULL) says why it failed. */
db_status_t db_open_live_rewound(const db_config_t *config, const char *path, unsigned long serial, db_t **out,
                                 char *error, size_t room);
/* Point-in-time recovery on an opened backup: the archive's later
 * records applied up to target_time (a timestamp; records at it included
 * unless !inclusive) or target_serial (0: none); neither: all. A recovery
 * that stops before the archive's last record begins a new history: the
 * database takes a new identity (db_identity), and archives elsewhere. */
db_status_t db_recover(db_t *db, const char *archive, const char *target_time, unsigned long target_serial,
                       int inclusive, unsigned long *applied);
/* The same, with the passphrase of the store that archived (key_size
 * bytes): an archive an encrypted store sealed is read with the keys of
 * the store recovering, or else with the copy of the archiving store's
 * key file it keeps, opened with key. */
db_status_t db_recover_with_key(db_t *db, const char *archive, const void *key, size_t key_size,
                                const char *target_time, unsigned long target_serial, int inclusive,
                                unsigned long *applied);
/* A base backup sent by a server and written by a replica: the store's
 * logical pages (4096 bytes each) as of now, and into an empty store,
 * then synced (the handle is then reopened to read the rows). */
unsigned long db_store_pages(db_t *db);
db_status_t db_store_read(db_t *db, unsigned long page, void *out);
db_status_t db_store_write(db_t *db, unsigned long page, const void *in);
db_status_t db_store_written(db_t *db);
unsigned long db_store_generation(db_t *db);
/* A base backup refreshed in place: its live directory opened without
 * reading the rows (one a refresh left unfinished too); then marked as
 * being restored (and another instance) so pages may be rewritten, and
 * cut to the source's page count, before db_store_written. */
db_status_t db_open_live_store(const char *path, db_t **out);
/* The same for an encrypted store, with config's key. */
db_status_t db_open_live_store_keyed(const db_config_t *config, const char *path, db_t **out);
db_status_t db_store_refresh_begin(db_t *db);
db_status_t db_store_truncate(db_t *db, unsigned long pages);
/* A replica (hot standby): statements that would write fail (25006). */
void db_set_standby(db_t *db, int on);
/* An engine thread's copy of a server's database (the server's
 * --engine-threads): an in-memory database opened from the primary's
 * snapshot, taken at serial, that then applies the primary's change
 * records (db_stream_apply). It answers reads only: a statement other
 * than a SELECT, a locking read, and what only the primary can answer
 * (sequences, set_config, advisory locks, the server's activity,
 * statistics, sizes and log positions) fail, and the server runs that
 * statement on the primary instead. */
db_status_t db_reader_copy_begin(db_t *db, unsigned long serial);
int db_is_reader_copy(const db_t *db);
/* Writes on the copies (the server's --engine-writes): a copy runs an
 * INSERT, UPDATE, DELETE or MERGE in a transaction it never commits
 * (db_reader_write_begin), hands what it changed to the primary as a
 * write set (db_reader_write_capture: *out is malloc's, NULL and 0 when
 * nothing changed; DB_STATE for a change that cannot travel), and undoes
 * it (db_reader_write_end, after either). The primary applies the set in
 * the session in use as an autocommit statement's commit
 * (db_writeset_apply): *applied 0 when one of its rows or keys moved on
 * meanwhile, or it cannot apply there; nothing changed then, and the
 * statement runs on the primary. db_writes_offloadable: the database
 * can apply write sets (a resident live or in-memory primary).
 * db_schema_serial changes with every change of the schema: a set
 * captured before one does not apply after it. */
db_status_t db_reader_write_begin(db_t *db);
db_status_t db_reader_write_capture(db_t *db, unsigned char **out, size_t *size);
void db_reader_write_end(db_t *db);
db_status_t db_writeset_apply(db_t *db, const unsigned char *bytes, size_t size, int *applied);
int db_writes_offloadable(const db_t *db);
unsigned long db_schema_serial(const db_t *db);
/* A READ COMMITTED transaction block's statements on the copies: a copy
 * replays what the block changed so far (db_writeset_replay, after
 * db_reader_write_begin) before the statement, and captures the whole set
 * again after it; the primary applies the entries from first on in the
 * session's open transaction (db_writeset_apply_open), the INSERT entries
 * before first at the slots firsts gives, and hands back every entry's
 * (*firsts_out, malloc's, (size_t)-1 for others; *count_out entries).
 * *applied 0 when they no longer fit: nothing changed. The open
 * transaction's journal must hold just the first entries.
 * db_block_offloadable: 0 when the session's open block cannot go to the
 * copies (another isolation level, savepoints, cursors, a pinned or
 * doomed one); 1 its reads can; 3 its reads and writes can.
 * db_transaction_changes: the entries of the open transaction's journal;
 * db_transaction_rows: their rows (one for a change of the schema), which
 * grow when an INSERT joins the entry before it. */
db_status_t db_writeset_replay(db_t *db, const unsigned char *bytes, size_t size);
db_status_t db_writeset_apply_open(db_t *db, const unsigned char *bytes, size_t size, size_t first,
                                   const size_t *firsts, size_t **firsts_out, size_t *count_out, int *applied);
int db_block_offloadable(const db_t *db);
size_t db_transaction_changes(const db_t *db);
size_t db_transaction_rows(const db_t *db);
/* Sequences on the copies: a primary and its copies draw a sequence's
 * (or an identity column's table's) next values from a range they share,
 * in turn under the caller's lock, so values rise in the order drawn, as
 * one sequence's. db_sequence_range, on the primary: the range of the
 * name, made at first, given more values when a quarter or less is left
 * (first, then twice the last part's, at most most; the sequence advanced
 * past them and logged); *out, unless NULL, a new reference to it. A copy
 * draws only in a write it captures, from the range it took
 * (db_reader_range: the reference becomes the copy's). One without a
 * range, or with a quarter of it left, wants: fn hears the name and
 * whether the copy has the range alive (db_reader_ranges_wanted, before
 * db_reader_write_end). A setval, restart or new definition on the primary
 * leaves its range dead, and copies want the next. A write set carries
 * the last value a captured write drew, which the primary's CURRVAL then
 * gives. Once the copies are gone, db_sequence_ranges_return gives the
 * primary's sequences back the values their ranges did not hand out. */
typedef struct db_sequence_range db_sequence_range_t;
typedef struct db_range_lock {
    void (*lock)(void *user);
    void (*unlock)(void *user);
    void *user;
} db_range_lock_t;
db_status_t db_sequence_range(db_t *db, const char *name, unsigned long first, unsigned long most,
                              const db_range_lock_t *lock, db_sequence_range_t **out);
db_status_t db_reader_range(db_t *db, const char *name, db_sequence_range_t *range);
void db_sequence_range_release(db_sequence_range_t *range);
db_status_t db_reader_ranges_wanted(db_t *db, void (*fn)(void *user, const char *name, int has), void *user);
/* A copy's write that goes to the primary instead (before
 * db_reader_write_end): the values it drew go back to their ranges, when
 * no one drew after them. */
void db_reader_write_undraw(db_t *db);
void db_sequence_ranges_return(db_t *db);
/* Many threads of one program writing one database (pool.c): a pool of
 * copies of a live database (1 to 64), each following its commits. Each
 * thread runs its statements in a pool session of its own (one thread at
 * a time per session): a read, and an INSERT, UPDATE, DELETE or MERGE
 * outside a transaction block, run on a copy the thread takes for it,
 * beside the other threads' statements, the write's changed rows then
 * applied to the database (or, when they moved on, the statement run on
 * the database). Every other statement, and every statement of a session
 * in a transaction block, runs on the database, one at a time, in the
 * session's own: blocks park between statements, and one that needs a
 * row another block holds waits for that block's end (a cycle of waits
 * fails it with 40P01: roll the block back). bind binds the statement's
 * parameters, rows takes its result's batches (either may run twice
 * over for one statement, on a copy and then the database, but rows only
 * when no batch came from the copy; nonzero stops the statement, 57014);
 * neither may run another statement of the pool. error gets the failure.
 * While the pool is open, the program reaches the database through it
 * alone; db_pool_close ends its sessions (rolling back their blocks) and
 * gives the sequences back the values their ranges did not hand out. */
typedef struct db_pool db_pool_t;
typedef struct db_pool_session db_pool_session_t;
typedef int (*db_pool_bind_fn)(void *user, db_stmt_t *stmt);
typedef int (*db_pool_rows_fn)(void *user, db_stmt_t *stmt, const db_batch_t *batch);
typedef struct db_pool_stats {
    unsigned long copies;           /* That follow the database. */
    unsigned long reads;            /* Answered by a copy. */
    unsigned long applied;          /* Writes whose rows a copy changed and the database applied. */
    unsigned long rerun;            /* Writes the database ran after their rows moved on. */
    unsigned long database;         /* Statements the database ran. */
    unsigned long waits;            /* Times a statement waited for another session's block. */
    unsigned long queued;           /* Commits' records some copy has not applied yet. */
} db_pool_stats_t;
db_status_t db_pool_open(db_t *db, int copies, db_pool_t **out);
void db_pool_close(db_pool_t *pool);
db_status_t db_pool_session_open(db_pool_t *pool, db_pool_session_t **out);
void db_pool_session_close(db_pool_session_t *session);
db_status_t db_pool_run(db_pool_session_t *session, const char *sql, db_pool_bind_fn bind, db_pool_rows_fn rows,
                        void *user, db_error_t *error);
void db_pool_stats(db_pool_t *pool, db_pool_stats_t *out);
/* The running session's state that a read depends on: its settings,
 * time zone, read-only default, text modes, user, role, schema and pid,
 * as bytes the same build reads back. *size: the bytes it took (at most
 * DB_SESSION_STATE_MAX); DB_LIMIT when capacity is short. */
#define DB_SESSION_STATE_MAX 8192
db_status_t db_session_state_save(db_t *db, unsigned char *out, size_t capacity, size_t *size);
/* Another database's session state (an engine thread's copy takes its
 * client's) for the running session: what differs changes, as SET, SET
 * ROLE or SET SCHEMA would change it. Outside a transaction. */
db_status_t db_session_state_load(db_t *db, const unsigned char *in, size_t size);
/* The running session made temporary objects: reads that might name
 * them stay where they are. Once made, it stays. */
int db_session_made_temporaries(const db_t *db);
/* The running session's next transaction would be SERIALIZABLE. */
int db_session_serializable(const db_t *db);
/* pg_wal_replay_pause was called (and not pg_wal_replay_resume): a
 * replica's server applies nothing until it is resumed or promoted. */
int db_replay_paused(db_t *db);
int db_is_standby(db_t *db);
/* A primary that lost its quorum of members (the server's automatic
 * failover) is fenced: it refuses writes as a standby does (25006) and
 * reports transaction_read_only, until it has its quorum again. */
void db_set_fenced(db_t *db, int on);
int db_is_fenced(db_t *db);
/* pg_promote's request, for the server to carry out: 1 once asked. */
int db_promote_requested(db_t *db);
/* The same request from the server itself (an election won). */
void db_request_promote(db_t *db);
/* pg_stat_replication's rows (a primary) and pg_stat_wal_receiver's row
 * (a replica), from a server: index from 0, 1 with *out filled. */
typedef struct db_replication {
    int receiver;                    /* 1: the replica's receiver row. */
    long pid;
    const char *user, *application, *client_addr, *state, *sync_state, *sender_host, *conninfo;
    int client_port, sender_port;
    unsigned long sent, written, flushed, replayed;
    double backend_start, reply_time, write_lag, flush_lag, replay_lag;
    int sync_priority;               /* synchronous_standby_names' rank; 0: asynchronous. */
    const char *slot;                /* The logical replication slot it streams, if any. */
} db_replication_t;
typedef int (*db_replication_fn)(void *user, size_t index, db_replication_t *out);
void db_set_replication_source(db_t *db, db_replication_fn fn, void *user);
/* A server's own settings, for SHOW and current_setting: fn answers a
 * name it keeps with its text (kept until the next call), or NULL. */
typedef const char *(*db_report_fn)(void *user, const char *name, size_t size);
void db_set_report_source(db_t *db, db_report_fn fn, void *user);
/* The running session's role is the database's owner (dsadb), whom
 * ALTER SYSTEM and pg_promote are for. */
int db_session_is_superuser(db_t *db);
/* Events a server counts for pg_stat_database: a statement failed in a
 * deadlock (DB_EVENT_DEADLOCK), a standby ended a transaction in the way
 * of recovery (DB_EVENT_CONFLICT), a session began (DB_EVENT_SESSION),
 * was terminated (DB_EVENT_KILLED), ended by a fatal error
 * (DB_EVENT_FATAL) or by its client going away (DB_EVENT_ABANDONED). */
#define DB_EVENT_DEADLOCK 1
#define DB_EVENT_CONFLICT 2
#define DB_EVENT_SESSION 3
#define DB_EVENT_KILLED 4
#define DB_EVENT_FATAL 5
#define DB_EVENT_ABANDONED 6
void db_note_event(db_t *db, int event);
/* The running session's TimeZone as SHOW gives it: a zone's name (such as
 * Europe/Rome), UTC, or a displacement (+05:30). */
const char *db_current_time_zone(db_t *db);
db_session_t *db_lock_holder(db_t *db);
/* CREATE INDEX CONCURRENTLY, as a server runs it: with builds on (off by
 * default, when the statement builds at once), the statement, outside a
 * transaction block, begins a build of the index while writes go on and
 * fails with DB_BUSY; db_index_build_of names its table and index while
 * the build goes on. db_index_build_step links the table's next rows (a
 * budget of them) as they then are, writes keeping the rows passed, and
 * sets *done once all are passed or the build ended (its table dropped
 * or altered); the statement run again then publishes the index, as
 * CREATE INDEX does (waiting, DB_BUSY, for open transactions as it
 * does), or reports why it could not. db_index_build_cancel drops a
 * build, for a connection that goes or is cancelled. */
void db_set_concurrent_builds(db_t *db, int on);
int db_index_build_of(db_stmt_t *stmt, char *table, size_t table_room, char *index, size_t index_room);
db_status_t db_index_build_step(db_t *db, const char *table, const char *index, size_t budget, int *done);
void db_index_build_cancel(db_t *db, const char *table, const char *index);
/* VACUUM the same way: on a paged writer that can compact in the
 * background (db_vacuum_background), a VACUUM starts the compaction, or
 * takes one already running, and fails with DB_BUSY; db_vacuum_waits says
 * so. Between statements db_compaction_poll copies the commits made since
 * over to the new generation and switches to it once caught up, the other
 * connections committing meanwhile, until db_compaction_stats counts it
 * finished or given up. Then db_vacuum_resume(stmt, 1) before the
 * statement runs again makes it return at once (0: it compacts the
 * ordinary way; -1: it fails, cancelled). */
int db_vacuum_waits(const db_stmt_t *stmt);
void db_vacuum_resume(db_stmt_t *stmt, int finished);
int db_vacuum_resumes(const db_stmt_t *stmt);  /* Still to take what db_vacuum_resume gave it. */
void db_compaction_poll(db_t *db);
/* A live database's log has outgrown its data (the setting compact_ratio):
 * db_compact rewrites the store as VACUUM does, with no transaction open
 * or parked (DB_BUSY otherwise). A commit does it by itself when it can;
 * a server with transactions always open waits for a quiet moment. */
int db_compaction_due(db_t *db);
db_status_t db_compact(db_t *db);
/* The current session's transaction cannot park (see above); 0 outside one. */
int db_session_pinned(db_t *db);
/* Deadlock prevention (deadlock_policy wait_die and wound_wait): a
 * transaction's age (the larger the stamp, the younger; 0 without one;
 * session NULL: the running one), and the wound an older transaction
 * deals a younger parked one that holds what it waits for: its changes
 * are dropped and its next statement fails with 40001. */
unsigned long db_transaction_stamp(db_t *db, const db_session_t *session);
db_status_t db_session_wound(db_t *db, db_session_t *session);
/* The running session's deadlock_policy: 0 detect, 1 no_wait, 2
 * wait_die, 3 wound_wait. */
int db_deadlock_policy(db_t *db);
/* The running session's lock_timeout: the milliseconds a statement waits
 * in the server for a locked row before it fails (55P03); 0 no limit. */
long db_lock_timeout(db_t *db);
/* A server authenticated user for the current session: the database owner
 * (dsadb) or a role, which becomes the session's user with that role's
 * privileges. SET SESSION AUTHORIZATION to another user then needs the
 * login to be the owner's (42501), and RESET SESSION AUTHORIZATION comes
 * back to it. DB_NOT_FOUND: no such role; DB_DENIED: the role is NOLOGIN
 * (28000). Outside a transaction. */
db_status_t db_session_login(db_t *db, const char *user);

/* Password logins, for servers: SCRAM-SHA-256 (RFC 5802 and 7677), as
 * PostgreSQL's protocol carries it, or a password sent as it is, checked
 * against the verifier CREATE or ALTER ROLE ... PASSWORD stored (the
 * password itself is never kept). A user who cannot log in with a
 * password (no such role, no password, past VALID UNTIL) still gets a
 * login, which fails at its end as a wrong password would. */
typedef struct db_login db_login_t;
db_status_t db_login_start(db_t *db, const char *user, db_login_t **out);
/* SCRAM: in is the client's message (client-first, then client-final),
 * out receives the server's (server-first, then server-final) as text.
 * *done becomes 1 once the client's proof is right: send out, then log
 * the session in. A wrong proof: DB_DENIED; a malformed message:
 * DB_SYNTAX. */
db_status_t db_login_scram(db_login_t *login, const char *in, size_t size, char *out, size_t capacity,
                           int *done);
/* A password sent as it is (PostgreSQL's password method): DB_OK or DB_DENIED. */
db_status_t db_login_password(db_login_t *login, const char *password);
/* SCRAM-SHA-256's client side, for a replica logging in to its primary:
 * the first message; the final one from the server's first and the
 * password (0: the server's first is no SCRAM message); the server's
 * final message checked (1: it knew the password). */
typedef struct db_scram_client {
    char nonce[32], bare[48];
    unsigned char signature[32];
} db_scram_client_t;
size_t db_scram_client_first(db_scram_client_t *c, char *out, size_t capacity);
size_t db_scram_client_final(db_scram_client_t *c, const char *password, const char *server_first, size_t n,
                             char *out, size_t capacity);
int db_scram_client_verify(const db_scram_client_t *c, const char *server_final, size_t n);
void db_login_free(db_login_t *login);
/* A session (not the current one) has a parked transaction. */
int db_session_in_transaction(const db_session_t *session);
const char *db_status_name(db_status_t status);
/* The SQLSTATE class a status reports when no message refines it. */
const char *db_status_sqlstate(db_status_t status);

/* Exactly one statement, with an optional trailing semicolon/comments.
 * The statement owns a copy of all SQL data it retains. */
db_status_t db_prepare(db_t *db, const char *sql, db_stmt_t **out);
size_t db_parameter_count(const db_stmt_t *stmt);
/* The name of parameter `index` (1-based) when the statement wrote it as
 * $name, without the $; NULL for a ?. A name used again in the same query
 * is one parameter; a subquery's use of it is another, of the same name:
 * bind every index whose name it is. */
const char *db_parameter_name(const db_stmt_t *stmt, size_t index);
/* What CQL's protocol says of a statement prepared from CQL text (SET
 * language = cql), one line each ('\n' between them): DB_CQL_COLUMN_TYPES
 * its result columns' CQL types; DB_CQL_MARKER_TYPES its bind markers'
 * types and DB_CQL_MARKER_NAMES their names (the column each binds, as
 * Cassandra names them: "id", "in(id)", "[limit]"); DB_CQL_TABLE its
 * keyspace, then its table. "" for one of no known type; NULL when the
 * statement has none, or is no CQL statement. */
#define DB_CQL_COLUMN_TYPES 0
#define DB_CQL_MARKER_TYPES 1
#define DB_CQL_MARKER_NAMES 2
#define DB_CQL_TABLE 3
const char *db_cql_info(const db_stmt_t *stmt, int what);
/* A CQL type as those lines spell it: a scalar's name; list<T>, set<T>, map<K, V>,
 * frozen<T>; tuple<T, ...>; a user type as udt<keyspace.name, field T,
 * ...>. Its parts point into the text; a user type's first part is its
 * name, the others its fields, each a name, a space and a type. 0 when
 * the text is no such type. */
#define DB_CQL_PARTS 66
typedef struct db_cql_type {
    int kind;                      /* 0 a scalar, 'l', 's', 'm', 't' a tuple, 'u' a user type. */
    int frozen;
    const char *bare;              /* The type without frozen<>. */
    size_t bare_size, count;
    const char *part[DB_CQL_PARTS];
    size_t size[DB_CQL_PARTS];
} db_cql_type_t;
int db_cql_type_parse(const char *type, size_t n, db_cql_type_t *out);
/* Whether values of the type are kept as JSON text for a tuple or a user
 * type, or are collections holding such texts. */
int db_cql_type_composite(const char *type, size_t n);
/* CQL's durations: the canonical text of a duration's text (room for 80
 * bytes), and the fields CQL's protocol sends, months, days and
 * nanoseconds, each a signed 64-bit big-endian value; 0 for no duration. */
int db_cql_duration_canonical(const char *t, size_t n, char *out, char *why);
int db_cql_duration_fields(const char *t, size_t n, unsigned char months[8], unsigned char days[8],
                           unsigned char nanos[8]);
int db_cql_duration_from_fields(const unsigned char months[8], const unsigned char days[8],
                                const unsigned char nanos[8], char *out);
/* The client's timestamp for the CQL writes that run next, in
 * microseconds since 1970 as two 32-bit halves (CQL's protocol sends it);
 * set 0 to write at the clock's time again. */
void db_cql_write_time(db_t *db, int set, unsigned long high, unsigned long low);
size_t db_column_count(const db_stmt_t *stmt);
const char *db_column_name(const db_stmt_t *stmt, size_t column);
/* The type db_next's vector for the column will have; DB_NULL when no
 * value fixes it yet (SELECT ?, before the parameter is bound). */
db_type_t db_column_type(const db_stmt_t *stmt, size_t column);
/* An INTEGER, TEXT or DECIMAL column as PostgreSQL's RowDescription types
 * it: int2 for SMALLINT, int8 for COUNT, integer SUMs and ranks, varchar
 * or bpchar with a declared length, numeric with its precision and scale
 * when every row has them, uuid, json, inet, cidr, macaddr and macaddr8
 * for those types' text, and the array types of these and of SMALLINT;
 * *size is the type's (-1 when it varies) and *typmod its modifier (-1
 * for none). 0 for other columns. */
unsigned long db_column_pg_type(db_stmt_t *stmt, size_t column, int *size, long *typmod);
/* PostgreSQL's binary form of a value of a type kept as text, by its oid
 * (uuid 2950, inet 869, cidr 650, macaddr 829, macaddr8 774): the bytes
 * into out, their count, or 0 for another type or text that is none. */
size_t db_pg_binary(unsigned long oid, const char *text, size_t size, unsigned char out[20]);
/* The text of such a binary value into out (no NUL), its size, or 0 for
 * a value that is none. */
size_t db_pg_binary_text(unsigned long oid, const unsigned char *data, size_t size, char out[64]);
/* 1 when the statement must be prepared again before it runs: the
 * catalog, a table's columns, the default schema or the session's
 * language changed since it was prepared (a server prepares it again
 * then, as PostgreSQL plans a cached statement again). */
int db_stale(const db_stmt_t *stmt);
/* A statement that waited for another transaction and runs again keeps
 * the names it resolved when it began: a change of the default schema or
 * its objects since then does not make it stale (a change of its tables
 * still does), as a statement under way in PostgreSQL keeps its plan. */
void db_keep_names(db_stmt_t *stmt);
const char *db_explain(const db_stmt_t *stmt);
/* PostgreSQL's command tag for the statement's kind ("SELECT", "INSERT",
 * "UPDATE", "DELETE", "MERGE", "BEGIN", "COMMIT", "ROLLBACK", "SAVEPOINT",
 * "RELEASE", "VACUUM", "CHECKPOINT", "SET", ...); NULL for the rest, whose
 * tag is their first words (CREATE TABLE, DROP INDEX, ...). */
const char *db_command_tag(const db_stmt_t *stmt);
/* Fixes the result columns' types under the values bound, without running
 * the statement, so db_column_type knows them (SELECT ? + 1 once bound). */
db_status_t db_describe(db_stmt_t *stmt);
size_t db_join_count(const db_stmt_t *stmt);
/* Number of forward page scans opened by this join during its last execution. */
size_t db_join_stream_scans(const db_stmt_t *stmt, size_t stage);
int db_join_stats(const db_stmt_t *stmt, size_t stage, db_join_stats_t *out);

/* Parameters are anonymous '?' placeholders, numbered from one. Text is
 * copied and may contain embedded NUL bytes. A failed bind preserves the old
 * binding. Binding a running cursor returns BUSY. */
db_status_t db_bind_null(db_stmt_t *stmt, size_t parameter);
db_status_t db_bind_integer(db_stmt_t *stmt, size_t parameter, long value);
/* Exact base-ten bindings. Supply an optional sign, digits, and for DECIMAL
 * an optional decimal point. No locale conversions or exponent notation. */
db_status_t db_bind_bigint(db_stmt_t *stmt, size_t parameter, const char *number);
db_status_t db_bind_decimal(db_stmt_t *stmt, size_t parameter, const char *number);
/* Temporal bindings accept the same ISO date/time spelling as SQL literals;
 * a time or timestamp ending in a displacement (+HH:MM, -HH:MM, Z) binds
 * TIME or TIMESTAMP WITH TIME ZONE. */
db_status_t db_bind_date(db_stmt_t *stmt, size_t parameter, const char *date);
db_status_t db_bind_time(db_stmt_t *stmt, size_t parameter, const char *time);
db_status_t db_bind_timestamp(db_stmt_t *stmt, size_t parameter, const char *timestamp);
/* PostgreSQL's interval (DB_INTERVAL), from its text ('1 mon 2 days 03:00',
 * ISO 8601's P1M2DT3H, '5 hours ago'), whatever interval_model says. */
db_status_t db_bind_interval(db_stmt_t *stmt, size_t parameter, const char *interval);
db_status_t db_bind_boolean(db_stmt_t *stmt, size_t parameter, int value);
/* DOUBLE PRECISION. NaN and infinities return DB_RANGE. */
db_status_t db_bind_double(db_stmt_t *stmt, size_t parameter, double value);
db_status_t db_bind_text(db_stmt_t *stmt, size_t parameter,
                         const char *text, size_t bytes);
/* A binary string (BINARY, VARBINARY, BLOB): bytes octets, copied. */
db_status_t db_bind_blob(db_stmt_t *stmt, size_t parameter,
                         const void *data, size_t bytes);
/* Bind an array (DB_ARRAY + t) or multiset (DB_MULTISET + t) of count
 * elements given as a vector of type t, the way results are returned:
 * valid[i], then integers (INTEGER and BOOLEAN) or texts (other types). */
db_status_t db_bind_collection(db_stmt_t *stmt, size_t parameter, db_type_t type,
                               const db_vector_t *elements, size_t count);
db_status_t db_clear_bindings(db_stmt_t *stmt);
/* The type a parameter's use asks for, as preparing learns it from a
 * column it is compared with, assigned to or computed with, or from a
 * spatial function argument. DB_NULL when nothing fixes it (SELECT ?). */
db_type_t db_parameter_type(const db_stmt_t *stmt, size_t parameter);
/* Text with no type of its own, read as the type the parameter wants the
 * way a quoted string in its place would be ('42' as an INTEGER, '2024-
 * 01-02' as a DATE), else bound as text: PostgreSQL's unknown parameters. */
db_status_t db_bind_untyped(db_stmt_t *stmt, size_t parameter, const char *text, size_t bytes);

/* execute restarts the statement and retains bindings and compatible result
 * buffers. Repeated reads can reuse those buffers; reset/finalize frees them.
 * Writes and transaction
 * control finish here. SELECT is consumed with next. Returned vectors/text
 * views expire on the next next/execute/reset/finalize call. */
db_status_t db_execute(db_stmt_t *stmt);
/* Fix the UTC clock that CURRENT_TIMESTAMP and system-versioned tables
 * read ("YYYY-MM-DD HH:MM:SS[.ffffff]"), or with NULL use the system's. */
db_status_t db_set_clock(db_t *db, const char *timestamp);
db_status_t db_next(db_stmt_t *stmt, const db_batch_t **out);
/* With on nonzero, the statement's DOUBLE result columns come as reals
 * (no base-ten views to format and parse back); from the next execute. */
void db_raw_doubles(db_stmt_t *stmt, int on);
/* Nonzero for a statement whose columns are known only once it runs (an
 * MDX query: its columns are its axes' tuples): run it to describe it. */
int db_describes_late(const db_stmt_t *stmt);
/* After CALL of a procedure that returns result sets (T471), the next one
 * becomes the statement's result: column count, names, types and next
 * read it. The first is current after db_execute unless the procedure has
 * OUT parameters, whose one-row result comes first. DB_DONE when no
 * result set is left. */
db_status_t db_next_result(db_stmt_t *stmt);
/* Bind an INTEGER key and consume a direct one-column INTEGER result by primary key or ROW_ID.
 * DB_ROW includes nullable hits (*valid == 0). DB_DONE means no result.
 * Successful calls leave the cursor exhausted and release its read guard. */
db_status_t db_lookup_integer(db_stmt_t *stmt, long key, long *value, int *valid);
/* Read an array of INTEGER keys through the same prepared query. Results
 * follow input order, including duplicates. A miss has found=valid=0;
 * a SQL NULL has found=1, valid=0. value is zero whenever valid is zero.
 * For count>0, supply non-overlapping arrays of at least count entries.
 * On DB_OK the last key remains bound and the cursor is exhausted.
 * A zero-length request leaves bindings and cursor unchanged. */
typedef struct db_integer_hit {
    long value;
    int found, valid;
} db_integer_hit_t;
db_status_t db_lookup_integers(db_stmt_t *stmt, const long *keys, size_t count,
                               db_integer_hit_t *out);
/* An in-memory cosine candidate index over one bound, two-column SELECT
 * (non-NULL INTEGER id, DOUBLE PRECISION ARRAY embedding). It copies just
 * the visible rows; NULL and zero embeddings have no direction and are
 * omitted, but count toward max_rows. Retained IDs must be unique.
 * Build is autocommit-only and consumes/resets the statement. A completed
 * index need not keep the statement alive, but must be freed before closing
 * the database. It is not a SQL index and never changes ORDER BY semantics. */
typedef struct db_vector_knn db_vector_knn_t;
typedef struct db_vector_neighbor {
    long id;
    double distance;                 /* Exact cosine distance for this candidate. */
} db_vector_neighbor_t;
typedef struct db_vector_ann_options {
    unsigned int hamming_radius;     /* 0 (matching bucket), 1 or 2. */
    size_t max_candidates;            /* Positive cap on exact distance evaluations. */
} db_vector_ann_options_t;
typedef struct db_vector_knn_stats {
    size_t indexed, buckets_probed, examined;
} db_vector_knn_stats_t;
db_status_t db_vector_knn_build(db_stmt_t *projection, size_t dimensions, unsigned int signature_bits,
                                size_t max_rows, db_vector_knn_t **out);
/* Search repeatedly on the same host handle/session, without interleaving
 * SQL execution. Rebuild after intervening SQL or a visibility change.
 * NULL options scans exhaustively. Non-NULL opts into approximation: search
 * may return fewer than k, with no silent full scan. Ties are by smaller ID.
 * The caller supplies room for k hits. On error, *count is zero. */
db_status_t db_vector_knn_search(db_vector_knn_t *index, const double *query, size_t dimensions, size_t k,
                                 const db_vector_ann_options_t *approximate, db_vector_neighbor_t *hits,
                                 size_t *count, db_vector_knn_stats_t *stats);
void db_vector_knn_free(db_vector_knn_t *index);

/* A graph projection is one bound SELECT of four INTEGER columns
 * (kind, id, src, dst). Kind 0 emits a vertex, ignoring src and dst.
 * Kind 1 emits an edge. IDs are non-NULL and unique within each kind.
 * Edges with missing endpoints are invisible. Search consumes the
 * statement using its SQL permissions and current read view.
 * On DB_OK, count=0 means unreachable. Otherwise ids alternates vertex
 * and edge IDs from start to target, preferring the smallest edge IDs
 * among paths of minimum length. Use (size_t)-1 for unlimited depth.
 * Destroy the path with the same database before reuse or db_close. */
typedef enum db_graph_direction {
    DB_GRAPH_OUT, DB_GRAPH_IN, DB_GRAPH_EITHER
} db_graph_direction_t;
typedef struct db_graph_path {
    size_t count;
    long *ids;
} db_graph_path_t;
db_status_t db_graph_shortest_path(db_stmt_t *projection, long start, long target,
                                    db_graph_direction_t direction, size_t max_hops, db_graph_path_t *out);
/* A copied named graph definition. All relations are in public. Key
 * names belong to the member's table; an endpoint's label identifies
 * the vertex member to which the edge's source/destination key maps.
 * Both arrays are sorted by exact (case-sensitive) label. */
#define DB_GRAPH_DEFINITION_LIMIT 8
#define DB_GRAPH_IDENTIFIER_BYTES 64
typedef struct db_graph_vertex_mapping {
    char label[DB_GRAPH_IDENTIFIER_BYTES], table[DB_GRAPH_IDENTIFIER_BYTES], key[DB_GRAPH_IDENTIFIER_BYTES];
} db_graph_vertex_mapping_t;
typedef struct db_graph_edge_mapping {
    char label[DB_GRAPH_IDENTIFIER_BYTES], table[DB_GRAPH_IDENTIFIER_BYTES], key[DB_GRAPH_IDENTIFIER_BYTES];
    char source_label[DB_GRAPH_IDENTIFIER_BYTES], source_key[DB_GRAPH_IDENTIFIER_BYTES];
    char destination_label[DB_GRAPH_IDENTIFIER_BYTES], destination_key[DB_GRAPH_IDENTIFIER_BYTES];
} db_graph_edge_mapping_t;
typedef struct db_graph_definition {
    size_t vertex_count, edge_count;
    db_graph_vertex_mapping_t vertices[DB_GRAPH_DEFINITION_LIMIT];
    db_graph_edge_mapping_t edges[DB_GRAPH_DEFINITION_LIMIT];
} db_graph_definition_t;
/* Look up an exact stored graph name in the current view, without reading
 * backing data rows or caching grants. Nonowners must have SELECT on every
 * mapped key and endpoint column, including isolated vertex keys. Missing
 * and inaccessible names both return 42501 for nonowners. The supplied
 * output is cleared on failure and never borrows from the database. */
db_status_t db_graph_inspect(db_t *db, const char *name, db_graph_definition_t *out);

/* Search a named property graph from the current catalog/read view.
 * The name is its exact stored identifier (unquoted SQL folds to lower
 * case). Each call resolves again and applies the invoker's SQL grants
 * and row policies to both backing relations. Result and ownership are
 * as for db_graph_shortest_path, with an empty result on failure. */
db_status_t db_graph_named_shortest_path(db_t *db, const char *name, long start, long target,
                                        db_graph_direction_t direction, size_t max_hops, db_graph_path_t *out);
/* A batch reads the projection once and runs at most one BFS per start
 * vertex. Supply disjoint arrays of count pairs and count empty paths.
 * The paths follow input order and own separate results, even for
 * duplicates. On execution failure all results are released and cleared.
 * Destroy each successful path before closing db. Count zero is a no-op. */
typedef struct db_graph_pair {
    long start, target;
} db_graph_pair_t;
db_status_t db_graph_shortest_paths(db_stmt_t *projection, const db_graph_pair_t *pairs, size_t count,
                                     db_graph_direction_t direction, size_t max_hops, db_graph_path_t *out);
/* Minimum hop counts in pair order. Missing and unreachable endpoints
 * return DB_GRAPH_UNREACHABLE. Provide count disjoint output slots. On
 * execution failure every distance is set to DB_GRAPH_UNREACHABLE.
 * No per-result allocation or cleanup is required. */
#define DB_GRAPH_UNREACHABLE ((size_t)-1)
db_status_t db_graph_distances(db_stmt_t *projection, const db_graph_pair_t *pairs, size_t count,
                                db_graph_direction_t direction, size_t max_hops, size_t *distances);
void db_graph_path_destroy(db_t *db, db_graph_path_t *path);

/* Borrowed for the duration of a call. Each array must hold strictly
 * increasing signed SQL INTEGER IDs. A zero count permits a NULL pointer.
 * Vertex and edge IDs are independent. Missing IDs have no effect. */
typedef struct db_graph_closures {
    const long *vertices, *edges;
    size_t vertex_count, edge_count;
} db_graph_closures_t;

/* Unsigned base-2^32 digits. Exact even on a C89 host with 32-bit long. */
typedef struct db_graph_cost {
    unsigned long high, low;
} db_graph_cost_t;

typedef struct db_graph_route_options {
    db_graph_direction_t direction;
    db_graph_cost_t max_cost;
    size_t max_rows, max_output_ids;
    int paths;
    size_t max_targets; /* nearest queries only */
    const db_graph_closures_t *closures; /* optional, borrowed */
} db_graph_route_options_t;

typedef struct db_graph_route {
    int found;
    db_graph_cost_t cost;
    db_graph_path_t path;
} db_graph_route_t;

/* Default to outward paths with unlimited rows, cost and aggregate ID count.
 * Supply one idle SELECT of (kind,id,src,dst,weight). The call consumes and
 * resets the statement, retaining binds. A zero count performs no read.
 * Success gives one answer per request. Errors leave *out NULL. Free on the
 * same database with the original count before closing that database. */
void db_graph_route_options_init(db_graph_route_options_t *options);
db_status_t db_graph_routes(db_stmt_t *s, const db_graph_pair_t *pairs, size_t count,
                            const db_graph_route_options_t *options, db_graph_route_t **out);
void db_graph_routes_free(db_t *db, db_graph_route_t *out, size_t count);

typedef struct db_graph_cost_row {
    long vertex;
    db_graph_cost_t cost;
} db_graph_cost_row_t;

/* All reachable vertices including start, sorted by signed vertex ID.
 * No rows for an absent start. Uses direction, max_rows, max_cost and closures.
 * Free a nonempty result with db_free_bytes before closing the database. */
db_status_t db_graph_costs_from(db_stmt_t *s, long start, const db_graph_route_options_t *options,
                                db_graph_cost_row_t **out, size_t *count);

typedef struct db_graph_nearest_row {
    long vertex, source;
    db_graph_cost_t cost;
    size_t hops; /* DB_GRAPH_UNREACHABLE when no source can reach this target */
} db_graph_nearest_row_t;

typedef struct db_graph_nearest {
    size_t count;
    db_graph_nearest_row_t *rows;
    db_graph_path_t *paths; /* NULL unless explicitly requested for targets */
} db_graph_nearest_t;

/* A single search from all visible sources. NULL targets with count zero
 * requests every reachable vertex in signed ID order, without paths.
 * Otherwise preserve input order and duplicates. Only explicit targets
 * with options->paths set request path construction. NULL options give
 * labels only. db_graph_route_options_init sets paths=1 for pair routes,
 * so set paths=0 for labels when supplying options and explicit targets.
 * An empty source set or empty vertex projection leaves paths NULL.
 * Free a successful result on the owning db before close. */
db_status_t db_graph_nearest_sources(db_stmt_t *s, const long *sources, size_t source_count,
                                     const long *targets, size_t target_count,
                                     const db_graph_route_options_t *options, db_graph_nearest_t *out);

/* Same input as db_graph_nearest_sources, two consecutive rows per target.
 * count is the number of rows (2 * number of targets). Slot 2*i is the
 * primary and 2*i+1 is the best distinct backup. Missing slots have hops
 * DB_GRAPH_UNREACHABLE. max_targets counts targets, max_output_ids covers
 * both paths. Free either result with db_graph_nearest_free. */
db_status_t db_graph_nearest_two(db_stmt_t *s, const long *sources, size_t source_count,
                                 const long *targets, size_t target_count,
                                 const db_graph_route_options_t *options, db_graph_nearest_t *out);
/* Two nearest-source passes over the same read. Explicit targets only.
 * before ignores the supplied closures, after applies them. The output
 * ID limit covers both results together. Pass separate output structures
 * and free both with db_graph_nearest_free. Errors leave both empty. */
db_status_t db_graph_compare_closures(db_stmt_t *s, const long *sources, size_t source_count,
                                      const long *targets, size_t target_count,
                                      const db_graph_route_options_t *options,
                                      db_graph_nearest_t *before, db_graph_nearest_t *after);
/* As above with db_graph_nearest_two's two rows per explicit target on
 * each side. The output cap covers primary and backup paths together. */
db_status_t db_graph_compare_two(db_stmt_t *s, const long *sources, size_t source_count,
                                 const long *targets, size_t target_count,
                                 const db_graph_route_options_t *options,
                                 db_graph_nearest_t *before, db_graph_nearest_t *after);
void db_graph_nearest_free(db_t *db, db_graph_nearest_t *out);

/* Independent closures. Each row describes a separate change to the same
 * baseline. extra_high counts carries past the two 32-bit cost digits.
 * evaluated is zero when surviving baseline routes prove zero impact. */
typedef struct db_graph_risk_row {
    long id;
    int is_vertex, evaluated;
    size_t lost, newly_exposed, lost_both, changed_source, higher_cost;
    db_graph_cost_t extra_cost;
    size_t extra_high;
} db_graph_risk_row_t;

typedef struct db_graph_risk {
    size_t assigned_before, protected_before, work, count;
    db_graph_risk_row_t *rows;
} db_graph_risk_t;

/* Both batches must be nonempty. options->closures supplies independent
 * candidates, NULL enumerates usable edges. No paths are produced.
 * Rows are in candidate order (vertices, then edges, each by signed ID).
 * Release the result on its owning database. Errors leave it empty. */
db_status_t db_graph_closure_impacts(db_stmt_t *s, const long *sources, size_t source_count,
                                     const long *targets, size_t target_count,
                                     const db_graph_route_options_t *options,
                                     size_t max_candidates, size_t max_work, db_graph_risk_t *out);
void db_graph_risk_free(db_t *db, db_graph_risk_t *out);

typedef enum db_graph_connectivity {
    DB_GRAPH_WEAK, DB_GRAPH_STRONG
} db_graph_connectivity_t;

typedef struct db_graph_label {
    long vertex;
    long label; /* least signed vertex ID in the component */
} db_graph_label_t;

typedef struct db_graph_partition {
    db_graph_label_t *rows; /* ascending vertex ID */
    size_t count;
    size_t groups;
} db_graph_partition_t;

/* A prepared graph SELECT (kind, id, src, dst), as for db_graph_distances.
 * Use an idle statement. Execution consumes and resets it, retaining binds.
 * Pass a fresh output or free the previous result first. On error the
 * output is empty. The result belongs to db and must be freed before close. */
db_status_t db_graph_partition_run(db_stmt_t *statement, db_graph_connectivity_t mode,
                                   db_graph_partition_t *out);
void db_graph_partition_free(db_t *db, db_graph_partition_t *result);

/* max_rows counts all projected vertex and edge rows, including dangling edges. */
db_status_t db_graph_partition_bounded(db_stmt_t *statement, db_graph_connectivity_t mode,
                                       size_t max_rows, db_graph_partition_t *out);
/* Counts input rows before closure filtering. */
db_status_t db_graph_partition_filtered(db_stmt_t *statement, db_graph_connectivity_t mode,
                                        size_t max_rows, const db_graph_closures_t *closures,
                                        db_graph_partition_t *out);
/* Returns count if the vertex is absent. */
size_t db_graph_partition_find(const db_graph_partition_t *p, long vertex);
/* One entry per vertex. Only the canonical labels have a nonzero count.
 * Release the returned array with db_free_bytes before closing db. */
db_status_t db_graph_partition_sizes(db_t *db, const db_graph_partition_t *p, size_t **out);

typedef struct db_graph_layer {
    long vertex;
    size_t layer; /* zero-based round, DB_GRAPH_UNREACHABLE if blocked */
} db_graph_layer_t;

typedef struct db_graph_topology {
    db_graph_layer_t *rows; /* ascending signed vertex ID */
    size_t count, runnable, layers;
    long *cycle; /* one forward cycle witness, first vertex repeated; NULL on a DAG */
    size_t cycle_count;
} db_graph_topology_t;

/* A bound, idle graph SELECT (kind,id,src,dst) with edges from prerequisites
 * to consumers. Input limits count rows before closures, including dangling
 * edges. The statement is consumed and reset, preserving binds.
 * Cycles are not errors: vertices on or downstream of a cycle are blocked.
 * On failure the output is empty. Pass a fresh output or free the old result
 * on its owning database before reuse or close. */
db_status_t db_graph_topology_run(db_stmt_t *statement, size_t max_rows,
                                 const db_graph_closures_t *closures, db_graph_topology_t *out);
void db_graph_topology_free(db_t *db, db_graph_topology_t *out);

/* Integer key/value view of an existing two-column table. Names are
 * exact, unqualified ASCII identifiers of at most 63 bytes. Use in the
 * embedded owner session. Close each view before closing the database.
 * Reads preserve the distinction between absent and SQL NULL. Get-many
 * uses the same ordering and array rules as db_lookup_integers. */
typedef struct db_kv db_kv_t;
db_status_t db_kv_open(db_t *db, const char *table, const char *key,
                       const char *value, db_kv_t **out);
/* An expiring map has an additional nullable TIMESTAMP(6) column.
 * A NULL deadline is permanent. A deadline <= the UTC clock is absent.
 * Ordinary put and successful replacement clear a previous deadline.
 * Relative TTLs are whole seconds in [1, DB_INTEGER_MAX]. */
db_status_t db_kv_open_expiring(db_t *db, const char *table, const char *key,
                                const char *value, const char *expiry, db_kv_t **out);
db_status_t db_kv_put_ttl(db_kv_t *map, long key, const long *value, long seconds);
db_status_t db_kv_expire(db_kv_t *map, long key, long seconds, int *changed);
db_status_t db_kv_persist(db_kv_t *map, long key, int *changed);
/* Supply 32 bytes. Empty text and found=1 means permanent. */
db_status_t db_kv_deadline(db_kv_t *map, long key, char out[32], int *found);
/* Seconds remaining, rounded up. Absent gives found=0. Permanent gives
 * found=1, valid=0. An interval beyond LONG_MAX reports DB_RANGE. */
db_status_t db_kv_ttl(db_kv_t *map, long key, db_integer_hit_t *out);
/* Reclaim at most limit expired rows in (deadline, key) order.
 * Zero is a no-op. Failures undo the entire sweep. */
db_status_t db_kv_sweep(db_kv_t *map, size_t limit, size_t *deleted);
/* Same sweep in the inclusive signed 32-bit key interval [low, high].
 * Reversed bounds are empty. Limit must be <= DB_INTEGER_MAX.
 * All candidates and guarded deletes use one sampled cutoff. */
db_status_t db_kv_sweep_range(db_kv_t *map, long low, long high,
                              size_t limit, size_t *deleted);
/* Visit at most limit existing keys in ascending key order in [low, high],
 * strictly after *after if provided. Count live and permanent keys toward
 * the limit. Delete just the expired keys visited, using one sampled cutoff.
 * The page is atomic. Leave *out empty on failure. An empty page has no
 * continuation. A full nonterminal page sets has_next and next_after; the
 * next call may return no keys. Continuations do not pin a database view. */
typedef struct db_kv_sweep_page {
    size_t visited, deleted;
    long next_after;
    int has_next;
} db_kv_sweep_page_t;
db_status_t db_kv_sweep_page(db_kv_t *map, long low, long high, const long *after,
                             size_t limit, db_kv_sweep_page_t *out);
void db_kv_close(db_kv_t *map);
db_status_t db_kv_get(db_kv_t *map, long key, db_integer_hit_t *out);
db_status_t db_kv_get_many(db_kv_t *map, const long *keys, size_t count, db_integer_hit_t *out);
/* A page of keys in the inclusive interval [low, high]. Nonzero
 * reverse starts at high. Supply at least capacity pairs. On DB_OK,
 * *count pairs are valid. SQL NULL is valid=0 with value=0.
 * A zero capacity is empty. Limit a page to DB_INTEGER_MAX keys. */
typedef struct db_kv_pair {
    long key, value;
    int valid;
} db_kv_pair_t;
db_status_t db_kv_scan(db_kv_t *map, long low, long high, int reverse,
                       db_kv_pair_t *out, size_t capacity, size_t *count);
/* Delete up to limit keys in scan order, in one statement. Use
 * DB_KV_ALL for the full inclusive interval. Requires a writable map. */
#define DB_KV_ALL ((size_t)-1)
db_status_t db_kv_delete_range(db_kv_t *map, long low, long high, int reverse,
                               size_t limit, size_t *deleted);
/* A NULL pointer to put stores SQL NULL. Delete reports whether a row
 * was removed. Compare-exchange issues one conditional DML statement.
 * found=0 means absent, found=1,valid=0 means SQL NULL. At least one of
 * expected and desired must be present. Mismatch is DB_OK, exchanged=0.
 * A match is part of the current transaction or its own autocommit. */
db_status_t db_kv_put(db_kv_t *map, long key, const long *value);
db_status_t db_kv_delete(db_kv_t *map, long key, int *deleted);
db_status_t db_kv_compare_exchange(db_kv_t *map, long key, db_integer_hit_t expected,
                                   db_integer_hit_t desired, int *exchanged);
/* Ordered, atomic operations on one integer map. A missing expected
 * state is a valid CHECK. A CHECK mismatch fails the whole batch with
 * DB_CONSTRAINT. A compare-exchange mismatch is a normal false result. */
typedef enum db_kv_action {
    DB_KV_GET, DB_KV_PUT, DB_KV_DELETE, DB_KV_COMPARE_EXCHANGE, DB_KV_CHECK,
    DB_KV_PUT_TTL, DB_KV_EXPIRE, DB_KV_PERSIST, DB_KV_DELETE_EXPIRED
} db_kv_action_t;
typedef struct db_kv_op {
    db_kv_action_t action;
    long key;
    db_integer_hit_t expected; /* CHECK and COMPARE_EXCHANGE, or .value seconds for PUT_TTL and EXPIRE */
    db_integer_hit_t desired;  /* PUT and PUT_TTL (must be present), or COMPARE_EXCHANGE */
} db_kv_op_t;
/* Optional provisional result callback, in order, before commit. The
 * value is populated for GET and CHECK. changed is true on a successful
 * write. Do not reenter the handle. Return a negative status to abort.
 * Discard results if the call fails. failed, if supplied, receives the
 * zero-based failing index, or count at success or a boundary failure.
 * An existing transaction keeps its earlier changes on a batch error. */
typedef db_status_t (*db_kv_result_fn)(void *user, size_t index, db_integer_hit_t value, int changed);
db_status_t db_kv_apply(db_kv_t *map, const db_kv_op_t *ops, size_t count,
                        db_kv_result_fn result, void *user, size_t *failed);
/* Same semantics across multiple open views of db, in exactly input
 * order. A nonempty batch samples one UTC cutoff if any view has an
 * expiry column. Views can alias the same table. A foreign or stale
 * view fails before any operation or callback. Read-only batches also
 * work on a pinned reader. The callback and failure rules are the same
 * as db_kv_apply. Do not close the views or mutate ops during the call. */
typedef struct db_kv_multi_op {
    db_kv_t *map;
    db_kv_op_t op;
} db_kv_multi_op_t;
db_status_t db_kv_apply_multi(db_t *db, const db_kv_multi_op_t *ops, size_t count,
                              db_kv_result_fn result, void *user, size_t *failed);
/* Maps of other values. The value column may also be a BIGINT, DOUBLE
 * PRECISION, BOOLEAN, TEXT (or VARCHAR), BYTEA or JSONB column, which
 * db_kv_value_type names. The calls above that carry values (get, put,
 * compare-exchange, scan and the two batch calls) need an INTEGER value
 * column and fail with DB_TYPE on another; the calls below work on every
 * map, and the key-only calls above on both. found and valid are as in
 * db_integer_hit_t. INTEGER, BIGINT and BOOLEAN values use integer,
 * DOUBLE PRECISION uses real, and TEXT, BYTEA and JSONB use data and
 * size: UTF-8 text, the octets, or the document's JSON text (written to
 * a map as JSON text). Data a call returns lives until the next call on
 * the map. */
typedef struct db_kv_value {
    int found, valid;
    long integer;
    double real;
    const char *data;
    size_t size;
} db_kv_value_t;
db_type_t db_kv_value_type(const db_kv_t *map);
db_status_t db_kv_get_values(db_kv_t *map, const long *keys, size_t count, db_kv_value_t *out);
/* Stores value (SQL NULL when not valid). Positive seconds also set a
 * deadline on an expiring map; 0 clears it, as db_kv_put does. */
db_status_t db_kv_put_value(db_kv_t *map, long key, const db_kv_value_t *value, long seconds);
/* As db_kv_compare_exchange: values compare as SQL's = does for the
 * column's type and collation. */
db_status_t db_kv_compare_exchange_value(db_kv_t *map, long key, const db_kv_value_t *expected,
                                         const db_kv_value_t *desired, int *exchanged);
typedef struct db_kv_entry {
    long key;
    db_kv_value_t value;
} db_kv_entry_t;
/* As db_kv_scan. */
db_status_t db_kv_scan_values(db_kv_t *map, long low, long high, int reverse,
                              db_kv_entry_t *out, size_t capacity, size_t *count);
/* As db_kv_apply_multi, each operation naming its map: seconds for
 * PUT_TTL and EXPIRE, expected for CHECK and COMPARE_EXCHANGE, desired
 * for PUT, PUT_TTL and COMPARE_EXCHANGE. The callback's value lives
 * until the callback returns. */
typedef struct db_kv_value_op {
    db_kv_t *map;
    db_kv_action_t action;
    long key, seconds;
    db_kv_value_t expected, desired;
} db_kv_value_op_t;
typedef db_status_t (*db_kv_value_fn)(void *user, size_t index, const db_kv_value_t *value, int changed);
db_status_t db_kv_apply_values(db_t *db, const db_kv_value_op_t *ops, size_t count,
                               db_kv_value_fn result, void *user, size_t *failed);
size_t db_changes(const db_stmt_t *stmt);
/* reset also releases a read cursor and clears cancellation, keeping binds.
 * It keeps the result vectors for the next execution while they take at
 * most 64 KiB (DSADB_RESET_KEEP_BYTES when the library is built) and a
 * 256th of the memory limit, and releases larger ones; db_finalize
 * releases everything. */
void db_reset(db_stmt_t *stmt);
/* Cooperative, same-thread cancellation between batch fetches. */
void db_cancel(db_stmt_t *stmt);
/* Run a same-thread callback approximately every interval executor work
 * units. A nonzero return interrupts the operation with DB_CANCELLED.
 * Use interval=0 or callback=NULL to disable. The callback must not reenter
 * the handle. Internal scans count toward the same connection-wide interval. */
typedef int (*db_progress_fn)(void *user);
void db_set_progress_handler(db_t *db, size_t interval, db_progress_fn callback, void *user);
void db_finalize(db_stmt_t *stmt);

/* The calls above that take a config, with the size of the caller's
 * db_config_t. The plain symbols serve binaries built before the struct
 * grew and foreign-function callers: they read the eight 1.0 fields. A
 * size smaller than those is read as them. */
void db_config_init_sized(db_config_t *config, size_t size);
db_status_t db_open_sized(const db_config_t *config, size_t size, db_t **out);
db_status_t db_open_live_sized(const db_config_t *config, size_t size, const char *directory, db_t **out);
db_status_t db_seed_live_sized(const db_config_t *config, size_t size, const char *directory,
                               const char *snapshot_path, db_t **out);
db_status_t db_open_snapshot_sized(const db_config_t *config, size_t size, const char *path, db_t **out);
db_status_t db_open_snapshot_reader_sized(const db_config_t *config, size_t size, const char *path, db_t **out);
db_status_t db_rebuild_live_index_sized(const db_config_t *config, size_t size, const char *directory);
db_status_t db_compact_paged_sized(const db_config_t *config, size_t size, const char *directory,
                                   const char *archive, db_paged_compact_stats_t *stats);
db_status_t db_open_paged_writer_sized(const db_config_t *config, size_t size, const char *directory, db_t **out);
db_status_t db_open_live_reader_sized(const db_config_t *config, size_t size, const char *directory, db_t **out);
db_status_t db_visit_snapshot_stats_sized(const db_config_t *config, size_t size, const char *path,
    const char *table, db_snapshot_table_fn on_table, db_snapshot_row_fn on_row,
    void *user, db_memory_stats_t *memory);
db_status_t db_open_live_rewound_sized(const db_config_t *config, size_t size, const char *path,
                                       unsigned long serial, db_t **out, char *error, size_t room);
#define DB_CONFIG_SIZE sizeof(db_config_t)
#define db_config_init(config) db_config_init_sized((config), DB_CONFIG_SIZE)
#define db_open(config, out) db_open_sized((config), DB_CONFIG_SIZE, (out))
#define db_open_live(config, directory, out) db_open_live_sized((config), DB_CONFIG_SIZE, (directory), (out))
#define db_seed_live(config, directory, snapshot_path, out) \
    db_seed_live_sized((config), DB_CONFIG_SIZE, (directory), (snapshot_path), (out))
#define db_open_snapshot(config, path, out) db_open_snapshot_sized((config), DB_CONFIG_SIZE, (path), (out))
#define db_open_snapshot_reader(config, path, out) \
    db_open_snapshot_reader_sized((config), DB_CONFIG_SIZE, (path), (out))
#define db_rebuild_live_index(config, directory) \
    db_rebuild_live_index_sized((config), DB_CONFIG_SIZE, (directory))
#define db_compact_paged(config, directory, archive, stats) \
    db_compact_paged_sized((config), DB_CONFIG_SIZE, (directory), (archive), (stats))
#define db_open_paged_writer(config, directory, out) \
    db_open_paged_writer_sized((config), DB_CONFIG_SIZE, (directory), (out))
#define db_open_live_reader(config, directory, out) \
    db_open_live_reader_sized((config), DB_CONFIG_SIZE, (directory), (out))
#define db_visit_snapshot(config, path, table, on_table, on_row, user) \
    db_visit_snapshot_stats_sized((config), DB_CONFIG_SIZE, (path), (table), (on_table), (on_row), (user), NULL)
#define db_visit_snapshot_stats(config, path, table, on_table, on_row, user, memory) \
    db_visit_snapshot_stats_sized((config), DB_CONFIG_SIZE, (path), (table), (on_table), (on_row), (user), (memory))
#define db_open_live_rewound(config, path, serial, out, error, room) \
    db_open_live_rewound_sized((config), DB_CONFIG_SIZE, (path), (serial), (out), (error), (room))

#ifdef __cplusplus
}
#endif
#endif
