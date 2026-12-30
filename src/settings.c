/* Engine settings: the switches between the two sides of a trade-off.
 * SET, SHOW, RESET, current_setting and set_config read and change them
 * for a connection; db_set_setting and db_get_setting from C. Each has a
 * default a build can change, as -DDSADB_DEFAULT_SYNCHRONOUS_COMMIT=0. */
#include "internal.h"
#include "settings_defaults.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef DSADB_DEFAULT_SYNCHRONOUS_COMMIT
#define DSADB_DEFAULT_SYNCHRONOUS_COMMIT 1
#endif
/* Posting lists (DB_PAGED_SECONDARY_LISTS): 0 for images older
 * readers take, 2 for postings as tree entries. */
#ifndef DSADB_DEFAULT_PAGED_SECONDARY
#define DSADB_DEFAULT_PAGED_SECONDARY 1
#endif
#ifndef DSADB_DEFAULT_PAGED_WAL_PAGES
#define DSADB_DEFAULT_PAGED_WAL_PAGES 0
#endif
#ifndef DSADB_DEFAULT_CHECKPOINT_PAGES
#define DSADB_DEFAULT_CHECKPOINT_PAGES 1024
#endif
#ifndef DSADB_DEFAULT_WAL_WRITER_DELAY
#define DSADB_DEFAULT_WAL_WRITER_DELAY 200
#endif
#ifndef DSADB_DEFAULT_STATEMENT_TIMEOUT
#define DSADB_DEFAULT_STATEMENT_TIMEOUT 0
#endif
#ifndef DSADB_DEFAULT_LOCK_TIMEOUT
#define DSADB_DEFAULT_LOCK_TIMEOUT 0
#endif
#ifndef DSADB_DEFAULT_HLL_PRECISION
#define DSADB_DEFAULT_HLL_PRECISION 12
#endif
#ifndef DSADB_DEFAULT_PARALLEL_WORKERS
#define DSADB_DEFAULT_PARALLEL_WORKERS 2
#endif
#ifndef DSADB_DEFAULT_BUFFER_REPLACEMENT
#define DSADB_DEFAULT_BUFFER_REPLACEMENT 2
#endif
#ifndef DSADB_DEFAULT_EVICTION_THRESHOLD
#define DSADB_DEFAULT_EVICTION_THRESHOLD 80
#endif
#ifndef DSADB_DEFAULT_EVICTION_TARGET
#define DSADB_DEFAULT_EVICTION_TARGET 60
#endif
#ifndef DSADB_DEFAULT_PARALLEL_MIN_ROWS
#define DSADB_DEFAULT_PARALLEL_MIN_ROWS 100000
#endif
#ifndef DSADB_DEFAULT_JOIN_COLLAPSE_LIMIT
#define DSADB_DEFAULT_JOIN_COLLAPSE_LIMIT 8
#endif
#ifndef DSADB_DEFAULT_STATISTICS_TARGET
#define DSADB_DEFAULT_STATISTICS_TARGET 100
#endif
#ifndef DSADB_DEFAULT_SERIALIZABLE_ISOLATION
#define DSADB_DEFAULT_SERIALIZABLE_ISOLATION 0
#endif
#ifndef DSADB_DEFAULT_PRED_LOCKS
#define DSADB_DEFAULT_PRED_LOCKS 256
#endif
#ifndef DSADB_DEFAULT_LOG_MIN_DURATION
#define DSADB_DEFAULT_LOG_MIN_DURATION -1
#endif
#ifndef DSADB_DEFAULT_LOG_STATEMENT
#define DSADB_DEFAULT_LOG_STATEMENT 0
#endif
#ifndef DSADB_DEFAULT_AT_TIME_ZONE
#define DSADB_DEFAULT_AT_TIME_ZONE 0
#endif
#ifndef DSADB_DEFAULT_HYBRID_SEARCH
#define DSADB_DEFAULT_HYBRID_SEARCH 1
#endif
/* HNSW indexes (hnsw.c): whether nearest-neighbour queries read them,
 * the candidates a search weighs, and the graph's links per node and the
 * candidates weighed for each node it takes; pgvector's defaults. */
#ifndef DSADB_DEFAULT_VECTOR_INDEX_SCANS
#define DSADB_DEFAULT_VECTOR_INDEX_SCANS 1
#endif
#ifndef DSADB_DEFAULT_HNSW_EF_SEARCH
#define DSADB_DEFAULT_HNSW_EF_SEARCH 40
#endif
#ifndef DSADB_DEFAULT_HNSW_M
#define DSADB_DEFAULT_HNSW_M 16
#endif
#ifndef DSADB_DEFAULT_HNSW_EF_CONSTRUCTION
#define DSADB_DEFAULT_HNSW_EF_CONSTRUCTION 64
#endif
/* HNSW nodes' vectors: floats, or eight bits each and a scale. */
#ifndef DSADB_DEFAULT_HNSW_QUANTIZATION
#define DSADB_DEFAULT_HNSW_QUANTIZATION 0
#endif
/* Incremental views kept by each statement, or once at COMMIT. */
#ifndef DSADB_DEFAULT_NULL_ORDER
#define DSADB_DEFAULT_NULL_ORDER 0
#endif
/* How a TIMESTAMP WITH TIME ZONE reads: SQL's own displacement, or
 * PostgreSQL's session zone (a server's). */
#ifndef DSADB_DEFAULT_TIMESTAMPTZ_MODEL
#define DSADB_DEFAULT_TIMESTAMPTZ_MODEL 0
#endif
/* How a BOOLEAN reads as text: SQL's TRUE and FALSE, or PostgreSQL's
 * true and false (t and f from concat; a server's). */
#ifndef DSADB_DEFAULT_BOOLEAN_TEXT
#define DSADB_DEFAULT_BOOLEAN_TEXT 0
#endif
/* What INTERVAL means without fields: SQL's day-time interval, or
 * PostgreSQL's interval of months, days and time (a server's). */
#ifndef DSADB_DEFAULT_INTERVAL_MODEL
#define DSADB_DEFAULT_INTERVAL_MODEL 0
#endif
#ifndef DSADB_DEFAULT_GRAPH_ADJACENCY
#define DSADB_DEFAULT_GRAPH_ADJACENCY 0
#endif
#ifndef DSADB_DEFAULT_INCREMENTAL_MAINTENANCE
#define DSADB_DEFAULT_INCREMENTAL_MAINTENANCE 0
#endif
/* Snapshots and compactions keep each HNSW graph beside its table, so an
 * open finds it made. */
#ifndef DSADB_DEFAULT_HNSW_KEEP_GRAPHS
#define DSADB_DEFAULT_HNSW_KEEP_GRAPHS 1
#endif
#if DSADB_DEFAULT_HNSW_EF_SEARCH < 1 || DSADB_DEFAULT_HNSW_EF_SEARCH > 1000
#error DSADB_DEFAULT_HNSW_EF_SEARCH must be between 1 and 1000
#endif
#if DSADB_DEFAULT_HNSW_M < 2 || DSADB_DEFAULT_HNSW_M > 100
#error DSADB_DEFAULT_HNSW_M must be between 2 and 100
#endif
#if DSADB_DEFAULT_HNSW_EF_CONSTRUCTION < 4 || DSADB_DEFAULT_HNSW_EF_CONSTRUCTION > 1000
#error DSADB_DEFAULT_HNSW_EF_CONSTRUCTION must be between 4 and 1000
#endif
#ifndef DSADB_DEFAULT_HYBRID_PROBE_LIMIT
#define DSADB_DEFAULT_HYBRID_PROBE_LIMIT 16
#endif
#ifndef DSADB_DEFAULT_PAGED_BIGINT_KEYS
#define DSADB_DEFAULT_PAGED_BIGINT_KEYS 2
#endif
#ifndef DSADB_DEFAULT_PAGED_SECONDARY_TYPES
#define DSADB_DEFAULT_PAGED_SECONDARY_TYPES 1
#endif
#ifndef DSADB_DEFAULT_PAGED_UNIQUE_PROBES
#define DSADB_DEFAULT_PAGED_UNIQUE_PROBES 1
#endif
#ifndef DSADB_DEFAULT_HYBRID_POINT_STEP
#define DSADB_DEFAULT_HYBRID_POINT_STEP 0
#endif
#ifndef DSADB_DEFAULT_PAGED_STATEMENT_ROWS
#define DSADB_DEFAULT_PAGED_STATEMENT_ROWS 16384
#endif
#ifndef DSADB_DEFAULT_PAGED_STATEMENT_BATCHES
#define DSADB_DEFAULT_PAGED_STATEMENT_BATCHES 0
#endif
#ifndef DSADB_DEFAULT_PAGED_RUNS
#define DSADB_DEFAULT_PAGED_RUNS 1
#endif
#ifndef DSADB_DEFAULT_PAGED_RUN_ROWS
#define DSADB_DEFAULT_PAGED_RUN_ROWS 0
#endif
#ifndef DSADB_DEFAULT_PAGED_RUN_LIMIT
#define DSADB_DEFAULT_PAGED_RUN_LIMIT 16
#endif
#ifndef DSADB_DEFAULT_COMPACTION_BACKGROUND
#define DSADB_DEFAULT_COMPACTION_BACKGROUND 1
#endif
#ifndef DSADB_DEFAULT_PAGED_MERGE_PACE
#define DSADB_DEFAULT_PAGED_MERGE_PACE 8
#endif
#ifndef DSADB_DEFAULT_PAGED_FLUSH_BACKGROUND
#define DSADB_DEFAULT_PAGED_FLUSH_BACKGROUND 1
#endif
#ifndef DSADB_DEFAULT_PAGED_TAIL_ROWS
#define DSADB_DEFAULT_PAGED_TAIL_ROWS 0
#endif
#ifndef DSADB_DEFAULT_COPY_ROWS
#define DSADB_DEFAULT_COPY_ROWS 16384
#endif
#ifndef DSADB_DEFAULT_HYBRID_RECHECK_COST
#define DSADB_DEFAULT_HYBRID_RECHECK_COST 32
#endif
#if DSADB_DEFAULT_HYBRID_RECHECK_COST < 1 || DSADB_DEFAULT_HYBRID_RECHECK_COST > 1048576
#error DSADB_DEFAULT_HYBRID_RECHECK_COST must be between 1 and 1048576
#endif
#if DSADB_DEFAULT_HYBRID_PROBE_LIMIT < 0 || DSADB_DEFAULT_HYBRID_PROBE_LIMIT > DB_HYBRID_PROBE_MAX
#error DSADB_DEFAULT_HYBRID_PROBE_LIMIT must be between 0 and 128
#endif
#ifndef DSADB_DEFAULT_COST_ROW
#define DSADB_DEFAULT_COST_ROW 100
#endif
#ifndef DSADB_DEFAULT_COST_PROBE
#define DSADB_DEFAULT_COST_PROBE 6400
#endif
/* Measured by bench/cost_calibration.py (several runs: a row an index
 * hands over cost 2.5 to 5 rows a scan reads, a vector distance 4 to 6
 * rows and 0.09 to 0.11 of a row for each of its values). */
#ifndef DSADB_DEFAULT_COST_INDEX_ROW
#define DSADB_DEFAULT_COST_INDEX_ROW 360
#endif
#ifndef DSADB_DEFAULT_COST_DISTANCE
#define DSADB_DEFAULT_COST_DISTANCE 500
#endif
#ifndef DSADB_DEFAULT_PAGED_TEXT_POSTINGS
#define DSADB_DEFAULT_PAGED_TEXT_POSTINGS 1
#endif
#ifndef DSADB_DEFAULT_COST_DISTANCE_VALUE
#define DSADB_DEFAULT_COST_DISTANCE_VALUE 10
#endif
#ifndef DSADB_DEFAULT_COST_COLUMN_ROW
#define DSADB_DEFAULT_COST_COLUMN_ROW 10
#endif
#ifndef DSADB_DEFAULT_COST_COLUMN_BUILD
#define DSADB_DEFAULT_COST_COLUMN_BUILD 120
#endif
#ifndef DSADB_DEFAULT_NATIVE_GRAPH_SEARCH
#define DSADB_DEFAULT_NATIVE_GRAPH_SEARCH 1
#endif
#ifndef DSADB_DEFAULT_INDEX_ADVICE
#define DSADB_DEFAULT_INDEX_ADVICE 1
#endif
#ifndef DSADB_DEFAULT_MDX_CROSSJOIN_PRUNING
#define DSADB_DEFAULT_MDX_CROSSJOIN_PRUNING 1024
#endif
#ifndef DSADB_DEFAULT_MDX_KEY_GROUPING
#define DSADB_DEFAULT_MDX_KEY_GROUPING 10000
#endif
#ifndef DSADB_DEFAULT_MDX_COLUMN_NAMES
#define DSADB_DEFAULT_MDX_COLUMN_NAMES 0
#endif
#ifndef DSADB_DEFAULT_LANGUAGE
#define DSADB_DEFAULT_LANGUAGE 0
#endif

#ifndef DSADB_DEFAULT_PERIOD_DELTA_LIMIT
#define DSADB_DEFAULT_PERIOD_DELTA_LIMIT 256
#endif
#if DSADB_DEFAULT_PERIOD_DELTA_LIMIT < 0 || DSADB_DEFAULT_PERIOD_DELTA_LIMIT > 1048576
#error DSADB_DEFAULT_PERIOD_DELTA_LIMIT must be between 0 and 1048576
#endif

#ifndef DSADB_DEFAULT_SPATIAL_DELTA_LIMIT
#define DSADB_DEFAULT_SPATIAL_DELTA_LIMIT 64
#endif
#if DSADB_DEFAULT_SPATIAL_DELTA_LIMIT < 0 || DSADB_DEFAULT_SPATIAL_DELTA_LIMIT > 4096
#error DSADB_DEFAULT_SPATIAL_DELTA_LIMIT must be between 0 and 4096
#endif
#ifndef DSADB_DEFAULT_COLUMNAR_SCANS
#define DSADB_DEFAULT_COLUMNAR_SCANS 1
#endif
#ifndef DSADB_DEFAULT_COMPACT_RATIO
#define DSADB_DEFAULT_COMPACT_RATIO 2
#endif
#ifndef DSADB_DEFAULT_TRACK_STATEMENTS
#define DSADB_DEFAULT_TRACK_STATEMENTS 0
#endif
/* The structures' defaults are specs, as SET takes them:
 * -DDSADB_DEFAULT_JOIN_MAP='"cuckoo(ways=3,slots=4)"'. A spec the build
 * gives that does not parse leaves the setting's first kind. */
#ifndef DSADB_DEFAULT_UNIQUE_MAP
#define DSADB_DEFAULT_UNIQUE_MAP "swiss"
#endif
#ifndef DSADB_DEFAULT_INDEX_MAP
#define DSADB_DEFAULT_INDEX_MAP "swiss"
#endif
#ifndef DSADB_DEFAULT_INDEX_ORDER
#define DSADB_DEFAULT_INDEX_ORDER "auto"
#endif
#ifndef DSADB_DEFAULT_JOIN_MAP
#define DSADB_DEFAULT_JOIN_MAP "swiss"
#endif
#ifndef DSADB_DEFAULT_GROUP_MAP
#define DSADB_DEFAULT_GROUP_MAP "swiss"
#endif
#ifndef DSADB_DEFAULT_DISTINCT_MAP
#define DSADB_DEFAULT_DISTINCT_MAP "swiss"
#endif

#ifndef DSADB_DEFAULT_PRED_LOCK_MAP
#define DSADB_DEFAULT_PRED_LOCK_MAP "swiss"
#endif

#ifndef DSADB_DEFAULT_CONCURRENCY_CONTROL
#define DSADB_DEFAULT_CONCURRENCY_CONTROL "pessimistic"
#endif
#ifndef DSADB_DEFAULT_DEADLOCK_POLICY
#define DSADB_DEFAULT_DEADLOCK_POLICY "detect"
#endif

#define SETTING_BOOL 0
#define SETTING_INT 1
#define SETTING_MAP 2              /* Any hash map's spec. */
#define SETTING_ROOM_MAP 3         /* A map whose reserve promises the room. */
#define SETTING_ORDER 4            /* An ordered view's spec. */
#define SETTING_SCHEDULER 5        /* concurrency_control's. */
#define SETTING_DEADLOCK 6         /* deadlock_policy's. */
#define SETTING_CHOICE 7           /* One of choices, by number. */
#define SETTING_MS 8               /* Milliseconds, with PostgreSQL's time units. */

typedef struct setting_def {
    const char *name;
    int kind;
    long minimum, maximum, initial;
    const char *description;
    const char *initial_spec;      /* The spec kinds' default. */
} setting_def_t;

static const char *const isolation_names[] = {
    "read uncommitted", "read committed", "repeatable read", "serializable", NULL
};
static const char *const serializable_names[] = { "ssi", "exclusive", NULL };
static const char *const log_statement_names[] = { "none", "ddl", "mod", "all", NULL };
static const char *const at_time_zone_names[] = { "standard", "postgresql", NULL };
static const char *const replacement_names[] = { "lru", "fifo", "clock", "sieve", NULL };
static const char *const language_names[] = { "sql", "cql", "mdx", NULL };
static const char *const mdx_column_names[] = { "caption", "unique", NULL };
static const char *const maintenance_names[] = { "statement", "commit", NULL };
static const char *const quantization_names[] = { "none", "int8", NULL };
static const char *const adjacency_names[] = { "auto", "index", "build", NULL };
static const char *const hybrid_candidate_names[] = { "auto", "range", "text", "intersect", "scan", NULL };
static const char *const point_step_names[] = { "cost", "always", NULL };
static const char *const statement_batch_names[] = { "memory", "always", NULL };
static const char *const bigint_key_names[] = { "off", "fit", "on", NULL };
static const char *const paged_secondary_names[] = { "off", "on", "entries", NULL };
static const char *const null_order_names[] = {
    "nulls_first_on_asc_last_on_desc", "nulls_last_on_asc_first_on_desc", "nulls_first", "nulls_last", NULL
};
/* synchronous_commit: every value but off syncs the log before a commit
 * returns; a server's synchronous standbys (synchronous_standby_names)
 * confirm it too for remote_write (received), on (synced in the
 * standby's own log) and remote_apply (applied). */
static const char *const synchronous_commit_names[] = {
    "off", "on", "local", "remote_write", "remote_apply", NULL
};

/* SETTING_CHOICE's names, NULL ending them. */
static const char *const *choices(int which)
{
    switch (which) {
    case DB_SETTING_DEFAULT_ISOLATION: return isolation_names;
    case DB_SETTING_LOG_STATEMENT: return log_statement_names;
    case DB_SETTING_AT_TIME_ZONE: case DB_SETTING_TIMESTAMPTZ_MODEL: case DB_SETTING_BOOLEAN_TEXT:
    case DB_SETTING_INTERVAL_MODEL:
        return at_time_zone_names;
    case DB_SETTING_SYNCHRONOUS_COMMIT: return synchronous_commit_names;
    case DB_SETTING_BUFFER_REPLACEMENT: return replacement_names;
    case DB_SETTING_LANGUAGE: return language_names;
    case DB_SETTING_MDX_COLUMN_NAMES: return mdx_column_names;
    case DB_SETTING_INCREMENTAL_MAINTENANCE: return maintenance_names;
    case DB_SETTING_HNSW_QUANTIZATION: return quantization_names;
    case DB_SETTING_GRAPH_ADJACENCY: return adjacency_names;
    case DB_SETTING_NULL_ORDER: return null_order_names;
    case DB_SETTING_HYBRID_CANDIDATES: return hybrid_candidate_names;
    case DB_SETTING_HYBRID_POINT_STEP: return point_step_names;
    case DB_SETTING_PAGED_STATEMENT_BATCHES: return statement_batch_names;
    case DB_SETTING_PAGED_BIGINT_KEYS: return bigint_key_names;
    case DB_SETTING_PAGED_SECONDARY: return paged_secondary_names;
    default: return serializable_names;
    }
}

static const setting_def_t settings[DB_SETTING_COUNT] = {
    { "synchronous_commit", SETTING_CHOICE, 0, 4, DSADB_DEFAULT_SYNCHRONOUS_COMMIT,
      "on (or local): a commit returns once its log is synced; off: it returns at once, the log synced at the "
      "next checkpoint, synchronous commit or close (a system crash can lose those commits, not consistency); "
      "with a server's synchronous standbys, remote_write waits until they received it, on until they "
      "synced it in their own log, remote_apply until they applied it", NULL },
    { "checkpoint_pages", SETTING_INT, 0, 1L << 30, DSADB_DEFAULT_CHECKPOINT_PAGES,
      "a live database checkpoints after a commit once its log holds this many 4096-byte pages; 0 only on "
      "CHECKPOINT", NULL },
    { "wal_writer_delay", SETTING_MS, 0, 86400000L, DSADB_DEFAULT_WAL_WRITER_DELAY,
      "milliseconds: with synchronous_commit off, a commit still syncs the log once the last sync is this old, "
      "which bounds the commits a crash can lose; 0 never by time", NULL },
    { "statement_timeout", SETTING_MS, 0, 86400000L, DSADB_DEFAULT_STATEMENT_TIMEOUT,
      "milliseconds of processor time a statement may run before it is cancelled (57014); 0 without limit", NULL },
    { "columnar_scans", SETTING_BOOL, 0, 1, DSADB_DEFAULT_COLUMNAR_SCANS,
      "on: aggregates over one table read its INTEGER columns as arrays kept while the table is unchanged; "
      "off: every scan reads rows", NULL },
    { "compact_ratio", SETTING_INT, 0, 1000, DSADB_DEFAULT_COMPACT_RATIO,
      "a live database rewrites its store as its rows (VACUUM) after a commit once the rows its log changed "
      "since the last rewrite outnumber its live rows this many times (and 65536); 0 only on VACUUM", NULL },
    { "track_statements", SETTING_BOOL, 0, 1, DSADB_DEFAULT_TRACK_STATEMENTS,
      "on: each statement an application prepares counts its executions, time and rows in pg_stat_statements; "
      "off: none is counted", NULL },
    { "unique_map", SETTING_ROOM_MAP, 0, 0, 0,
      "the hash map a UNIQUE constraint or primary key made from now on keeps its keys in: swiss, robin_hood "
      "or open, with their parameters (SELECT * FROM dsadb_structures)", DSADB_DEFAULT_UNIQUE_MAP },
    { "index_map", SETTING_ROOM_MAP, 0, 0, 0,
      "the hash map an index made from now on without WITH (map = ...) keeps its keys in: swiss, robin_hood or "
      "open", DSADB_DEFAULT_INDEX_MAP },
    { "index_order", SETTING_ORDER, 0, 0, 0,
      "the structure an index made from now on without WITH (order = ...) keeps its values in order in, for "
      "ranges and ORDER BY: auto, array, ab, weight_balanced, randomized, treap, avl, chromatic or none",
      DSADB_DEFAULT_INDEX_ORDER },
    { "join_map", SETTING_MAP, 0, 0, 0,
      "the hash map a hash join builds: swiss, robin_hood, cuckoo, open, coalesced, linear or extendible",
      DSADB_DEFAULT_JOIN_MAP },
    { "group_map", SETTING_MAP, 0, 0, 0,
      "the hash map GROUP BY gathers its groups in: any map kind", DSADB_DEFAULT_GROUP_MAP },
    { "distinct_map", SETTING_MAP, 0, 0, 0,
      "the hash map DISTINCT, set operations and DISTINCT aggregates keep the rows seen in: any map kind",
      DSADB_DEFAULT_DISTINCT_MAP },
    { "concurrency_control", SETTING_SCHEDULER, 0, 0, 0,
      "how this session's transactions keep the rows they wrote while others run: pessimistic (locks: "
      "others wait), optimistic (no locks: the first to commit a row wins, the others fail with 40001) or "
      "adaptive(hot, window) (locks on the rows that met conflicts lately, optimistic on the others)",
      DSADB_DEFAULT_CONCURRENCY_CONTROL },
    { "deadlock_policy", SETTING_DEADLOCK, 0, 0, 0,
      "what a statement of this session does on a row another transaction locked: detect (waits; a wait-for "
      "cycle fails with 40P01), no_wait (fails, 55P03), wait_die (an older transaction waits, a younger "
      "fails with 40P01) or wound_wait (an older one dooms the younger holder and goes on, a younger waits)",
      DSADB_DEFAULT_DEADLOCK_POLICY },
    { "lock_timeout", SETTING_MS, 0, 86400000L, DSADB_DEFAULT_LOCK_TIMEOUT,
      "milliseconds a statement of this session waits in the server for a row another transaction locked "
      "before it fails (55P03); 0 waits until that transaction ends", NULL },
    { "hll_precision", SETTING_INT, 4, 16, DSADB_DEFAULT_HLL_PRECISION,
      "approx_count_distinct's HyperLogLog sketch (from DSA) keeps 2^hll_precision one-byte registers per "
      "group in statements prepared from then on; its standard error is about 1.04 / sqrt(2^hll_precision): "
      "12 (4 KiB) 1.6%, 16 (64 KiB) 0.4%",
      NULL },
    { "join_collapse_limit", SETTING_INT, 1, 32, DSADB_DEFAULT_JOIN_COLLAPSE_LIMIT,
      "a SELECT of up to this many base tables joined by inner and comma joins takes them in the order its "
      "statistics say costs least, once that is under half the written order's cost; 1 keeps the order written",
      NULL },
    { "default_statistics_target", SETTING_INT, 1, 10000, DSADB_DEFAULT_STATISTICS_TARGET,
      "ANALYZE reads up to 300 times this many rows of a table and keeps up to this many most common values "
      "and histogram buckets per column", NULL },
    { "default_transaction_isolation", SETTING_CHOICE, 0, 3, DSADB_DEFAULT_TRANSACTION_ISOLATION,
      "the isolation level of a transaction that names none, and of a statement outside one: read uncommitted "
      "and read committed read other sessions' commits at each statement, repeatable read a snapshot, "
      "serializable a snapshot whose read-write dependencies are watched (serializable_isolation)", NULL },
    { "serializable_isolation", SETTING_CHOICE, 0, 1, DSADB_DEFAULT_SERIALIZABLE_ISOLATION,
      "how a SERIALIZABLE transaction of this session runs: ssi (beside other sessions on a snapshot; one "
      "whose reads and writes would close a cycle of dependencies fails with 40001) or exclusive (it keeps "
      "the database until it ends: others wait, none fails for it)", NULL },
    { "max_pred_locks_per_relation", SETTING_INT, 1, 1000000L, DSADB_DEFAULT_PRED_LOCKS,
      "SERIALIZABLE: past this many keys of one table read, or rows written, a transaction holds the whole "
      "table instead (less to keep, more false conflicts)", NULL },
    { "predicate_lock_map", SETTING_MAP, 0, 0, 0,
      "the hash map a SERIALIZABLE transaction keeps the keys and tables it read and wrote in: any map kind",
      DSADB_DEFAULT_PRED_LOCK_MAP },
    { "log_min_duration_statement", SETTING_MS, -1, 2147483647L, DSADB_DEFAULT_LOG_MIN_DURATION,
      "milliseconds: a server logs (to its standard error) each statement of this session that ran at least "
      "this long, with its text; 0 every statement, -1 none", NULL },
    { "log_statement", SETTING_CHOICE, 0, 3, DSADB_DEFAULT_LOG_STATEMENT,
      "which statements of this session a server logs (to its standard error) as they arrive: none, ddl "
      "(CREATE, ALTER, DROP and their kin), mod (those and INSERT, UPDATE, DELETE, MERGE, TRUNCATE, COPY "
      "FROM), all", NULL },
    { "at_time_zone", SETTING_CHOICE, 0, 1, DSADB_DEFAULT_AT_TIME_ZONE,
      "x AT TIME ZONE z and AT LOCAL in statements prepared after: standard (SQL's: the instant in zone z, "
      "with its displacement; a value without a zone read first in the session's) or postgresql "
      "(PostgreSQL's: a TIMESTAMP WITH TIME ZONE becomes z's local TIMESTAMP, a TIMESTAMP or DATE is read "
      "as z's local time)", NULL },
    { "max_parallel_workers_per_gather", SETTING_INT, 0, 64, DSADB_DEFAULT_PARALLEL_WORKERS,
      "threads beside the statement's own that decide a large resident table's WHERE before its scan reads "
      "the rows in order (results unchanged); 0 scans alone", NULL },
    { "min_parallel_rows", SETTING_INT, 2, 2000000000L, DSADB_DEFAULT_PARALLEL_MIN_ROWS,
      "the fewest rows a table holds for its scan to use max_parallel_workers_per_gather", NULL },
    { "buffer_replacement", SETTING_CHOICE, 0, 3, DSADB_DEFAULT_BUFFER_REPLACEMENT,
      "with a buffer pool (buffer_pool_size), which page of the heap file the pool gives up for the next: "
      "lru (least recently released), fifo (first admitted), clock (second chance, PostgreSQL's sweep) or "
      "sieve (FIFO with visited bits and a hand that stays)", NULL },
    { "row_eviction_threshold", SETTING_INT, 1, 100, DSADB_DEFAULT_EVICTION_THRESHOLD,
      "with a buffer pool: percent of memory_limit past which rows leave memory for the heap file before the "
      "next statement", NULL },
    { "row_eviction_target", SETTING_INT, 0, 100, DSADB_DEFAULT_EVICTION_TARGET,
      "with a buffer pool: percent of memory_limit that evicting rows brings memory back under", NULL },
    { "hybrid_search", SETTING_BOOL, 0, 1, DSADB_DEFAULT_HYBRID_SEARCH,
      "on enables adaptive range and text intersection and point R-tree candidates with exact rechecking", NULL },
    { "paged_wal_pages", SETTING_INT, 0, 1L << 30, DSADB_DEFAULT_PAGED_WAL_PAGES,
      "maximum 4096-byte log pages for a paged writer including two headers. "
      "A pinned checkpoint can make COMMIT return BUSY. Zero disables the limit", NULL },
    { "paged_secondary", SETTING_CHOICE, 0, 2, DSADB_DEFAULT_PAGED_SECONDARY,
      "indexed images with postings of secondary keys, which paged reads and writes use: on, a key's "
      "postings in a stripe packed in a list (v33 and later); entries, one tree entry each, as older "
      "readers expect; off, none", NULL },
    { "spatial_delta_limit", SETTING_INT, 0, 4096, DSADB_DEFAULT_SPATIAL_DELTA_LIMIT,
      "distinct changed slots retained per point R-tree before rebuilding on a later read. "
      "Zero discards the tree on the first change", NULL },
    { "hybrid_probe_limit", SETTING_INT, 0, DB_HYBRID_PROBE_MAX, DSADB_DEFAULT_HYBRID_PROBE_LIMIT,
      "maximum point hits to try before fetching a window query's range or text slots. "
      "Zero disables the speculative point traversal", NULL },
    { "hybrid_spatial_recheck_rows", SETTING_INT, 0, 64, 0,
      "with hybrid_search, skip a spatial index probe when a complete earlier candidate list has no more "
      "than this many rows; zero retains the normal spatial probe", NULL },
    { "candidate_budget", SETTING_INT, 0, 2147483647, 0,
      "most rows one index candidate source (range, IN list, text postings, point index) may supply; "
      "beyond it the statement reads the table instead. Zero sets no limit", NULL },
    { "period_delta_limit", SETTING_INT, 0, 1L << 20, DSADB_DEFAULT_PERIOD_DELTA_LIMIT,
      "distinct changed slots retained per period index (an interval tree over an index on a period's start "
      "and end) before rebuilding on a later read. Zero discards the tree on the first change", NULL },
    { "native_graph_search", SETTING_BOOL, 0, 1, DSADB_DEFAULT_NATIVE_GRAPH_SEARCH,
      "on runs GRAPH_TABLE's and GQL's MATCH ANY over integer keys as a native breadth-first search over "
      "a compressed sparse row of the visible edges; off keeps the recursive query", NULL },
    { "cost_row", SETTING_INT, 1, 1L << 20, DSADB_DEFAULT_COST_ROW,
      "the cost of reading one row in a scan, the unit the engines' costs are in (dsadb_engines)", NULL },
    { "cost_probe", SETTING_INT, 1, 1L << 30, DSADB_DEFAULT_COST_PROBE,
      "the cost of one index probe, in cost_row's units: 6400 against 100, a probe costs as 64 rows read "
      "(dsadb_engines)", NULL },
    { "cost_column_row", SETTING_INT, 0, 1L << 20, DSADB_DEFAULT_COST_COLUMN_ROW,
      "the cost of one row read from a column copy's arrays, in cost_row's units (dsadb_engines)", NULL },
    { "cost_column_build", SETTING_INT, 0, 1L << 30, DSADB_DEFAULT_COST_COLUMN_BUILD,
      "the cost of building one row into a column copy, in cost_row's units: a build is made when the queries "
      "it is expected to answer save more (dsadb_engines)", NULL },
    { "language", SETTING_CHOICE, 0, 2, DSADB_DEFAULT_LANGUAGE,
      "the language the session's statements are read in: sql, cql (Cassandra's query language, compiled "
      "into SQL over the same tables) or mdx (queries of cubes; other statements stay SQL)", NULL },
    { "mdx_column_names", SETTING_CHOICE, 0, 1, DSADB_DEFAULT_MDX_COLUMN_NAMES,
      "how an MDX result names a column of the COLUMNS axis: caption (its members' captions, joined by /) or "
      "unique (its tuple's unique names, as MDX writes the tuple)", NULL },
    { "mdx_crossjoin_pruning", SETTING_INT, 0, 1L << 30, DSADB_DEFAULT_MDX_CROSSJOIN_PRUNING,
      "the size from which a NON EMPTY axis's crossjoin first reads, in one SQL query, which of its tuples have "
      "facts, and keeps only those; 0 never does", NULL },
    { "mdx_key_grouping", SETTING_INT, 0, 1L << 30, DSADB_DEFAULT_MDX_KEY_GROUPING,
      "the fact rows from which MDX reads cells by grouping the facts by their dimensions' keys alone (one "
      "table, which column mirrors answer) and mapping the keys to members; 0 never does", NULL },
    { "index_advice", SETTING_BOOL, 0, 1, DSADB_DEFAULT_INDEX_ADVICE,
      "on notes each scan of a table whose condition on a column an index could have read, for "
      "dsadb_index_advice; nothing is created", NULL },
    { "vector_index_scans", SETTING_BOOL, 0, 1, DSADB_DEFAULT_VECTOR_INDEX_SCANS,
      "on takes the rows of ORDER BY a vector distance LIMIT n from an HNSW index's graph, ranked exactly "
      "(approximate: a near row the graph misses is left out); off ranks every row", NULL },
    { "hnsw_ef_search", SETTING_INT, 1, 1000, DSADB_DEFAULT_HNSW_EF_SEARCH,
      "candidates an HNSW search weighs (at least the LIMIT): more finds more of the true nearest rows, "
      "slower", NULL },
    { "hnsw_m", SETTING_INT, 2, 100, DSADB_DEFAULT_HNSW_M,
      "links per node on each layer of an HNSW graph made after (twice that on the bottom layer)", NULL },
    { "hnsw_ef_construction", SETTING_INT, 4, 1000, DSADB_DEFAULT_HNSW_EF_CONSTRUCTION,
      "candidates weighed for each node an HNSW graph made after takes: more makes a better graph, slower",
      NULL },
    { "hnsw_keep_graphs", SETTING_BOOL, 0, 1, DSADB_DEFAULT_HNSW_KEEP_GRAPHS,
      "on keeps each HNSW graph in snapshots and compactions, so opening them finds it made (its links, and "
      "dead nodes' vectors); off writes none, and the first search after an open makes it again", NULL },
    { "incremental_maintenance", SETTING_CHOICE, 0, 1, DSADB_DEFAULT_INCREMENTAL_MAINTENANCE,
      "statement keeps incremental materialized views from each statement's changes; commit keeps them once, "
      "from all of a transaction's, when it commits (inside it they stay as they were)", NULL },
    { "hnsw_quantization", SETTING_CHOICE, 0, 1, DSADB_DEFAULT_HNSW_QUANTIZATION,
      "how the nodes of an HNSW graph made after keep their vectors: none as floats, int8 in eight bits each "
      "and a scale, a quarter of the memory (the rows the graph proposes are still ranked exactly)", NULL },
    { "graph_adjacency", SETTING_CHOICE, 0, 2, DSADB_DEFAULT_GRAPH_ADJACENCY,
      "index: MATCH ANY's native search follows an index on the edge table's source column (and one on its "
      "destination for edges read both ways), which writes keep, reading only the edges it reaches; build: it "
      "reads every edge and builds a compressed sparse row; auto follows the index unless the starts are a "
      "quarter of the vertices, and builds once it has read a quarter of the edges", NULL },
    { "default_null_order", SETTING_CHOICE, 0, 3, DSADB_DEFAULT_NULL_ORDER,
      "where a sort key without NULLS FIRST or LAST puts NULLs, in statements prepared from then on: "
      "nulls_first_on_asc_last_on_desc below every value, as SQLite, MySQL and SQL Server (a library's "
      "default); nulls_last_on_asc_first_on_desc above every value, as PostgreSQL and Oracle (a server's); "
      "nulls_first or nulls_last whichever the direction", NULL },
    { "timestamptz_model", SETTING_CHOICE, 0, 1, DSADB_DEFAULT_TIMESTAMPTZ_MODEL,
      "how a TIMESTAMP WITH TIME ZONE reads: standard (SQL's: in the displacement it was given, a library's "
      "default) or postgresql (PostgreSQL's timestamptz, a server's: an instant shown, EXTRACTed, truncated, "
      "formatted and moved by days and months in the session's zone)", NULL },
    { "boolean_text", SETTING_CHOICE, 0, 1, DSADB_DEFAULT_BOOLEAN_TEXT,
      "how a BOOLEAN reads as text: standard (TRUE and FALSE, as SQL's CAST writes them; a library's default) "
      "or postgresql (true and false from a cast or ||, t and f from concat, as PostgreSQL writes them; a "
      "server's)", NULL },
    { "interval_model", SETTING_CHOICE, 0, 1, DSADB_DEFAULT_INTERVAL_MODEL,
      "what INTERVAL means, as a type and in INTERVAL 'text', in statements prepared from then on: standard "
      "(SQL's year-month or day-time interval, by its fields or its text; a library's default) or postgresql "
      "(PostgreSQL's interval of months, days and time, read and written as PostgreSQL does; a server's)",
      NULL },
    { "hybrid_candidates", SETTING_CHOICE, 0, 4, 0,
      "with hybrid_search, the candidates a window query with a range and a text search reads: auto chooses "
      "by their sizes; range, text and intersect (both lists together) force that list, without the point "
      "trial before it; scan reads every row. To measure each, or overrule a choice", NULL },
    { "hybrid_recheck_cost", SETTING_INT, 1, 1048576, DSADB_DEFAULT_HYBRID_RECHECK_COST,
      "with hybrid_search, what rechecking one candidate row against a window query's whole WHERE costs, in "
      "index entries read: the query reads the range, the text posting or both, whichever leaves the least "
      "to read and recheck", NULL },
    { "paged_bigint_keys", SETTING_CHOICE, 0, 2, DSADB_DEFAULT_PAGED_BIGINT_KEYS,
      "how indexed images keep a table keyed by BIGINT, which the paged writer then writes: on, with 64-bit "
      "keys whatever its keys (versions 9 to 16); fit, when every key fits in 32 bits (v3, or v4 with "
      "paged_secondary); off, not indexed, as older readers expect", NULL },
    { "paged_secondary_types", SETTING_BOOL, 0, 1, DSADB_DEFAULT_PAGED_SECONDARY_TYPES,
      "with paged_secondary, build indexed images (v6, or v8 with wide keys) whose secondary postings "
      "also cover BIGINT, DATE, TIMESTAMP, DOUBLE, TEXT and BINARY columns; off builds images older "
      "readers open", NULL },
    { "paged_unique_probes", SETTING_BOOL, 0, 1, DSADB_DEFAULT_PAGED_UNIQUE_PROBES,
      "the paged writer checks a UNIQUE key's new values through its column's postings, reading only the "
      "rows with their codes; off reads every row of the table, as it does for keys without postings", NULL },
    { "hybrid_point_step", SETTING_CHOICE, 0, 1, DSADB_DEFAULT_HYBRID_POINT_STEP,
      "with hybrid_search, when a window query's complete candidate list meets its point window: cost, when the "
      "point tree is built, or when building it, reading the window's points and rechecking the rows left "
      "costs less than rechecking every candidate; always, whenever the list is longer than the point "
      "trial's size", NULL },
    { "paged_statement_rows", SETTING_INT, 0, 2147483647, DSADB_DEFAULT_PAGED_STATEMENT_ROWS,
      "rows a paged UPDATE or DELETE holds in memory before it stages them and keeps only the slots of the "
      "rest, read again a batch at a time (when it changes no key or UNIQUE column, without RETURNING); "
      "zero holds them all", NULL },
    { "paged_statement_batches", SETTING_CHOICE, 0, 1, DSADB_DEFAULT_PAGED_STATEMENT_BATCHES,
      "when a paged UPDATE or DELETE past paged_statement_rows rows goes on a batch at a time: memory, once a "
      "quarter of the memory budget is in use (reading the rows again costs a second pass); always, at once",
      NULL },
    { "paged_tail_rows", SETTING_INT, 0, 2147483647, DSADB_DEFAULT_PAGED_TAIL_ROWS,
      "changed slots of an indexed live table kept in memory before they move to B+ trees on a private "
      "temporary file, sealed like the store (at least 4096); zero keeps as many as a quarter of the memory "
      "budget holds", NULL },
    { "copy_rows", SETTING_INT, 0, 2147483647, DSADB_DEFAULT_COPY_ROWS,
      "rows COPY ... FROM and LOAD DATA read from their file before the INSERT takes them and the next ones "
      "are read, through a window that moves along the file; zero reads the whole file first", NULL },
    { "paged_runs", SETTING_BOOL, 0, 1, DSADB_DEFAULT_PAGED_RUNS,
      "on: a paged writer writes its tables' changed slots as durable sorted runs after a commit once they "
      "pass paged_run_rows, so opening replays only the segments after the last run; off: opening replays "
      "every segment since the base", NULL },
    { "paged_run_rows", SETTING_INT, 0, 2147483647, DSADB_DEFAULT_PAGED_RUN_ROWS,
      "changed slots a paged writer keeps in its tail before a commit writes them as a run (at least 4096); "
      "zero: as many as its tail keeps in memory (paged_tail_rows)", NULL },
    { "paged_run_limit", SETTING_INT, 2, 1024, DSADB_DEFAULT_PAGED_RUN_LIMIT,
      "durable runs a paged store keeps before a writer merges them all into one (four runs of like size "
      "merge before)", NULL },
    { "paged_merge_pace", SETTING_INT, 0, 1024, DSADB_DEFAULT_PAGED_MERGE_PACE,
      "entries of a merge of runs in progress a paged writer writes after a commit per slot it changed (at "
      "least 4096 a commit), so a merge spreads over commits; zero merges at once", NULL },
    { "compaction_background", SETTING_BOOL, 0, 1, DSADB_DEFAULT_COMPACTION_BACKGROUND,
      "an automatic compaction of a resident live store runs in a forked child while the writer goes on "
      "committing; off: the writer waits for it, as VACUUM does", NULL },
    { "cost_index_row", SETTING_INT, 1, 1L << 20, DSADB_DEFAULT_COST_INDEX_ROW,
      "the cost of one row an index read hands over, in cost_row's units: 360 against 100, as 3.6 rows a scan "
      "reads (bench/cost_calibration.py measures it)", NULL },
    { "cost_distance", SETTING_INT, 0, 1L << 30, DSADB_DEFAULT_COST_DISTANCE,
      "the fixed cost of one vector distance, in cost_row's units (bench/cost_calibration.py)", NULL },
    { "cost_distance_value", SETTING_INT, 0, 1L << 20, DSADB_DEFAULT_COST_DISTANCE_VALUE,
      "the cost of each value of a vector distance, in cost_row's units: 768 values cost 500 + 768 x 10, "
      "as 82 rows read", NULL },
    { "paged_text_postings", SETTING_BOOL, 0, 1, DSADB_DEFAULT_PAGED_TEXT_POSTINGS,
      "with paged_secondary_types, indexed images post a text index's tsvectors once for each lexeme "
      "(v17 and later), which text searches read; off keeps one TEXT key for each, in smaller images "
      "older readers open", NULL },
    { "paged_flush_background", SETTING_BOOL, 0, 1, DSADB_DEFAULT_PAGED_FLUSH_BACKGROUND,
      "on: the commit that fills a paged writer's tails forks a child that writes their run while the writer "
      "goes on committing, and a later commit names it; off: that commit writes the run itself", NULL }
};

static int spec_kind(int kind)
{
    return kind == SETTING_MAP || kind == SETTING_ROOM_MAP || kind == SETTING_ORDER || kind == SETTING_SCHEDULER ||
           kind == SETTING_DEADLOCK;
}

/* A spec's text as its setting reads it: 0 when it reads none. */
static int spec_parse(const setting_def_t *d, const char *text, size_t size, long *out)
{
    long spec;
    if (d->kind == SETTING_SCHEDULER) {
        if (!db_scheduler_spec_parse(text, size, &spec)) return 0;
    } else if (d->kind == SETTING_DEADLOCK) {
        if (!db_deadlock_spec_parse(text, size, &spec)) return 0;
    } else if (d->kind == SETTING_ORDER) {
        if (!db_order_spec_parse(text, size, &spec)) return 0;
    } else {
        if (!db_map_spec_parse(text, size, &spec)) return 0;
        if (d->kind == SETTING_ROOM_MAP && !db_map_spec_reserves(spec)) return 0;
    }
    *out = spec;
    return 1;
}

void db_settings_init(db_t *db)
{
    size_t i;
    for (i = 0; i < DB_SETTING_COUNT; i++) db->settings[i] = db_setting_default((int)i);
}

static int same_name(const char *a, const char *b, size_t size)
{
    size_t i;
    for (i = 0; i < size; i++)
        if (!b[i] || tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) return 0;
    return !b[size];
}

int db_setting_find(const char *name, size_t size)
{
    int i;
    for (i = 0; i < DB_SETTING_COUNT; i++)
        if (same_name(name, settings[i].name, size)) return i;
    return -1;
}

const char *db_setting_name(int which)
{
    return which >= 0 && which < DB_SETTING_COUNT ? settings[which].name : NULL;
}

const char *db_setting_description(int which)
{
    return which >= 0 && which < DB_SETTING_COUNT ? settings[which].description : NULL;
}

long db_setting_default(int which)
{
    long spec;
    if (!spec_kind(settings[which].kind)) return settings[which].initial;
    if (!spec_parse(&settings[which], settings[which].initial_spec, strlen(settings[which].initial_spec), &spec))
        return 0;
    return spec;
}

int db_deadlock_policy(db_t *db)
{
    return db ? DB_MAP_KIND(db->settings[DB_SETTING_DEADLOCK_POLICY]) : 0;
}

long db_lock_timeout(db_t *db)
{
    return db ? db->settings[DB_SETTING_LOCK_TIMEOUT] : 0;
}

int db_setting_is_spec(int which)
{
    return spec_kind(settings[which].kind);
}

/* A choice setting's value by name (SHOW's), or NULL. */
const char *db_setting_choice_name(int which, long value)
{
    const char *const *names;
    long i;
    if (which < 0 || which >= DB_SETTING_COUNT || settings[which].kind != SETTING_CHOICE) return NULL;
    names = choices(which);
    for (i = 0; names[i] && i < value; i++) continue;
    return i == value ? names[i] : NULL;
}

/* pg_settings' vartype. */
const char *db_setting_type(int which)
{
    return settings[which].kind == SETTING_BOOL ? "bool" :
           settings[which].kind == SETTING_INT || settings[which].kind == SETTING_MS ? "integer" :
           settings[which].kind == SETTING_CHOICE ? "enum" : "string";
}

/* pg_settings' unit: "ms" for a time, else NULL. */
const char *db_setting_unit(int which)
{
    return settings[which].kind == SETTING_MS ? "ms" : NULL;
}

/* PostgreSQL's time units, in milliseconds, largest first. */
static const struct {
    const char *name;
    double ms;
} time_units[] = {
    { "d", 86400000.0 }, { "h", 3600000.0 }, { "min", 60000.0 }, { "s", 1000.0 }, { "ms", 1.0 }, { "us", 0.001 }
};

/* A time as PostgreSQL takes one: a number, a fraction allowed, then a
 * unit (us, ms, s, min, h, d; none: milliseconds), spaces between them
 * allowed. Rounded to the nearest millisecond, half to even. */
static int parse_ms(const char *text, size_t size, long *out)
{
    char buffer[64], *end;
    double value, whole, part;
    size_t i, n;
    if (!size || size >= sizeof(buffer)) return 0;
    memcpy(buffer, text, size);
    buffer[size] = '\0';
    if (!isdigit((unsigned char)buffer[0]) && buffer[0] != '-' && buffer[0] != '.') return 0;
    value = strtod(buffer, &end);
    if (end == buffer) return 0;
    while (*end == ' ') end++;
    if (*end) {
        n = strlen(end);
        for (i = 0; i < sizeof(time_units) / sizeof(*time_units); i++)
            if (strlen(time_units[i].name) == n && !memcmp(end, time_units[i].name, n)) break;
        if (i == sizeof(time_units) / sizeof(*time_units)) return 0;
        value *= time_units[i].ms;
    }
    if (value > 2147483647.0 || value < -2147483648.0) return 0;
    whole = floor(value);
    part = value - whole;
    if (part > 0.5 || (part == 0.5 && fmod(whole, 2.0) != 0.0)) whole += 1.0;
    *out = (long)whole;
    return 1;
}

/* A time as PostgreSQL shows one: in the largest unit it is a whole
 * number of, 0 and negative values bare. */
static void show_ms(long value, char *out, size_t room)
{
    size_t i;
    if (room < 24) {
        if (room) out[0] = '\0';
        return;
    }
    if (value <= 0) {
        sprintf(out, "%ld", value);
        return;
    }
    for (i = 0; i < sizeof(time_units) / sizeof(*time_units) - 1; i++)
        if (value % (long)time_units[i].ms == 0) break;
    sprintf(out, "%ld%s", value / (long)time_units[i].ms, time_units[i].name);
}

/* pg_settings' category. */
const char *db_setting_category(int which)
{
    switch (which) {
    case DB_SETTING_PAGED_WAL_PAGES: case DB_SETTING_HNSW_KEEP_GRAPHS:
    case DB_SETTING_SYNCHRONOUS_COMMIT: case DB_SETTING_CHECKPOINT_PAGES: case DB_SETTING_WAL_WRITER_DELAY:
        return "Write-Ahead Log";
    case DB_SETTING_STATEMENT_TIMEOUT: case DB_SETTING_DEFAULT_ISOLATION: case DB_SETTING_LANGUAGE:
    case DB_SETTING_INCREMENTAL_MAINTENANCE:
    case DB_SETTING_MDX_COLUMN_NAMES: case DB_SETTING_MDX_CROSSJOIN_PRUNING: case DB_SETTING_MDX_KEY_GROUPING:
        return "Client Connection Defaults / Statement Behavior";
    case DB_SETTING_TRACK_STATEMENTS: case DB_SETTING_INDEX_ADVICE:
        return "Statistics / Cumulative Query and Index Statistics";
    case DB_SETTING_CONCURRENCY_CONTROL: case DB_SETTING_DEADLOCK_POLICY: case DB_SETTING_LOCK_TIMEOUT:
    case DB_SETTING_SERIALIZABLE_ISOLATION: case DB_SETTING_PRED_LOCKS: case DB_SETTING_PRED_LOCK_MAP:
        return "Lock Management";
    case DB_SETTING_PAGED_SECONDARY: case DB_SETTING_PAGED_BIGINT_KEYS: case DB_SETTING_PAGED_SECONDARY_TYPES:
    case DB_SETTING_PAGED_TEXT_POSTINGS:
    case DB_SETTING_PAGED_UNIQUE_PROBES: case DB_SETTING_PAGED_STATEMENT_ROWS:
    case DB_SETTING_PAGED_STATEMENT_BATCHES: case DB_SETTING_PAGED_TAIL_ROWS: case DB_SETTING_PAGED_RUNS:
    case DB_SETTING_PAGED_RUN_ROWS: case DB_SETTING_PAGED_RUN_LIMIT: case DB_SETTING_PAGED_MERGE_PACE:
    case DB_SETTING_PAGED_FLUSH_BACKGROUND:
    case DB_SETTING_HYBRID_SEARCH: case DB_SETTING_SPATIAL_DELTA_LIMIT: case DB_SETTING_HYBRID_PROBE_LIMIT: case DB_SETTING_HYBRID_SPATIAL_RECHECK_ROWS:
    case DB_SETTING_CANDIDATE_BUDGET: case DB_SETTING_PERIOD_DELTA_LIMIT: case DB_SETTING_NATIVE_GRAPH_SEARCH:
    case DB_SETTING_COLUMNAR_SCANS: case DB_SETTING_JOIN_MAP: case DB_SETTING_GROUP_MAP:
    case DB_SETTING_DISTINCT_MAP: case DB_SETTING_VECTOR_INDEX_SCANS: case DB_SETTING_HNSW_EF_SEARCH:
    case DB_SETTING_HNSW_QUANTIZATION: case DB_SETTING_GRAPH_ADJACENCY: case DB_SETTING_HYBRID_CANDIDATES:
    case DB_SETTING_HYBRID_RECHECK_COST: case DB_SETTING_HYBRID_POINT_STEP:
        return "Query Tuning / Planner Method Configuration";
    case DB_SETTING_JOIN_COLLAPSE_LIMIT: case DB_SETTING_STATISTICS_TARGET:
        return "Query Tuning / Other Planner Options";
    case DB_SETTING_LOG_MIN_DURATION: return "Reporting and Logging / When to Log";
    case DB_SETTING_LOG_STATEMENT: return "Reporting and Logging / What to Log";
    case DB_SETTING_AT_TIME_ZONE: case DB_SETTING_NULL_ORDER: case DB_SETTING_TIMESTAMPTZ_MODEL:
    case DB_SETTING_BOOLEAN_TEXT: case DB_SETTING_INTERVAL_MODEL:
        return "Version and Platform Compatibility / Other Platforms and Clients";
    case DB_SETTING_PARALLEL_WORKERS: case DB_SETTING_PARALLEL_MIN_ROWS: return "Resource Usage / Asynchronous Behavior";
    case DB_SETTING_BUFFER_REPLACEMENT: case DB_SETTING_EVICTION_THRESHOLD: case DB_SETTING_EVICTION_TARGET:
    case DB_SETTING_COPY_ROWS:
        return "Resource Usage / Memory";
    }
    return "Resource Usage / Structures";
}

/* A value's text as its setting reads it; 0 when it reads none. */
int db_setting_parse(int which, const char *text, size_t size, long *out)
{
    const setting_def_t *d;
    long value;
    size_t i;
    d = &settings[which];
    while (size && isspace((unsigned char)*text)) text++, size--;
    while (size && isspace((unsigned char)text[size - 1])) size--;
    if (spec_kind(d->kind)) return spec_parse(d, text, size, out);
    if (d->kind == SETTING_CHOICE) {
        for (i = 0; choices(which)[i]; i++)
            if (same_name(text, choices(which)[i], size)) {
                *out = (long)i;
                return 1;
            }
        if (which == DB_SETTING_SYNCHRONOUS_COMMIT || which == DB_SETTING_PAGED_SECONDARY) {
            /* And a boolean's spellings, as PostgreSQL takes them. */
            if (same_name(text, "true", size) || same_name(text, "yes", size) || same_name(text, "1", size)) *out = 1;
            else if (same_name(text, "false", size) || same_name(text, "no", size) || same_name(text, "0", size))
                *out = 0;
            else return 0;
            return 1;
        }
        return 0;
    }
    if (d->kind == SETTING_BOOL) {
        if (same_name(text, "on", size) || same_name(text, "true", size) || same_name(text, "yes", size) ||
            same_name(text, "1", size)) *out = 1;
        else if (same_name(text, "off", size) || same_name(text, "false", size) || same_name(text, "no", size) ||
                 same_name(text, "0", size)) *out = 0;
        else return 0;
        return 1;
    }
    if (d->kind == SETTING_MS) {
        if (!parse_ms(text, size, &value)) return 0;
    } else {
        int negative;
        negative = size && text[0] == '-' && d->minimum < 0;
        if (negative) text++, size--;
        if (!size || size > 10) return 0;
        for (i = 0, value = 0; i < size; i++) {
            if (!isdigit((unsigned char)text[i])) return 0;
            value = value * 10 + (text[i] - '0');
        }
        if (negative) value = -value;
    }
    if (value < d->minimum || value > d->maximum) return 0;
    *out = value;
    return 1;
}

/* The setting's current value as SHOW reads it, into out (64 bytes do). */
void db_setting_text(const db_t *db, int which, char *out, size_t room)
{
    if (settings[which].kind == SETTING_ORDER) {
        db_order_spec_text(db->settings[which], out, room);
        return;
    }
    if (settings[which].kind == SETTING_SCHEDULER) {
        db_scheduler_spec_text(db->settings[which], out, room);
        return;
    }
    if (settings[which].kind == SETTING_DEADLOCK) {
        db_deadlock_spec_text(db->settings[which], out, room);
        return;
    }
    if (spec_kind(settings[which].kind)) {
        db_map_spec_text(db->settings[which], out, room);
        return;
    }
    if (settings[which].kind == SETTING_CHOICE && room) {
        strncpy(out, choices(which)[db->settings[which]], room);
        out[room - 1] = '\0';
        return;
    }
    if (settings[which].kind == SETTING_BOOL) {
        strncpy(out, db->settings[which] ? "on" : "off", room);
        out[room - 1] = '\0';
        return;
    }
    if (settings[which].kind == SETTING_MS) {
        show_ms(db->settings[which], out, room);
        return;
    }
    if (room >= 24) sprintf(out, "%ld", db->settings[which]);
    else if (room) out[0] = '\0';
}

db_status_t db_set_setting(db_t *db, const char *name, const char *value)
{
    int which;
    long parsed;
    if (!db || !name || !value) return DB_ERROR;
    db_clear_error(db);
    which = db_setting_find(name, strlen(name));
    if (which < 0) return db_fail(db, DB_NOT_FOUND, 0, "unrecognized configuration parameter");
    if (!db_setting_parse(which, value, strlen(value), &parsed))
        return db_fail(db, DB_RANGE, 0, "invalid value for parameter");
    db->settings[which] = parsed;
    return DB_OK;
}

db_status_t db_get_setting(db_t *db, const char *name, char *out, size_t size)
{
    int which;
    if (!db || !name || !out || !size) return DB_ERROR;
    db_clear_error(db);
    which = db_setting_find(name, strlen(name));
    if (which < 0) return db_fail(db, DB_NOT_FOUND, 0, "unrecognized configuration parameter");
    db_setting_text(db, which, out, size);
    return DB_OK;
}

/* SET (local 0) or SET LOCAL (1). In a transaction a rollback undoes
 * either, and SET LOCAL's value ends with the transaction; outside one,
 * SET LOCAL changes nothing, as PostgreSQL's. */
db_status_t db_setting_assign(db_t *db, int which, long value, int local)
{
    db_settings_saved_t *saved;
    /* Back to keeping views by statement: what was noted is kept first. */
    if (which == DB_SETTING_INCREMENTAL_MAINTENANCE && db->settings[which] && !value && db->transaction) {
        db_status_t status;
        status = db_ivm_flush(db);
        if (status != DB_OK) return status;
    }
    if (db->transaction && !db->settings_saved) {
        db->settings_saved = (db_settings_saved_t *)db_alloc(db, sizeof(*db->settings_saved));
        if (!db->settings_saved) return db_alloc_error(db);
        db->settings_changed = 0;
    }
    /* Statements prepared under the other AT TIME ZONE prepare again. */
    if ((which == DB_SETTING_AT_TIME_ZONE || which == DB_SETTING_NULL_ORDER ||
         which == DB_SETTING_TIMESTAMPTZ_MODEL || which == DB_SETTING_INTERVAL_MODEL) && db->settings[which] != value)
        db->resolution_serial++;
    if (!db->transaction) {
        if (!local) db->settings[which] = value;
        return DB_OK;
    }
    saved = db->settings_saved;
    if (!db->settings_changed) {
        memset(saved->changed, 0, sizeof(saved->changed));
        db->settings_changed = 1;
    }
    if (!saved->changed[which]) {
        saved->changed[which] = 1;
        saved->before[which] = saved->after[which] = db->settings[which];
    }
    db->settings[which] = value;
    if (!local) saved->after[which] = value;
    return DB_OK;
}

/* The transaction ended: SET's values stay after a commit. */
void db_settings_end(db_t *db, int committed)
{
    int i;
    db_stat_transaction_end(db, committed);
    db_custom_end(db, committed);
    /* Every transaction ends here: its snapshot, if it had one, and its
     * watch as a serializable one (ssi.c), too. */
    db_snapshot_end(db);
    db_ssi_end(db, committed);
    ds_vec_clear(&db->marks);
    db_advisory_end_transaction(db);
    db_notify_end_transaction(db, committed);
    db_constraint_modes_end(db);
    db->isolation = 0;
    db->snapshot_pending = 0;
    db->txn_queried = 0;
    if (!db->settings_changed) return;
    for (i = 0; i < DB_SETTING_COUNT; i++)
        if (db->settings_saved->changed[i]) {
            long value;
            value = committed ? db->settings_saved->after[i] : db->settings_saved->before[i];
            if ((i == DB_SETTING_AT_TIME_ZONE || i == DB_SETTING_NULL_ORDER || i == DB_SETTING_TIMESTAMPTZ_MODEL ||
                 i == DB_SETTING_INTERVAL_MODEL) && db->settings[i] != value)
                db->resolution_serial++;
            db->settings[i] = value;
        }
    db->settings_changed = 0;
}

void db_set_report_source(db_t *db, db_report_fn fn, void *user)
{
    if (!db) return;
    db->report = fn;
    db->report_user = user;
}

/* PostgreSQL's read-only reports that drivers ask for, with this
 * engine's answers. */
static const char *const reports[][2] = {
    { "server_version", "16.0" }, { "server_version_num", "160000" }, { "server_encoding", "UTF8" },
    { "client_encoding", "UTF8" }, { "datestyle", "ISO, MDY" }, { "intervalstyle", "postgres" },
    { "timezone", "UTC" }, { "integer_datetimes", "on" }, { "max_identifier_length", "63" }, { "lc_collate", "C" },
    { "lc_ctype", "C" }, { "is_superuser", "on" }, { "application_name", "" }, { "search_path", "public" },
    { "extra_float_digits", "1" }, { "block_size", "4096" }, { "max_connections", "1000" },
    { "wal_level", "logical" }, { "max_wal_senders", "10" }, { "max_replication_slots", "10" }
};

/* A report's text, or NULL; buffer (32 bytes) holds one computed.
 * standard_conforming_strings and TimeZone follow the session. */
static const char *fixed_zone_text(const db_t *db, char *buffer);

const char *db_setting_report(const db_t *db, const char *name, size_t size, char *buffer)
{
    size_t i;
    /* The open transaction's level; outside one, the next one's. */
    if (same_name(name, "transaction_isolation", size)) {
        if (db->transaction && db->isolation) return db_isolation_name(db->isolation);
        if (db->next_isolation) return db_isolation_name(db->next_isolation);
        return db_isolation_name((int)db->settings[DB_SETTING_DEFAULT_ISOLATION]);
    }
    if (same_name(name, "standard_conforming_strings", size))
        return db->text_mode & DB_TEXT_BACKSLASH ? "off" : "on";
    if (same_name(name, "max_prepared_transactions", size)) {
        sprintf(buffer, "%ld", db->max_prepared);
        return buffer;
    }
    if (same_name(name, "max_index_keys", size)) {
        sprintf(buffer, "%lu", (unsigned long)DB_MAX_COLUMNS);
        return buffer;
    }
    /* The pool's frames; 0 (no pool) keeps every row in memory. */
    if (same_name(name, "buffer_pool_size", size) || same_name(name, "shared_buffers", size)) {
        unsigned long bytes;
        bytes = (unsigned long)db->buffer_pool_size;
        if (bytes && !(bytes % (1024UL * 1024UL))) sprintf(buffer, "%luMB", bytes / (1024UL * 1024UL));
        else if (bytes && !(bytes % 1024UL)) sprintf(buffer, "%lukB", bytes / 1024UL);
        else sprintf(buffer, "%lu", bytes);
        return buffer;
    }
    if (same_name(name, "session_replication_role", size)) {
        const char *role;
        role = db_custom_get((db_t *)db, "session_replication_role", 24);
        return role && *role ? role : "origin";
    }
    /* A hot standby is read-only (libpq's target_session_attrs asks). */
    if (same_name(name, "in_hot_standby", size)) return db->standby ? "on" : "off";
    /* An encrypted store's cipher (cipher.c); every page has a checksum. */
    if (same_name(name, "data_encryption", size)) return db_encrypted(db) ? "chacha20-poly1305" : "off";
    if (same_name(name, "data_checksums", size)) return "on";
    if (same_name(name, "data_compression", size)) return db_store_compressed(db) ? "lz4" : "off";
    if (same_name(name, "default_transaction_read_only", size))
        return db->standby || db->fenced || db->session_read_only ? "on" : "off";
    if (same_name(name, "transaction_read_only", size))
        return db->standby || db->fenced || db->read_only ||
               (!db->transaction && (db->next_access_mode ? db->next_access_mode == 1 : db->session_read_only)) ?
               "on" : "off";
    if (db->report) {
        const char *text;
        text = db->report(db->report_user, name, size);
        if (text) return text;
    }
    if (same_name(name, "timezone", size) && db->session_named) return db_zone_name(db->session_named);
    if (same_name(name, "timezone", size) && db->session_zone) return fixed_zone_text(db, buffer);
    for (i = 0; i < sizeof(reports) / sizeof(reports[0]); i++)
        if (same_name(name, reports[i][0], size)) return reports[i][1];
    return NULL;
}

static db_status_t setting_result(db_stmt_t *s, const char *text, db_value_t *out)
{
    size_t size;
    char *copy;
    size = strlen(text);
    copy = (char *)db_text_alloc(s, size + 1);
    if (!copy) return db_alloc_error(s->db);
    memcpy(copy, text, size + 1);
    db_value_clear(out);
    out->type = DB_TEXT;
    out->u.basic.text.data = copy;
    out->u.basic.text.size = size;
    return DB_OK;
}

/* current_setting(name [, missing_ok]) and set_config(name, value,
 * is_local). Names that are no engine setting: set_config's value (the
 * PostgreSQL settings a dump sets mean nothing here), and
 * current_setting's error unless missing_ok. */
db_status_t db_setting_function(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    db_t *db;
    char text[64];
    int which;
    long value;
    db_status_t status;
    db = s->db;
    which = db_setting_find(args[0].u.basic.text.data, args[0].u.basic.text.size);
    if (ins->op == OP_CURRENT_SETTING) {
        if (which < 0) {
            const char *report;
            report = same_name(args[0].u.basic.text.data, "session_replication_role", args[0].u.basic.text.size) ?
                     NULL : db_custom_get(db, args[0].u.basic.text.data, args[0].u.basic.text.size);
            if (report) return setting_result(s, report, out);
            report = db_setting_report(db, args[0].u.basic.text.data, args[0].u.basic.text.size, text);
            if (report) return setting_result(s, report, out);
            if (ins->index == 2 && args[1].u.basic.integer) return DB_OK;
            return db_fail(db, DB_NOT_FOUND, 0, "unrecognized configuration parameter");
        }
        db_setting_text(db, which, text, sizeof(text));
        return setting_result(s, text, out);
    }
    if (which < 0 && args[0].u.basic.text.size == 8 &&
        same_name(args[0].u.basic.text.data, "timezone", 8)) {
        /* set_config('TimeZone', zone, is_local): as SET TIME ZONE. */
        char name[256];
        const char *report;
        size_t n;
        int zone;
        n = args[1].u.basic.text.size;
        if (n >= sizeof(name)) n = sizeof(name) - 1;
        memcpy(name, args[1].u.basic.text.data, n);
        name[n] = '\0';
        zone = 0;
        if (db->settings[DB_SETTING_AT_TIME_ZONE]) {
            /* As SET TIME ZONE reads it, PostgreSQL's way. */
            int hours;
            hours = db_pg_zone_hours(name, n, &zone);
            if (hours < 0) {
                char message[200];
                sprintf(message, "invalid value for parameter \"TimeZone\": \"%.100s\"", name);
                return db_fail_state(db, "22023", DB_RANGE, 0, message);
            }
            status = hours ? db_set_time_zone(db, NULL, zone) : db_set_time_zone(db, name, 0);
        } else status = db_zone_text(name, n, &zone) ? db_set_time_zone(db, NULL, zone) : db_set_time_zone(db, name, 0);
        if (status != DB_OK) return status;
        report = db_setting_report(db, "timezone", 8, text);
        return setting_result(s, report ? report : "UTC", out);
    }
    if (which < 0 && memchr(args[0].u.basic.text.data, '.', args[0].u.basic.text.size)) {
        /* set_config('app.user', value, is_local): a custom setting, as
         * SET [LOCAL] keeps it (session.c). */
        status = db_custom_set(db, args[0].u.basic.text.data, args[0].u.basic.text.size,
                               args[1].type == DB_NULL ? NULL : args[1].u.basic.text.data,
                               args[1].type == DB_NULL ? 0 : args[1].u.basic.text.size,
                               args[2].type == DB_BOOLEAN && args[2].u.basic.integer);
        if (status != DB_OK) return status;
        if (args[1].type == DB_NULL) return setting_result(s, "", out);
        *out = args[1];
        return DB_OK;
    }
    if (which < 0) {
        *out = args[1];
        return DB_OK;
    }
    if (!db_setting_parse(which, args[1].u.basic.text.data, args[1].u.basic.text.size, &value))
        return db_fail(db, DB_RANGE, 0, "invalid value for parameter");
    status = db_setting_assign(db, which, value, args[2].type == DB_BOOLEAN && args[2].u.basic.integer);
    if (status != DB_OK) return status;
    db_setting_text(db, which, text, sizeof(text));
    return setting_result(s, text, out);
}

long db_log_min_duration(db_t *db)
{
    return db ? db->settings[DB_SETTING_LOG_MIN_DURATION] : -1;
}

/* SET TIME ZONE: a zone's name (zones.c), or a displacement in minutes. */
db_status_t db_set_time_zone(db_t *db, const char *name, int minutes)
{
    const db_zone_t *z;
    if (!name) {
        db->session_named = NULL;
        db->session_zone = minutes;
        return DB_OK;
    }
    /* PostgreSQL's reading (at_time_zone) takes POSIX TZ strings with
     * short or empty abbreviations ('-05:30'); UTC and GMT are UTC where
     * no file names them. */
    z = db->settings[DB_SETTING_AT_TIME_ZONE] ? db_zone_find_lenient(db, name, strlen(name)) :
        db_zone_find(db, name, strlen(name));
    if (!z && strlen(name) == 3 && (same_name(name, "utc", 3) || same_name(name, "gmt", 3))) {
        db->session_named = NULL;
        db->session_zone = 0;
        return DB_OK;
    }
    if (!z) {
        char message[200];
        sprintf(message, "invalid value for parameter \"TimeZone\": \"%.100s\"", name);
        return db_fail_state(db, "22023", DB_RANGE, 0, message);
    }
    db->session_named = z;
    db->session_zone = 0;
    return DB_OK;
}

/* The session's displacement as SHOW TIME ZONE gives it: +05:30, or as
 * PostgreSQL names its fixed zones (at_time_zone), POSIX's <+05:30>-05:30. */
static const char *fixed_zone_text(const db_t *db, char *buffer)
{
    int minutes;
    char sign;
    minutes = db->session_zone < 0 ? -db->session_zone : db->session_zone;
    sign = db->session_zone < 0 ? '-' : '+';
    if (!db->settings[DB_SETTING_AT_TIME_ZONE]) {
        sprintf(buffer, "%c%02d:%02d", sign, minutes / 60 % 100, minutes % 60);
        return buffer;
    }
    if (minutes % 60)
        sprintf(buffer, "<%c%02d:%02d>%c%02d:%02d", sign, minutes / 60 % 100, minutes % 60, sign == '-' ? '+' : '-',
                minutes / 60 % 100, minutes % 60);
    else sprintf(buffer, "<%c%02d>%c%02d", sign, minutes / 60 % 100, sign == '-' ? '+' : '-', minutes / 60 % 100);
    return buffer;
}

const char *db_current_time_zone(db_t *db)
{
    if (db->session_named) return db_zone_name(db->session_named);
    if (!db->session_zone) return "UTC";
    return fixed_zone_text(db, db->zone_text);
}

int db_log_statement(db_t *db)
{
    return db ? (int)db->settings[DB_SETTING_LOG_STATEMENT] : 0;
}
