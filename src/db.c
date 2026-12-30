#define _POSIX_C_SOURCE 200809L
#include "internal.h"
#include "graph_match.h"
#include "snapshot.h"
#include <dsa/algorithms/sort.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <time.h>

static const char *const profile_names[] = {
    "plan", "actual_rows", "batches", "fetch_us", "page_reads", "decoded_rows", "range_count_rows",
    "join_candidates", "join_matches", "filtered_prefixes", "join_stream_scans",
    "setup_us", "total_us", "subquery_access", "subquery_candidates",
    "candidate_sources", "range_candidates", "text_candidates", "point_candidates", "candidate_rows",
    "distance_calls", "budget_source", "budget_rows"
};
#define PROFILE_COLUMNS (sizeof(profile_names)/sizeof(profile_names[0]))
/* The plan, subquery_access, candidate_sources and budget_source are text. */
#define PROFILE_TEXT(i) ((i) == 0 || (i) == 13 || (i) == 15 || (i) == 21)

typedef struct db_profile {
    db_batch_t batch;
    db_vector_t vectors[PROFILE_COLUMNS];
    db_text_t texts[PROFILE_COLUMNS];
    char numbers[PROFILE_COLUMNS][32];
    double setup_us;
    const char *access;
    const char *actual;
    size_t candidates;
    unsigned char valid;
} db_profile_t;

db_status_t db_prepare_profile(db_stmt_t *s)
{
    s->profile = (db_profile_t *)db_arena_alloc(s, sizeof(*s->profile));
    return s->profile ? DB_OK : db_alloc_error(s->db);
}

void db_profile_column_mirror(db_stmt_t *s)
{
    s->profile->actual = " | USED COLUMN MIRROR";
}


const char *db_status_name(db_status_t status)
{
    switch (status) {
    case DB_OK: return "OK";
    case DB_ROW: return "ROW";
    case DB_DONE: return "DONE";
    case DB_NOMEM: return "NOMEM";
    case DB_LIMIT: return "LIMIT";
    case DB_SYNTAX: return "SYNTAX";
    case DB_TYPE: return "TYPE";
    case DB_RANGE: return "RANGE";
    case DB_NOT_FOUND: return "NOT_FOUND";
    case DB_CONSTRAINT: return "CONSTRAINT";
    case DB_BUSY: return "BUSY";
    case DB_STATE: return "STATE";
    case DB_CANCELLED: return "CANCELLED";
    case DB_IO: return "IO";
    case DB_IO_UNCERTAIN: return "IO_UNCERTAIN";
    case DB_CORRUPT: return "CORRUPT";
    case DB_FORMAT: return "FORMAT";
    case DB_DENIED: return "DENIED";
    case DB_UNSUPPORTED: return "UNSUPPORTED";
    default: return "ERROR";
    }
}

db_status_t (db_open)(const db_config_t *config, db_t **out)
{
    return db_open_sized(config, DB_CONFIG_SIZE_1_0, out);
}

db_status_t db_open_sized(const db_config_t *config, size_t size, db_t **out)
{
    db_config_t defaults;
    db_config_t chosen;
    db_config_t full;
    db_t *db;
    ds_rh_map_config_t map;
    db_status_t status;
    if (out == NULL) return DB_ERROR;
    *out = NULL;
    db_config_init(&defaults);
    config = db_config_complete(config, size, &full);
    chosen = config != NULL ? *config : defaults;
    if (chosen.paged_secondary < -1 || chosen.paged_secondary > 2) return DB_RANGE;
    if ((chosen.allocate == NULL) != (chosen.release == NULL)) return DB_ERROR;
    if (chosen.allocate == NULL) {
        chosen.allocate = defaults.allocate; chosen.release = defaults.release;
    }
    if (chosen.memory_limit < sizeof(*db) || chosen.max_sql_bytes == 0 ||
        chosen.max_sql_bytes > 1048576UL || chosen.max_expression_nodes == 0 ||
        chosen.max_expression_nodes > 65536UL || chosen.max_expression_depth == 0 ||
        chosen.max_expression_depth > 128 || chosen.batch_rows == 0 ||
        chosen.batch_rows > 4096) return DB_LIMIT;
    db = (db_t *)chosen.allocate(sizeof(*db), chosen.allocator_user);
    if (db == NULL) return DB_NOMEM;
    memset(db, 0, sizeof(*db));
    db->config.memory_limit = chosen.memory_limit;
    db->config.max_sql_bytes = chosen.max_sql_bytes;
    db->config.max_expression_nodes = chosen.max_expression_nodes;
    db->config.max_expression_depth = chosen.max_expression_depth;
    db->config.batch_rows = chosen.batch_rows;
    db->config.allocate = chosen.allocate;
    db->config.release = chosen.release;
    db->config.allocator_user = chosen.allocator_user;
    db->config.buffer_pool_size = chosen.buffer_pool_size;
    db->config.paged_secondary = chosen.paged_secondary;
    db->sort_memory = chosen.memory_limit / 8;
    if (db->sort_memory > 67108864UL) db->sort_memory = 67108864UL;
    db->used = db->peak = sizeof(*db);
    db->open_time = db->stat_reset_time = db->stat_shared_reset_time = db_wall_seconds();
    db_settings_init(db);
    if (chosen.paged_secondary >= 0)
        db->settings[DB_SETTING_PAGED_SECONDARY] = chosen.paged_secondary;
    db_memory_init(db);
    db_cache_init(db);
    db->buffer_pool_size = chosen.buffer_pool_size;
    /* DSADB_EVICT_TORTURE (evict.c): every database pools, every row it
     * may leaves at every safe point. */
    /* Not where the allocator itself is under test: the rows that come
     * and go would change what it counts. */
    if (!db->buffer_pool_size && db_cache_torture() && !db_config_own_allocator(config) &&
        chosen.memory_limit >= 4UL * 1024UL * 1024UL)
        db->buffer_pool_size = 16 * 8192;
    if (db->buffer_pool_size > chosen.memory_limit / 2) db->buffer_pool_size = chosen.memory_limit / 2;
    ds_vec_init(&db->journal, sizeof(db_change_t), &db->context);
    ds_vec_init(&db->marks, sizeof(row_mark_t), &db->context);
    ds_vec_init(&db->constraint_modes, sizeof(db_constraint_mode_t), &db->context);
    ds_vec_init(&db->prepared, sizeof(db_prepared_t), &db->context);
    ds_vec_init(&db->mdx_objects, sizeof(db_mdx_object_t), &db->context);
    ds_vec_init(&db->cursors, sizeof(db_cursor_t *), &db->context);
    ds_vec_init(&db->savepoints, sizeof(db_savepoint_t), &db->context);
    ds_vec_init(&db->pending_keys, sizeof(char *), &db->context);
    db_clear_error(db);
    ds_rh_map_config_init(&map);
    map.key_size = sizeof(char *); map.value_size = sizeof(db_table_t *);
    map.hash = ds_rh_map_hash_cstr; map.equal = ds_rh_map_equal_cstr;
    map.context = &db->context;
    if (ds_rh_map_init(&db->catalog, &map, 16) != DS_OK) {
        status = db->allocation_error;
        chosen.release(db, chosen.allocator_user);
        return status;
    }
    *out = db;
    return DB_OK;
}

db_row_slot_t *(db_slot)(db_table_t *table, size_t position)
{
    return (db_row_slot_t *)ds_vec_at(&table->rows, position);
}

void db_row_destroy(db_t *db, db_value_t *row, size_t width)
{
    size_t i;
    if (row == NULL) return;
    for (i = 0; i < width; i++) db_value_release(db, &row[i]);
    db_free(db, row);
}

/* A row of width cells for t, zeroed: carved from t's blocks when its
 * rows live there, which saves an allocation and a release per row. */
static db_value_t *new_row(db_t *db, db_table_t *t, size_t width)
{
    size_t bytes, size;
    db_value_t *row, *block;
    if (!t->rows_in_blocks) return (db_value_t *)db_calloc(db, width, sizeof(db_value_t));
    if (width > DB_NONE / sizeof(db_value_t) - 2) {
        db->allocation_error = DB_LIMIT;
        return NULL;
    }
    bytes = (width ? width : 1) * sizeof(db_value_t);
    if (bytes > t->row_room) {
        /* The first cell of a block links the blocks. */
        size = t->row_block_bytes ? t->row_block_bytes * 2 : 16384;
        if (size > 1048576) size = 1048576;
        if (size < bytes + sizeof(db_value_t)) size = bytes + sizeof(db_value_t);
        block = (db_value_t *)db_alloc(db, size);
        if (!block) return NULL;
        *(void **)block = t->row_blocks;
        t->row_blocks = block;
        t->row_cursor = (char *)(block + 1);
        t->row_room = size - sizeof(db_value_t);
        t->row_block_bytes = size;
    }
    row = (db_value_t *)t->row_cursor;
    t->row_cursor += bytes;
    t->row_room -= bytes;
    memset(row, 0, bytes);
    return row;
}

/* Every row of t with its cells: one by one, or the blocks at once. */
static void destroy_rows(db_t *db, db_table_t *t)
{
    size_t i, j, width;
    db_value_t *row;
    width = ds_vec_size(&t->columns);
    /* Evicted rows first: their records, and their kept strings (evict.c). */
    db_cache_drop_table(db, t);
    for (i = 0; i < ds_vec_size(&t->rows); i++) {
        row = db_slot(t, i)->stored;
        if (!t->rows_in_blocks) db_row_destroy(db, row, width);
        else if (row) for (j = 0; j < width; j++) db_value_release(db, &row[j]);
    }
    while (t->row_blocks) {
        void *next;
        next = *(void **)t->row_blocks;
        db_free(db, t->row_blocks);
        t->row_blocks = next;
    }
    t->row_cursor = NULL;
    t->row_room = t->row_block_bytes = 0;
}

/* A session's temporary namespace, pg_temp_<temp_id>: its tables (and
 * their sequences and triggers, named there too) leave the catalog; each
 * goes once no statement holds it. */
void db_drop_temporary(db_t *db, unsigned long temp_id)
{
    char prefix[48];
    size_t n, cursor, count, i;
    const void *key;
    void *value;
    db_table_t *found[64];
    if (!temp_id) return;
    sprintf(prefix, "pg_temp_%lu.", temp_id);
    n = strlen(prefix);
    do {
        count = 0;
        cursor = 0;
        while (count < 64 && ds_rh_map_next(&db->catalog, &cursor, &key, &value))
            if (!strncmp(*(const char *const *)key, prefix, n)) found[count++] = *(db_table_t **)value;
        for (i = 0; i < count; i++) {
            db_table_t *t;
            t = found[i];
            ds_rh_map_remove(&db->catalog, &t->name, NULL);
            (void)db_auth_rename(db, t->name, NULL, NULL);
            db_clear_error(db);
            t->detached = 1;
            if (!t->plan_refs) db_table_destroy(db, t);
        }
    } while (count == 64);
}

void db_table_destroy(db_t *db, db_table_t *table)
{
    size_t i;
    db_column_t *column;
    if (table == NULL) return;
    db_stats_free(db, table);
    db_mirror_free(db, table);
    destroy_rows(db, table);
    for (i = 0; i < ds_vec_size(&table->columns); i++) {
        column = (db_column_t *)ds_vec_at(&table->columns, i);
        db_free(db, column->name);
        db_free(db, column->domain);
        if (db_text_default(column)) db_free(db, column->sequence);
        if (!column->domain_default) db_value_release(db, &column->default_value);
    }
    db_disk_drop(db, table);
    db_key_order_drop(db, table);
    db_destroy_checks(db, &table->checks);
    db_unique_destroy(db, table);
    db_free(db, table->view_text);
    db_free(db, table->enum_labels);
    if (table->shape) db_table_destroy(db, table->shape);
    db_sequence_range_drop(db, table);
    db_free(db, table->sequence);
    db_free(db, table->identity);
    for (i = 0; i < ds_vec_size(&table->generated); i++)
        db_free(db, ((db_generated_t *)ds_vec_at(&table->generated, i))->text);
    ds_vec_destroy(&table->generated);
    db_foreign_keys_destroy(db, table);
    db_indexes_destroy(db, table);
    db_keymap_destroy(&table->index);
    ds_vec_destroy(&table->rows);
    ds_vec_destroy(&table->columns);
    db_free(db, table->period_name);
    db_free(db, table->primary_name);
    db_free(db, table->name);
    db_free(db, table);
}

db_status_t db_close(db_t *db)
{
    size_t cursor;
    const void *key;
    void *value;
    db_kept_config_t config;
    int unsynced;
    if (db == NULL) return DB_ERROR;
    db_ivm_free(db);
    db_session_triggers_free(db);
    if (db->statements != 0) return db_fail(db, DB_BUSY, 0, "finalize statements before closing");
    if (db->vector_indexes) return db_fail(db, DB_BUSY, 0, "free vector projections before closing");
    /* A background compaction finishes first: its copy of the commits
     * reads them with the tables' columns (background.c); a flush in the
     * background too (snapshot.c). */
    db_background_close(db);
    db_paged_flush_finish(db);
    if (db->writer) db_paged_undo(db, 0);
    db_undo_to(db, 0);
    db_prepared_release(db);
    db_snapshot_close(db);
    db_sessions_close(db);
    db_free(db, db->settings_saved);
    db->settings_saved = NULL;
    db->settings_changed = 0;
    /* After the sessions: a parked serializable transaction's goes with
     * its session first. */
    db_ssi_close(db);
    db_advisory_close(db);
    db_notify_close(db);
    if (db->signals_ready) ds_vec_destroy(&db->signals);
    db->signals_ready = 0;
    db->session_named = NULL;
    db_zones_close(db);
    /* A clean close logs exact sequence states, so reopening does not skip
     * the unused part of a reservation. Failure only leaves that gap. */
    if (db->live && !db->uncertain && !db->read_store) {
        db_sequence_t exact, *seq;
        db_table_t *t;
        cursor = 0;
        while (ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
            t = *(db_table_t **)value;
            seq = t->sequence ? t->sequence : t->identity;
            if (!seq || !seq->has_reserved || !db_compare_values(&seq->reserved, &seq->current)) continue;
            exact = *seq;
            exact.has_reserved = 0;
            if (db_live_sequence(db, t, &exact) != DB_OK) break;
        }
        db_clear_error(db);
    }
    db_destroy_cursors(db);
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &value))
        db_table_destroy(db, *(db_table_t **)value);
    ds_rh_map_destroy(&db->catalog);
    /* After the tables: their evicted rows' strings came back first. */
    db_cache_close(db);
    db_free(db, db->heap_directory);
    ds_vec_destroy(&db->journal);
    ds_vec_destroy(&db->marks);
    ds_vec_destroy(&db->constraint_modes);
    while (ds_vec_size(&db->prepared)) {
        db_prepared_t entry;
        ds_vec_pop(&db->prepared, &entry);
        db_free(db, entry.name);
        db_free(db, entry.text);
    }
    ds_vec_destroy(&db->prepared);
    db_mdx_objects_free(db, &db->mdx_objects);
    while (ds_vec_size(&db->pending_keys)) {
        char *text;
        ds_vec_pop(&db->pending_keys, &text);
        db_free(db, text);
    }
    ds_vec_destroy(&db->pending_keys);
    db_free(db, db->session_schema);
    for (cursor = 0; cursor < 4; cursor++) db_free(db, db->cql_info[cursor]);
    db_free(db, db->session_user);
    db_free(db, db->login_user);
    db_query_stats_free(db);
    db_advice_free(db);
    db_free(db, db->session_role);
    db_auth_destroy(db);
    ds_vec_destroy(&db->savepoints);
    db_regex_cache_clear(db);
    db_jsonpath_cache_clear(db);
    db_reader_close(db);
    unsynced = db_live_close(db);
    db_stream_close(db);
    db_free(db, db->delta_tail);
    db_free(db, db->temp_directory);
    db_flush_block_cache(db);
    config = db->config;
    config.release(db, config.allocator_user);
    /* Commits synchronous_commit off left unsynced may not be durable. */
    return unsynced ? DB_IO_UNCERTAIN : DB_OK;
}

const db_error_t *db_last_error(const db_t *db) { return db != NULL ? &db->error : NULL; }
void db_memory_stats(const db_t *db, db_memory_stats_t *out)
{
    if (db == NULL || out == NULL) return;
    out->used = db->used; out->peak = db->peak; out->limit = db->config.memory_limit;
}

void db_set_sort_memory(db_t *db, size_t bytes)
{
    if (db) db->sort_memory = bytes;
}

db_status_t db_set_temp_directory(db_t *db, const char *path)
{
    char *copy;
    if (!db) return DB_ERROR;
    db_clear_error(db);
    if (path && !*path) return db_fail(db, DB_ERROR, 0, "empty temporary directory path");
    copy = path ? db_copy(db, path, strlen(path)) : NULL;
    if (path && !copy) return db_alloc_error(db);
    db_free(db, db->temp_directory);
    db->temp_directory = copy;
    return DB_OK;
}

void db_search_stats(const db_stmt_t *stmt, db_search_stats_t *out)
{
    if (!out) return;
    if (!stmt) memset(out, 0, sizeof(*out));
    /* A NULL session_user is the implicit owner. Keep routine owner
     * point lookups off the catalog, even when collecting counters. */
    else if (stmt->db->session_user && !db_is_owner_user(db_current_user(stmt->db)) &&
             db_rls_present(stmt->db)) {
        memset(out, 0, sizeof(*out));
        out->redacted = 1;
    } else *out = stmt->search_stats;
}

void db_sort_stats(const db_stmt_t *stmt, db_sort_stats_t *out)
{
    if (!out) return;
    if (stmt) *out = stmt->sort_stats;
    else memset(out, 0, sizeof(*out));
}

void db_group_sort_stats(const db_stmt_t *stmt, db_sort_stats_t *out)
{
    if (!out) return;
    if (stmt) *out = stmt->group_sort_stats;
    else memset(out, 0, sizeof(*out));
}

void db_distinct_sort_stats(const db_stmt_t *stmt, db_sort_stats_t *out)
{
    if (!out) return;
    if (stmt) *out = stmt->distinct_sort_stats;
    else memset(out, 0, sizeof(*out));
}

db_status_t db_statement_new(db_t *db, db_stmt_t **out)
{
    db_stmt_t *stmt;
    stmt = (db_stmt_t *)db_calloc(db, 1, sizeof(*stmt));
    if (stmt == NULL) return db_alloc_error(db);
    stmt->db = db; stmt->limit = DB_NONE; stmt->point_row = DB_NONE;
    stmt->batch_capacity = db->config.batch_rows;
    stmt->sort_memory = db->sort_memory;
    db->statements++;
    ds_vec_init(&stmt->columns, sizeof(db_column_t), &db->context);
    ds_vec_init(&stmt->projections, sizeof(db_projection_t), &db->context);
    ds_vec_init(&stmt->targets, sizeof(db_target_t), &db->context);
    ds_vec_init(&stmt->write_exprs, sizeof(db_expr_t *), &db->context);
    stmt->case_operand = DB_NONE;
    ds_vec_init(&stmt->programs, sizeof(db_program_t *), &db->context);
    ds_vec_init(&stmt->visible, sizeof(db_visible_column_t), &db->context);
    ds_vec_init(&stmt->joins, sizeof(db_join_t), &db->context);
    ds_vec_init(&stmt->groups, sizeof(db_group_key_t), &db->context);
    ds_vec_init(&stmt->order, sizeof(db_order_t), &db->context);
    ds_vec_init(&stmt->aggregates, sizeof(db_aggregate_t), &db->context);
    ds_vec_init(&stmt->parameters, sizeof(db_parameter_t), &db->context);
    ds_vec_init(&stmt->window_inputs, sizeof(db_window_input_t), &db->context);
    ds_vec_init(&stmt->windows, sizeof(db_window_t *), &db->context);
    ds_vec_init(&stmt->window_sorts, sizeof(db_window_sort_t *), &db->context);
    ds_vec_init(&stmt->check_defs, sizeof(db_check_def_t), &db->context);
    ds_vec_init(&stmt->unique_defs, sizeof(db_unique_def_t), &db->context);
    ds_vec_init(&stmt->merge_clauses, sizeof(db_merge_clause_t), &db->context);
    ds_vec_init(&stmt->sequences, sizeof(db_table_t *), &db->context);
    ds_vec_init(&stmt->definitions, sizeof(db_table_t *), &db->context);
    ds_vec_init(&stmt->generated_defs, sizeof(db_generated_def_t), &db->context);
    ds_vec_init(&stmt->foreign_key_defs, sizeof(db_foreign_key_def_t), &db->context);
    ds_vec_init(&stmt->generated, sizeof(db_generated_program_t), &db->context);
    ds_vec_init(&stmt->checks, sizeof(db_check_program_t), &db->context);
    ds_vec_init(&stmt->domain_checks, sizeof(db_domain_rules_t), &db->context);
    ds_vec_init(&stmt->domain_rules, sizeof(db_stmt_t *), &db->context);
    ds_vec_init(&stmt->returned, sizeof(db_value_t *), &db->context);
    ds_vec_init(&stmt->final_ids, sizeof(unsigned long), &db->context);
    ds_vec_init(&stmt->outer_refs, sizeof(db_outer_ref_t), &db->context);
    if (db->temp_directory) {
        stmt->temp_directory = db_arena_copy(stmt, db->temp_directory, strlen(db->temp_directory));
        if (!stmt->temp_directory) { db_finalize(stmt); return db_alloc_error(db); }
    }
    *out = stmt;
    return DB_OK;
}

static db_status_t bind_value(db_stmt_t *stmt, size_t index, const db_value_t *value);

/* ---- Cursors -------------------------------------------------------- */

static db_prepared_t *find_prepared(db_t *db, const char *name, size_t *at);

/* 0 when text starts with word, ignoring ASCII case. */
static int prefix_differs(const char *text, const char *word, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++) {
        int a, b;
        a = (unsigned char)text[i];
        b = (unsigned char)word[i];
        if (a >= 'A' && a <= 'Z') a += 'a' - 'A';
        if (a != b) return 1;
    }
    return 0;
}

static db_cursor_t *find_cursor(db_t *db, const char *name, size_t *at)
{
    db_cursor_t *c;
    size_t i;
    for (i = 0; i < ds_vec_size(&db->cursors); i++) {
        c = *(db_cursor_t **)ds_vec_at(&db->cursors, i);
        if (!strcmp(c->name, name)) {
            if (at) *at = i;
            return c;
        }
    }
    return NULL;
}

static db_status_t run_sql(db_t *db, const char *sql)
{
    db_stmt_t *s;
    db_status_t status;
    status = db_prepare(db, sql, &s);
    if (status != DB_OK) return status;
    status = db_execute(s);
    db_finalize(s);
    return status;
}

/* Append a delimited identifier. */
static char *quoted(char *out, const char *name)
{
    *out++ = '"';
    for (; *name; name++) {
        if (*name == '"') *out++ = '"';
        *out++ = *name;
    }
    *out++ = '"';
    *out = '\0';
    return out;
}

/* Drop the hidden table of a cursor closed by COMMIT or ROLLBACK. */
static void drop_stale(db_t *db, db_cursor_t *c)
{
    char sql[256];
    db_error_t saved;
    if (!c->stale || !c->table) return;
    c->stale = 0;
    if (strlen(c->table) > 100) return;
    saved = db->error;
    strcpy(sql, "DROP TABLE IF EXISTS MODULE.");
    quoted(sql + strlen(sql), c->table);
    if (!db->transaction) run_sql(db, sql);
    db->error = saved;
}

static void free_cursor(db_t *db, db_cursor_t *c)
{
    size_t i;
    for (i = 0; i < c->width; i++) db_free(db, c->columns[i]);
    db_free(db, c->columns);
    db_free(db, c->name);
    db_free(db, c->query);
    db_free(db, c->table);
    db_free(db, c->base);
    db_free(db, c);
}

void db_destroy_cursors(db_t *db)
{
    while (ds_vec_size(&db->cursors)) {
        db_cursor_t *c;
        ds_vec_pop(&db->cursors, &c);
        free_cursor(db, c);
    }
    ds_vec_destroy(&db->cursors);
}

/* COMMIT closes cursors without HOLD; ROLLBACK closes every cursor. Their
 * tables are dropped by the next cursor statement outside a transaction. */
void db_close_cursors(db_t *db, int commit)
{
    db_cursor_t *c;
    size_t i;
    for (i = 0; i < ds_vec_size(&db->cursors); i++) {
        c = *(db_cursor_t **)ds_vec_at(&db->cursors, i);
        if (!c->open || (commit && c->hold)) continue;
        c->open = 0;
        c->stale = 1;
    }
}

/* Where a FETCH or MOVE leaves the cursor and which rows it reads,
 * first to last (0 for none) in reading order. */
static db_status_t fetch_range(db_t *db, db_cursor_t *c, int kind, long count, size_t *first, size_t *last)
{
    long n, at, target, step;
    n = (long)c->count;
    at = (long)c->position;
    *first = *last = 0;
    if (!c->scroll && kind != FETCH_NEXT && kind != FETCH_FORWARD)
        return db_fail(db, DB_STATE, 0, "cursor is not scrollable: declare it SCROLL");
    if (kind == FETCH_FORWARD || kind == FETCH_BACKWARD) {
        step = kind == FETCH_FORWARD ? 1 : -1;
        if (count == 0) {
            if (at >= 1 && at <= n) *first = *last = (size_t)at;
            return DB_OK;
        }
        if (count < 0) count = n + 1;
        target = at + step;
        if (target < 1 || target > n) {
            c->position = step > 0 ? (size_t)(n + 1) : 0;
            return DB_OK;
        }
        *first = (size_t)target;
        if (step > 0) {
            *last = (size_t)(at + count > n ? n : at + count);
            c->position = at + count > n ? (size_t)(n + 1) : *last;
        } else {
            *last = (size_t)(at - count < 1 ? 1 : at - count);
            c->position = at - count < 1 ? 0 : *last;
        }
        return DB_OK;
    }
    target = kind == FETCH_NEXT ? at + 1 : kind == FETCH_PRIOR ? at - 1 : kind == FETCH_FIRST ? 1 :
             kind == FETCH_LAST ? n : kind == FETCH_RELATIVE ? at + count :
             count >= 0 ? count : n + 1 + count;
    if (target < 1) c->position = 0;
    else if (target > n) c->position = (size_t)(n + 1);
    else {
        c->position = (size_t)target;
        *first = *last = (size_t)target;
    }
    return DB_OK;
}

/* FETCH ... FROM cursor: the query that reads rows first to last of the
 * cursor's table, bound when it is executed. */
static db_status_t prepare_fetch(db_t *db, db_stmt_t *scratch, db_stmt_t **out)
{
    db_cursor_t *c;
    char *sql, *at;
    size_t i, size;
    db_status_t status;
    c = find_cursor(db, scratch->cursor_name, NULL);
    if (!c) return db_fail(db, DB_NOT_FOUND, 0, "unknown cursor");
    if (!c->open) return db_fail(db, DB_STATE, 0, "cursor is not open");
    if (!c->scroll && scratch->fetch_kind != FETCH_NEXT && scratch->fetch_kind != FETCH_FORWARD)
        return db_fail(db, DB_STATE, 0, "cursor is not scrollable: declare it SCROLL");
    size = 160 + 2 * strlen(c->table);
    for (i = 0; i < c->width; i++) size += 2 * strlen(c->columns[i]) + 40;
    sql = (char *)db_alloc(db, size);
    if (!sql) return db_alloc_error(db);
    at = sql;
    strcpy(at, "SELECT ");
    at += strlen(at);
    for (i = 0; i < c->width; i++) {
        char number[40];
        sprintf(number, "%s\"%lu\" AS ", i ? ", " : "", (unsigned long)(i + 1));
        strcpy(at, number);
        at = quoted(at + strlen(at), c->columns[i]);
    }
    strcpy(at, " FROM MODULE.");
    at = quoted(at + strlen(at), c->table);
    strcpy(at, scratch->fetch_kind == FETCH_BACKWARD ?
           " WHERE ROW_ID() BETWEEN ? AND ? ORDER BY ROW_ID() DESC" :
           " WHERE ROW_ID() BETWEEN ? AND ? ORDER BY ROW_ID()");
    status = db_prepare(db, sql, out);
    db_free(db, sql);
    if (status != DB_OK) return status;
    (*out)->cursor_name = db_arena_copy(*out, c->name, strlen(c->name));
    (*out)->fetch_kind = scratch->fetch_kind;
    (*out)->fetch_count = scratch->fetch_count;
    (*out)->cursor_fetch = 1;
    if (!(*out)->cursor_name) { db_finalize(*out); *out = NULL; return db_alloc_error(db); }
    return DB_OK;
}

static db_status_t bind_hidden(db_stmt_t *stmt, size_t index, long value)
{
    db_value_t v;
    db_status_t status;
    int fetch;
    size_t current;
    v = db_row_id_value((unsigned long)value);
    fetch = stmt->cursor_fetch;
    current = stmt->current_of;
    stmt->cursor_fetch = 0;
    stmt->current_of = 0;
    status = bind_value(stmt, index, &v);
    stmt->cursor_fetch = fetch;
    stmt->current_of = current;
    return status;
}

/* Before a FETCH runs, the rows it reads; before a statement WHERE CURRENT
 * OF a cursor runs, the base row's ROW_ID. */
static db_status_t bind_cursor(db_stmt_t *stmt)
{
    db_t *db;
    db_cursor_t *c;
    db_table_t **found;
    const db_value_t *row;
    const char *key;
    size_t first, last;
    db_status_t status;
    db = stmt->db;
    c = find_cursor(db, stmt->cursor_name, NULL);
    if (!c) return db_fail(db, DB_NOT_FOUND, 0, "unknown cursor");
    if (!c->open) return db_fail(db, DB_STATE, 0, "cursor is not open");
    if (stmt->cursor_fetch) {
        status = fetch_range(db, c, stmt->fetch_kind, stmt->fetch_count, &first, &last);
        if (status != DB_OK) return status;
        if (stmt->fetch_kind == FETCH_BACKWARD) { size_t t; t = first; first = last; last = t; }
        status = bind_hidden(stmt, 1, first ? (long)first : 1);
        if (status == DB_OK) status = bind_hidden(stmt, 2, first ? (long)last : 0);
        return status;
    }
    if (stmt->current_of != ds_vec_size(&stmt->parameters))
        return db_fail(db, DB_SYNTAX, 0, "parameters cannot follow WHERE CURRENT OF");
    if (!c->updatable) return db_fail(db, DB_STATE, 0, "cursor is not updatable");
    if (!stmt->table_name || strcmp(stmt->table_name, c->base))
        return db_fail(db, DB_STATE, 0, "the cursor does not read that table");
    if (c->position < 1 || c->position > c->count) return db_fail(db, DB_STATE, 0, "cursor is not on a row");
    key = c->table;
    found = (db_table_t **)ds_rh_map_get(&db->catalog, &key);
    if (!found || c->position > ds_vec_size(&(*found)->rows)) return db_fail(db, DB_STATE, 0, "cursor is not open");
    row = db_row_get(db, *found, db_slot(*found, c->position - 1));
    if (!row || row[0].type == DB_NULL) return db_fail(db, DB_STATE, 0, "the cursor's row is gone");
    {
        db_value_t id;
        size_t current;
        id = row[0];
        current = stmt->current_of;
        stmt->current_of = 0;
        status = bind_value(stmt, current, &id);
        stmt->current_of = current;
    }
    return status;
}

/* DECLARE, OPEN, CLOSE and MOVE. */
db_status_t db_cursor_statement(db_stmt_t *stmt)
{
    db_t *db;
    db_cursor_t *c;
    db_stmt_t *query;
    char *sql, *at, *rewritten;
    size_t i, width, length, place;
    db_status_t status;
    db = stmt->db;
    for (i = 0; i < ds_vec_size(&db->cursors); i++) drop_stale(db, *(db_cursor_t **)ds_vec_at(&db->cursors, i));
    if (stmt->kind == ST_CLOSE_CURSOR && !stmt->cursor_name) {
        for (i = 0; i < ds_vec_size(&db->cursors); i++) {
            c = *(db_cursor_t **)ds_vec_at(&db->cursors, i);
            if (c->open) { c->open = 0; c->stale = 1; drop_stale(db, c); }
        }
        return DB_OK;
    }
    c = find_cursor(db, stmt->cursor_name, &place);
    if (stmt->kind == ST_DECLARE_CURSOR) {
        const char *text;
        db_prepared_t *named;
        if (c) return db_fail(db, DB_CONSTRAINT, 0, "duplicate cursor name");
        /* DECLARE c CURSOR FOR statement: a dynamic cursor over a PREPAREd query. */
        text = stmt->cursor_query;
        named = strcspn(text, " \t\n\r(") == strlen(text) ? find_prepared(db, text, NULL) : NULL;
        if (named) text = named->text;
        status = db_prepare(db, text, &query);
        if (status != DB_OK) return status;
        width = db_column_count(query);
        if (!width) { db_finalize(query); return db_fail(db, DB_TYPE, 0, "a cursor needs a query"); }
        c = (db_cursor_t *)db_calloc(db, 1, sizeof(*c));
        if (!c) { db_finalize(query); return db_alloc_error(db); }
        c->columns = (char **)db_calloc(db, width, sizeof(char *));
        c->name = db_copy(db, stmt->cursor_name, strlen(stmt->cursor_name));
        c->query = db_copy(db, text, strlen(text));
        length = strlen(stmt->cursor_name);
        c->table = (char *)db_alloc(db, length + 16);
        if (c->table) { strcpy(c->table, "dsadb cursor "); strcat(c->table, stmt->cursor_name); }
        status = c->columns && c->name && c->query && c->table ? DB_OK : db_alloc_error(db);
        for (i = 0; status == DB_OK && i < width; i++) {
            c->columns[i] = db_copy(db, db_column_name(query, i), strlen(db_column_name(query, i)));
            if (!c->columns[i]) status = db_alloc_error(db);
            else c->width++;
        }
        db_finalize(query);
        c->scroll = (stmt->cursor_flags & 1) != 0;
        c->hold = (stmt->cursor_flags & 2) != 0;
        c->for_update = (stmt->cursor_flags & 4) != 0;
        if (status == DB_OK && ds_vec_push(&db->cursors, &c) != DS_OK) status = db_alloc_error(db);
        if (status != DB_OK) free_cursor(db, c);
        return status;
    }
    if (!c) return db_fail(db, DB_NOT_FOUND, 0, "unknown cursor");
    if (stmt->kind == ST_CLOSE_CURSOR) {
        if (!c->open) return db_fail(db, DB_STATE, 0, "cursor is not open");
        c->open = 0;
        c->stale = 1;
        if (db->transaction) {
            /* Dropped now, inside the transaction, so ROLLBACK keeps nothing. */
            char drop[256];
            c->stale = 0;
            if (strlen(c->table) > 100) return DB_OK;
            strcpy(drop, "DROP TABLE IF EXISTS MODULE.");
            quoted(drop + strlen(drop), c->table);
            return run_sql(db, drop);
        }
        drop_stale(db, c);
        return DB_OK;
    }
    if (stmt->kind == ST_MOVE_CURSOR) {
        size_t first, last;
        if (!c->open) return db_fail(db, DB_STATE, 0, "cursor is not open");
        status = fetch_range(db, c, stmt->fetch_kind, stmt->fetch_count, &first, &last);
        stmt->changes = first ? (first > last ? first - last : last - first) + 1 : 0;
        return status;
    }
    /* OPEN: the query into the cursor's table, with the base ROW_ID first
     * when the query reads one table and keeps its rows. */
    if (c->open) return db_fail(db, DB_STATE, 0, "cursor is already open");
    length = strlen(c->query) + strlen(c->table) * 2 + c->width * 16 + 200;
    sql = (char *)db_alloc(db, length);
    rewritten = (char *)db_alloc(db, strlen(c->query) + 40);
    if (!sql || !rewritten) { db_free(db, sql); db_free(db, rewritten); return db_alloc_error(db); }
    db_free(db, c->base);
    c->base = NULL;
    c->updatable = 0;
    {
        /* SELECT [ALL] list ... becomes SELECT ROW_ID(), list ... */
        const char *q;
        q = c->query;
        while (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r') q++;
        if (!prefix_differs(q, "select", 6) && (q[6] == ' ' || q[6] == '\t' || q[6] == '\n')) {
            const char *rest;
            rest = q + 6;
            while (*rest == ' ' || *rest == '\t' || *rest == '\n' || *rest == '\r') rest++;
            if (prefix_differs(rest, "distinct", 8)) {
                strcpy(rewritten, "SELECT ROW_ID(), ");
                if (!prefix_differs(rest, "all", 3) && (rest[3] == ' ' || rest[3] == '\n')) rest += 3;
                strcat(rewritten, rest);
                status = db_prepare(db, rewritten, &query);
                if (status == DB_OK) {
                    if (query->table && !query->table->view_text && db_column_count(query) == c->width + 1 &&
                        ds_vec_size(&query->joins) == 0) {
                        c->base = db_copy(db, query->table->name, strlen(query->table->name));
                        c->updatable = c->base != NULL;
                    }
                    db_finalize(query);
                }
                db_clear_error(db);
            }
        }
    }
    if (c->for_update && !c->updatable) {
        db_free(db, sql);
        db_free(db, rewritten);
        return db_fail(db, DB_STATE, 0, "a FOR UPDATE cursor needs a query of one table's rows");
    }
    /* A table left by a cursor closed at COMMIT or ROLLBACK goes first. */
    strcpy(sql, "DROP TABLE IF EXISTS MODULE.");
    quoted(sql + strlen(sql), c->table);
    status = run_sql(db, sql);
    if (status != DB_OK) { db_free(db, sql); db_free(db, rewritten); return status; }
    at = sql;
    strcpy(at, "CREATE LOCAL TEMPORARY TABLE MODULE.");
    at = quoted(at + strlen(at), c->table);
    strcpy(at, " (");
    at += 2;
    for (i = 0; i < c->width + (size_t)c->updatable; i++) {
        char number[32];
        sprintf(number, "%s\"%lu\"", i ? ", " : "", (unsigned long)(i + 1 - (size_t)c->updatable));
        strcpy(at, number);
        at += strlen(at);
    }
    strcpy(at, ") ON COMMIT PRESERVE ROWS AS ");
    strcat(at, c->updatable ? rewritten : c->query);
    strcat(at, " WITH DATA");
    db_free(db, rewritten);
    status = run_sql(db, sql);
    db_free(db, sql);
    if (status != DB_OK) return status;
    {
        db_table_t **found;
        const char *key;
        key = c->table;
        found = (db_table_t **)ds_rh_map_get(&db->catalog, &key);
        c->count = found ? ds_vec_size(&(*found)->rows) - (*found)->holes : 0;
    }
    c->open = 1;
    c->stale = 0;
    c->position = 0;
    (void)place;
    return DB_OK;
}

static db_prepared_t *find_prepared(db_t *db, const char *name, size_t *at)
{
    db_prepared_t *entry;
    size_t i;
    for (i = 0; i < ds_vec_size(&db->prepared); i++) {
        entry = (db_prepared_t *)ds_vec_at(&db->prepared, i);
        if (!strcmp(entry->name, name)) {
            if (at) *at = i;
            return entry;
        }
    }
    return NULL;
}

/* PREPARE checks its statement by preparing it, then names it, replacing
 * any statement of that name; DEALLOCATE forgets one name or all. */
static int has_dollar_parameters(const char *t);

/* Text run to its end, its rows read and dropped. */
static db_status_t run_to_end(db_t *db, const char *sql)
{
    db_stmt_t *s;
    const db_batch_t *batch;
    db_status_t status;
    status = db_prepare(db, sql, &s);
    if (status != DB_OK) return status;
    status = db_execute(s);
    while (status == DB_OK && db_column_count(s)) {
        status = db_next(s, &batch);
        if (status == DB_ROW) status = DB_OK;
        else if (status == DB_DONE) break;
    }
    db_finalize(s);
    return status == DB_DONE ? DB_OK : status;
}

/* PostgreSQL's DISCARD: what the session set up goes. ALL, outside a
 * transaction block only, closes its cursors, resets its settings and its
 * authorization, forgets its PREPAREd statements and lets go of its
 * advisory locks, then does TEMP; TEMP drops its temporary tables. PLANS
 * and SEQUENCES have nothing to forget: statements here prepare again
 * when the catalog changes under them, and currval is the database's. A
 * server forgets the protocol's prepared statements too. */
db_status_t db_discard_statement(db_stmt_t *stmt)
{
    db_t *db;
    db_status_t status;
    int all;
    db = stmt->db;
    all = !strcmp(stmt->prepare_name, "all");
    if (all) {
        if (db->transaction)
            return db_fail_state(db, "25001", DB_STATE, 0, "DISCARD ALL cannot run inside a transaction block");
        if (db->dynamic_depth >= 8) return db_fail(db, DB_LIMIT, 0, "dynamic statements nested too deeply");
        db->dynamic_depth++;
        status = run_to_end(db, "CLOSE ALL");
        if (status == DB_OK) status = run_to_end(db, "RESET ALL");
        if (status == DB_OK) status = run_to_end(db, "SET SESSION AUTHORIZATION DEFAULT");
        if (status == DB_OK) status = run_to_end(db, "DEALLOCATE ALL");
        if (status == DB_OK) status = run_to_end(db, "SELECT pg_advisory_unlock_all()");
        db->dynamic_depth--;
        if (status != DB_OK) return status;
    }
    if (!all && strcmp(stmt->prepare_name, "temp")) return DB_OK;
    if (db->temp_id) {
        db_drop_temporary(db, db->temp_id);
        return DB_OK;
    }
    /* Without sessions, the temporary tables are the catalog's own: each
     * dropped by name. */
    for (;;) {
        char sql[600], *at;
        size_t cursor;
        const void *key;
        void *value;
        db_table_t *t;
        cursor = 0;
        t = NULL;
        while (ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
            t = *(db_table_t **)value;
            if (t->temporary && !t->detached && strlen(t->name) < 250) break;
            t = NULL;
        }
        if (!t) return DB_OK;
        at = sql + sprintf(sql, "DROP TABLE ");
        (void)quoted(at, t->name);
        db->dynamic_depth++;
        status = run_to_end(db, sql);
        db->dynamic_depth--;
        if (status != DB_OK) return status;
    }
}

db_status_t db_prepared_statement(db_stmt_t *stmt)
{
    db_t *db;
    db_prepared_t *entry, fresh;
    db_stmt_t *check;
    db_status_t status;
    size_t at;
    db = stmt->db;
    if (stmt->kind == ST_DEALLOCATE) {
        db->prepared_serial++;
        if (!stmt->prepare_name) {
            while (ds_vec_size(&db->prepared)) {
                ds_vec_pop(&db->prepared, &fresh);
                db_free(db, fresh.name);
                db_free(db, fresh.text);
            }
            return DB_OK;
        }
        entry = find_prepared(db, stmt->prepare_name, &at);
        if (!entry) return db_fail(db, DB_NOT_FOUND, 0, "unknown prepared statement");
        db_free(db, entry->name);
        db_free(db, entry->text);
        ds_vec_erase(&db->prepared, at, NULL);
        return DB_OK;
    }
    if (db->dynamic_depth >= 8) return db_fail(db, DB_LIMIT, 0, "dynamic statements nested too deeply");
    if (!has_dollar_parameters(stmt->prepare_text)) {
        /* PostgreSQL's $n are checked when EXECUTE gives their values. */
        db->dynamic_depth++;
        status = db_prepare(db, stmt->prepare_text, &check);
        db->dynamic_depth--;
        if (status != DB_OK) return status;
        db_finalize(check);
    }
    fresh.name = db_copy(db, stmt->prepare_name, strlen(stmt->prepare_name));
    fresh.text = db_copy(db, stmt->prepare_text, strlen(stmt->prepare_text));
    fresh.serial = ++db->prepared_serial;
    fresh.prepared_at = db_wall_seconds();
    entry = find_prepared(db, stmt->prepare_name, NULL);
    if (!fresh.name || !fresh.text || (!entry && ds_vec_push(&db->prepared, &fresh) != DS_OK)) {
        db_free(db, fresh.name);
        db_free(db, fresh.text);
        return db_alloc_error(db);
    }
    if (entry) {
        db_free(db, entry->name);
        db_free(db, entry->text);
        *entry = fresh;
    }
    return DB_OK;
}

/* The end of the quoted text, dollar-quoted text or comment at i, or i. */
static size_t skip_quoted(const char *t, size_t n, size_t i)
{
    size_t k;
    if (t[i] == '\'' || t[i] == '"') {
        char q;
        q = t[i];
        for (k = i + 1; k < n; k++)
            if (t[k] == q) {
                if (k + 1 < n && t[k + 1] == q) k++;
                else return k + 1;
            }
        return n;
    }
    if (t[i] == '-' && i + 1 < n && t[i + 1] == '-') {
        for (k = i; k < n && t[k] != '\n'; k++) {}
        return k;
    }
    if (t[i] == '/' && i + 1 < n && t[i + 1] == '*') {
        for (k = i + 2; k + 1 < n && !(t[k] == '*' && t[k + 1] == '/'); k++) {}
        return k + 2 <= n ? k + 2 : n;
    }
    if (t[i] == '$' && !(i + 1 < n && t[i + 1] >= '0' && t[i + 1] <= '9')) {
        size_t tag;
        for (tag = i + 1; tag < n && (t[tag] == '_' || (t[tag] >= 'a' && t[tag] <= 'z') ||
                                       (t[tag] >= 'A' && t[tag] <= 'Z') || (t[tag] >= '0' && t[tag] <= '9')); tag++) {}
        if (tag < n && t[tag] == '$') {
            size_t length;
            length = tag + 1 - i;
            for (k = tag + 1; k + length <= n; k++)
                if (t[k] == '$' && !memcmp(t + k, t + i, length)) return k + length;
            return n;
        }
    }
    return i;
}

/* Whether text has PostgreSQL's $n parameters. */
static int has_dollar_parameters(const char *t)
{
    size_t i, n, next;
    n = strlen(t);
    for (i = 0; i < n; i++) {
        next = skip_quoted(t, n, i);
        if (next != i) {
            i = next - 1;
            continue;
        }
        if (t[i] == '$' && i + 1 < n && t[i + 1] >= '1' && t[i + 1] <= '9' &&
            !(i && (t[i - 1] == '_' || (t[i - 1] >= 'a' && t[i - 1] <= 'z') || (t[i - 1] >= 'A' && t[i - 1] <= 'Z'))))
            return 1;
    }
    return 0;
}

/* PostgreSQL's EXECUTE name (values): the prepared text with each $n
 * made (the n-th value), the values split at their top-level commas. */
static char *with_values(db_t *db, const char *text, const char *values, size_t size)
{
    size_t starts[100], ends[100], count, i, n, depth, next, from;
    db_sql_text_t b;
    count = 0;
    depth = 0;
    from = 0;
    for (i = 0; i <= size; i++) {
        if (i < size) {
            next = skip_quoted(values, size, i);
            if (next != i) {
                i = next - 1;
                continue;
            }
            if (values[i] == '(' || values[i] == '[') depth++;
            else if ((values[i] == ')' || values[i] == ']') && depth) depth--;
        }
        if (i == size || (values[i] == ',' && !depth)) {
            if (count == 100) {
                db_fail(db, DB_LIMIT, 0, "EXECUTE takes at most 100 values");
                return NULL;
            }
            starts[count] = from;
            ends[count++] = i;
            from = i + 1;
        }
    }
    if (count == 1 && starts[0] == ends[0]) count = 0;
    memset(&b, 0, sizeof(b));
    b.db = db;
    n = strlen(text);
    for (i = 0; i < n; ) {
        next = skip_quoted(text, n, i);
        if (next != i) {
            db_sql_add(&b, text + i, next - i);
            i = next;
            continue;
        }
        if (text[i] == '$' && i + 1 < n && text[i + 1] >= '1' && text[i + 1] <= '9' &&
            !(i && (text[i - 1] == '_' || (text[i - 1] >= 'a' && text[i - 1] <= 'z') ||
                    (text[i - 1] >= 'A' && text[i - 1] <= 'Z')))) {
            unsigned long k;
            for (k = 0, i++; i < n && text[i] >= '0' && text[i] <= '9'; i++)
                k = k * 10 + (unsigned long)(text[i] - '0');
            if (k > count) {
                db_free(db, b.data);
                db_fail_state(db, "42P02", DB_SYNTAX, 0, "there is no parameter $n for that n");
                return NULL;
            }
            db_sql_add(&b, "(", 1);
            db_sql_add(&b, values + starts[k - 1], ends[k - 1] - starts[k - 1]);
            db_sql_add(&b, ")", 1);
            continue;
        }
        db_sql_add(&b, text + i, 1);
        i++;
    }
    if (b.failed || !b.data) {
        db_free(db, b.data);
        db_alloc_error(db);
        return NULL;
    }
    return b.data;
}

/* The highest $n of a statement's text, read as with_values reads it. */
static unsigned long highest_parameter(const char *text)
{
    size_t i, n, next;
    unsigned long k, high;
    n = strlen(text);
    high = 0;
    for (i = 0; i < n; ) {
        next = skip_quoted(text, n, i);
        if (next != i) {
            i = next;
            continue;
        }
        if (text[i] == '$' && i + 1 < n && text[i + 1] >= '1' && text[i + 1] <= '9' &&
            !(i && (text[i - 1] == '_' || (text[i - 1] >= 'a' && text[i - 1] <= 'z') ||
                    (text[i - 1] >= 'A' && text[i - 1] <= 'Z')))) {
            for (k = 0, i++; i < n && text[i] >= '0' && text[i] <= '9'; i++)
                k = k * 10 + (unsigned long)(text[i] - '0');
            if (k > high) high = k;
            continue;
        }
        i++;
    }
    return high;
}

/* How many values a list has, split at its top-level commas. */
static unsigned long value_count(const char *values, size_t size)
{
    size_t i, next, depth;
    unsigned long count;
    int any;
    count = 1;
    depth = 0;
    any = 0;
    for (i = 0; i < size; i++) {
        next = skip_quoted(values, size, i);
        if (next != i) {
            i = next - 1;
            any = 1;
            continue;
        }
        if (values[i] == '(' || values[i] == '[') depth++;
        else if ((values[i] == ')' || values[i] == ']') && depth) depth--;
        else if (values[i] == ',' && !depth) count++;
        if (values[i] != ' ' && values[i] != '\t' && values[i] != '\n' && values[i] != '\r') any = 1;
    }
    return any ? count : 0;
}

char *db_prepared_query(db_t *db, const char *name, const char *values, size_t size)
{
    db_prepared_t *entry;
    char *copy;
    size_t n;
    entry = find_prepared(db, name, NULL);
    if (!entry) {
        db_fail_state(db, "26000", DB_NOT_FOUND, 0, "unknown prepared statement");
        return NULL;
    }
    if (highest_parameter(entry->text) != value_count(values, size)) {
        char message[160];
        sprintf(message, "wrong number of parameters for prepared statement \"%.*s\"", (int)strlen(name) > 80 ? 80 :
                (int)strlen(name), name);
        db_fail_state(db, "42601", DB_SYNTAX, 0, message);
        return NULL;
    }
    if (size) return with_values(db, entry->text, values, size);
    n = strlen(entry->text);
    copy = (char *)db_alloc(db, n + 1);
    if (!copy) {
        db_alloc_error(db);
        return NULL;
    }
    memcpy(copy, entry->text, n + 1);
    return copy;
}

/* EXECUTE IMMEDIATE 'text' and EXECUTE name [USING values] are prepared
 * as the statement they run: its text, with USING's values bound to its
 * parameters (evaluated once, as VALUES (...) would). PostgreSQL's
 * EXECUTE name (values) puts each value where its $n is. *handled is 0
 * for any other statement. */
static db_status_t prepare_dynamic(db_t *db, const char *sql, size_t size, db_stmt_t **out, int *handled)
{
    db_stmt_t *scratch = NULL, *values = NULL;
    db_prepared_t *entry;
    const db_batch_t *batch = NULL;
    char *name, *text, *query, *substituted;
    size_t begin, end, i, count;
    int kind;
    db_status_t status;
    *handled = 0;
    /* Only a statement starting with EXECUTE or FETCH (after spaces and comments). */
    for (i = 0; i < size && (sql[i] == ' ' || sql[i] == '\t' || sql[i] == '\n' || sql[i] == '\r'); i++) {}
    if (i < size && sql[i] != 'e' && sql[i] != 'E' && sql[i] != 'f' && sql[i] != 'F' && sql[i] != '-' &&
        sql[i] != '/') return DB_OK;
    status = db_statement_new(db, &scratch);
    if (status != DB_OK) { *handled = 1; return status; }
    kind = db_parse_fetch(scratch, sql, size);
    if (kind) {
        *handled = 1;
        status = kind < 0 ? db->error.code : prepare_fetch(db, scratch, out);
        db_finalize(scratch);
        return status;
    }
    kind = db_parse_execute(scratch, sql, size, &name, &text, &begin, &end);
    if (!kind) { db_finalize(scratch); return DB_OK; }
    *handled = 1;
    if (kind < 0) { status = db->error.code; db_finalize(scratch); return status; }
    substituted = NULL;
    if (kind == 2 || kind == 3) {
        entry = find_prepared(db, name, NULL);
        if (!entry) { db_finalize(scratch); return db_fail(db, DB_NOT_FOUND, 0, "unknown prepared statement"); }
        text = entry->text;
    }
    if (kind == 3) {
        substituted = with_values(db, text, sql + begin, end - begin);
        if (!substituted) {
            status = db->error.code;
            db_finalize(scratch);
            return status;
        }
        text = substituted;
        begin = end = 0;
        kind = 2;
    }
    if (db->dynamic_depth >= 8) {
        db_free(db, substituted);
        db_finalize(scratch);
        return db_fail(db, DB_LIMIT, 0, "dynamic statements nested too deeply");
    }
    db->dynamic_depth++;
    status = db_prepare(db, text, out);
    db->dynamic_depth--;
    db_free(db, substituted);
    if (status == DB_OK && kind == 1 && db_parameter_count(*out))
        status = db_fail(db, DB_SYNTAX, 0, "EXECUTE IMMEDIATE takes no parameters");
    if (status == DB_OK && kind == 2) {
        (*out)->dynamic_name = db_arena_copy(*out, name, strlen(name));
        (*out)->dynamic_serial = db->prepared_serial;
        if (!(*out)->dynamic_name) status = db_alloc_error(db);
    }
    if (status == DB_OK && begin < end) {
        /* USING values: one row of VALUES, bound in order. */
        query = (char *)db_arena_alloc(scratch, end - begin + 16);
        if (!query) status = db_alloc_error(db);
        else {
            memcpy(query, "VALUES (", 8);
            memcpy(query + 8, sql + begin, end - begin);
            memcpy(query + 8 + (end - begin), "\n)", 3);
            query[end - begin + 11] = '\0';
            status = db_prepare(db, query, &values);
        }
        if (status == DB_OK) {
            count = db_column_count(values);
            if (db_parameter_count(values))
                status = db_fail(db, DB_SYNTAX, begin, "EXECUTE ... USING takes values, not parameters");
            else if (count != db_parameter_count(*out))
                status = db_fail(db, DB_SYNTAX, begin, "EXECUTE ... USING needs one value per parameter");
            if (status == DB_OK) status = db_execute(values);
            if (status == DB_OK) status = db_next(values, &batch);
            if (status == DB_ROW) status = DB_OK;
            for (i = 0; status == DB_OK && i < count; i++) {
                db_value_t value;
                status = db_vector_cell(db, &batch->columns[i], 0, &value);
                if (status == DB_OK) status = bind_value(*out, i + 1, &value);
            }
            if (status == DB_OK) (*out)->dynamic_bound = 1;
            db_finalize(values);
        }
    }
    db_finalize(scratch);
    if (status != DB_OK && *out) { db_finalize(*out); *out = NULL; }
    return status;
}

/* A query that calls a function that may change data reads the stored
 * tables of its FROM clauses through derived tables of their rows, made
 * as it starts (PostgreSQL's snapshot): the function may change them as
 * the query runs (SELECT f(id) FROM t), so does an INSERT's query (INSERT
 * ... SELECT f(id) FROM t). It is parsed again so; if that fails it stays
 * as it was, and such a change fails as it runs. */
static db_status_t parse_snapshot(db_t *db, db_stmt_t **stmt, const char *sql, size_t size)
{
    db_stmt_t *again;
    db_status_t status;
    if ((*stmt)->kind == ST_INSERT ? !(*stmt)->insert_source || !db_calls_writer((*stmt)->insert_source) :
        (*stmt)->kind != ST_SELECT || (*stmt)->lock_mode || !db_calls_writer(*stmt))
        return DB_OK;
    status = db_statement_new(db, &again);
    if (status != DB_OK) return status;
    again->routine_scope = (*stmt)->routine_scope;
    again->writer_calls = 3;
    status = db_parse(again, sql, size);
    if (status == DB_OK) status = db_matview_guard(again);
    if (status == DB_OK) status = db_ledger_guard(again);
    if (status == DB_OK) status = db_ivm_guard(again);
    if (status == DB_OK) status = db_compile(again);
    if (status != DB_OK) {
        db_finalize(again);
        if (status == DB_NOMEM) return status;
        db_clear_error(db);
        return DB_OK;
    }
    db_finalize(*stmt);
    *stmt = again;
    return DB_OK;
}

db_status_t db_prepare(db_t *db, const char *sql, db_stmt_t **out)
{
    db_stmt_t *stmt;
    size_t size;
    db_status_t status;
    int defining, handled;
    if (out != NULL) *out = NULL;
    if (db == NULL || sql == NULL || out == NULL) return DB_ERROR;
    db_clear_error(db);
    if (db_check_usable(db) != DB_OK) return db->error.code;
    size = 0;
    while (size <= db->config.max_sql_bytes && sql[size] != '\0') size++;
    if (size > db->config.max_sql_bytes) return db_fail(db, DB_LIMIT, size, "SQL size limit exceeded");
    status = prepare_dynamic(db, sql, size, out, &handled);
    if (handled) return status;
    status = db_statement_new(db, &stmt);
    if (status != DB_OK) return status;
    /* A stored definition (view, trigger, assertion) sets defining while
     * it is parsed and compiled, nested statements included. */
    defining = db->defining;
    status = db_parse(stmt, sql, size);
    if (status == DB_OK) status = db_matview_guard(stmt);
    if (status == DB_OK) status = db_ledger_guard(stmt);
    if (status == DB_OK) status = db_ivm_guard(stmt);
    if (status == DB_OK && db->writer && !db_paged_allowed(stmt))
        status = db_fail(db, DB_STATE, 0, "statement requires a resident writer");
    /* A reader takes SELECTs and the session's own statements: cursors,
     * prepared names, time zone, schema, authorization, and SET, RESET
     * and the other no-ops marked as sessions' (cursor_flags 3). */
    if (status == DB_OK && db->read_store && !db->writer && (stmt->kind != ST_SELECT || stmt->has_delta) &&
        !(db->paged_layout_rules && stmt->kind == ST_UPDATE) &&
        !(stmt->kind == ST_MAINTENANCE && stmt->cursor_flags == 3) &&
        stmt->kind != ST_PREPARE && stmt->kind != ST_DEALLOCATE && stmt->kind != ST_DISCARD &&
        stmt->kind != ST_SET_ZONE &&
        stmt->kind != ST_DECLARE_CURSOR && stmt->kind != ST_CLOSE_CURSOR && stmt->kind != ST_MOVE_CURSOR &&
        stmt->kind != ST_SET_AUTHORIZATION && stmt->kind != ST_SET_TRANSACTION && stmt->kind != ST_SET_SCHEMA &&
        stmt->kind != ST_CALL)
        status = db_fail(db, DB_STATE, 0, "paged database is read-only");
    if (status == DB_OK) status = db_compile(stmt);
    if (status == DB_OK) status = parse_snapshot(db, &stmt, sql, size);
    if (status == DB_OK && db->writer) status = db_paged_validate(stmt);
    if (status == DB_OK) status = db_requirements_recorded(stmt);
    db->defining = defining;
    if (status != DB_OK) { db_finalize(stmt); return status; }
    *out = stmt;
    return DB_OK;
}

/* A routine's statement: names no column binds may be its variables. */
db_status_t db_prepare_scoped(db_t *db, const char *sql, const db_psm_var_t *scope, db_stmt_t **out)
{
    db_stmt_t *stmt;
    db_status_t status;
    int defining;
    *out = NULL;
    db_clear_error(db);
    status = db_statement_new(db, &stmt);
    if (status != DB_OK) return status;
    stmt->routine_scope = scope;
    defining = db->defining;
    status = db_parse(stmt, sql, strlen(sql));
    if (status == DB_OK) status = db_matview_guard(stmt);
    if (status == DB_OK) status = db_ledger_guard(stmt);
    if (status == DB_OK) status = db_ivm_guard(stmt);
    /* A procedure reads a paged database; it cannot change it. */
    if (status == DB_OK && db->read_store && ((stmt->kind != ST_SELECT && stmt->kind != ST_CALL) || stmt->has_delta))
        status = db_fail(db, DB_STATE, 0, "paged database is read-only");
    if (status == DB_OK) status = db_compile(stmt);
    if (status == DB_OK) status = parse_snapshot(db, &stmt, sql, strlen(sql));
    if (status == DB_OK) status = db_requirements_recorded(stmt);
    db->defining = defining;
    if (status != DB_OK) { db_finalize(stmt); return status; }
    *out = stmt;
    return DB_OK;
}

size_t db_join_count(const db_stmt_t *stmt)
{
    return stmt ? ds_vec_size(&stmt->joins) : 0;
}

size_t db_join_stream_scans(const db_stmt_t *s, size_t stage)
{
    const db_join_t *join;
    if (stage >= db_join_count(s)) return 0;
    join = (const db_join_t *)ds_vec_at((ds_vec_t *)&s->joins, stage);
    return join->stream_scans;
}

int db_join_stats(const db_stmt_t *stmt, size_t stage, db_join_stats_t *out)
{
    const db_join_t *join;
    if (!out) return 0;
    memset(out, 0, sizeof(*out));
    if (stage >= db_join_count(stmt)) return 0;
    join = (const db_join_t *)ds_vec_at((ds_vec_t *)&stmt->joins, stage);
    *out = join->stats;
    out->key_columns = join->hash_column == DB_NONE ? (join->probe != DB_NONE) : join->key_count;
    return 1;
}

size_t db_parameter_count(const db_stmt_t *stmt)
{
    const db_derived_t *d;
    size_t count;
    if (!stmt || stmt->dynamic_bound || stmt->cursor_fetch) return 0;
    count = ds_vec_size(&stmt->parameters) + db_parameter_count(stmt->insert_source);
    if (stmt->current_of) count--;
    for (d = stmt->sources; d; d = d->next) count += d->parameters;
    return count;
}
const char *db_parameter_name(const db_stmt_t *stmt, size_t index)
{
    const db_derived_t *d;
    if (!stmt || stmt->dynamic_bound || stmt->cursor_fetch || (stmt->current_of && index >= stmt->current_of))
        return NULL;
    if (stmt->insert_source) {
        size_t source_count;
        source_count = db_parameter_count(stmt->insert_source);
        if (index <= source_count) return db_parameter_name(stmt->insert_source, index);
        index -= source_count;
    }
    for (d = stmt->sources; d && index > d->preceding; d = d->next) {
        if (index - d->preceding <= d->parameters) return db_parameter_name(d->query, index - d->preceding);
        index -= d->parameters;
    }
    if (index == 0 || index > ds_vec_size(&stmt->parameters)) return NULL;
    return ((const db_parameter_t *)ds_vec_at((ds_vec_t *)&stmt->parameters, index - 1))->name;
}

/* The result set a CALL reads now, when one of its dynamic result sets. */
static const db_result_set_t *current_result(const db_stmt_t *stmt)
{
    const db_result_set_t *rs;
    size_t i;
    if (!stmt->result_index) return NULL;
    for (rs = stmt->result_sets, i = 1; rs && i < stmt->result_index; rs = rs->next) i++;
    return rs;
}

size_t db_column_count(const db_stmt_t *stmt)
{
    if (stmt != NULL && stmt->result_index) return current_result(stmt)->width;
    if (stmt == NULL || (stmt->kind != ST_SELECT && !stmt->returning)) return 0;
    if (stmt->profile) return PROFILE_COLUMNS;
    return stmt->explain_only ? 1 : ds_vec_size(&stmt->projections);
}
const char *db_column_name(const db_stmt_t *stmt, size_t column)
{
    db_projection_t *projection;
    if (stmt == NULL || column >= db_column_count(stmt)) return NULL;
    if (stmt->result_index) return current_result(stmt)->names[column];
    if (stmt->profile) return profile_names[column];
    if (stmt->explain_only) return "plan";
    projection = (db_projection_t *)ds_vec_at((ds_vec_t *)&stmt->projections, column);
    return projection->name;
}
db_type_t db_column_type(const db_stmt_t *stmt, size_t column)
{
    db_projection_t *projection;
    int type;
    if (stmt == NULL || column >= db_column_count(stmt)) return DB_NULL;
    if (stmt->result_index) return current_result(stmt)->types[column];
    if (stmt->profile) return PROFILE_TEXT(column) ? DB_TEXT : DB_BIGINT;
    if (stmt->explain_only) return DB_TEXT;
    projection = (db_projection_t *)ds_vec_at((ds_vec_t *)&stmt->projections, column);
    type = stmt->values_query ? projection->values_type : projection->program->type;
    return type == DB_UNKNOWN ? DB_NULL : (db_type_t)type;
}
const char *db_explain(const db_stmt_t *stmt) { return stmt != NULL ? stmt->plan : NULL; }
int db_describes_late(const db_stmt_t *stmt) { return stmt != NULL && stmt->kind == ST_MDX && !stmt->result_index; }

const char *db_cql_info(const db_stmt_t *stmt, int what)
{
    if (!stmt || what < 0 || what > 3) return NULL;
    return stmt->cql_info[what];
}
size_t db_changes(const db_stmt_t *stmt) { return stmt != NULL ? stmt->changes : 0; }

/* An internal caller's value as it is (ledger.c). */
db_status_t db_bind_typed(db_stmt_t *stmt, size_t index, const db_value_t *value)
{
    return bind_value(stmt, index, value);
}

static db_status_t bind_value(db_stmt_t *stmt, size_t index, const db_value_t *value)
{
    db_parameter_t *parameter;
    db_value_t copy;
    db_derived_t *d;
    if (stmt == NULL) return DB_ERROR;
    if (stmt->db->error.code != DB_OK || stmt->db->error.sqlstate[0] != '0') db_clear_error(stmt->db);
    else stmt->db->allocation_error = DB_NOMEM;
    if (stmt->dynamic_bound || stmt->cursor_fetch || (stmt->current_of && index >= stmt->current_of))
        return db_fail(stmt->db, DB_RANGE, 0, "parameter index out of range");
    if (stmt->state == ST_RUNNING) return db_fail(stmt->db, DB_BUSY, 0, "reset the cursor before binding");
    if (stmt->insert_source) {
        size_t source_count;
        source_count = db_parameter_count(stmt->insert_source);
        if (index <= source_count) return bind_value(stmt->insert_source, index, value);
        index -= source_count;
    }
    for (d = stmt->sources; d && index > d->preceding; d = d->next) {
        if (index - d->preceding <= d->parameters) {
            db_derived_t *clone;
            db_status_t status;
            stmt->binding_types_valid = 0;
            status = bind_value(d->query, index - d->preceding, value);
            for (clone = d->next; status == DB_OK && clone; clone = clone->next)
                if (clone->clone_of == d) status = bind_value(clone->query, index - d->preceding, value);
            return status;
        }
        index -= d->parameters;
    }
    if (index == 0 || index > ds_vec_size(&stmt->parameters))
        return db_fail(stmt->db, DB_RANGE, 0, "parameter index out of range");
    copy = *value;
    parameter = (db_parameter_t *)ds_vec_at(&stmt->parameters, index - 1);
    if (db_is_string(copy.type) && parameter->value.type == copy.type &&
        copy.u.basic.text.size <= parameter->value.u.basic.text.size) {
        /* A string no longer than the bound one reuses its copy. */
        char *data;
        data = (char *)parameter->value.u.basic.text.data;
        if (copy.u.basic.text.size) memmove(data, value->u.basic.text.data, copy.u.basic.text.size);
        data[copy.u.basic.text.size] = '\0';
        copy.u.basic.text.data = data;
        parameter->value = copy;
        parameter->bound = 1;
        return DB_OK;
    }
    if (db_is_string(copy.type)) {
        copy.u.basic.text.data = db_copy(stmt->db, value->u.basic.text.data, value->u.basic.text.size);
        if (copy.u.basic.text.data == NULL) return db_alloc_error(stmt->db);
    }
    if (!parameter->bound || parameter->value.type != copy.type) stmt->binding_types_valid = 0;
    if (db_is_string(parameter->value.type)) db_value_release(stmt->db, &parameter->value);
    parameter->value = copy; parameter->bound = 1;
    return DB_OK;
}

db_status_t db_bind_cell(db_stmt_t *stmt, size_t index, const db_value_t *value)
{
    return bind_value(stmt, index, value);
}

/* The parameter numbered index (from one) as bind_value finds it. */
static const db_parameter_t *public_parameter(const db_stmt_t *stmt, size_t index)
{
    const db_derived_t *d;
    if (!stmt || stmt->dynamic_bound || stmt->cursor_fetch || (stmt->current_of && index >= stmt->current_of))
        return NULL;
    if (stmt->insert_source) {
        size_t source_count;
        source_count = db_parameter_count(stmt->insert_source);
        if (index <= source_count) return public_parameter(stmt->insert_source, index);
        index -= source_count;
    }
    for (d = stmt->sources; d && index > d->preceding; d = d->next) {
        if (index - d->preceding <= d->parameters) return public_parameter(d->query, index - d->preceding);
        index -= d->parameters;
    }
    if (index == 0 || index > ds_vec_size((ds_vec_t *)&stmt->parameters)) return NULL;
    return (const db_parameter_t *)ds_vec_at((ds_vec_t *)&stmt->parameters, index - 1);
}

const char *db_command_tag(const db_stmt_t *stmt)
{
    if (!stmt) return NULL;
    switch (stmt->kind) {
    case ST_SELECT: return "SELECT";
    case ST_INSERT: return "INSERT";
    case ST_UPDATE: return "UPDATE";
    case ST_DELETE: return "DELETE";
    case ST_MERGE: return "MERGE";
    case ST_TRUNCATE: return "TRUNCATE TABLE";
    case ST_BEGIN: return "BEGIN";
    case ST_COMMIT: return "COMMIT";
    case ST_ROLLBACK: case ST_ROLLBACK_TO: return "ROLLBACK";
    case ST_SAVEPOINT: return "SAVEPOINT";
    case ST_RELEASE: return "RELEASE";
    case ST_CHECKPOINT: return "CHECKPOINT";
    case ST_VACUUM: return "VACUUM";
    case ST_CALL: return "CALL";
    case ST_LOCK: return "LOCK TABLE";
    case ST_PREPARE: return "PREPARE";
    case ST_DEALLOCATE: return stmt->prepare_name ? "DEALLOCATE" : "DEALLOCATE ALL";
    case ST_DISCARD:
        return !strcmp(stmt->prepare_name, "all") ? "DISCARD ALL" : !strcmp(stmt->prepare_name, "plans") ?
               "DISCARD PLANS" : !strcmp(stmt->prepare_name, "sequences") ? "DISCARD SEQUENCES" : "DISCARD TEMP";
    case ST_DECLARE_CURSOR: return "DECLARE CURSOR";
    case ST_CLOSE_CURSOR: return "CLOSE CURSOR";
    case ST_COMMENT: return "COMMENT";
    case ST_PROPERTY_GRAPH: return stmt->graph_definition ? "CREATE PROPERTY GRAPH" : "DROP PROPERTY GRAPH";
    case ST_CUBE: return (stmt->cube_flags & 4) ? db_mdx_session_tag(stmt) :
                         (stmt->cube_flags & 16) ? ((stmt->cube_flags & 1) ? "CREATE GRAPH TYPE" : "DROP GRAPH TYPE") :
                         (stmt->cube_flags & 1) ? "CREATE CUBE" : "DROP CUBE";
    case ST_MDX: return "SELECT";
    case ST_ALTER_INDEX: return "ALTER INDEX";
    case ST_TABLE_STORAGE: return "ALTER TABLE";
    case ST_SET_TRANSACTION: case ST_SET_ZONE: case ST_SET_AUTHORIZATION: case ST_SET_SCHEMA: return "SET";
    case ST_SET_CONSTRAINTS: return "SET CONSTRAINTS";
    case ST_PREPARE_TRANSACTION: return "PREPARE TRANSACTION";
    case ST_COMMIT_PREPARED: return "COMMIT PREPARED";
    case ST_ROLLBACK_PREPARED: return "ROLLBACK PREPARED";
    case ST_LOGICAL: {
        static const char *const tags[6] = { "CREATE PUBLICATION", "DROP PUBLICATION", "ALTER PUBLICATION",
                                             "CREATE SUBSCRIPTION", "DROP SUBSCRIPTION", "ALTER SUBSCRIPTION" };
        const char *g;
        int verb, sub;
        g = stmt->gid ? stmt->gid : "";
        verb = (g[0] | 32) == 'c' ? 0 : (g[0] | 32) == 'd' ? 1 : 2;
        while (*g && *g != ' ' && *g != '\t' && *g != '\n') g++;
        while (*g == ' ' || *g == '\t' || *g == '\n') g++;
        sub = (g[0] | 32) == 's';
        return tags[sub * 3 + verb];
    }
    default: return NULL;
    }
}

db_type_t db_parameter_type(const db_stmt_t *stmt, size_t parameter)
{
    const db_parameter_t *p;
    p = public_parameter(stmt, parameter);
    return p && p->wanted != DB_UNKNOWN && p->wanted != DB_PAIR ? (db_type_t)p->wanted : DB_NULL;
}

/* Text read as the type the parameter wants, the way a quoted string in
 * its place would be: a number, BOOLEAN, datetime or interval; else the
 * text itself. */
db_status_t db_bind_untyped(db_stmt_t *stmt, size_t parameter, const char *text, size_t bytes)
{
    const db_parameter_t *p;
    db_value_t value, typed;
    db_status_t status;
    int type;
    if (stmt == NULL) return DB_ERROR;
    if (text == NULL && bytes != 0) return db_fail(stmt->db, DB_ERROR, 0, "NULL text with nonzero length");
    db_value_clear(&value);
    value.type = DB_TEXT;
    value.u.basic.text.data = text;
    value.u.basic.text.size = bytes;
    p = public_parameter(stmt, parameter);
    type = p ? p->wanted : DB_NULL;
    if (db_is_collection(type) && type != DB_ARRAY + DB_NULL) {
        /* An array wanted: PostgreSQL's array text, '{a,b}'. */
        db_column_t column;
        memset(&column, 0, sizeof(column));
        column.type = type;
        db_clear_error(stmt->db);
        status = db_collection_literal(stmt, &column, text ? text : "", bytes, &typed);
        if (status != DB_OK) return status;
        return bind_value(stmt, parameter, &typed);
    }
    if (!(db_is_numeric(type) || type == DB_BOOLEAN || db_is_temporal(type) || db_is_any_interval(type) ||
          type == DB_JSONB || type == DB_BINARY))
        return bind_value(stmt, parameter, &value);
    db_clear_error(stmt->db);
    status = db_untyped_value(stmt->db, &value, type, &typed, 0);
    if (status != DB_OK) return status;
    status = bind_value(stmt, parameter, &typed);
    db_value_release(stmt->db, &typed);
    return status;
}

db_status_t db_bind_null(db_stmt_t *stmt, size_t index)
{
    db_value_t value;
    db_value_clear(&value);
    return bind_value(stmt, index, &value);
}
db_status_t db_bind_integer(db_stmt_t *stmt, size_t index, long integer)
{
    db_value_t value;
    if (stmt == NULL) return DB_ERROR;
    if (integer < DB_INTEGER_MIN || integer > DB_INTEGER_MAX)
        return db_fail(stmt->db, DB_RANGE, 0, "INTEGER binding out of range");
    db_value_clear(&value); value.type = DB_INTEGER; value.u.basic.integer = integer;
    return bind_value(stmt, index, &value);
}
static db_status_t bind_formatted(db_stmt_t *s, size_t index, const char *str, db_type_t type)
{
    db_value_t v;
    db_status_t status;
    if (!s) return DB_ERROR;
    if (!str) return db_fail(s->db, DB_TYPE, 0, "missing formatted binding");
    /* A time or timestamp with a displacement binds WITH TIME ZONE. */
    if ((type == DB_TIME || type == DB_TIMESTAMP) && db_temporal_zoned(str, strlen(str), type == DB_TIMESTAMP))
        type = type == DB_TIME ? DB_TIME_TZ : DB_TIMESTAMP_TZ;
    if (db_is_temporal(type)) status = db_parse_temporal(s->db,str,strlen(str),type,0,&v);
    else status = db_parse_number(s->db,str,strlen(str),0,type,0,&v);
    return status == DB_OK ? bind_value(s,index,&v) : status;
}

db_status_t db_bind_bigint(db_stmt_t *s, size_t index, const char *str)
{
    return bind_formatted(s,index,str,DB_BIGINT);
}

db_status_t db_bind_decimal(db_stmt_t *s, size_t index, const char *str)
{
    return bind_formatted(s,index,str,DB_DECIMAL);
}

db_status_t db_bind_date(db_stmt_t *s, size_t index, const char *str)
{
    return bind_formatted(s,index,str,DB_DATE);
}

db_status_t db_bind_interval(db_stmt_t *s, size_t index, const char *str)
{
    db_value_t v;
    db_status_t status;
    if (!s) return DB_ERROR;
    if (!str) return db_fail(s->db, DB_TYPE, 0, "missing formatted binding");
    status = db_pgi_parse(s->db, str, strlen(str), 0, 6, 0, &v);
    return status == DB_OK ? bind_value(s, index, &v) : status;
}

db_status_t db_bind_time(db_stmt_t *s, size_t index, const char *str)
{
    return bind_formatted(s,index,str,DB_TIME);
}

db_status_t db_bind_timestamp(db_stmt_t *s, size_t index, const char *str)
{
    return bind_formatted(s,index,str,DB_TIMESTAMP);
}

db_status_t db_bind_double(db_stmt_t *stmt, size_t index, double real)
{
    db_value_t value;
    db_status_t status;
    if (stmt == NULL) return DB_ERROR;
    status = db_double_value(stmt->db, real, 0, &value);
    return status == DB_OK ? bind_value(stmt, index, &value) : status;
}
db_status_t db_bind_boolean(db_stmt_t *stmt, size_t index, int boolean)
{
    db_value_t value;
    db_value_clear(&value); value.type = DB_BOOLEAN; value.u.basic.integer = boolean != 0;
    return bind_value(stmt, index, &value);
}
db_status_t db_bind_blob(db_stmt_t *stmt, size_t index, const void *data, size_t bytes)
{
    db_value_t value;
    if (stmt == NULL) return DB_ERROR;
    if (data == NULL && bytes != 0) return db_fail(stmt->db, DB_ERROR, 0, "NULL data with nonzero length");
    db_value_clear(&value); value.type = DB_BINARY;
    value.u.basic.text.data = (const char *)data; value.u.basic.text.size = bytes;
    return bind_value(stmt, index, &value);
}

db_status_t db_bind_collection(db_stmt_t *stmt, size_t index, db_type_t type, const db_vector_t *elements,
                               size_t count)
{
    db_value_t *values, packed;
    size_t i;
    db_status_t status;
    if (stmt == NULL) return DB_ERROR;
    if (!db_is_collection(type) || (count && (!elements || (int)elements->type != (int)db_element_type(type))))
        return db_fail(stmt->db, DB_TYPE, 0, "a collection binding needs elements of its element type");
    values = (db_value_t *)db_alloc(stmt->db, (count + 1) * sizeof(*values));
    if (!values) return db_alloc_error(stmt->db);
    status = DB_OK;
    for (i = 0; i < count && status == DB_OK; i++) status = db_vector_cell(stmt->db, elements, i, &values[i]);
    if (status == DB_OK) status = db_collection_pack(stmt->db, NULL, type, values, count, &packed);
    db_free(stmt->db, values);
    if (status != DB_OK) return status;
    status = bind_value(stmt, index, &packed);
    db_free(stmt->db, (void *)packed.u.basic.text.data);
    return status;
}

db_status_t db_bind_text(db_stmt_t *stmt, size_t index, const char *text, size_t bytes)
{
    db_value_t value;
    if (stmt == NULL) return DB_ERROR;
    if (text == NULL && bytes != 0) return db_fail(stmt->db, DB_ERROR, 0, "NULL text with nonzero length");
    db_value_clear(&value); value.type = DB_TEXT;
    value.u.basic.text.data = text; value.u.basic.text.size = bytes;
    return bind_value(stmt, index, &value);
}

db_status_t db_clear_bindings(db_stmt_t *stmt)
{
    size_t i;
    db_derived_t *d;
    db_parameter_t *parameter;
    if (stmt == NULL) return DB_ERROR;
    if (stmt->dynamic_bound) return DB_OK;
    if (stmt->state == ST_RUNNING) return db_fail(stmt->db, DB_BUSY, 0, "reset the cursor before binding");
    if (stmt->insert_source) {
        db_status_t status;
        status = db_clear_bindings(stmt->insert_source);
        if (status != DB_OK) return status;
    }
    for (d = stmt->sources; d; d = d->next) {
        db_status_t status;
        if (!d->query) continue;
        status = db_clear_bindings(d->query);
        if (status != DB_OK) return status;
    }
    stmt->binding_types_valid = 0;
    for (i = 0; i < ds_vec_size(&stmt->parameters); i++) {
        parameter = (db_parameter_t *)ds_vec_at(&stmt->parameters, i);
        db_value_release(stmt->db, &parameter->value); parameter->bound = 0;
    }
    return DB_OK;
}

static void lazy_end(db_t *db, db_derived_t *d);

static void clear_source(db_t *db, db_derived_t *d)
{
    db_table_t *t;
    d->ready = 0;
    lazy_end(db, d);
    db_free(db, d->int_keys);
    d->int_keys = NULL;
    db_free(db, d->int_bits);
    d->int_bits = NULL;
    d->int_count = 0;
    t = d->table;
    if (!t) return;
    if (ds_vec_size(&t->indexes)) {
        db_indexes_destroy(db, t);
        ds_vec_init(&t->indexes, sizeof(db_index_t *), &db->context);
    }
    destroy_rows(db, t);
    ds_vec_destroy(&t->rows);
    ds_vec_init(&t->rows, sizeof(db_row_slot_t), &db->context);
    t->last_id = 0;
}

/* The enclosing statement finished: its tables may change before the
 * next execution, so the subqueries' automatic indexes go too. */
static void memo_clear(db_t *db, db_derived_t *d)
{
    if (d->memo) {
        db_map_destroy(d->memo);
        db_free(db, d->memo);
        d->memo = NULL;
    }
    db_free_text(db, &d->memo_text);
    d->memo_hits = d->memo_misses = 0;
    if (d->memo_state < 3) d->memo_state = 0;
}

void db_clear_sources(db_stmt_t *stmt)
{
    db_derived_t *d;
    for (d = stmt->sources; d; d = d->next) {
        clear_source(stmt->db, d);
        memo_clear(stmt->db, d);
        if (d->correlated) db_drop_auto_index(d->query);
        /* A function body's subqueries ran on the caller's behalf. */
        if (d->query && d->query->function_name && d->query->sources) db_clear_sources(d->query);
    }
}

void db_drop_auto_index(db_stmt_t *s)
{
    s->auto_unavailable = 0;
    s->auto_exact = 0;
    if (s->left_copy) {
        db_table_destroy(s->db, s->left_copy);
        s->left_copy = NULL;
    }
    if (!s->auto_slots) return;
    db_free(s->db, s->auto_slots);
    s->auto_slots = NULL;
    s->auto_count = 0;
    s->probe_slots = NULL;
    s->range_active = 0;
}

/* Whether t holds rows of the query's own: a derived table's, a table
 * function's, VALUES'. */
static int own_rows(const db_stmt_t *s, const db_table_t *t)
{
    const db_derived_t *d;
    for (d = s->sources; d; d = d->next)
        if (d->table == t) return 1;
    return 0;
}

/* Whether a query reads a table's rows where they lie as it runs: its
 * first FROM item or a join's is a stored table. Its read guard holds
 * writes off (check_execution); one that reads only rows of its own,
 * copied as they were made, does not count among the readers, so a
 * function it calls may change data, as PostgreSQL's volatile function
 * may (SELECT f(x), PERFORM f(x)). */
static int reads_shared(const db_stmt_t *s)
{
    size_t i;
    if (s->table && !(s->series && s->table == &s->series->schema) && !own_rows(s, s->table)) return 1;
    if (s->disk_scan) return 1;
    for (i = 0; i < ds_vec_size(&s->joins); i++) {
        const db_join_t *join;
        join = (const db_join_t *)ds_vec_at((ds_vec_t *)&s->joins, i);
        if (join->table && !own_rows(s, join->table)) return 1;
    }
    return 0;
}

static void release_guard(db_stmt_t *stmt)
{
    size_t i;
    if (stmt->read_guard && stmt->point_columns) {
        stmt->db->readers--;
        stmt->read_guard = 0;
        if (stmt->sources) db_clear_sources(stmt);
        return;
    }
    if (stmt->read_guard) {
        if (stmt->tie_row) {
            for (i = 0; i < stmt->result_width; i++) db_value_release(stmt->db, &stmt->tie_row[i]);
            db_free(stmt->db, stmt->tie_row); stmt->tie_row = NULL;
        }
        db_disk_close(stmt);
        db_close_groups(stmt);
        db_window_close(stmt);
        db_sort_close(stmt);
        db_drop_join_hashes(stmt);
        if (stmt->candidate && stmt->keep) db_close_best(stmt);
        ds_vec_destroy(&stmt->results);
        db_close_distinct_filter(stmt);
        if (stmt->candidate) {
            if (stmt->distinct && !stmt->sorted_distinct) db_map_destroy(&stmt->output_set);
            db_free(stmt->db, stmt->candidate);
            stmt->candidate = NULL;
        }
        for (i = 0; i < ds_vec_size(&stmt->joins); i++) {
            db_join_t *join;
            join = (db_join_t *)ds_vec_at(&stmt->joins, i);
            db_table_destroy(stmt->db, join->paged_rows);
            join->paged_rows = NULL;
        }
        if (stmt->read_guard == 1) stmt->db->readers--;
        stmt->read_guard = 0;
    }
    if (stmt->compound) db_set_close(stmt, stmt->compound);
    if (stmt->sources) db_clear_sources(stmt);
    if (stmt->probe_query) {
        db_free(stmt->db, stmt->probe_slots);
        stmt->probe_slots = NULL;
        stmt->range_active = stmt->probe_exact = stmt->query_probed = 0;
    }
}

/* Internal restart keeps result capacity for a repeated prepared query.
 * Public reset still releases it, giving callers an explicit budget boundary. */
static void clear_text_chunks(db_stmt_t *stmt)
{
    while (stmt->text_chunks) {
        db_chunk_t *chunk;
        chunk = stmt->text_chunks;
        stmt->text_chunks = chunk->next;
        ds_arena_destroy(&chunk->arena,&stmt->db->context);
        db_free(stmt->db,chunk);
    }
}

/* pg_input_is_valid's SELECT CAST (? AS type) (builtins.c), its
 * parameter bound: the value computed from its program and dropped (1),
 * once a run has typed the program for what is bound; 0 when it must run
 * in full. */
int db_eval_projection(db_stmt_t *q, db_status_t *status)
{
    db_projection_t *p;
    db_value_t out;
    if (!q->binding_types_valid || q->state == ST_RUNNING || q->values_query || ds_vec_size(&q->projections) != 1 ||
        q->sources || q->table)
        return 0;
    p = (db_projection_t *)ds_vec_at(&q->projections, 0);
    if (!p->program || p->window) return 0;
    *status = db_eval(q, p->program, NULL, &out);
    clear_text_chunks(q);
    return 1;
}

/* ALTER COLUMN ... SET DATA TYPE: a stored value as the column's new type.
 * Within one kind of type (strings, numbers, datetimes) it is assigned as
 * an INSERT would; across kinds it is CAST first, then assigned, so a
 * string too long or a number out of range fails rather than shrinks. */
/* Whether a column's values convert to the type at all: as CAST allows. */
db_status_t db_convert_allowed(db_stmt_t *scratch, int from, const db_column_t *to)
{
    db_instruction_t ins;
    db_value_t arg;
    int type;
    if (from == (int)to->type || (db_is_numeric(from) && db_is_numeric(to->type))) return DB_OK;
    memset(&ins, 0, sizeof(ins));
    ins.op = OP_CAST;
    ins.value.type = to->type;
    db_value_clear(&arg);
    arg.type = DB_INTEGER;
    arg.u.basic.integer = from;
    if (db_scalar_type(scratch, &ins, &arg, &type) != DB_OK) {
        db_clear_error(scratch->db);
        return db_fail(scratch->db, DB_TYPE, 0, "the column's values cannot be converted to that type");
    }
    return DB_OK;
}

db_status_t db_convert_value(db_stmt_t *scratch, const db_column_t *to, const db_value_t *from, db_value_t *out)
{
    db_instruction_t ins;
    db_value_t cast;
    db_status_t status;
    db_value_clear(out);
    if (from->type == DB_NULL || from->type == to->type ||
        (db_is_numeric(from->type) && db_is_numeric(to->type)) ||
        (db_is_temporal(from->type) && db_can_assign_type(from->type, to->type)))
        return db_copy_cell(scratch->db, to, from, out);
    memset(&ins, 0, sizeof(ins));
    ins.op = OP_CAST;
    ins.value.type = to->type;
    ins.value.u.cast.precision = (unsigned char)to->precision;
    ins.value.u.cast.scale = (unsigned char)to->scale;
    ins.value.u.cast.smallint = (unsigned char)to->smallint;
    db_value_clear(&cast);
    status = db_scalar(scratch, &ins, from, &cast);
    if (status == DB_OK) status = db_copy_cell(scratch->db, to, &cast, out);
    clear_text_chunks(scratch);
    return status;
}

/* A value of a domain: NOT NULL, then each CHECK; unknown passes. */
db_status_t db_domain_check(db_stmt_t *rules, const db_value_t *value)
{
    db_check_program_t *check;
    db_value_t result;
    db_status_t status;
    char message[200];
    size_t i;
    if (rules->domain_not_null && value->type == DB_NULL) {
        sprintf(message, "domain %.63s does not allow null values", rules->domain_name);
        return db_fail(rules->db, DB_CONSTRAINT, 0, message);
    }
    status = DB_OK;
    for (i = 0; status == DB_OK && i < ds_vec_size(&rules->checks); i++) {
        check = (db_check_program_t *)ds_vec_at(&rules->checks, i);
        status = db_eval(rules, check->program, value, &result);
        if (status == DB_OK && result.type != DB_NULL && !result.u.basic.integer && value->type == DB_TEXT &&
            !strcmp(check->name, "enum_label") && db_enum_labels(rules->db, rules->domain_name)) {
            /* No label of an enumerated type: PostgreSQL's enum_in error. */
            sprintf(message, "invalid input value for enum %.63s: \"%.*s\"",
                    strncmp(rules->domain_name, "pg_temp_", 8) ? rules->domain_name : db_bare_name(rules->domain_name),
                    (int)(value->u.basic.text.size > 100 ? 100 : value->u.basic.text.size),
                    value->u.basic.text.data);
            status = db_fail_state(rules->db, "22P02", DB_TYPE, 0, message);
        } else if (status == DB_OK && result.type != DB_NULL && !result.u.basic.integer) {
            sprintf(message, "value for domain %.63s violates check constraint %.63s", rules->domain_name,
                    check->name);
            status = db_fail(rules->db, DB_CONSTRAINT, 0, message);
        }
    }
    clear_text_chunks(rules);
    return status;
}

static void restart_cursor(db_stmt_t *stmt)
{
    size_t i;
    release_guard(stmt);
    if (stmt->spatial_cache) db_spatial_release(stmt);
    clear_text_chunks(stmt);
    db_clear_returned(stmt);
    stmt->buffered = 0;
    stmt->batch.row_count = 0;
    stmt->state = ST_READY;
    stmt->position = stmt->matched = stmt->emitted = stmt->changes = 0;
    stmt->plain_scan = 0;
    stmt->leading_state = 0;
    stmt->order_done = 0;
    stmt->point_row = DB_NONE; stmt->cancelled = 0;
    stmt->scan_fallback = 0;
    stmt->covered_count = stmt->filtered_prefixes = 0;
    stmt->key_cursor = stmt->index_cursor = 0;
    if (stmt->point_columns) return;
    stmt->limit_left_id = 0;
    stmt->join_floor = stmt->drain_join = 0;
    stmt->join_depth = stmt->result_position = 0;
    stmt->materialized = stmt->ties_done = 0;
    memset(&stmt->page_stats, 0, sizeof(stmt->page_stats));
    memset(&stmt->search_stats, 0, sizeof(stmt->search_stats));
    memset(&stmt->sort_stats, 0, sizeof(stmt->sort_stats));
    memset(&stmt->distinct_sort_stats, 0, sizeof(stmt->distinct_sort_stats));
    memset(&stmt->group_sort_stats, 0, sizeof(stmt->group_sort_stats));
    for (i = 0; i < ds_vec_size(&stmt->joins); i++) {
        db_join_t *join;
        join = (db_join_t *)ds_vec_at(&stmt->joins, i);
        memset(&join->stats, 0, sizeof(join->stats));
        join->position = join->unmatched_position = join->stream_scans = 0;
        join->streaming = join->page_probe && (join->kind == JOIN_RIGHT || join->kind == JOIN_FULL);
        join->matched = join->extended = join->scan_only = 0;
    }
}

static void release_vectors(db_stmt_t *stmt);

/* Reset for another execution. Internal re-executions (recursive arms,
 * derived tables, set operation inputs, restarts) keep the result vectors;
 * db_reset keeps them while they take at most these bytes and a 256th of
 * the memory limit, for the next execution to fill again without
 * allocating and zeroing them, and releases larger ones (0 releases them
 * always). */
#ifndef DSADB_RESET_KEEP_BYTES
#define DSADB_RESET_KEEP_BYTES 65536
#endif

static size_t reset_keep(const db_t *db)
{
    size_t share;
    share = db->config.memory_limit / 256;
    return share < DSADB_RESET_KEEP_BYTES ? share : DSADB_RESET_KEEP_BYTES;
}

/* The bytes a statement's result vectors take, about. */
static size_t vector_bytes(const db_stmt_t *stmt)
{
    size_t i, bytes;
    for (bytes = 0, i = 0; stmt->vectors && i < stmt->vector_count; i++) {
        const db_vector_t *v;
        v = &stmt->vectors[i];
        bytes += stmt->vector_capacity * (1 + (v->integers ? sizeof(long) : 0) + (v->reals ? sizeof(double) : 0) +
                                          (v->texts ? sizeof(db_text_t) + DB_VECTOR_TEXT(v->type) : 0));
    }
    return bytes;
}

static void reset_statement(db_stmt_t *stmt, int keep)
{
    db_call_t *call;
    if (stmt == NULL) return;
    if (stmt->result_sets) {
        db_result_sets_free(stmt->db, stmt->result_sets);
        stmt->result_sets = NULL;
        stmt->result_count = stmt->result_index = stmt->result_row = 0;
    }
    for (call = stmt->psm_calls; call; call = call->next_psm) db_function_cache_free(stmt->db, call);
    restart_cursor(stmt);
    db_parallel_release(stmt);
    db_row_holder_release(stmt->db, &stmt->held);
    {
        size_t j;
        for (j = 0; j < ds_vec_size(&stmt->joins); j++)
            db_row_holder_release(stmt->db, &((db_join_t *)ds_vec_at(&stmt->joins, j))->held);
    }
    if (stmt->key_range) {
        db_free(stmt->db, stmt->probe_slots);
        stmt->probe_slots = NULL;
        stmt->key_slot_capacity = 0;
    }
    if (stmt->insert_source) reset_statement(stmt->insert_source, keep);
    memset(&stmt->batch, 0, sizeof(stmt->batch));
    if (!keep && vector_bytes(stmt) > reset_keep(stmt->db)) release_vectors(stmt);
    if (stmt->vectors) {
        stmt->batch.columns = stmt->vectors;
        stmt->batch.column_count = stmt->vector_count;
    }
}

static void stat_close(db_stmt_t *s);

void db_reset(db_stmt_t *stmt)
{
    if (stmt && stmt->stat_open) stat_close(stmt);
    reset_statement(stmt, 0);
    if (stmt) db_notify_rows_done(stmt->db, 0);
}

void db_reset_keep(db_stmt_t *stmt)
{
    reset_statement(stmt, 1);
}

void db_raw_doubles(db_stmt_t *stmt, int on)
{
    if (stmt) stmt->raw_doubles = (stmt->raw_doubles & ~DB_RAW_REALS) | (on ? DB_RAW_REALS : 0);
}

static db_status_t batch_create(db_stmt_t *stmt);

db_status_t db_raw_bits(db_stmt_t *stmt, int bits)
{
    if (!stmt || stmt->raw_doubles == bits) return DB_OK;
    stmt->raw_doubles = bits;
    /* A CALL's result sets make their vectors at each batch. */
    return stmt->vectors && !stmt->result_sets ? batch_create(stmt) : DB_OK;
}

/* Types whose vectors keep a slot a row for their text (or value). */
static int slotted(db_type_t type)
{
    return db_is_wide(type) || db_is_temporal(type) || type == DB_DOUBLE || db_is_any_interval(type);
}

/* Slots made for the other of DB_RAW_VALUES and text. */
static int slots_differ(const db_stmt_t *stmt, const db_vector_t *v)
{
    return v->texts && slotted(v->type) &&
           (v->texts[0].size == DB_RAW_CELL) != ((stmt->raw_doubles & DB_RAW_VALUES) != 0);
}

/* A vector's views, each with its slot: DB_VECTOR_TEXT bytes for text, a
 * db_value_t's for DB_RAW_VALUES. */
static db_text_t *slot_views(db_stmt_t *stmt, db_type_t type, size_t capacity)
{
    db_text_t *texts;
    char *bytes;
    size_t j, room;
    int raw;
    raw = (stmt->raw_doubles & DB_RAW_VALUES) != 0;
    room = raw ? sizeof(db_value_t) : DB_VECTOR_TEXT(type);
    texts = (db_text_t *)db_calloc(stmt->db, capacity, sizeof(*texts) + room);
    if (!texts) return NULL;
    bytes = (char *)(texts + capacity);
    for (j = 0; j < capacity; j++) {
        texts[j].data = bytes + j * room;
        if (raw) texts[j].size = DB_RAW_CELL;
    }
    return texts;
}

static void release_vectors(db_stmt_t *stmt)
{
    size_t i;
    if (stmt->vectors != NULL) {
        for (i = 0; i < stmt->vector_count; i++) {
            db_free(stmt->db, (void *)stmt->vectors[i].valid);
            db_free(stmt->db, (void *)stmt->vectors[i].integers);
            db_free(stmt->db, (void *)stmt->vectors[i].texts);
            db_free(stmt->db, (void *)stmt->vectors[i].reals);
        }
        db_free(stmt->db, stmt->vectors);
    }
    stmt->vectors = NULL;
    stmt->vector_count = stmt->vector_capacity = 0;
}

void db_set_progress_handler(db_t *db, size_t interval, db_progress_fn callback, void *user)
{
    if (!db) return;
    db->progress = interval ? callback : NULL;
    db->progress_user = user;
    db->progress_remaining = db->progress_interval = interval;
    db_progress_reconfigure(db);
}

/* Interrupt checks run for the progress handler, or for a statement
 * timeout every 4096 steps. */
void db_progress_reconfigure(db_t *db)
{
    if (db->progress) return;
    db->progress_interval = db->settings[DB_SETTING_STATEMENT_TIMEOUT] > 0 ? 4096 : 0;
    if (!db->progress_remaining || db->progress_remaining > db->progress_interval)
        db->progress_remaining = db->progress_interval;
}

int db_progress_stop(db_t *db)
{
    long limit;
    db->progress_remaining = db->progress_interval;
    limit = db->settings[DB_SETTING_STATEMENT_TIMEOUT];
    if (limit > 0) {
        unsigned long used;
        used = (unsigned long)clock() - db->statement_started;
        if ((double)used * 1000.0 / CLOCKS_PER_SEC >= (double)limit) {
            db_fail_state(db, "57014", DB_CANCELLED, 0, "canceling statement due to statement timeout");
            return 1;
        }
    }
    if (!db->progress || !db->progress(db->progress_user)) return 0;
    db_fail_state(db, "57014", DB_CANCELLED, 0, "canceling statement due to user request");
    return 1;
}

void db_cancel(db_stmt_t *stmt) { if (stmt != NULL) stmt->cancelled = 1; }

void db_finalize(db_stmt_t *stmt)
{
    db_t *db;
    db_chunk_t *chunk;
    db_chunk_t *next;
    db_program_t *program;
    size_t i;
    if (stmt == NULL) return;
    if (stmt->stat_open) stat_close(stmt);
    db = stmt->db;
    db_reset(stmt);
    release_vectors(stmt);
    db_clear_bindings(stmt);
    db_free(db, stmt->costs_text);
    stmt->costs_text = NULL;
    for (i = 0; i < 4; i++) {
        db_free(db, stmt->cql_info[i]);
        stmt->cql_info[i] = NULL;
    }
    if (stmt->mdx) db_mdx_free(stmt);
    if (stmt->insert_source && stmt->insert_source->left_derived && stmt->insert_source->left_derived->file)
        db_copy_close(stmt->db, stmt->insert_source->left_derived->file);
    db_finalize(stmt->insert_source);
    db_finalize(stmt->copy_query);
    for (i = 0; i < ds_vec_size(&stmt->programs); i++) {
        program = *(db_program_t **)ds_vec_at(&stmt->programs, i);
        if (program->regs && program->regs != (void *)program) db_free(db, program->regs);
        ds_vec_destroy(&program->code);
    }
    ds_vec_destroy(&stmt->columns); ds_vec_destroy(&stmt->projections);
    ds_vec_destroy(&stmt->targets);
    ds_vec_destroy(&stmt->write_exprs); ds_vec_destroy(&stmt->programs);
    db_free(stmt->db, stmt->case_values);
    stmt->case_values = NULL;
    stmt->case_capacity = stmt->case_depth = 0;
    ds_vec_destroy(&stmt->parameters);
    ds_vec_destroy(&stmt->groups);
    ds_vec_destroy(&stmt->aggregates);
    ds_vec_destroy(&stmt->order);
    ds_vec_destroy(&stmt->window_inputs);
    ds_vec_destroy(&stmt->windows);
    ds_vec_destroy(&stmt->window_sorts);
    ds_vec_destroy(&stmt->window_rows);
    ds_vec_destroy(&stmt->check_defs);
    ds_vec_destroy(&stmt->unique_defs);
    ds_vec_destroy(&stmt->merge_clauses);
    ds_vec_destroy(&stmt->generated_defs);
    ds_vec_destroy(&stmt->foreign_key_defs);
    ds_vec_destroy(&stmt->generated);
    {
        size_t i;
        db_table_t *t;
        for (i = 0; i < ds_vec_size(&stmt->sequences); i++) {
            t = *(db_table_t **)ds_vec_at(&stmt->sequences, i);
            if (!--t->plan_refs && t->detached) db_table_destroy(db, t);
        }
        ds_vec_destroy(&stmt->sequences);
        for (i = 0; i < ds_vec_size(&stmt->definitions); i++) {
            t = *(db_table_t **)ds_vec_at(&stmt->definitions, i);
            if (!--t->plan_refs && t->detached) db_table_destroy(db, t);
        }
        ds_vec_destroy(&stmt->definitions);
    }
    ds_vec_destroy(&stmt->checks);
    for (i = 0; i < ds_vec_size(&stmt->domain_checks); i++)
        db_finalize(((db_domain_rules_t *)ds_vec_at(&stmt->domain_checks, i))->rules);
    ds_vec_destroy(&stmt->domain_checks);
    for (i = 0; i < ds_vec_size(&stmt->domain_rules); i++)
        db_finalize(*(db_stmt_t **)ds_vec_at(&stmt->domain_rules, i));
    ds_vec_destroy(&stmt->domain_rules);
    ds_vec_destroy(&stmt->returned);
    ds_vec_destroy(&stmt->final_ids);
    db_free(db, stmt->update_cells);
    db_free(db, stmt->update_slots);
    for (i = 0; i < ds_vec_size(&stmt->outer_refs); i++)
        db_value_release(db, &((db_outer_ref_t *)ds_vec_at(&stmt->outer_refs, i))->value);
    ds_vec_destroy(&stmt->outer_refs);
    db_drop_auto_index(stmt);
    db_vector_texts_free(stmt);
    db_free(db, stmt->index_slots);
    if (stmt->rare) db_free(db, stmt->rare->list_slots);
    if (stmt->rare && stmt->rare->shapes) db_table_destroy(db, stmt->rare->shapes);
    db_free(db, stmt->like_bounds);
    db_free(db, stmt->bound_text[0]);
    db_free(db, stmt->bound_text[1]);
    db_free(db, stmt->stack);
    if (stmt->series && stmt->table==&stmt->series->schema) {
        ds_vec_destroy(&stmt->table->columns);
        stmt->table=NULL;
    }
    if (!stmt->left_derived && stmt->table != NULL) {
        stmt->table->plan_refs--;
        if ((stmt->table->detached || stmt->table->info) && !stmt->table->plan_refs) db_table_destroy(db, stmt->table);
    }
    for (i = 0; i < ds_vec_size(&stmt->joins); i++) {
        db_join_t *join;
        join = (db_join_t *)ds_vec_at(&stmt->joins, i);
        if (!join->derived && join->table) {
            join->table->plan_refs--;
            if ((join->table->detached || join->table->info) && !join->table->plan_refs) db_table_destroy(db, join->table);
        }
    }
    ds_vec_destroy(&stmt->visible);
    ds_vec_destroy(&stmt->joins);
    {
        db_derived_t *d;
        /* Referencing queries borrow earlier definitions' tables. */
        for (d = stmt->sources; d; d = d->next) {
            db_finalize(d->query);
            db_match_destroy(db, d->match);
            db_free(db, d->int_keys);
            db_free(db, d->int_bits);
        }
        for (d = stmt->sources; d; d = d->next) db_table_destroy(db, d->table);
    }
    chunk = stmt->chunks;
    while (chunk != NULL) {
        next = chunk->next;
        ds_arena_destroy(&chunk->arena, &db->context);
        db_free(db, chunk); chunk = next;
    }
    db->statements--;
    db_free(db, stmt);
}

db_status_t db_make_table(db_t *db, const char *name, const db_column_t *columns,
                            size_t width, db_table_t **out)
{
    db_table_t *table;
    db_column_t column;
    size_t i;
    db_status_t status;
    table = (db_table_t *)db_calloc(db, 1, sizeof(*table));
    if (table == NULL) return db_alloc_error(db);
    table->primary = DB_NONE;
    table->period_start = table->period_end = DB_NONE;
    ds_vec_init(&table->columns, sizeof(db_column_t), &db->context);
    ds_vec_init(&table->rows, sizeof(db_row_slot_t), &db->context);
    ds_vec_init(&table->checks, sizeof(db_check_t), &db->context);
    ds_vec_init(&table->uniques, sizeof(db_unique_t *), &db->context);
    ds_vec_init(&table->generated, sizeof(db_generated_t), &db->context);
    ds_vec_init(&table->foreign_keys, sizeof(db_foreign_key_t *), &db->context);
    ds_vec_init(&table->indexes, sizeof(db_index_t *), &db->context);
    if (db_keymap_init(&table->index, db) != DS_OK) goto failed;
    table->name = db_copy(db, name, strlen(name));
    if (table->name == NULL) goto failed;
    for (i = 0; i < width; i++) {
        column = columns[i];
        db_value_clear(&column.default_value);
        column.domain = column.sequence = NULL;
        column.name = db_copy(db, columns[i].name, strlen(columns[i].name));
        if (column.name == NULL) goto failed;
        if (columns[i].domain) column.domain = db_copy(db, columns[i].domain, strlen(columns[i].domain));
        if (db_text_default(&columns[i]))
            column.sequence = db_copy(db, columns[i].sequence, strlen(columns[i].sequence));
        if ((columns[i].domain && !column.domain) || (db_text_default(&columns[i]) && !column.sequence) ||
            ds_vec_push(&table->columns, &column) != DS_OK) {
            db_free(db, column.name);
            db_free(db, column.domain);
            db_free(db, column.sequence);
            goto failed;
        }
        if (column.has_default && !column.clock_default && !column.domain_default) {
            db_column_t *stored;
            stored = (db_column_t *)ds_vec_back(&table->columns);
            if (columns[i].default_value.type == DB_RECORD) {
                /* A composite default, the type's already: its bytes, which
                 * need no type (a snapshot's tables load before it). */
                char *bytes;
                bytes = db_copy(db, columns[i].default_value.u.basic.text.data,
                                columns[i].default_value.u.basic.text.size);
                if (!bytes) { db_table_destroy(db, table); return db_alloc_error(db); }
                stored->default_value = columns[i].default_value;
                stored->default_value.u.basic.text.data = bytes;
                continue;
            }
            status = db_copy_cell(db, stored, &columns[i].default_value, &stored->default_value);
            if (status != DB_OK) { db_table_destroy(db, table); return status; }
        }
        if (column.primary) table->primary = i;
    }
    *out = table;
    return DB_OK;
failed:
    db_table_destroy(db, table);
    return db_alloc_error(db);
}

db_status_t db_create_table(db_t *db, const char *name, const db_column_t *columns,
                            size_t width, const db_check_t *checks, size_t check_count,
                            db_table_t **out)
{
    db_table_t *table;
    db_status_t status;
    if (ds_rh_map_contains(&db->catalog, &name))
        return db_fail(db, DB_CONSTRAINT, 0, "table already exists");
    status = db_make_table(db, name, columns, width, &table);
    if (status != DB_OK) return status;
    status = db_set_checks(db, table, checks, check_count);
    if (status != DB_OK) { db_table_destroy(db, table); return status; }
    if (ds_rh_map_insert(&db->catalog, &table->name, &table) != DS_OK) {
        db_table_destroy(db, table);
        return db_alloc_error(db);
    }
    db_note_name(db, table->name);
    if (out) *out = table;
    return DB_OK;
}

static void rows_destroy(db_t *db, ds_vec_t *rows, size_t width)
{
    size_t i;
    db_value_t *row;
    for (i = 0; i < ds_vec_size(rows); i++) {
        row = *(db_value_t **)ds_vec_at(rows, i);
        db_row_destroy(db, row, width);
    }
    ds_vec_destroy(rows);
}

/* Text borrows the batch buffer until the caller copies the cell. */
db_status_t db_vector_cell(db_t *db, const db_vector_t *v, size_t i, db_value_t *out)
{
    db_value_clear(out);
    if (!v->valid[i]) return DB_OK;
    if (!db_is_string(v->type) && v->texts && v->texts[i].size == DB_RAW_CELL) {
        /* DB_RAW_VALUES: the value, of the column's type as its text
         * would have been read. */
        memcpy(out, v->texts[i].data, sizeof(*out));
        if (out->type != v->type && out->type != DB_NULL) db_widen(out, v->type);
        return DB_OK;
    }
    out->type = v->type;
    if (db_is_string(v->type)) out->u.basic.text = v->texts[i];
    else if (db_is_temporal(v->type))
        return db_parse_temporal(db, v->texts[i].data, v->texts[i].size, v->type, 0, out);
    else if (db_is_wide(v->type))
        return db_parse_number(db, v->texts[i].data, v->texts[i].size, 0, v->type, 0, out);
    else if (v->type == DB_DOUBLE && v->reals) out->u.real = v->reals[i];   /* db_raw_doubles */
    else if (v->type == DB_DOUBLE)
        return db_parse_double(db, v->texts[i].data, v->texts[i].size, 0, out);
    else if (v->type == DB_INTERVAL)
        return db_pgi_parse(db, v->texts[i].data, v->texts[i].size, 0, 6, 0, out);
    else if (db_is_interval(v->type))
        return db_parse_interval(db, v->texts[i].data, v->texts[i].size,
                                 v->type == DB_INTERVAL_YM ? DB_QUALIFIER(DB_FIELD_YEAR, DB_FIELD_MONTH) :
                                                             DB_QUALIFIER(DB_FIELD_DAY, DB_FIELD_SECOND), 0, out);
    else out->u.basic.integer = v->integers[i];
    return DB_OK;
}

/* Room in a table's primary key map for needed keys. A robin-hood
 * insertion shifts the run of entries after its slot, and the runs grow
 * long as the map fills: grow it once it is five eighths full (the map
 * itself waits for seven eighths). Near the memory budget, settle for the
 * map's own limit. */
static int reserve_keys(db_t *db, db_table_t *t, size_t needed)
{
    size_t capacity, roomy, held;
    ds_rh_map_t *map;
    /* Keys in order go to runs, which grow as they need; the map's share
     * is reserved early. */
    held = db_keymap_size(&t->index);
    map = db_keymap_map(&t->index, needed > held ? needed - held : 0, &needed);
    if (!needed) return 1;
    capacity = ds_rh_map_capacity(map);
    if (needed <= capacity / 8 * 5) return 1;
    roomy = needed < DB_NONE / 2 ? needed + needed / 2 : needed;
    if (ds_rh_map_reserve(map, roomy) == DS_OK) return 1;
    if (needed <= capacity - capacity / 8) {
        /* No room to grow early: the map still takes the key. */
        db_clear_error(db);
        return 1;
    }
    if (db->allocation_error != DB_LIMIT || roomy == needed) return 0;
    return ds_rh_map_reserve(map, needed) == DS_OK;
}

/* Grow a table's row vector geometrically, so that single-row INSERTs do
 * not copy the whole vector each time. Near the memory budget, settle for
 * the exact size. */
static int reserve_rows(db_t *db, db_table_t *t, size_t needed)
{
    size_t capacity;
    capacity = ds_vec_capacity(&t->rows);
    if (needed <= capacity) return 1;
    capacity = capacity < DB_NONE / 3 ? capacity + capacity / 2 : needed;
    if (capacity < needed) capacity = needed;
    if (capacity < 8) capacity = 8;
    if (ds_vec_reserve(&t->rows, capacity) == DS_OK) return 1;
    if (capacity == needed || db->allocation_error != DB_LIMIT) return 0;
    return ds_vec_reserve(&t->rows, needed) == DS_OK;
}

int db_reserve_rows(db_t *db, db_table_t *t, size_t needed)
{
    return reserve_rows(db, t, needed);
}

int db_reserve_keys(db_t *db, db_table_t *t, size_t needed)
{
    return reserve_keys(db, t, needed);
}

/* SELECT CAST((text) AS type) for an expression default. */
static db_status_t default_select(db_t *db, const db_column_t *col, int cast, db_sql_text_t *b)
{
    memset(b, 0, sizeof(*b));
    b->db = db;
    db_sql_put(b, cast ? "SELECT CAST((" : "SELECT (");
    db_sql_put(b, col->sequence);
    db_sql_put(b, ")");
    if (cast) {
        db_sql_put(b, " AS ");
        db_sql_column_type(b, col);
        db_sql_put(b, ")");
    }
    if (b->failed || !b->data) {
        db_free(db, b->data);
        b->data = NULL;
        return db_alloc_error(db);
    }
    return DB_OK;
}

static db_status_t default_row(db_t *db, const db_batch_t *b, size_t r, void *user)
{
    db_value_t *out, v;
    db_status_t status;
    out = (db_value_t *)user;
    status = db_vector_cell(db, &b->columns[0], r, &v);
    if (status != DB_OK) return status;
    if (db_is_string(v.type)) {
        char *copy;
        copy = db_copy(db, v.u.basic.text.data, v.u.basic.text.size);
        if (!copy) return db_alloc_error(db);
        v.u.basic.text.data = copy;
    }
    db_value_release(db, out);
    *out = v;
    return DB_OK;
}

db_status_t db_default_text_value(db_t *db, const char *owner, const db_column_t *col, db_value_t *out)
{
    db_sql_text_t b;
    db_scope_t scope;
    db_status_t status;
    db_value_clear(out);
    status = default_select(db, col, 1, &b);
    if (status != DB_OK) return status;
    if (owner) db_scope_enter(db, &scope, owner);
    status = db_sql_run_text(db, &b, 0, default_row, out);
    if (owner) db_scope_leave(db, &scope);
    db_free(db, b.data);
    if (status != DB_OK) db_value_release(db, out);
    return status;
}

db_status_t db_default_check(db_t *db, const db_column_t *col)
{
    db_sql_text_t b;
    db_stmt_t *probe;
    db_status_t status;
    int type;
    status = default_select(db, col, 0, &b);
    if (status != DB_OK) return status;
    probe = NULL;
    status = db_prepare(db, b.data, &probe);
    db_free(db, b.data);
    if (status == DB_OK && col->type != DB_NULL) {
        type = (int)db_column_type(probe, 0);
        if (type != DB_NULL && !db_can_store_type(type, (int)col->type) &&
            db_convert_allowed(probe, type, col) != DB_OK) {
            db_clear_error(db);
            status = db_fail_state(db, "42804", DB_TYPE, 0, "the default expression's type does not convert to "
                                   "the column's type");
        }
    }
    db_finalize(probe);
    return status;
}

db_status_t db_expression_value(db_stmt_t *s, const db_column_t *col, db_value_t *out)
{
    const db_column_t *first;
    db_value_t owned;
    size_t i, width;
    db_status_t status;
    if (s->rare && s->rare->default_programs && s->table) {
        first = (const db_column_t *)ds_vec_data(&s->table->columns);
        width = ds_vec_size(&s->table->columns);
        for (i = 0; i < width && col != first + i; i++) continue;
        if (i < width && s->rare->default_programs[i]) return db_eval(s, s->rare->default_programs[i], NULL, out);
    }
    /* No program for it here: the text alone, its value kept by the statement. */
    status = db_default_text_value(s->db, s->table ? s->table->name : NULL, col, &owned);
    if (status != DB_OK) return status;
    *out = owned;
    if (db_is_string(owned.type)) {
        char *kept;
        kept = (char *)db_text_alloc(s, owned.u.basic.text.size + 1);
        if (kept) memcpy(kept, owned.u.basic.text.data, owned.u.basic.text.size);
        out->u.basic.text.data = kept;
        db_value_release(s->db, &owned);
        if (!kept) return db_alloc_error(s->db);
    }
    return DB_OK;
}

db_status_t db_computed_default(db_stmt_t *s, const db_column_t *col, db_value_t *out)
{
    if (db_expression_default(col)) return db_expression_value(s, col, out);
    if (db_sequence_default(col)) {
        db_table_t **found;
        const char *key;
        key = col->sequence;
        found = (db_table_t **)ds_rh_map_get(&s->db->catalog, &key);
        if (!found || !(*found)->sequence) return db_fail(s->db, DB_NOT_FOUND, 0, "unknown sequence");
        return db_sequence_next(s->db, *found, (*found)->sequence, out);
    }
    if (db_uuid_default(col)) return db_uuid_value(s, out);
    if (db_uuid_time_default(col)) return db_uuid_v1_value(s, out);
    *out = db_clock_value(s->db, col->type, s->clock_value);
    return DB_OK;
}

static int derived_reads_table(const db_derived_t *d, const db_table_t *table, int depth);

/* Whether a statement may read table: itself, its joins, its derived
 * tables and subqueries, recursively; a set operation, a view, a
 * recursive query or a pattern match counts as reading it. */
static int statement_reads_table(const db_stmt_t *s, const db_table_t *table, int depth)
{
    const db_derived_t *d;
    const db_join_t *join;
    size_t i;
    if (!s) return 0;
    if (depth > 64 || s->compound || s->table == table) return 1;
    for (i = 0; i < ds_vec_size(&s->joins); i++) {
        join = (const db_join_t *)ds_vec_at((ds_vec_t *)&s->joins, i);
        if (join->table == table || (join->derived && derived_reads_table(join->derived, table, depth + 1)))
            return 1;
    }
    if (s->left_derived && derived_reads_table(s->left_derived, table, depth + 1)) return 1;
    for (d = s->sources; d; d = d->next)
        if (derived_reads_table(d, table, depth + 1)) return 1;
    return 0;
}

static int derived_reads_table(const db_derived_t *d, const db_table_t *table, int depth)
{
    /* A file's rows (COPY): its query only declares the columns. */
    if (d->file) return 0;
    if (d->view_key || d->match || d->reach || d->recursive || d->table == table) return 1;
    return d->query ? statement_reads_table(d->query, table, depth) : 0;
}

/* A paged INSERT past paged_statement_rows rows under memory pressure
 * (paged_statement_batches) stages the rows it holds and goes on: its
 * keys are then the index's to find. Its source must not read the table,
 * which would see the staged rows. */
static int insert_batches(db_stmt_t *stmt, db_table_t *table)
{
    return stmt->kind == ST_INSERT && stmt->db->writer && table->disk && !stmt->upsert && !stmt->returning &&
           stmt->db->settings[DB_SETTING_PAGED_STATEMENT_ROWS] &&
           (!stmt->insert_source || !statement_reads_table(stmt->insert_source, table, 0));
}

/* COPY ... FROM's file, when the INSERT's source is the derived table
 * that reads it (a foreign table's is read whole). */
static db_copy_t *copy_file(db_stmt_t *source)
{
    db_derived_t *d;
    d = source->left_derived;
    return d && d->file && !d->file->foreign ? d->file : NULL;
}

static db_status_t fetch_batch(db_stmt_t *stmt, const db_batch_t **out);

/* A query run whole, its rows kept for db_next: it holds no table in
 * place while what reads its rows runs a BEFORE trigger's or a function's
 * change between them (the guard of check_execution). */
static db_status_t execute_kept(db_stmt_t *q, const db_temporal_t *clock)
{
    const db_batch_t *batch;
    db_status_t status;
    status = db_execute_at(q, clock);
    while (status == DB_OK && (status = fetch_batch(q, &batch)) == DB_ROW) status = db_buffer_batch(q, batch);
    if (status == DB_DONE) status = DB_OK;
    if (status != DB_OK) return status;
    q->buffered = 1;
    q->state = ST_RUNNING;
    return DB_OK;
}

/* Whether a change reads its query's rows whole first: its BEFORE row
 * triggers run functions, which may change data between the rows. -1 on
 * an error. (A function its query calls reads that query's own copies:
 * parse_snapshot.) */
static int keeps_rows(db_stmt_t *stmt)
{
    return db_trigger_before_function(stmt);
}

/* The INSERT's source run, a COPY's file read copy_rows rows at a time. */
static db_status_t source_start(db_stmt_t *stmt, db_copy_t **copy)
{
    db_status_t status;
    int keep;
    *copy = copy_file(stmt->insert_source);
    if (*copy) (*copy)->piece_rows = (size_t)stmt->db->settings[DB_SETTING_COPY_ROWS];
    /* Its rows reach insert_rows as values, not text read back. */
    status = db_raw_bits(stmt->insert_source, DB_RAW_REALS | DB_RAW_VALUES);
    if (status != DB_OK) return status;
    keep = *copy ? 0 : keeps_rows(stmt);
    if (keep < 0) return stmt->db->error.code;
    return keep ? execute_kept(stmt->insert_source, &stmt->clock_value) :
                  db_execute_at(stmt->insert_source, &stmt->clock_value);
}

/* The source's next batch: past its last, while a COPY's file goes on,
 * the source runs again for the next rows, the last ones let go. */
static db_status_t source_next(db_stmt_t *stmt, db_copy_t *copy, const db_batch_t **batch)
{
    db_status_t status;
    status = db_next(stmt->insert_source, batch);
    while (status == DB_DONE && copy && copy->more) {
        clear_source(stmt->db, stmt->insert_source->left_derived);
        db_reset_keep(stmt->insert_source);
        status = db_execute_at(stmt->insert_source, &stmt->clock_value);
        if (status == DB_OK) status = db_next(stmt->insert_source, batch);
    }
    return status;
}

static int insert_batch_due(db_stmt_t *stmt, size_t held)
{
    db_t *db;
    db = stmt->db;
    return held >= (size_t)db->settings[DB_SETTING_PAGED_STATEMENT_ROWS] &&
           (db->settings[DB_SETTING_PAGED_STATEMENT_BATCHES] == STATEMENT_BATCHES_ALWAYS ||
            db->used >= db->config.memory_limit / 4);
}

static db_status_t stage_insert_batch(db_stmt_t *stmt, db_table_t *table, ds_vec_t *pending, size_t *staged)
{
    db_t *db;
    db_status_t status;
    size_t count, width, i;
    db = stmt->db;
    count = ds_vec_size(pending);
    if (ds_vec_size(&table->uniques)) {
        status = db_paged_check_uniques(stmt, pending);
        if (status != DB_OK) return status;
    }
    if (count > DB_ROW_ID_MAX - table->last_id) return db_fail(db, DB_LIMIT, 0, "row count overflow");
    status = db_paged_insert_part(stmt, pending);
    if (status != DB_OK) return status;
    *staged += count;
    width = ds_vec_size(&table->columns);
    for (i = 0; i < count; i++) db_row_destroy(db, *(db_value_t **)ds_vec_at(pending, i), width);
    ds_vec_clear(pending);
    return DB_OK;
}

static db_status_t insert_rows(db_stmt_t *stmt, db_table_t *table, db_change_t *record)
{
    db_t *db;
    ds_vec_t pending;
    ds_rh_map_t keys;
    ds_rh_map_config_t config;
    db_value_t *row;
    db_value_t value;
    db_column_t *column;
    const db_target_t *targets;
    size_t slot;
    db_program_t *program;
    db_status_t status;
    ds_status_t ds_status;
    size_t width;
    size_t count;
    size_t i;
    size_t j;
    size_t position;
    size_t published;
    const db_batch_t *batch;
    const db_vector_t *vector;
    size_t source_row, default_count;
    size_t defaults[DB_MAX_COLUMNS];
    /* A sequence default's sequence, found once for the statement's rows
     * (a SERIAL's: DROP SEQUENCE refuses one a default draws from). */
    db_table_t *drawn[DB_MAX_COLUMNS];
    unsigned char supplied[DB_MAX_COLUMNS];
    db_key_t key, next_key;
    size_t staged, mark;
    int single, batches, deferred, upserting, nulled, omitted;
    db_upsert_t upsert;
    db_copy_t *copy;
    db = stmt->db;
    staged = mark = 0;
    copy = NULL;
    upserting = stmt->upsert && !db->writer;
    upsert.per_row = 0;
    if (upserting && db_upsert_start(stmt, &upsert) != DB_OK) return db->error.code;
    batches = insert_batches(stmt, table);
    /* An upsert's rows that update keep their generated cells: those of
     * the rows it inserts are computed there (db_upsert_defers). */
    deferred = db_upsert_defers(stmt);
    if (table->has_key_high) next_key = table->key_high;
    else memset(&next_key, 0, sizeof(next_key));
    width = ds_vec_size(&table->columns);
    count = stmt->default_values ? 1 : ds_vec_size(&stmt->write_exprs) / stmt->insert_width;
    batch = NULL;
    source_row = 0;
    targets = (const db_target_t *)ds_vec_data(&stmt->targets);
    memset(supplied, 0, sizeof(supplied));
    for (j = 0; j < stmt->insert_width; j++) supplied[targets ? targets[j].column : j] = 1;
    default_count = 0;
    omitted = 0;
    for (j = 0; j < width; j++) {
        column = (db_column_t *)ds_vec_at(&table->columns, j);
        if (!supplied[j] && column->has_default) {
            drawn[default_count] = NULL;
            if (db_sequence_default(column)) {
                db_table_t **found;
                const char *key;
                key = column->sequence;
                found = (db_table_t **)ds_rh_map_get(&db->catalog, &key);
                if (found && (*found)->sequence) drawn[default_count] = *found;
            }
            defaults[default_count++] = j;
        }
        /* A NOT NULL column left without a value: a BEFORE trigger
         * may yet fill it. */
        else if (!supplied[j] && column->not_null && !(stmt->auto_key && j == table->primary) &&
                 !(stmt->identity_fill && table->identity && j == table->identity_column) &&
                 !db_is_generated(table, j))
            omitted = 1;
    }
    ds_vec_init(&pending, sizeof(db_value_t *), &db->context);
    memset(&keys, 0, sizeof(keys));
    status = DB_OK; published = 0;
    /* One row cannot repeat a key of the same statement: no key set. */
    single = !stmt->insert_source && count == 1;
    if (!single) {
        db_key_config(db,&config);
        if (ds_rh_map_init(&keys, &config, 0) != DS_OK) { status = db_alloc_error(db); goto done; }
    }
    if (stmt->insert_source && stmt->kind == ST_INSERT) {
        status = source_start(stmt, &copy);
        if (status != DB_OK) goto done;
        for (j = 0; j < stmt->insert_width; j++) {
            slot = targets ? targets[j].column : j;
            column = (db_column_t *)ds_vec_at(&table->columns, slot);
            vector = &stmt->insert_source->vectors[j];
            if (vector->type != DB_NULL && !db_can_store_type(vector->type,column->type)) {
                status = db_fail(db, DB_TYPE, 0, "SELECT type differs from INSERT target");
                goto done;
            }
        }
    }
    for (i = 0; ; i++) {
        if (DB_INTERRUPTED(db)) { status = DB_CANCELLED; goto done; }
        if (stmt->insert_source) {
            if (!batch || source_row == batch->row_count) {
                status = source_next(stmt, copy, &batch);
                if (status == DB_DONE) { status = DB_OK; break; }
                if (status != DB_ROW) goto done;
                source_row = 0;
            }
        } else if (i == count) break;
        row = (db_value_t *)db_calloc(db, width, sizeof(*row));
        if (row == NULL) { status = db_alloc_error(db); goto done; }
        if (ds_vec_push(&pending, &row) != DS_OK) {
            db_free(db, row); status = db_alloc_error(db); goto done;
        }
        /* A NULL for a NOT NULL column stays until the row is whole: its
         * BEFORE triggers may yet fill it (db_not_null_row). */
        nulled = 0;
        for (j = 0; j < default_count; j++) {
            slot = defaults[j];
            column = (db_column_t *)ds_vec_at(&table->columns, slot);
            if (drawn[j]) {
                status = db_sequence_next(db, drawn[j], drawn[j]->sequence, &value);
                if (status != DB_OK) goto done;
            } else if (column->clock_default) {
                status = db_computed_default(stmt, column, &value);
                if (status != DB_OK) goto done;
            } else value = column->default_value;
            if (value.type == DB_NULL && column->not_null) { nulled = 1; continue; }
            status = db_copy_cell(db, column, &value, &row[slot]);
            if (status != DB_OK) goto done;
        }
        for (j = 0; j < stmt->insert_width; j++) {
            slot = targets == NULL ? j : targets[j].column;
            if (batch) {
                status = db_vector_cell(db, &batch->columns[j], source_row, &value);
                if (status != DB_OK) goto done;
            } else {
                program = *(db_program_t **)ds_vec_at(&stmt->programs, i * stmt->insert_width + j);
                status = db_eval(stmt, program, NULL, &value);
                if (status != DB_OK) goto done;
            }
            column = (db_column_t *)ds_vec_at(&table->columns, slot);
            /* A generated column's DEFAULT: computed below, NOT NULL then. */
            if (ds_vec_size(&table->generated) && db_is_generated(table, slot)) continue;
            status = db_default_marked(stmt, column, &value);
            if (status != DB_OK) goto done;
            if (stmt->default_key && slot == table->primary && value.type == DB_NULL &&
                value.zone == DB_DEFAULT_KEY) {
                /* After every key stored so far, this statement's included. */
                if (table->has_key_high && db_key_compare(&table->key_high, &next_key) > 0)
                    next_key = table->key_high;
                status = db_next_key(db, table, &next_key, &value);
                if (status != DB_OK) goto done;
                row[slot] = value;
                continue;
            }
            if (value.type == DB_NULL && column->not_null) { nulled = 1; continue; }
            status = db_copy_cell(db, column, &value, &row[slot]);
            if (status != DB_OK) goto done;
        }
        if (batch) source_row++;
        if (stmt->default_key && row[table->primary].type != DB_NULL) {
            /* A DEFAULT key of a later row comes after this row's. */
            db_key_t given;
            db_primary_key(&row[table->primary], &given);
            if (db_key_compare(&given, &next_key) > 0) next_key = given;
        }
        if (stmt->identity_fill) {
            column = (db_column_t *)ds_vec_at(&table->columns, table->identity_column);
            db_value_release(db, &row[table->identity_column]);
            status = db_sequence_next(db, table, table->identity, &value);
            if (status == DB_OK) status = db_copy_cell(db, column, &value, &row[table->identity_column]);
            if (status != DB_OK) goto done;
        }
        if (stmt->auto_key) {
            /* After any key stored meanwhile (a BEFORE trigger's INSERT). */
            if (table->has_key_high && db_key_compare(&table->key_high, &next_key) > 0) next_key = table->key_high;
            status = db_next_key(db, table, &next_key, &value);
            if (status != DB_OK) goto done;
            row[table->primary] = value;
        }
        if (stmt->triggers) {
            status = db_trigger_before_row_skip(stmt, DB_EVENT_INSERT, NULL, NULL, row);
            if (status == DB_DONE) {
                /* A trigger left the row out. */
                ds_vec_pop(&pending, NULL);
                db_row_destroy(db, row, width);
                status = DB_OK;
                continue;
            }
            if (status != DB_OK) goto done;
        }
        if (ds_vec_size(&stmt->generated) && !deferred) {
            status = db_generate(stmt, row);
            if (status != DB_OK) goto done;
        }
        if (nulled || omitted || stmt->triggers) {
            status = db_not_null_row(stmt, table, row);
            if (status != DB_OK) goto done;
        }
        /* CHECK sees the proposed row before conflict handling. */
        if (DB_HAS_CHECKS(stmt)) {
            status = db_check_row(stmt, row);
            if (status != DB_OK) goto done;
        }
        if (stmt->upsert) {
            /* With BEFORE trigger functions, each row as it comes, before
             * the next one's triggers, as PostgreSQL's; the source is read
             * whole then (keeps_rows), else the rows wait for its end. */
            if (upsert.per_row) {
                status = db_upsert_row(stmt, (db_value_t **)ds_vec_back(&pending), deferred, &upsert);
                if (status != DB_OK) goto done;
            }
            continue;
        }
        if (table->primary != DB_NONE) {
            db_primary_key(&row[table->primary],&key);
            if (db->writer && table->disk) {
                int found;
                status = db_paged_conflict(stmt, row, &found);
                if (status != DB_OK) goto done;
                if (found) {
                    if (stmt->skip_conflict && (!stmt->conflict_count || !stmt->conflict_unique)) {
                        ds_vec_pop(&pending, NULL);
                        db_row_destroy(db, row, width);
                        continue;
                    }
                    status = db_primary_violation(db, table, &row[table->primary]);
                    goto done;
                }
            }
            if (db_keymap_contains(&table->index, &key) || (!single && ds_rh_map_contains(&keys, &key))) {
                /* DO NOTHING skips the row when the key is its arbiter. */
                if (stmt->skip_conflict && (!stmt->conflict_count || !stmt->conflict_unique)) {
                    ds_vec_pop(&pending, NULL);
                    db_row_destroy(db, row, width);
                    continue;
                }
                status = db_primary_violation(db, table, &row[table->primary]);
                goto done;
            }
            if (!single && ds_rh_map_insert(&keys, &key, &i) != DS_OK) { status = db_alloc_error(db); goto done; }
        }
        if (batches && insert_batch_due(stmt, ds_vec_size(&pending))) {
            if (!staged) mark = db_paged_pending(db);
            status = stage_insert_batch(stmt, table, &pending, &staged);
            if (status != DB_OK) goto done;
            if (!single) ds_rh_map_clear(&keys);
        }
    }
    if (stmt->upsert) {
        if (db->writer) status = db_paged_upsert(stmt, &pending);
        else {
            for (i = 0; !upsert.per_row && status == DB_OK && i < ds_vec_size(&pending); i++)
                status = db_upsert_row(stmt, (db_value_t **)ds_vec_at(&pending, i), deferred, &upsert);
            upserting = 0;
            status = db_upsert_end(stmt, &upsert, status);
        }
        goto done;
    }
    if (ds_vec_size(&table->uniques)) {
        status = db->writer && table->disk ? db_paged_check_uniques(stmt, &pending) :
                 db_unique_check(db, table, &pending, !stmt->skip_conflict ? 0 : !stmt->conflict_count ? 1 :
                                 stmt->conflict_unique ? (int)stmt->conflict_unique + 1 : 0);
        if (status != DB_OK) goto done;
    }
    count = ds_vec_size(&pending);
    if (!count) {
        if (staged && !db->transaction) status = db_finish_transaction(db);
        if (status == DB_OK && staged) stmt->changes = staged;
        goto done;
    }
    if (count > DB_ROW_ID_MAX - table->last_id || count > DB_NONE - ds_vec_size(&table->rows)) {
        status = db_fail(db, DB_LIMIT, 0, "row count overflow"); goto done;
    }
    /* Evaluate RETURNING before publishing, so its errors abort the write. */
    for (i = 0; stmt->returning && i < count; i++) {
        if (DB_INTERRUPTED(db)) { status = DB_CANCELLED; goto done; }
        stmt->left_id = table->last_id + 1 + i;
        status = db_return_row(stmt, *(db_value_t **)ds_vec_at(&pending, i));
        if (status != DB_OK) goto done;
    }
    if (db->writer && table->disk) {
        status = db_paged_insert(stmt, &pending);
        if (status == DB_OK) stmt->changes += staged;
        goto done;
    }
    position = ds_vec_size(&table->rows);
    /* Rows its triggers' statements stored meanwhile come before. */
    if (record) record->first = position;
    if (!reserve_rows(db, table, position + count) ||
        (table->primary != DB_NONE && !reserve_keys(db, table, db_keymap_size(&table->index) + count))) {
        status = db_alloc_error(db); goto done;
    }
    status = db_unique_reserve(db, table, count);
    if (status != DB_OK) goto done;
    /* No allocations after reservation. Roll back unexpected index errors. */
    if (table->primary != DB_NONE) {
        for (i = 0; i < count; i++) {
            row = *(db_value_t **)ds_vec_at(&pending, i);
            db_primary_key(&row[table->primary],&key);
            j = position + i;
            ds_status = db_keymap_insert(&table->index, &key, j);
            if (ds_status != DS_OK) {
                /* A run of keys may need memory; what was put in comes out below. */
                status = ds_status == DS_ERR_ALLOC ? db_alloc_error(db) :
                         db_fail(db, DB_ERROR, 0, "reserved index insertion failed");
                goto done;
            }
            db_note_key(db, table, &key);
            published++;
        }
    }
    if (ds_vec_resize(&table->rows, position + count, NULL) != DS_OK) {
        status = db_fail(db, DB_ERROR, 0, "reserved row insertion failed"); goto done;
    }
    for (i = 0; i < count; i++) {
        db_row_slot_t *slot;
        slot = db_slot(table, position + i);
        slot->stored = *(db_value_t **)ds_vec_at(&pending, i);
        slot->id = ++table->last_id;
        db_unique_publish(db, table, slot->stored, position + i);
    }
    stmt->changes = count;
    if (stmt->kind == ST_CREATE || db->transaction || db->live != NULL) {
        /* Later updates in this transaction may replace these row slots.
         * The journal keeps a view of the values as originally inserted. */
        record->items = pending;
        ds_vec_init(&pending, sizeof(db_value_t *), &db->context);
    } else ds_vec_clear(&pending);
done:
    if (upserting) status = db_upsert_end(stmt, &upsert, status);
    if (stmt->insert_source) db_reset(stmt->insert_source);
    if (copy) db_copy_close(db, copy);
    /* A failed batch, or the source failing past one, takes back them all. */
    if (status != DB_OK && staged) db_paged_undo(db, mark);
    if (status != DB_OK && published != 0) {
        for (i = 0; i < published; i++) {
            row = *(db_value_t **)ds_vec_at(&pending, i);
            db_primary_key(&row[table->primary],&key);
            db_keymap_remove(&table->index, &key, NULL);
        }
    }
    rows_destroy(db, &pending, width);
    if (!single) ds_rh_map_destroy(&keys);
    return status;
}

/* Keep the names visible at CREATE until the journal has been encoded.
 * Later ALTER statements can change the same table in this transaction. */
static db_status_t journal_create(db_stmt_t *s, db_change_t *change, int journaled)
{
    size_t i, width, check_count;
    db_column_t *column;
    db_check_t checks[DB_MAX_CHECKS];
    db_check_def_t *def;
    db_status_t status;
    width = ds_vec_size(&s->columns);
    if (s->sequence_def && !width) {
        /* CREATE SEQUENCE: a catalog entry with no columns or rows. */
        status = db_create_sequence(s->db, s->table_name, s->sequence_def, &change->table);
        if (status == DB_OK) change->name = change->table->name;
        /* CREATE TEMP SEQUENCE: the session's, never stored. */
        if (status == DB_OK && s->temporary) {
            change->table->temporary = s->temporary;
            s->db->session_temporaries = 1;
        }
        return status;
    }
    check_count = ds_vec_size(&s->check_defs);
    for (i = 0; i < check_count; i++) {
        def = (db_check_def_t *)ds_vec_at(&s->check_defs, i);
        checks[i].name = def->name;
        checks[i].text = def->text;
        checks[i].separate_wal = 0;
    }
    if (journaled) {
        ds_vec_init(&change->items, sizeof(char *), &s->db->context);
        if (ds_vec_resize(&change->items, width, NULL) != DS_OK)
            return db_alloc_error(s->db);
    }
    /* CREATE AS publishes only after all lazy catalog reads have finished. */
    if (s->insert_source)
        status = db_make_table(s->db, s->table_name, (const db_column_t *)ds_vec_data(&s->columns),
                               width, &change->table);
    else
        status = db_create_table(s->db, s->table_name, (const db_column_t *)ds_vec_data(&s->columns),
                                 width, checks, check_count, &change->table);
    if (status == DB_OK) {
        change->table->temporary = s->temporary;
        change->table->on_commit_delete = s->temporary && s->on_commit_delete;
        if (s->temporary) s->db->session_temporaries = 1;
    }
    if (status == DB_OK && (s->primary_name || s->period_name)) {
        if (s->primary_name)
            change->table->primary_name = db_copy(s->db, s->primary_name, strlen(s->primary_name));
        if (s->period_name) {
            change->table->period_name = db_copy(s->db, s->period_name, strlen(s->period_name));
            change->table->period_start = s->period_start;
            change->table->period_end = s->period_end;
        }
        if ((s->primary_name && !change->table->primary_name) || (s->period_name && !change->table->period_name)) {
            status = db_alloc_error(s->db);
            ds_rh_map_remove(&s->db->catalog, &change->table->name, NULL);
            db_table_destroy(s->db, change->table);
        }
    }
    for (i = 0; status == DB_OK && i < ds_vec_size(&s->unique_defs); i++) {
        db_unique_def_t *u;
        u = (db_unique_def_t *)ds_vec_at(&s->unique_defs, i);
        if (u->index_kind == 1) {
            /* A MySQL INDEX or KEY: a secondary index. */
            db_index_t *ix;
            db_index_options_t options;
            if (u->cloned) options = u->options;
            else db_index_default_options(s->db, u->method, &options);
            status = ds_vec_reserve(&change->table->indexes, ds_vec_size(&change->table->indexes) + 1) == DS_OK ?
                     db_index_new(s->db, change->table, u->name, u->index, u->count, &options, &ix) :
                     db_alloc_error(s->db);
            if (status == DB_OK) ds_vec_push(&change->table->indexes, &ix);
        } else
        status = db_unique_add_including(s->db, change->table, u->name, u->index, u->count, u->include_index,
                                         u->include_count, u->nulls_not_distinct | (u->primary << 2) |
                                         (u->overlaps || u->exclusion ? 8 : 0) | (u->index_kind == 2 ? 2 : 0) |
                                         (u->deferrable << 4) | (u->initially_deferred << 5));
        if (status == DB_OK && u->exclusion)
            db_unique_exclusion(*(db_unique_t **)ds_vec_back(&change->table->uniques), u->exclude, u->exclusion);
        if (status != DB_OK && !s->insert_source) {
            ds_rh_map_remove(&s->db->catalog, &change->table->name, NULL);
            db_table_destroy(s->db, change->table);
        } else if (status != DB_OK) db_table_destroy(s->db, change->table);
    }
    for (i = 0; status == DB_OK && i < ds_vec_size(&s->generated_defs); i++) {
        db_generated_def_t *gen;
        db_generated_t stored;
        gen = (db_generated_def_t *)ds_vec_at(&s->generated_defs, i);
        stored.column = gen->column;
        stored.text = db_copy(s->db, gen->text, strlen(gen->text));
        if (!stored.text || ds_vec_push(&change->table->generated, &stored) != DS_OK) {
            db_free(s->db, stored.text);
            status = db_alloc_error(s->db);
            ds_rh_map_remove(&s->db->catalog, &change->table->name, NULL);
            db_table_destroy(s->db, change->table);
        }
    }
    if (status == DB_OK && ds_vec_size(&s->foreign_key_defs)) {
        status = db_attach_foreign_keys(s, change->table);
        if (status != DB_OK) {
            ds_rh_map_remove(&s->db->catalog, &change->table->name, NULL);
            db_table_destroy(s->db, change->table);
        }
    }
    if (status == DB_OK && s->sequence_def && s->identity_column != DB_NONE) {
        db_table_t *t;
        t = change->table;
        t->identity = (db_sequence_t *)db_calloc(s->db, 1, sizeof(*t->identity));
        status = t->identity ? db_sequence_define(s->db, t->identity, s->sequence_def, NULL) : db_alloc_error(s->db);
        t->identity_column = s->identity_column;
        t->identity_always = s->identity_always;
        if (status != DB_OK) {
            ds_rh_map_remove(&s->db->catalog, &t->name, NULL);
            db_table_destroy(s->db, t);
        }
    }
    for (i = 0; status == DB_OK && !s->insert_source && i < width; i++) {
        status = db_domain_inherit(s->db, (db_column_t *)ds_vec_at(&change->table->columns, i));
        if (status != DB_OK) {
            ds_rh_map_remove(&s->db->catalog, &change->table->name, NULL);
            db_table_destroy(s->db, change->table);
        }
    }
    if (status != DB_OK) {
        if (journaled) ds_vec_destroy(&change->items);
        return status;
    }
    change->name = change->table->name;
    if (journaled) for (i = 0; i < width; i++) {
        column = (db_column_t *)ds_vec_at(&change->table->columns, i);
        *(char **)ds_vec_at(&change->items, i) = column->name;
    }
    return DB_OK;
}

/* Privileges follow their objects: dropping one revokes them, renaming
 * one or its column carries them along, in the same transaction as the
 * change (grants_need says which changes, before they run). */
static int temporary_only(db_stmt_t *stmt);

static int grants_need(db_stmt_t *stmt)
{
    if (stmt->kind != ST_DROP && stmt->kind != ST_RENAME_TABLE && stmt->kind != ST_RENAME_COLUMN &&
        stmt->kind != ST_DROP_COLUMN) return 0;
    return stmt->table_name && !stmt->drop_schema && !temporary_only(stmt) && db_auth_present(stmt->db);
}

static db_status_t grants_follow(db_stmt_t *stmt)
{
    const char *key;
    key = stmt->table_name;
    switch (stmt->kind) {
    case ST_DROP: return db_auth_rename(stmt->db, key, NULL, NULL);
    case ST_RENAME_TABLE: return stmt->new_name ? db_auth_rename(stmt->db, key, NULL, stmt->new_name) : DB_OK;
    case ST_RENAME_COLUMN:
        return stmt->old_column && stmt->new_name ? db_auth_rename(stmt->db, key, stmt->old_column, stmt->new_name) :
               DB_OK;
    case ST_DROP_COLUMN:
        return stmt->old_column ? db_auth_rename(stmt->db, key, stmt->old_column, NULL) : DB_OK;
    default: return DB_OK;
    }
}

/* ALTER DEFAULT PRIVILEGES: a new object (not one CREATE OR REPLACE or
 * IF NOT EXISTS found) gets its creator's defaults, in the same
 * transaction. */
static int defaults_need(db_stmt_t *stmt)
{
    if (stmt->kind != ST_CREATE || stmt->temporary || !stmt->table_name || !db_auth_defaults_present(stmt->db))
        return 0;
    return !ds_rh_map_contains(&stmt->db->catalog, &stmt->table_name);
}

static db_status_t defaults_follow(db_stmt_t *stmt)
{
    db_table_t **found, *t;
    char key[140];
    size_t n;
    char kind;
    found = (db_table_t **)ds_rh_map_get(&stmt->db->catalog, &stmt->table_name);
    if (!found) return DB_OK;
    t = *found;
    if (db_is_trigger(t) || db_is_assertion(t) || db_is_module(t) || t->temporary) return DB_OK;
    kind = db_is_schema(t) ? 'N' : t->sequence ? 'S' : db_is_function(t) ? 'F' : db_is_domain(t) ? 'D' : 'T';
    n = strlen(t->name);
    if (n >= sizeof(key)) return DB_OK;
    memcpy(key, t->name, n + 1);
    if (kind == 'F') {
        /* An overload's entry, name#2: the routine's grants cover it. */
        while (n && key[n - 1] >= '0' && key[n - 1] <= '9') n--;
        if (n > 1 && n < strlen(key) && key[n - 1] == '#') key[n - 1] = '\0';
    }
    return db_auth_defaults_apply(stmt->db, key, kind);
}

/* MySQL's ON UPDATE CURRENT_TIMESTAMP, after CREATE TABLE or ADD COLUMN
 * made the table: for each such column a BEFORE UPDATE trigger, named
 * <table>_<column>_on_update, that sets it to the time of the statement
 * when the update changes another column and leaves it unassigned. */
static db_status_t on_update_follow(db_stmt_t *stmt)
{
    db_t *db;
    db_table_t **found, *table;
    const db_column_t *col;
    const char *key;
    db_sql_text_t b;
    char name[160], *candidate;
    size_t i, j, width, schema, others;
    unsigned long suffix;
    db_status_t status;
    db = stmt->db;
    key = stmt->table_name;
    found = key ? (db_table_t **)ds_rh_map_get(&db->catalog, &key) : NULL;
    if (!found) return DB_OK;
    table = *found;
    width = ds_vec_size(&table->columns);
    schema = db_schema_length(key);
    status = DB_OK;
    for (i = 0; status == DB_OK && i < stmt->on_update_count; i++) {
        others = 0;
        for (j = 0; j < width; j++) {
            col = (const db_column_t *)ds_vec_at(&table->columns, j);
            if (strcmp(col->name, stmt->on_update[i])) others++;
        }
        if (!others) continue;
        /* A free name in the table's schema. */
        candidate = NULL;
        for (suffix = 1; suffix < 1000 && !candidate; suffix++) {
            const char *probe;
            char full[260];
            if (suffix == 1) sprintf(name, "%.60s_%.60s_on_update", db_bare_name(key), stmt->on_update[i]);
            else sprintf(name, "%.60s_%.60s_on_update_%lu", db_bare_name(key), stmt->on_update[i], suffix);
            if (schema) {
                memcpy(full, key, schema + 1);
                strcpy(full + schema + 1, name);
            } else strcpy(full, name);
            probe = full;
            if (!ds_rh_map_get(&db->catalog, &probe)) candidate = name;
        }
        if (!candidate) return db_fail(db, DB_CONSTRAINT, 0, "no free name for the ON UPDATE trigger");
        memset(&b, 0, sizeof(b));
        b.db = db;
        db_sql_put(&b, "CREATE TRIGGER ");
        if (schema) {
            char part[64];
            memcpy(part, key, schema < 63 ? schema : 63);
            part[schema < 63 ? schema : 63] = '\0';
            db_sql_quoted(&b, part, '"');
            db_sql_put(&b, ".");
        }
        db_sql_quoted(&b, candidate, '"');
        db_sql_put(&b, " BEFORE UPDATE ON ");
        db_sql_qualified(&b, key);
        db_sql_put(&b, " REFERENCING OLD ROW AS \"o\" NEW ROW AS \"n\" FOR EACH ROW WHEN ((");
        for (j = 0, others = 0; j < width; j++) {
            col = (const db_column_t *)ds_vec_at(&table->columns, j);
            if (!strcmp(col->name, stmt->on_update[i])) continue;
            if (others++) db_sql_put(&b, ", ");
            db_sql_put(&b, "\"n\".");
            db_sql_quoted(&b, col->name, '"');
        }
        db_sql_put(&b, others == 1 ? ", NULL) IS DISTINCT FROM (" : ") IS DISTINCT FROM (");
        for (j = 0, others = 0; j < width; j++) {
            col = (const db_column_t *)ds_vec_at(&table->columns, j);
            if (!strcmp(col->name, stmt->on_update[i])) continue;
            if (others++) db_sql_put(&b, ", ");
            db_sql_put(&b, "\"o\".");
            db_sql_quoted(&b, col->name, '"');
        }
        db_sql_put(&b, others == 1 ? ", NULL) AND \"n\"." : ") AND \"n\".");
        db_sql_quoted(&b, stmt->on_update[i], '"');
        db_sql_put(&b, " IS NOT DISTINCT FROM \"o\".");
        db_sql_quoted(&b, stmt->on_update[i], '"');
        db_sql_put(&b, ") SET \"n\".");
        db_sql_quoted(&b, stmt->on_update[i], '"');
        db_sql_put(&b, stmt->on_update_zoned[i] ? " = CURRENT_TIMESTAMP" : " = LOCALTIMESTAMP");
        status = db_sql_run_text(db, &b, 0, NULL, NULL);
        db_free(db, b.data);
    }
    return status;
}

/* DROP TABLE and RENAME TO: the table's row security goes or follows. */
static int policies_need(db_stmt_t *stmt)
{
    return (stmt->kind == ST_DROP || stmt->kind == ST_RENAME_TABLE) && stmt->table_name && !stmt->drop_schema &&
           db_rls_present(stmt->db);
}

static db_status_t policies_follow(db_stmt_t *stmt)
{
    /* RENAME TO's new name is already the table's key, its schema kept. */
    if (stmt->kind == ST_DROP) return db_policy_follow(stmt->db, stmt->table_name, NULL);
    return stmt->new_name ? db_policy_follow(stmt->db, stmt->table_name, stmt->new_name) : DB_OK;
}

/* CREATE TABLE ... PARTITION BY, and DROP, RENAME and column changes of
 * a partitioned table or a partition. */
static int partitions_need(db_stmt_t *stmt)
{
    if (stmt->kind == ST_CREATE) return stmt->partition_strategy != NULL;
    if (stmt->kind != ST_DROP && stmt->kind != ST_RENAME_TABLE && stmt->kind != ST_ADD_COLUMN &&
        stmt->kind != ST_DROP_COLUMN && stmt->kind != ST_RENAME_COLUMN && stmt->kind != ST_ALTER_COLUMN)
        return 0;
    return stmt->table_name && db_partitions_present(stmt->db) &&
           (db_is_partitioned(stmt->db, stmt->table_name) ||
            (stmt->kind == ST_RENAME_TABLE && db_is_partition(stmt->db, stmt->table_name)));
}

/* DROP TABLE a, b, ...: each as DROP TABLE name would, as the session. */
static db_status_t drop_list(db_stmt_t *stmt)
{
    db_sql_text_t b;
    db_status_t status;
    size_t i;
    memset(&b, 0, sizeof(b));
    b.db = stmt->db;
    status = DB_OK;
    for (i = 0; i < stmt->drop_list_count && status == DB_OK; i++) {
        b.size = 0;
        if (!strcmp(stmt->drop_verb, "ALTER TABLE")) {
            /* ALTER TABLE's actions, each its statement's (sql.c). */
            status = db_sql_run(stmt->db, stmt->drop_list[i], 0, NULL, NULL);
            continue;
        }
        if (!strcmp(stmt->drop_verb, "TRUNCATE")) {
            db_sql_put(&b, "TRUNCATE TABLE ");
            db_sql_qualified(&b, stmt->drop_list[i]);
            if (stmt->restart_identity) db_sql_put(&b, " RESTART IDENTITY");
            status = b.failed ? db_alloc_error(stmt->db) : db_sql_run(stmt->db, b.data, 0, NULL, NULL);
            continue;
        }
        db_sql_put(&b, "DROP ");
        db_sql_put(&b, stmt->drop_verb);
        db_sql_put(&b, stmt->if_exists ? " IF EXISTS " : " ");
        db_sql_qualified(&b, stmt->drop_list[i]);
        if (stmt->drop_behavior == DROP_CASCADE) db_sql_put(&b, " CASCADE");
        else if (stmt->drop_behavior == DROP_RESTRICT) db_sql_put(&b, " RESTRICT");
        status = b.failed ? db_alloc_error(stmt->db) : db_sql_run(stmt->db, b.data, 0, NULL, NULL);
    }
    db_free(stmt->db, b.data);
    return status;
}

/* CREATE and DROP FOREIGN TABLE, and RENAME of a foreign table. */
static int foreign_need(db_stmt_t *stmt)
{
    if (stmt->kind == ST_CREATE || stmt->kind == ST_DROP) return stmt->foreign_table;
    return stmt->kind == ST_RENAME_TABLE && db_foreign_present(stmt->db) &&
           db_is_foreign_table(stmt->db, stmt->table_name);
}

static db_status_t foreign_follow(db_stmt_t *stmt)
{
    db_table_t **found;
    const char *key;
    if (stmt->kind == ST_CREATE) {
        /* Its file's rows are the table's: no key can hold for them. */
        if (!db_is_owner_user(db_current_user(stmt->db)))
            return db_fail_state(stmt->db, "42501", DB_DENIED, 0, "only the database owner can create foreign tables");
        key = stmt->table_name;
        found = (db_table_t **)ds_rh_map_get(&stmt->db->catalog, &key);
        if (found && (db_has_primary(*found) || ds_vec_size(&(*found)->uniques) ||
                      ds_vec_size(&(*found)->foreign_keys)))
            return db_fail_state(stmt->db, "42809", DB_TYPE, 0,
                                 "primary key, unique and foreign key constraints are not supported on foreign tables");
        if (!found) return DB_OK;
    }
    return db_foreign_follow(stmt);
}

static int on_update_need(db_stmt_t *stmt)
{
    return (stmt->on_update_count && (stmt->kind == ST_CREATE || stmt->kind == ST_ADD_COLUMN)) ||
           (stmt->deferred_key_count && stmt->kind == ST_CREATE);
}

/* CREATE TABLE while FOREIGN_KEY_CHECKS = 0: its foreign keys wait. */
static db_status_t defer_keys(db_stmt_t *stmt)
{
    db_t *db;
    char *entry;
    size_t i, a, b;
    db = stmt->db;
    for (i = 0; i < stmt->deferred_key_count; i++) {
        a = strlen(stmt->table_name);
        b = strlen(stmt->deferred_keys[i]);
        entry = (char *)db_alloc(db, a + b + 2);
        if (!entry) return db_alloc_error(db);
        memcpy(entry, stmt->table_name, a + 1);
        memcpy(entry + a + 1, stmt->deferred_keys[i], b + 1);
        if (ds_vec_push(&db->pending_keys, &entry) != DS_OK) {
            db_free(db, entry);
            return db_alloc_error(db);
        }
    }
    return DB_OK;
}

/* Who may run it (12.1): what it reads, writes, calls and uses needs
 * privileges; creating, changing or dropping an object of a schema needs
 * the schema, and a schema is created by the database owner or for
 * oneself. Temporary tables are their session's. */
static db_status_t authorize(db_stmt_t *stmt)
{
    db_t *db;
    const char *key, *user;
    db_status_t status;
    db = stmt->db;
    if (db->internal_auth) return DB_OK;
    key = NULL;
    user = db_current_user(db);
    switch (stmt->kind) {
    case ST_CREATE:
        if (stmt->temporary) break;
        if (stmt->view_text && !strncmp(stmt->view_text, "SCHEMA ", 7)) {
            if (!db_is_owner_user(user) && strcmp(stmt->view_text + 7, user))
                return db_fail(db, DB_DENIED, 0, "permission denied: only the database owner creates a schema for another user");
            break;
        }
        key = stmt->table_name;
        break;
    case ST_DROP: case ST_RENAME_TABLE: case ST_RENAME_COLUMN: case ST_ADD_COLUMN: case ST_DROP_COLUMN:
    case ST_ALTER_COLUMN: case ST_ALTER_SEQUENCE: case ST_ADD_CONSTRAINT: case ST_DROP_CONSTRAINT:
    case ST_CREATE_INDEX:
        key = stmt->table_name;
        break;
    case ST_DROP_INDEX:
        if (stmt->constraint_name) {
            db_table_t *table;
            db_unique_t *unique;
            if (db_index_named(db, stmt->constraint_name, &table, &unique) || unique) key = table->name;
            else if (table) key = table->name;
        }
        break;
    default:
        break;
    }
    if (key) {
        db_table_t **found;
        found = (db_table_t **)ds_rh_map_get(&db->catalog, &key);
        /* An object that is not there is the statement's own error (or
         * nothing to do, with IF EXISTS), except for a new one. */
        if (found ? !(*found)->temporary : stmt->kind == ST_CREATE) {
            status = db_check_owner(db, key);
            if (status != DB_OK) return status;
        }
    }
    return db_check_privileges(stmt);
}

static db_status_t check_binding_types(db_stmt_t *stmt);

/* Why the statement must be prepared again before it runs (the catalog,
 * a table's columns, the default schema or the session's language
 * changed since), or NULL. */
static const char *stale_reason(db_stmt_t *stmt)
{
    size_t i;
    if (stmt->table && stmt->table->detached)
        return "table is no longer in the catalog; prepare again";
    /* Text read in another language than the session's now. */
    if (stmt->language && stmt->language != stmt->db->settings[DB_SETTING_LANGUAGE] + 1)
        return "the session's language changed; prepare again";
    /* Names without a schema may find other objects now. */
    if (stmt->resolves && stmt->resolution_serial != stmt->db->resolution_serial)
        return "the default schema or its objects changed; prepare again";
    if (stmt->catalog_text && stmt->ddl_serial != stmt->db->ddl_serial)
        return "the catalog changed; prepare again";
    /* EXECUTE name ran the statements the names had then, nested ones
     * included: any PREPARE or DEALLOCATE since means preparing again. */
    if (stmt->dynamic_name && stmt->dynamic_serial != stmt->db->prepared_serial)
        return "the prepared statement changed; prepare again";
    for (i = 0; i < ds_vec_size(&stmt->sequences); i++)
        if ((*(db_table_t **)ds_vec_at(&stmt->sequences, i))->detached)
            return "sequence is no longer in the catalog; prepare again";
    /* The statement compiled a view's query or a function's body. */
    for (i = 0; i < ds_vec_size(&stmt->definitions); i++)
        if ((*(db_table_t **)ds_vec_at(&stmt->definitions, i))->detached)
            return "a view or function was replaced or dropped; prepare again";
    if (stmt->table && stmt->table->version != stmt->table_version)
        return "table columns changed; prepare again";
    for (i = 0; i < ds_vec_size(&stmt->joins); i++) {
        db_join_t *join;
        join = (db_join_t *)ds_vec_at(&stmt->joins, i);
        if (join->table->detached)
            return "table is no longer in the catalog; prepare again";
        if (join->table->version != join->table_version)
            return "table columns changed; prepare again";
    }
    return NULL;
}

static int stale_tree(db_stmt_t *stmt)
{
    db_derived_t *d;
    if (stale_reason(stmt)) return 1;
    for (d = stmt->sources; d && !stmt->explain_only; d = d->next)
        if (d->query && stale_tree(d->query)) return 1;
    return 0;
}

int db_stale(const db_stmt_t *stmt)
{
    /* Only read: ds_vec_at takes no const vector. */
    return stmt != NULL && stale_tree((db_stmt_t *)stmt);
}

static void keep_names(db_stmt_t *stmt)
{
    db_derived_t *d;
    if (stmt->resolves) stmt->resolution_serial = stmt->db->resolution_serial;
    for (d = stmt->sources; d && !stmt->explain_only; d = d->next)
        if (d->query) keep_names(d->query);
}

void db_keep_names(db_stmt_t *stmt)
{
    if (stmt) keep_names(stmt);
}

static db_status_t check_execution(db_stmt_t *stmt)
{
    size_t i;
    db_status_t status;
    db_derived_t *d;
    const char *reason;
    /* A statement prepared before the catalog changed prepares again
     * before anything it bound is checked. */
    reason = stale_reason(stmt);
    if (reason) return db_fail(stmt->db, DB_STATE, 0, reason);
    if (stmt->graph_matches) {
        status = db_graph_check_matches(stmt);
        if (status != DB_OK) return status;
    }
    for (d = stmt->sources; d && !stmt->explain_only; d = d->next) {
        status = check_execution(d->query);
        if (status != DB_OK) return status;
        /* A table function's rows are assigned to its declared columns. */
        if (d->arm_label || d->call || d->call_arguments) continue;
        /* MATCH_RECOGNIZE reads its query into a table of the query's shape. */
        for (i = 0; i < ds_vec_size(&(d->match ? d->match->input_table : d->table)->columns); i++) {
            db_projection_t *p;
            db_column_t *c;
            int type;
            p = (db_projection_t *)ds_vec_at(&d->query->projections, i);
            c = (db_column_t *)ds_vec_at(&(d->match ? d->match->input_table : d->table)->columns, i);
            type = d->query->values_query ? p->values_type : p->program->type;
            if (type != DB_NULL && type != (int)c->type) {
                if ((int)c->type == DB_UNKNOWN && type != DB_UNKNOWN && type != DB_PAIR) {
                    /* A correlated query's column whose type waited on its
                     * parameters (`SELECT x + ? ... WHERE y = outer.y`)
                     * settles at the first run; the programs reading it
                     * are typed again below. */
                    c->type = (db_type_t)type;
                    if (type == DB_DECIMAL) c->precision = 0;
                    if (db_is_temporal(type) && type != DB_DATE) c->precision = 6;
                    stmt->binding_types_valid = 0;
                    continue;
                }
                return db_fail(stmt->db, DB_TYPE, 0, "derived column type changed; use CAST");
            }
        }
    }
    /* A table whose rows a statement under way is changing takes no other
     * change of its rows until they are stored: its BEFORE triggers and the
     * functions it calls change other tables (PostgreSQL's may change this
     * one too). */
    if (stmt->table && stmt->table->changing &&
        (stmt->kind == ST_INSERT || stmt->kind == ST_UPDATE || stmt->kind == ST_DELETE || stmt->kind == ST_MERGE ||
         stmt->kind == ST_TRUNCATE)) {
        char message[160];
        sprintf(message, "table \"%.63s\" is being changed by the statement that runs this one (an AFTER trigger "
                "can change it)", db_bare_name(stmt->table->name));
        return db_fail_state(stmt->db, "27000", DB_STATE, 0, message);
    }
    /* An INSERT's rows wait to be stored: its table's rows may change, not
     * all go at once, as in PostgreSQL. */
    if (stmt->table && stmt->table->inserting && stmt->kind == ST_TRUNCATE) {
        char message[160];
        sprintf(message, "cannot TRUNCATE \"%.63s\" because it is being used by active queries in this session",
                db_bare_name(stmt->table->name));
        return db_fail_state(stmt->db, "55006", DB_STATE, 0, message);
    }
    /* What the running routine may run (routine.c): a STABLE function
     * changes nothing, a BEFORE trigger or a function a change of rows
     * calls changes data but not the schema. */
    if (stmt->db->frame && stmt->db->frame->refuses) {
        status = db_routine_allows(stmt);
        if (status != DB_OK) return status;
    }
    /* CALL itself writes nothing; what it runs is checked in turn. Nor
     * does NOTIFY (notify.c). */
    if (stmt->kind != ST_SELECT && stmt->kind != ST_CALL && stmt->db->readers != 0 &&
        !(stmt->kind == ST_MAINTENANCE && stmt->rare && stmt->rare->notify_channel)) {
        if (stmt->db->function_depth)
            return db_fail_state(stmt->db, "0A000", DB_BUSY, 0, "a function cannot change data while a query "
                                 "that calls it reads a table (read the rows first: WITH ... AS MATERIALIZED)");
        return db_fail(stmt->db, DB_BUSY, 0, "active read cursors block writes; reset or finalize them");
    }
    /* A published table whose replica identity is NOTHING takes no update
     * or delete, as in PostgreSQL (logical.c). */
    if (stmt->db->logical_publications && (stmt->kind == ST_UPDATE || stmt->kind == ST_DELETE) && stmt->table) {
        status = db_replica_identity_check(stmt->db, stmt->table, stmt->kind == ST_DELETE);
        if (status != DB_OK) return status;
    }
    return check_binding_types(stmt);
}

/* The types of the values bound: the program's and the results'. */
static db_status_t check_binding_types(db_stmt_t *stmt)
{
    db_program_t *program;
    db_status_t status;
    size_t i;
    if (!stmt->binding_types_valid) {
        if (stmt->compound) {
            status = db_set_types(stmt, stmt->compound);
            if (status != DB_OK) return status;
        }
        for (i = 0; i < ds_vec_size(&stmt->programs); i++) {
            program = *(db_program_t **)ds_vec_at(&stmt->programs, i);
            status = db_check_program(stmt, program, !stmt->explain_only);
            if (status != DB_OK) return status;
        }
        if (stmt->kind == ST_UPDATE || stmt->upsert) {
            status = db_check_assignments(stmt);
            if (status != DB_OK) return status;
        }
        if (stmt->values_query) {
            status = db_values_types(stmt);
            if (status != DB_OK) return status;
        }
        stmt->binding_types_valid = 1;
    }
    return DB_OK;
}

static db_status_t describe_sources(db_stmt_t *stmt, size_t depth)
{
    db_derived_t *d;
    db_status_t status;
    if (depth > 32) return DB_OK;
    for (d = stmt->sources; d; d = d->next)
        if (d->query) {
            status = describe_sources(d->query, depth + 1);
            if (status != DB_OK) return status;
        }
    if (stmt->insert_source) {
        status = describe_sources(stmt->insert_source, depth + 1);
        if (status != DB_OK) return status;
    }
    return check_binding_types(stmt);
}

/* Results' types under the values bound, without running the statement. */
db_status_t db_describe(db_stmt_t *stmt)
{
    size_t i;
    if (!stmt) return DB_ERROR;
    db_clear_error(stmt->db);
    if (stmt->kind != ST_SELECT && stmt->kind != ST_INSERT && stmt->kind != ST_UPDATE && stmt->kind != ST_DELETE &&
        stmt->kind != ST_MERGE)
        return DB_OK;
    for (i = 1; i <= db_parameter_count(stmt); i++) {
        const db_parameter_t *p;
        p = public_parameter(stmt, i);
        if (p && !p->bound) return DB_OK;
    }
    return describe_sources(stmt, 0);
}

/* Type modifiers belong to the result. Keys, defaults and NOT NULL belong
 * to the source relation and need not hold after a join or projection. */
static db_column_t *input_column(db_stmt_t *s, size_t slot)
{
    size_t i;
    db_join_t *join;
    if (s->table && slot < ds_vec_size(&s->table->columns))
        return (db_column_t *)ds_vec_at(&s->table->columns, slot);
    for (i = 0; i < ds_vec_size(&s->joins); i++) {
        join = (db_join_t *)ds_vec_at(&s->joins, i);
        if (slot >= join->start && slot - join->start < join->width)
            return (db_column_t *)ds_vec_at(&join->table->columns, slot - join->start);
    }
    return NULL;
}

static unsigned char decimal_scale(db_stmt_t *s, db_instruction_t *ins)
{
    db_parameter_t *parameter;
    if (ins->op == OP_PARAM) {
        parameter = (db_parameter_t *)ds_vec_at(&s->parameters, ins->index);
        return parameter->value.type == DB_DECIMAL ? parameter->value.u.num.scale : 0;
    }
    if (ins->op == OP_OUTER) return 0;
    if (ins->op == OP_VARIABLE)
        return ins->value.u.variable.type == DB_DECIMAL ? ins->value.u.variable.scale : 0;
    if (ins->value.type != DB_DECIMAL) return 0;
    if (ins->op == OP_LITERAL) return ins->value.u.num.scale;
    if (ins->op == OP_CAST || ins->op == OP_TRY_CAST || ins->op == OP_JSON_VALUE) return ins->value.u.cast.scale;
    return 0;
}

int db_result_small(db_stmt_t *s, size_t i)
{
    db_projection_t *p;
    db_program_t *program;
    size_t width, k;
    int small;
    width = ds_vec_size(&s->projections);
    if (i >= width) return DB_SMALL_NO;
    p = (db_projection_t *)ds_vec_at(&s->projections, i);
    if (s->values_query && ds_vec_size(&s->programs) > width) {
        /* VALUES: what its rows' expressions meet in. */
        small = DB_SMALL_ANY;
        for (k = i; k < ds_vec_size(&s->programs); k += width) {
            program = *(db_program_t **)ds_vec_at(&s->programs, k);
            small = db_small_meet(small, program->small);
        }
        return small;
    }
    return p->program ? p->program->small : DB_SMALL_NO;
}

/* Return true for a decimal whose final scale depends on the result rows.
 * Recompute on each execution because a bound parameter can change type. */
static int result_column(db_stmt_t *s, size_t i, db_column_t *out)
{
    db_projection_t *p;
    db_program_t *program;
    db_instruction_t *ins;
    db_column_t *in;
    db_group_key_t *group;
    char *name;
    size_t width;
    unsigned char scale;
    name = out->name;
    memset(out, 0, sizeof(*out));
    out->name = name;
    p = (db_projection_t *)ds_vec_at(&s->projections, i);
    out->type = (db_type_t)(s->values_query ? p->values_type : p->program->type);
    /* A SMALLINT expression's column is SMALLINT, as PostgreSQL's. */
    if ((out->type == DB_INTEGER || out->type == DB_ARRAY + DB_INTEGER) && db_result_small(s, i) == DB_SMALL_YES)
        out->smallint = 1;
    /* A uuid, json, address or range expression's is of that type too. */
    if (out->type == DB_TEXT || out->type == DB_ARRAY + DB_TEXT)
        out->pg_type = (unsigned char)db_small_pg(db_result_small(s, i));
    if (db_pg_ranged(out->pg_type)) out->collation = db_range_collation(out->pg_type);
    if (out->type == DB_DECIMAL) out->precision = DB_PRECISION;
    if (db_zoneless(out->type) == DB_TIME || db_zoneless(out->type) == DB_TIMESTAMP) out->precision = 6;
    /* A collection made by an expression keeps its elements' fractions:
     * datetimes to the microsecond, and decimals as they are (precision 0,
     * see db_collection_assign). */
    if (db_is_collection(out->type) &&
        (db_zoneless(db_element_type(out->type)) == DB_TIME || db_zoneless(db_element_type(out->type)) == DB_TIMESTAMP))
        out->precision = 6;
    if (out->type == DB_INTERVAL_YM) out->precision = DB_QUALIFIER(DB_FIELD_YEAR, DB_FIELD_MONTH);
    if (out->type == DB_INTERVAL_DT) {
        out->precision = DB_QUALIFIER(DB_FIELD_DAY, DB_FIELD_SECOND);
        out->scale = 6;
    }
    width = ds_vec_size(&s->projections);
    if (s->values_query && ds_vec_size(&s->programs) > width) {
        if (out->type != DB_DECIMAL) return 0;
        for (; i < ds_vec_size(&s->programs); i += width) {
            program = *(db_program_t **)ds_vec_at(&s->programs, i);
            scale = decimal_scale(s, (db_instruction_t *)ds_vec_back(&program->code));
            if (scale > out->scale) out->scale = scale;
        }
        return 1;
    }
    ins = (db_instruction_t *)ds_vec_back(&p->program->code);
    if (ins->op == OP_GROUP) {
        group = (db_group_key_t *)ds_vec_at(&s->groups, ins->index);
        ins = (db_instruction_t *)ds_vec_back(&group->program->code);
    }
    if (ins->op == OP_ENUM) {
        /* The column is of the enumerated type. */
        out->labels = ins->value.u.basic.text.data;
        if (ins - 1 >= (db_instruction_t *)ds_vec_data(&p->program->code)) ins--;
    }
    if (ins->op == OP_COLLATE) {
        /* The column takes the collation, implicitly (6.31), and the
         * operand's length. */
        out->collation = (int)(ins->value.u.basic.integer & 0x7F);
        if (ins - 1 >= (db_instruction_t *)ds_vec_data(&p->program->code) &&
            ((ins - 1)->op == OP_COLUMN || (ins - 1)->op == OP_CAST || (ins - 1)->op == OP_JSON_VALUE)) ins--;
    }
    in = NULL;
    if (ins->op == OP_RECORD_CAST || ((ins->op == OP_RECORD || ins->op == OP_POPULATE) && ins->value.u.relation)) {
        /* A value of the composite type, or of a table's row type. */
        out->domain = db_named_row_type(s->db, ins->value.u.relation) ? ins->value.u.relation->name : NULL;
        return 0;
    }
    if (ins->op == OP_RECORD_FIELD)
        in = (db_column_t *)db_field_at(ins->value.u.relation, (size_t)ins->value.zone);
    if (ins->op == OP_COLUMN) in = input_column(s, ins->index);
    if (ins->op == OP_SUBQUERY && ins->value.u.query->kind == SOURCE_SCALAR)
        in = (db_column_t *)ds_vec_at(&ins->value.u.query->table->columns, ins->value.u.query->field);
    if (ins->op == OP_CALL)
        in = ins->value.u.call->psm ? &ins->value.u.call->result :
             (db_column_t *)ds_vec_at(&ins->value.u.call->body->table->columns, 0);
    if (in) {
        out->char_limit = in->char_limit;
        out->fixed_char = in->fixed_char;
        out->pg_subscript = in->pg_subscript;
        out->smallint = in->smallint;
        out->pg_type = in->pg_type;
        if (db_pg_ranged(in->pg_type)) out->collation = db_range_collation(in->pg_type);
        out->precision = in->precision;
        out->scale = in->scale;
        /* A column of a domain is of the domain, as in PostgreSQL (the
         * new table copies the name), and a field of a composite type's. */
        if (ins->op == OP_COLUMN || ((ins->op == OP_RECORD_FIELD || ins->op == OP_CALL) && in->type == DB_RECORD))
            out->domain = in->domain;
        if (out->type == DB_DECIMAL && !out->precision) {
            out->precision = DB_PRECISION;
            return 1;
        }
    } else if (ins->op == OP_CAST || ins->op == OP_TRY_CAST || ins->op == OP_JSON_VALUE) {
        out->smallint = ins->value.u.cast.smallint;
        out->pg_type = ins->value.u.cast.pg_type;
        if (db_pg_ranged(out->pg_type)) out->collation = db_range_collation(out->pg_type);
        out->precision = ins->value.u.cast.precision;
        out->scale = ins->value.u.cast.scale;
        out->char_limit = ins->value.u.cast.char_limit;
        out->fixed_char = ins->value.u.cast.fixed_char;
        if (out->type == DB_DECIMAL && !out->precision) {
            /* To unconstrained NUMERIC: each value keeps its scale. */
            out->precision = DB_PRECISION;
            return 1;
        }
    } else if (out->type == DB_DECIMAL) {
        out->scale = decimal_scale(s, ins);
        if (ins->op == OP_AGG) {
            /* SUM, MIN and MAX of a decimal column keep its scale, rows
             * or none. */
            db_aggregate_t *a;
            db_instruction_t *arg;
            a = (db_aggregate_t *)ds_vec_at(&s->aggregates, ins->index);
            if (a->argument && (a->kind == AGG_SUM || a->kind == AGG_MIN || a->kind == AGG_MAX ||
                                a->kind == AGG_AVG) && ds_vec_size(&a->argument->code)) {
                arg = (db_instruction_t *)ds_vec_back(&a->argument->code);
                in = arg->op == OP_COLUMN ? input_column(s, arg->index) : NULL;
                if (in && in->type == DB_DECIMAL) out->scale = in->scale;
                else if (arg->op == OP_CAST || arg->op == OP_TRY_CAST || arg->op == OP_JSON_VALUE) out->scale = arg->value.u.cast.scale;
            }
        }
        return 1;
    }
    return 0;
}

/* A DECIMAL result column's precision and scale when every row has them
 * (1), or 0 when its scale depends on the rows (arrow.c). */
void db_result_wire(db_stmt_t *s, size_t i, db_column_t *out, int *bigint)
{
    db_projection_t *p;
    db_instruction_t *ins;
    *bigint = 0;
    memset(out, 0, sizeof(*out));
    if (i >= ds_vec_size(&s->projections)) return;
    if (result_column(s, i, out) && out->type == DB_DECIMAL) out->precision = out->scale = 0;
    p = (db_projection_t *)ds_vec_at(&s->projections, i);
    if (s->values_query || !p->program || out->type != DB_INTEGER || !ds_vec_size(&p->program->code)) return;
    ins = (db_instruction_t *)ds_vec_back(&p->program->code);
    if (ins->op == OP_AGG) {
        const db_aggregate_t *a;
        a = (const db_aggregate_t *)ds_vec_at(&s->aggregates, ins->index);
        *bigint = a->kind == AGG_COUNT || a->kind == AGG_COUNT_IF || a->kind == AGG_REGR_COUNT ||
                  (a->kind == AGG_SUM && a->argument && a->argument->type == DB_INTEGER);
    } else if (ins->op == OP_WINDOW && ins->value.u.window) {
        const db_window_t *w;
        w = ins->value.u.window;
        *bigint = w->fn == WIN_ROW_NUMBER || w->fn == WIN_RANK || w->fn == WIN_DENSE_RANK ||
                  (w->fn == WIN_AGGREGATE && (w->aggregate == AGG_COUNT || w->aggregate == AGG_COUNT_IF ||
                                              (w->aggregate == AGG_SUM && w->args[0] &&
                                               w->args[0]->type == DB_INTEGER)));
    }
}

int db_result_decimal(db_stmt_t *s, size_t i, int *precision, int *scale)
{
    db_column_t c;
    int varies;
    if (i >= ds_vec_size(&s->projections)) return 0;
    c.name = NULL;
    varies = result_column(s, i, &c);
    *precision = c.precision ? c.precision : DB_PRECISION;
    *scale = c.scale;
    return !varies && db_base_type(c.type) == DB_DECIMAL;
}

db_status_t db_derived_schema(db_derived_t *d, char *alias, char **names, size_t count)
{
    return db_query_schema(d->query, alias, names, count, &d->table);
}

db_status_t db_query_schema(db_stmt_t *s, char *alias, char **names, size_t count,
                            db_table_t **out)
{
    db_column_t columns[DB_MAX_COLUMNS];
    db_projection_t *p;
    size_t i, width;
    width = db_column_count(s);
    if (width > DB_MAX_COLUMNS || count > width)
        return db_fail(s->db, DB_LIMIT, 0, "derived column count out of range");
    for (i = 0; i < width; i++) {
        p = (db_projection_t *)ds_vec_at(&s->projections, i);
        /* Names may repeat, as in PostgreSQL: a reference to one is
         * ambiguous. */
        columns[i].name = i < count ? names[i] : p->name;
        /* A private column can keep different decimal scales per row.
         * Zero precision tells a later CREATE AS to infer a common scale. */
        if (result_column(s, i, &columns[i])) columns[i].precision = 0;
        /* A type that depends on outer references is settled when the
         * enclosing statement types them (db_correlate_types). */
        /* A NULL with no type (SELECT NULL AS c) is text, as PostgreSQL
         * resolves one; a parameter with none needs its CAST. */
        if ((int)columns[i].type == DB_UNKNOWN && !(s->correlated_scope && ds_vec_size(&s->outer_refs))) {
            if (p->expr && p->expr->op == OP_LITERAL && p->expr->value.type == DB_NULL) columns[i].type = DB_TEXT;
            else return db_fail(s->db, DB_TYPE, 0, "use CAST to specify the derived column type");
        }
    }
    return db_make_table(s->db, alias, columns, width, out);
}

/* Copy a batch into owned rows of t's shape. Numeric and DATE cells widen
 * to the column type, as recursive arms may return narrower values. */
static db_status_t append_rows(db_t *db, db_table_t *t, ds_vec_t *rows, const db_batch_t *batch)
{
    size_t i, j, width;
    db_row_slot_t slot;
    db_value_t value;
    db_column_t *column;
    db_status_t status;
    width = batch->column_count;
    for (i = 0; i < batch->row_count; i++) {
        if (DB_INTERRUPTED(db)) return DB_CANCELLED;
        if (t->last_id == DB_ROW_ID_MAX)
            return db_fail(db, DB_LIMIT, 0, "too many derived rows");
        slot.id = ++t->last_id;
        slot.stored = rows == &t->rows ? new_row(db, t, width) : (db_value_t *)db_calloc(db, width, sizeof(*slot.stored));
        if (!slot.stored) return db_alloc_error(db);
        if (ds_vec_push(rows, &slot) != DS_OK) {
            if (!t->rows_in_blocks || rows != &t->rows) db_free(db, slot.stored);
            return db_alloc_error(db);
        }
        for (j = 0; j < width; j++) {
            status = db_vector_cell(db, &batch->columns[j], i, &value);
            if (status != DB_OK) return status;
            column = (db_column_t *)ds_vec_at(&t->columns, j);
            if (db_is_string(value.type)) {
                status = db_copy_cell(db, column, &value, &slot.stored[j]);
                if (status != DB_OK) return status;
            } else {
                status = db_widen_zoned(db, &value, column->type, 0);
                if (status != DB_OK) return status;
                slot.stored[j] = value;
            }
        }
    }
    return DB_OK;
}

/* A derived table's rows straight from its query's values, without the
 * batch's text forms of numbers and datetimes: as append_rows would
 * store them. */
typedef struct db_derived_sink {
    db_t *db;
    db_derived_t *d;
    size_t offset;
} db_derived_sink_t;

static db_status_t derived_row(void *user, const db_value_t *values)
{
    db_derived_sink_t *sink;
    db_table_t *t;
    db_row_slot_t slot;
    db_value_t value;
    db_column_t *column;
    size_t j, width;
    db_status_t status;
    sink = (db_derived_sink_t *)user;
    t = sink->d->table;
    width = ds_vec_size(&t->columns);
    if (DB_INTERRUPTED(sink->db)) return DB_CANCELLED;
    if (sink->d->kind == SOURCE_SCALAR && ds_vec_size(&t->rows))
        return db_fail(sink->db, DB_CONSTRAINT, sink->offset, "scalar subquery returned multiple rows");
    if (t->last_id == DB_ROW_ID_MAX) return db_fail(sink->db, DB_LIMIT, 0, "too many derived rows");
    slot.id = ++t->last_id;
    slot.stored = new_row(sink->db, t, width);
    if (!slot.stored) return db_alloc_error(sink->db);
    /* Emplaced: ds_vec_push stages a copy of every element it appends. */
    {
        db_row_slot_t *placed;
        placed = (db_row_slot_t *)ds_vec_emplace(&t->rows);
        if (!placed) {
            if (!t->rows_in_blocks) db_free(sink->db, slot.stored);
            return db_alloc_error(sink->db);
        }
        *placed = slot;
    }
    column = (db_column_t *)DB_VDATA(&t->columns);
    for (j = 0; j < width; j++) {
        value = values[j];
        if (db_is_string(value.type) || (sink->d->call && value.type != DB_NULL)) {
            /* A table function's rows are assigned to its RETURNS TABLE. */
            status = db_copy_cell(sink->db, &column[j], &value, &slot.stored[j]);
            if (status != DB_OK) {
                if (sink->d->call) db_function_error(sink->db, sink->d->call->name, sink->offset);
                return status;
            }
        } else {
            if (value.type != column[j].type && value.type != DB_NULL) {
                status = db_widen_zoned(sink->db, &value, (int)column[j].type, 0);
                if (status != DB_OK) return status;
            }
            slot.stored[j] = value;
        }
    }
    return DB_OK;
}

static db_status_t append_derived(db_derived_t *d, const db_batch_t *batch)
{
    return append_rows(d->query->db, d->table, &d->table->rows, batch);
}

static db_status_t bound_count(db_stmt_t *stmt, size_t index, size_t *out);

static void destroy_slots(db_t *db, ds_vec_t *rows, size_t width, size_t from)
{
    size_t i;
    for (i = from; i < ds_vec_size(rows); i++)
        db_row_destroy(db, ((db_row_slot_t *)ds_vec_at(rows, i))->stored, width);
    ds_vec_resize(rows, from, NULL);
}

static void union_arms(db_set_t *node, db_stmt_t **arms, size_t *count)
{
    if (node->op == SET_INPUT) { arms[(*count)++] = node->input; return; }
    union_arms(node->left, arms, count);
    union_arms(node->right, arms, count);
}

static db_status_t run_arm(db_stmt_t *s, db_stmt_t *owner, db_stmt_t *arm, db_table_t *t, ds_vec_t *rows)
{
    const db_batch_t *batch;
    db_page_scan_stats_t pages;
    db_status_t status;
    status = db_correlate_arm(owner, arm);
    if (status == DB_OK) status = db_raw_bits(arm, DB_RAW_REALS | DB_RAW_VALUES);
    if (status == DB_OK) status = db_execute_at(arm, &s->clock_value);
    if (status != DB_OK) return status;
    while ((status = db_next(arm, &batch)) == DB_ROW) {
        status = append_rows(s->db, t, rows, batch);
        if (status != DB_OK) break;
    }
    db_page_scan_stats(arm, &pages);
    db_add_page_stats(&s->page_stats, &pages);
    db_reset_keep(arm);
    return status == DB_DONE ? DB_OK : status;
}

/* Order-preserving, prefix-free bytes for one value of a column; out may
 * be NULL to size. NULL sorts first. */
static size_t key_bytes(const db_value_t *v, unsigned char *out)
{
    unsigned char b[40], digits[76];
    size_t n, i, k;
    unsigned long u;
    int little, negative, e;
    if (v->type == DB_NULL) { if (out) out[0] = 0; return 1; }
    b[0] = 1;
    n = 1;
    switch (v->type) {
    case DB_TEXT: case DB_BINARY: case DB_JSONB:
        for (i = 0; i < v->u.basic.text.size; i++) {
            if (out) out[n] = (unsigned char)v->u.basic.text.data[i];
            n++;
            if (!v->u.basic.text.data[i]) { if (out) out[n] = 0xFF; n++; }
        }
        if (out) { out[0] = 1; out[n] = 0; out[n + 1] = 0; }
        return n + 2;
    case DB_BIGINT: case DB_DECIMAL: case DB_INTERVAL_YM: case DB_INTERVAL_DT:
        /* Sign, then 38 integer and 38 fraction digits in base 100. */
        memset(digits, 0, sizeof(digits));
        negative = 0;
        for (k = 0; k < 2 * sizeof(v->u.num.pair); k++) {
            int d;
            d = k % 2 ? v->u.num.pair[k / 2] / 10 : v->u.num.pair[k / 2] % 10;
            e = (int)k - (int)v->u.num.scale;
            if (d) { digits[37 - e] = (unsigned char)d; negative = v->u.num.negative; }
        }
        b[n++] = negative ? 0 : 1;
        for (k = 0; k < 38; k++) {
            unsigned char pair;
            pair = (unsigned char)(digits[2 * k] * 10 + digits[2 * k + 1]);
            b[n++] = negative ? (unsigned char)(99 - pair) : pair;
        }
        break;
    case DB_DOUBLE:
        {
            double real;
            unsigned char raw[sizeof(double)];
            union { unsigned long u; unsigned char c[sizeof(unsigned long)]; } probe;
            real = v->u.real == 0.0 ? 0.0 : v->u.real;
            memcpy(raw, &real, sizeof(raw));
            probe.u = 1;
            little = probe.c[0] == 1;
            for (i = 0; i < sizeof(raw); i++) b[n + i] = raw[little ? sizeof(raw) - 1 - i : i];
            if (b[n] & 0x80) for (i = 0; i < sizeof(raw); i++) b[n + i] = (unsigned char)~b[n + i];
            else b[n] |= 0x80;
            n += sizeof(raw);
        }
        break;
    default:
        {
            long parts[3];
            size_t count;
            count = 0;
            /* WITH TIME ZONE orders by the UTC instant. */
            if (v->type == DB_DATE || db_zoneless(v->type) == DB_TIMESTAMP) parts[count++] = v->u.temporal.day;
            if (db_zoneless(v->type) == DB_TIME || db_zoneless(v->type) == DB_TIMESTAMP) {
                parts[count++] = v->u.temporal.second;
                parts[count++] = v->u.temporal.microsecond;
            }
            if (!count) parts[count++] = v->u.basic.integer;   /* INTEGER, BOOLEAN */
            for (i = 0; i < count; i++) {
                u = ((unsigned long)parts[i] + 2147483648UL) & 0xFFFFFFFFUL;
                b[n++] = (unsigned char)(u >> 24);
                b[n++] = (unsigned char)(u >> 16);
                b[n++] = (unsigned char)(u >> 8);
                b[n++] = (unsigned char)u;
            }
        }
        break;
    }
    if (out) memcpy(out, b, n);
    return n;
}

/* Upper-case hex of a key over the given columns, then '/'. A column
 * flagged DB_SEARCH_DESC has its bytes inverted, which reverses the order
 * of prefix-free keys; NULL's byte (0, or 2 to follow the others) makes it
 * come first or, flagged DB_SEARCH_NULLS_LAST, last. */
static size_t hex_key(const db_value_t *row, const size_t *columns, size_t count, const unsigned char *flags,
                      char *out)
{
    static const char hex[] = "0123456789ABCDEF";
    unsigned char bytes[64], flip;
    size_t i, j, n, used;
    used = 0;
    for (i = 0; i < count; i++) {
        flip = flags && (flags[i] & DB_SEARCH_DESC) ? 0xFF : 0;
        n = key_bytes(&row[columns[i]], NULL);
        if (n <= sizeof(bytes)) {
            key_bytes(&row[columns[i]], bytes);
            if (flags && row[columns[i]].type == DB_NULL &&
                !(flags[i] & DB_SEARCH_NULLS_LAST) != !(flags[i] & DB_SEARCH_DESC)) bytes[0] = 2;
            if (out) for (j = 0; j < n; j++) {
                out[used + 2 * j] = hex[(bytes[j] ^ flip) >> 4];
                out[used + 2 * j + 1] = hex[(bytes[j] ^ flip) & 15];
            }
        } else if (out) {
            /* Long text: escape on the fly. */
            const db_text_t *t;
            size_t at;
            unsigned char c;
            t = &row[columns[i]].u.basic.text;
            at = used;
            out[at++] = hex[(1 ^ flip) >> 4]; out[at++] = hex[(1 ^ flip) & 15];
            for (j = 0; j < t->size; j++) {
                c = (unsigned char)((unsigned char)t->data[j] ^ flip);
                out[at++] = hex[c >> 4];
                out[at++] = hex[c & 15];
                if (!t->data[j]) { out[at++] = hex[(0xFF ^ flip) >> 4]; out[at++] = hex[(0xFF ^ flip) & 15]; }
            }
            for (j = 0; j < 4; j++) out[at++] = hex[flip & 15];
        }
        used += 2 * n;
    }
    if (out) out[used] = '/';
    return used + 1;
}

static db_status_t owned_text(db_t *db, size_t size, char **data, db_value_t *cell)
{
    *data = (char *)db_alloc(db, size + 1);
    if (!*data) return db_alloc_error(db);
    (*data)[size] = '\0';
    db_value_release(db, cell);
    cell->type = DB_TEXT;
    cell->u.basic.integer = 0;
    cell->u.basic.text.data = *data;
    cell->u.basic.text.size = size;
    return DB_OK;
}

/* Replace the parent's sequence, mark and path with this row's. */
static db_status_t search_row(db_t *db, const db_search_cycle_t *x, db_value_t *row)
{
    db_value_t parent;
    char *data, *key;
    size_t size, n, at;
    unsigned long depth;
    db_status_t status;
    int found;
    if (x->search) {
        parent = row[x->seq];
        n = hex_key(row, x->by, x->by_count, x->by_flags, NULL);
        if (x->search == 1) {
            size = (parent.type == DB_TEXT ? parent.u.basic.text.size : 0);
            if (n > DB_NONE / 2 - size) return db_fail(db, DB_LIMIT, 0, "SEARCH sequence is too long");
            data = (char *)db_alloc(db, size + n + 1);
            if (!data) return db_alloc_error(db);
            if (size) memcpy(data, parent.u.basic.text.data, size);
            hex_key(row, x->by, x->by_count, x->by_flags, data + size);
            size += n;
        } else {
            static const char hex[] = "0123456789ABCDEF";
            depth = 0;
            if (parent.type == DB_TEXT) {
                for (at = 0; at < 8 && at < parent.u.basic.text.size; at++) {
                    char c;
                    c = parent.u.basic.text.data[at];
                    depth = depth * 16 + (unsigned long)(c <= '9' ? c - '0' : c - 'A' + 10);
                }
                depth++;
            }
            size = 9 + n;
            data = (char *)db_alloc(db, size + 1);
            if (!data) return db_alloc_error(db);
            for (at = 0; at < 8; at++) data[at] = hex[(depth >> (28 - 4 * at)) & 15];
            data[8] = '/';
            hex_key(row, x->by, x->by_count, x->by_flags, data + 9);
        }
        data[size] = '\0';
        db_value_release(db, &row[x->seq]);
        row[x->seq].type = DB_TEXT;
        row[x->seq].u.basic.integer = 0;
        row[x->seq].u.basic.text.data = data;
        row[x->seq].u.basic.text.size = size;
    }
    if (x->mark != DB_NONE) {
        parent = row[x->path];
        n = hex_key(row, x->cycle, x->cycle_count, NULL, NULL);
        size = parent.type == DB_TEXT ? parent.u.basic.text.size : 0;
        if (n > DB_NONE / 2 - size) return db_fail(db, DB_LIMIT, 0, "CYCLE path is too long");
        data = (char *)db_alloc(db, size + n + 1);
        if (!data) return db_alloc_error(db);
        if (size) memcpy(data, parent.u.basic.text.data, size);
        key = data + size;
        hex_key(row, x->cycle, x->cycle_count, NULL, key);
        data[size + n] = '\0';
        /* A cycle: the key is already an element of the parent's path. */
        found = 0;
        for (at = 0; at < size && !found; ) {
            size_t end;
            for (end = at; end < size && data[end] != '/'; end++) {}
            found = end + 1 - at == n && !memcmp(data + at, key, n);
            at = end + 1;
        }
        db_value_release(db, &row[x->path]);
        row[x->path].type = DB_TEXT;
        row[x->path].u.basic.integer = 0;
        row[x->path].u.basic.text.data = data;
        row[x->path].u.basic.text.size = size + n;
        parent = found ? x->cycle_value : x->default_value;
        if (parent.type == DB_TEXT) {
            status = owned_text(db, parent.u.basic.text.size, &data, &row[x->mark]);
            if (status != DB_OK) return status;
            if (parent.u.basic.text.size) memcpy(data, parent.u.basic.text.data, parent.u.basic.text.size);
        } else {
            db_value_release(db, &row[x->mark]);
            row[x->mark] = parent;
        }
    }
    return DB_OK;
}

static db_status_t search_rows(db_t *db, const db_search_cycle_t *x, ds_vec_t *rows, size_t from)
{
    size_t i;
    db_status_t status;
    for (i = from; i < ds_vec_size(rows); i++) {
        status = search_row(db, x, ((db_row_slot_t *)ds_vec_at(rows, i))->stored);
        if (status != DB_OK) return status;
    }
    return DB_OK;
}

static int marked_cycle(const db_search_cycle_t *x, const db_value_t *row)
{
    return x && x->mark != DB_NONE && row[x->mark].type != DB_NULL &&
           !db_compare_values(&row[x->mark], &x->cycle_value);
}

/* Evaluate WITH RECURSIVE to a fixpoint. The table shows each arm the
 * previous iteration's new rows (the working table); result owns every
 * accepted row and replaces it at the end. UNION also drops any row equal
 * to an earlier one. A body LIMIT caps the total, OFFSET drops a prefix. */
/* After its execution starts: an arm that only scans the working table,
 * a whole resident table in slot order with nothing that waits for the
 * end of its input, can read rows appended while it runs. */
/* Joins after the working table may stream too when each reads a base
 * table that stays as it is: its hash, built at the first probe, serves
 * every row the queue gains, and no join waits for the end of its left
 * input (as RIGHT and FULL do). */
static int static_joins(const db_stmt_t *arm, const db_table_t *t)
{
    const db_join_t *j;
    size_t i;
    for (i = 0; i < ds_vec_size(&arm->joins); i++) {
        j = (const db_join_t *)ds_vec_at((ds_vec_t *)&arm->joins, i);
        if ((j->kind != JOIN_INNER && j->kind != JOIN_CROSS && j->kind != JOIN_LEFT) || j->table == t ||
            j->derived || j->info != INFO_NONE || !j->table || j->table->disk || j->lateral_refs ||
            j->computed || j->natural || j->using_columns) return 0;
    }
    return 1;
}

static int streaming_arm(const db_stmt_t *arm, const db_table_t *t)
{
    return arm->table == t && arm->recursive_refs <= 1 && !arm->compound && static_joins(arm, t) && !arm->grouped &&
           !arm->distinct && !ds_vec_size(&arm->order) && !arm->windowed && !arm->values_query &&
           !arm->existence_only && !arm->returning && !arm->buffered && !arm->point_columns &&
           !arm->probe_query && !arm->offset && arm->limit == DB_NONE && !arm->keep &&
           !arm->left_copy && !arm->key_cursor && !arm->series && !arm->probe_list && !arm->range_active &&
           !arm->lookup && !arm->lower_id && !arm->upper_id && arm->id_order >= 0 && !arm->sources;
}

typedef struct db_queue {
    db_t *db;
    db_derived_t *d;
    db_map_t *seen;
    size_t cap;
} db_queue_t;

/* A new row for the queue, owned, deduplicated for UNION; DB_DONE once
 * the queue holds the rows the query can return. */
static db_status_t enqueue(db_queue_t *q, db_row_slot_t *slot)
{
    db_table_t *t;
    size_t width;
    t = q->d->table;
    width = ds_vec_size(&t->columns);
    if (ds_vec_size(&t->rows) >= q->cap) {
        db_row_destroy(q->db, slot->stored, width);
        return DB_DONE;
    }
    if (!q->d->union_all) {
        if (db_map_contains(q->seen, slot->stored)) {
            db_row_destroy(q->db, slot->stored, width);
            return DB_OK;
        }
        if (db_map_insert(q->seen, slot->stored, NULL) != DS_OK) {
            db_row_destroy(q->db, slot->stored, width);
            return db_alloc_error(q->db);
        }
    }
    if (ds_vec_push(&t->rows, slot) != DS_OK) {
        db_row_destroy(q->db, slot->stored, width);
        return db_alloc_error(q->db);
    }
    return ds_vec_size(&t->rows) >= q->cap ? DB_DONE : DB_OK;
}

/* The arm's sink: copy its output row as a row of the working table. */
static db_status_t queue_row(void *user, const db_value_t *values)
{
    db_queue_t *q;
    db_table_t *t;
    db_row_slot_t slot;
    db_column_t *column;
    db_value_t value;
    size_t j, width;
    db_status_t status;
    q = (db_queue_t *)user;
    t = q->d->table;
    width = ds_vec_size(&t->columns);
    if (DB_INTERRUPTED(q->db)) return DB_CANCELLED;
    if (t->last_id == DB_ROW_ID_MAX) return db_fail(q->db, DB_LIMIT, 0, "too many derived rows");
    slot.id = ++t->last_id;
    slot.stored = (db_value_t *)db_calloc(q->db, width, sizeof(*slot.stored));
    if (!slot.stored) return db_alloc_error(q->db);
    for (j = 0; j < width; j++) {
        value = values[j];
        column = (db_column_t *)ds_vec_at(&t->columns, j);
        if (db_is_string(value.type)) {
            status = db_copy_cell(q->db, column, &value, &slot.stored[j]);
            if (status != DB_OK) {
                db_row_destroy(q->db, slot.stored, width);
                return status;
            }
        } else {
            status = db_widen_zoned(q->db, &value, column->type, 0);
            if (status != DB_OK) {
                db_row_destroy(q->db, slot.stored, width);
                return status;
            }
            slot.stored[j] = value;
        }
    }
    return enqueue(q, &slot);
}

/* WITH RECURSIVE with one recursive arm that streams: the working table
 * is a queue the arm reads while each row it returns joins the queue's
 * end. Rows are expanded in the order the iterations would expand them,
 * one level after another, in one run of the arm. */
static db_status_t stream_recursive(db_stmt_t *s, db_derived_t *d, db_stmt_t *arm, ds_vec_t *fresh,
                                    db_map_t *seen, size_t cap)
{
    const db_batch_t *batch;
    db_page_scan_stats_t pages;
    db_queue_t q;
    size_t i;
    db_status_t status;
    q.db = s->db;
    q.d = d;
    q.seen = seen;
    q.cap = cap;
    status = DB_OK;
    for (i = 0; i < ds_vec_size(fresh); i++) {
        if (status == DB_OK) {
            status = enqueue(&q, (db_row_slot_t *)ds_vec_at(fresh, i));
            if (status == DB_DONE) status = DB_DONE;
        } else db_row_destroy(s->db, ((db_row_slot_t *)ds_vec_at(fresh, i))->stored, ds_vec_size(&d->table->columns));
    }
    ds_vec_clear(fresh);
    if (status == DB_OK) {
        arm->sink = queue_row;
        arm->sink_user = &q;
        status = db_next(arm, &batch);
        arm->sink = NULL;
        arm->sink_user = NULL;
    }
    if (status == DB_DONE || status == DB_ROW) status = DB_OK;
    db_page_scan_stats(arm, &pages);
    db_add_page_stats(&s->page_stats, &pages);
    db_reset_keep(arm);
    return status;
}

/* WITH RECURSIVE read by one query that wants only some of its rows
 * (LIMIT or FETCH FIRST, or EXISTS, without ORDER BY, grouping or
 * DISTINCT): its rows come an iteration at a time, as that query's scan
 * reaches the end of those it has (select.c, left_next), so a recursion
 * without an end stops once the reader has its rows, as PostgreSQL's
 * does. The table holds every row so far; the arms read working, the
 * last iteration's, in its place while an iteration runs. */
struct db_lazy_recursion {
    ds_vec_t working;              /* The table's rows own these. */
    db_map_t seen;                 /* UNION: the rows so far. */
    size_t width;                  /* The rows' width, which seen's hash reads. */
    int running;                   /* An iteration runs: no reader asks for more. */
};

static int lazy_reader(const db_stmt_t *s, const db_derived_t *d)
{
    return d->readers == 1 && s->left_derived == d && s->table == d->table && !ds_vec_size(&s->joins) &&
           (s->limit != DB_NONE || s->limit_parameter || s->existence_only) && !s->compound && !s->grouped &&
           !s->distinct && !ds_vec_size(&s->order) && !s->windowed && !s->with_ties && !s->left_copy && !d->search &&
           !d->query->offset && !d->query->offset_parameter && d->query->limit == DB_NONE &&
           !d->query->limit_parameter;
}

static void lazy_end(db_t *db, db_derived_t *d)
{
    struct db_lazy_recursion *z;
    z = d->lazy;
    if (!z) return;
    if (!d->union_all) db_map_destroy(&z->seen);
    ds_vec_destroy(&z->working);
    db_free(db, z);
    d->lazy = NULL;
}

/* An iteration's rows join the table's, those UNION has not seen, and
 * become the working rows. */
static db_status_t lazy_absorb(db_t *db, db_derived_t *d, ds_vec_t *fresh)
{
    struct db_lazy_recursion *z;
    db_table_t *t;
    db_row_slot_t *slot;
    size_t i, width;
    db_status_t status;
    z = d->lazy;
    t = d->table;
    width = ds_vec_size(&t->columns);
    status = DB_OK;
    ds_vec_clear(&z->working);
    for (i = 0; i < ds_vec_size(fresh); i++) {
        slot = (db_row_slot_t *)ds_vec_at(fresh, i);
        if (status != DB_OK) { db_row_destroy(db, slot->stored, width); continue; }
        if (!d->union_all) {
            if (db_map_contains(&z->seen, slot->stored)) { db_row_destroy(db, slot->stored, width); continue; }
            if (db_map_insert(&z->seen, slot->stored, NULL) != DS_OK) {
                status = db_alloc_error(db);
                db_row_destroy(db, slot->stored, width);
                continue;
            }
        }
        if (ds_vec_push(&t->rows, slot) != DS_OK) {
            /* UNION's map holds it: the table must own it before it goes. */
            if (!d->union_all) db_map_remove(&z->seen, slot->stored, NULL);
            db_row_destroy(db, slot->stored, width);
            status = db_alloc_error(db);
            continue;
        }
        if (ds_vec_push(&z->working, slot) != DS_OK) status = db_alloc_error(db);
    }
    ds_vec_clear(fresh);
    return status;
}

/* One iteration: the recursive arms over the working rows. */
static db_status_t lazy_iterate(db_stmt_t *s, db_derived_t *d)
{
    db_stmt_t *arms[DB_MAX_COLUMNS + 1];
    struct db_lazy_recursion *z;
    ds_vec_t rows, fresh;
    db_table_t *t;
    size_t count, i;
    db_status_t status;
    z = d->lazy;
    t = d->table;
    count = 0;
    union_arms(d->query->compound, arms, &count);
    ds_vec_init(&fresh, sizeof(db_row_slot_t), &s->db->context);
    rows = t->rows;
    t->rows = z->working;
    z->running = 1;
    status = DB_OK;
    for (i = 1; i < count && status == DB_OK; i++) status = run_arm(s, d->query, arms[i], t, &fresh);
    z->running = 0;
    z->working = t->rows;
    t->rows = rows;
    if (status == DB_OK) status = lazy_absorb(s->db, d, &fresh);
    destroy_slots(s->db, &fresh, ds_vec_size(&t->columns), 0);
    ds_vec_destroy(&fresh);
    return status;
}

/* The anchor's rows, and the state that makes the next iterations'. */
static db_status_t lazy_begin(db_stmt_t *s, db_derived_t *d)
{
    db_stmt_t *arms[DB_MAX_COLUMNS + 1];
    struct db_lazy_recursion *z;
    ds_vec_t fresh;
    size_t count, width;
    db_status_t status;
    width = ds_vec_size(&d->table->columns);
    z = (struct db_lazy_recursion *)db_calloc(s->db, 1, sizeof(*z));
    if (!z) return db_alloc_error(s->db);
    z->width = width;
    if (!d->union_all) {
        status = db_tuple_map(s, &z->seen, &z->width, 0, DB_MAP_ROLE_DISTINCT);
        if (status != DB_OK) { db_free(s->db, z); return status; }
    }
    ds_vec_init(&z->working, sizeof(db_row_slot_t), &s->db->context);
    d->lazy = z;
    d->ready = 1;
    count = 0;
    union_arms(d->query->compound, arms, &count);
    ds_vec_init(&fresh, sizeof(db_row_slot_t), &s->db->context);
    z->running = 1;
    status = run_arm(s, d->query, arms[0], d->table, &fresh);
    z->running = 0;
    if (status == DB_OK) status = lazy_absorb(s->db, d, &fresh);
    destroy_slots(s->db, &fresh, width, 0);
    ds_vec_destroy(&fresh);
    if (status != DB_OK) {
        lazy_end(s->db, d);
        destroy_slots(s->db, &d->table->rows, width, 0);
        d->ready = 0;
    }
    return status;
}

db_status_t db_recursion_more(db_stmt_t *s, db_derived_t *d)
{
    struct db_lazy_recursion *z;
    size_t before;
    db_status_t status;
    z = d->lazy;
    if (!z || z->running) return DB_DONE;
    before = ds_vec_size(&d->table->rows);
    while (ds_vec_size(&z->working)) {
        if (DB_INTERRUPTED(s->db)) return DB_CANCELLED;
        status = lazy_iterate(s, d);
        if (status != DB_OK) return status;
        if (ds_vec_size(&d->table->rows) > before) return DB_ROW;
    }
    lazy_end(s->db, d);
    return DB_DONE;
}

static db_status_t materialize_recursive(db_stmt_t *s, db_derived_t *d)
{
    db_stmt_t *arms[DB_MAX_COLUMNS + 1];
    ds_vec_t result, fresh;
    db_map_t seen;
    db_table_t *t;
    db_row_slot_t *slot;
    size_t count, width, i, keep, cap, limit, offset;
    db_status_t status;
    t = d->table;
    width = ds_vec_size(&t->columns);
    count = 0;
    union_arms(d->query->compound, arms, &count);
    if (lazy_reader(s, d)) return lazy_begin(s, d);
    limit = d->query->limit;
    offset = d->query->offset;
    status = bound_count(d->query, d->query->limit_parameter, &limit);
    if (status == DB_OK) status = bound_count(d->query, d->query->offset_parameter, &offset);
    if (status != DB_OK) return status;
    cap = limit == DB_NONE || offset > DB_NONE - limit ? DB_NONE : limit + offset;
    ds_vec_init(&result, sizeof(db_row_slot_t), &s->db->context);
    ds_vec_init(&fresh, sizeof(db_row_slot_t), &s->db->context);
    if (!d->union_all) {
        status = db_tuple_map(s, &seen, &width, 0, DB_MAP_ROLE_DISTINCT);
        if (status != DB_OK) return status;
    }
    /* Consumers, including the arms, read the working table directly. */
    d->ready = 1;
    status = cap ? run_arm(s, d->query, arms[0], t, &fresh) : DB_OK;
    if (status == DB_OK && cap && count == 2 && !d->search && !ds_vec_size(&t->rows)) {
        status = db_correlate_arm(d->query, arms[1]);
        if (status == DB_OK) status = db_execute_at(arms[1], &s->clock_value);
        if (status == DB_OK && streaming_arm(arms[1], t)) {
            status = stream_recursive(s, d, arms[1], &fresh, &seen, cap);
            destroy_slots(s->db, &fresh, width, 0);
            ds_vec_destroy(&fresh);
            ds_vec_destroy(&result);
            if (!d->union_all) db_map_destroy(&seen);
            if (status != DB_OK) {
                destroy_slots(s->db, &t->rows, width, 0);
                d->ready = 0;
                return status;
            }
            if (offset) {
                keep = offset < ds_vec_size(&t->rows) ? offset : ds_vec_size(&t->rows);
                for (i = 0; i < keep; i++) db_row_destroy(s->db, db_slot(t, i)->stored, width);
                ds_vec_erase_range(&t->rows, 0, keep);
            }
            return DB_OK;
        }
        if (status == DB_OK) db_reset_keep(arms[1]);
    }
    while (status == DB_OK && ds_vec_size(&fresh)) {
        if (d->search) {
            status = search_rows(s->db, d->search, &fresh, 0);
            if (status != DB_OK) break;
        }
        keep = 0;
        for (i = 0; i < ds_vec_size(&fresh); i++) {
            slot = (db_row_slot_t *)ds_vec_at(&fresh, i);
            if (!d->union_all) {
                if (db_map_contains(&seen, slot->stored)) {
                    db_row_destroy(s->db, slot->stored, width);
                    continue;
                }
                if (db_map_insert(&seen, slot->stored, NULL) != DS_OK) {
                    status = db_alloc_error(s->db);
                    db_row_destroy(s->db, slot->stored, width);
                    break;
                }
            }
            ds_vec_set(&fresh, keep++, slot);
        }
        if (status != DB_OK) {
            /* Keep the rows already accepted so the cleanup below owns them. */
            for (i = i + 1; i < ds_vec_size(&fresh); i++)
                db_row_destroy(s->db, ((db_row_slot_t *)ds_vec_at(&fresh, i))->stored, width);
            ds_vec_resize(&fresh, keep, NULL);
            break;
        }
        ds_vec_resize(&fresh, keep, NULL);
        if (keep > cap - ds_vec_size(&result)) destroy_slots(s->db, &fresh, width, cap - ds_vec_size(&result));
        if (!ds_vec_size(&fresh)) break;
        if (ds_vec_append(&result, ds_vec_data(&fresh), ds_vec_size(&fresh)) != DS_OK) {
            status = db_alloc_error(s->db);
            break;
        }
        /* The arms now see only this iteration's rows; result owns them.
         * Rows that close a cycle are kept but not expanded. */
        ds_vec_clear(&t->rows);
        for (i = 0; i < ds_vec_size(&fresh); i++) {
            slot = (db_row_slot_t *)ds_vec_at(&fresh, i);
            if (marked_cycle(d->search, slot->stored)) continue;
            if (ds_vec_push(&t->rows, slot) != DS_OK) break;
        }
        if (i < ds_vec_size(&fresh)) {
            ds_vec_clear(&fresh);
            status = db_alloc_error(s->db);
            break;
        }
        ds_vec_clear(&fresh);
        if (ds_vec_size(&result) >= cap) break;
        for (i = 1; i < count && status == DB_OK; i++) status = run_arm(s, d->query, arms[i], t, &fresh);
    }
    destroy_slots(s->db, &fresh, width, 0);
    ds_vec_destroy(&fresh);
    if (!d->union_all) db_map_destroy(&seen);
    ds_vec_destroy(&t->rows);
    if (status != DB_OK) {
        destroy_slots(s->db, &result, width, 0);
        ds_vec_destroy(&result);
        ds_vec_init(&t->rows, sizeof(db_row_slot_t), &s->db->context);
        d->ready = 0;
        return status;
    }
    if (offset) {
        keep = offset < ds_vec_size(&result) ? offset : ds_vec_size(&result);
        for (i = 0; i < keep; i++)
            db_row_destroy(s->db, ((db_row_slot_t *)ds_vec_at(&result, i))->stored, width);
        ds_vec_erase_range(&result, 0, keep);
    }
    t->rows = result;
    return DB_OK;
}

/* A WITH definition can be referenced by siblings or deeper queries.
 * Only its declaring statement clears the result on reset. */
/* FOR SYSTEM_TIME: keep the versions whose [row start, row end) the
 * bounds select. AS OF x: start <= x < end. FROM x TO y: start < y and
 * x < end, when x < y. BETWEEN x AND y: start <= y and x < end, when
 * x <= y (SYMMETRIC orders them). ALL: every version. A NULL bound keeps
 * none. */
static db_status_t keep_versions(db_stmt_t *s, db_derived_t *d)
{
    db_value_t bound[2], *row;
    db_row_slot_t *slot;
    db_table_t *t;
    size_t i, kept, width;
    int keep, none;
    db_status_t status;
    t = d->table;
    width = ds_vec_size(&t->columns);
    none = 0;
    for (i = 0; i < 2; i++) {
        db_value_clear(&bound[i]);
        if (!d->system_programs[i]) continue;
        status = db_eval(s, d->system_programs[i], NULL, &bound[i]);
        if (status != DB_OK) return status;
        if (bound[i].type == DB_NULL) none = 1;
        else if (bound[i].type == DB_TIMESTAMP_TZ) {
            /* System times are UTC instants, as a zoned value holds its own. */
            bound[i].type = DB_TIMESTAMP;
            bound[i].zone = 0;
        } else if (bound[i].type != DB_DATE && bound[i].type != DB_TIMESTAMP)
            return db_fail(s->db, DB_TYPE, 0, "FOR SYSTEM_TIME bounds are timestamps");
    }
    if (!none && d->system_time == SYSTEM_TIME_BETWEEN && d->symmetric &&
        db_compare_values(&bound[0], &bound[1]) > 0) {
        db_value_t swap;
        swap = bound[0]; bound[0] = bound[1]; bound[1] = swap;
    }
    if (!none && ((d->system_time == SYSTEM_TIME_FROM && db_compare_values(&bound[0], &bound[1]) >= 0) ||
                  (d->system_time == SYSTEM_TIME_BETWEEN && db_compare_values(&bound[0], &bound[1]) > 0)))
        none = 1;
    kept = 0;
    for (i = 0; i < ds_vec_size(&t->rows); i++) {
        slot = db_slot(t, i);
        row = slot->stored;
        if (none) keep = 0;
        else if (d->system_time == SYSTEM_TIME_ALL) keep = 1;
        else keep = db_compare_values(&bound[0], &row[d->system_end]) < 0 &&
                    (d->system_time == SYSTEM_TIME_AS_OF ? db_compare_values(&row[d->system_start], &bound[0]) <= 0 :
                     d->system_time == SYSTEM_TIME_FROM ? db_compare_values(&row[d->system_start], &bound[1]) < 0 :
                     db_compare_values(&row[d->system_start], &bound[1]) <= 0);
        if (keep) *db_slot(t, kept++) = *slot;
        else db_row_destroy(s->db, row, width);
    }
    ds_vec_resize(&t->rows, kept, NULL);
    return DB_OK;
}

/* A table function's arguments, assigned to its parameters as a scalar
 * call assigns them; empty when RETURNS NULL ON NULL INPUT meets a NULL.
 * values, for an SQL/PSM body, takes them; NULL binds the body query's
 * parameters. */
static db_status_t bind_table_call(db_stmt_t *s, db_derived_t *d, size_t offset, int *empty, db_value_t *values)
{
    const db_call_t *call;
    db_derived_t *a;
    db_parameter_t *parameter;
    db_value_t args[DB_MAX_COLUMNS], value;
    db_status_t status;
    size_t i;
    call = d->call;
    a = d->call_args;
    *empty = 0;
    status = DB_OK;
    if (a) {
        a->query->clock_value = s->clock_value;
        for (i = 0; status == DB_OK && i < call->count; i++)
            status = db_eval(a->query, ((db_projection_t *)ds_vec_at(&a->query->projections, i))->program, NULL,
                             &args[i]);
    }
    for (i = 0; status == DB_OK && i < call->count; i++) {
        if (call->null_input && args[i].type == DB_NULL) { *empty = 1; break; }
        status = db_copy_cell(s->db, &call->types[i], &args[i], &value);
        if (status == DB_OK && call->domains && call->domains[i]) {
            status = db_domain_check(call->domains[i], &value);
            if (status != DB_OK) db_value_release(s->db, &value);
        }
        if (status != DB_OK) break;
        if (values) {
            values[i] = value;
            continue;
        }
        parameter = (db_parameter_t *)ds_vec_at(&d->query->parameters, i);
        db_value_release(s->db, &parameter->value);
        parameter->value = value;
        parameter->bound = 1;
    }
    if (values && (status != DB_OK || *empty)) {
        size_t j;
        for (j = 0; j < i; j++) db_value_release(s->db, &values[j]);
    }
    if (a) {
        clear_text_chunks(a->query);
        a->ready = 1;
    }
    if (status != DB_OK && status != DB_CANCELLED) db_function_error(s->db, call->name, offset);
    return status;
}

static int compare_subquery_rows(const void *a, const void *b);

/* A subquery's strings compare under its columns' collations (F690):
 * its rows hold them tagged. */
static void tag_derived(db_derived_t *d)
{
    db_column_t *column;
    db_value_t *row;
    size_t c, i, n;
    if (!d->table) return;
    n = ds_vec_size(&d->table->rows);
    for (c = 0; c < ds_vec_size(&d->table->columns); c++) {
        column = (db_column_t *)ds_vec_at(&d->table->columns, c);
        if (column->type != DB_TEXT || (!column->collation && !column->labels)) continue;
        for (i = 0; i < n; i++) {
            row = db_slot(d->table, i)->stored;
            if (!row || row[c].type != DB_TEXT) continue;
            if (column->labels) {
                /* Labels keep their positions. */
                long position;
                position = db_enum_position(column->labels, &row[c].u.basic.text);
                if (position >= 0) row[c].zone = (short)(DB_ENUM_TAG | position);
            } else row[c].zone = (short)(DB_COLLATE_TAG | column->collation);
        }
    }
}

/* ANY and ALL compare `argument op value` under the argument's explicit
 * collation, else its own, else the column's: rows sort under it. */
static void sort_subquery(db_derived_t *d, int collation)
{
    db_value_t *row;
    size_t i, count;
    count = ds_vec_size(&d->table->rows);
    for (i = 0; i < count; i++) {
        row = db_slot(d->table, i)->stored;
        if (row->type == DB_TEXT) row->zone = (short)(collation ? DB_COLLATE_TAG | collation : 0);
    }
    if (count > 1) qsort(ds_vec_data(&d->table->rows), count, sizeof(db_row_slot_t), compare_subquery_rows);
    d->sorted_collation = collation;
}

/* FOR SYSTEM_TIME keeps a version only when its row end is past the
 * first bound (the lesser, for BETWEEN SYMMETRIC): the history's arm is
 * told so for this materialization, and keep_versions still decides. */
static db_status_t materialize_source(db_stmt_t *s, db_derived_t *d, size_t offset);

/* A derived table's rows, for sources computed from another (graph_reach.c). */
db_status_t db_derived_materialize(db_stmt_t *s, db_derived_t *d) { return materialize_source(s, d, 0); }

static db_status_t time_bound(db_stmt_t *s, db_derived_t *d)
{
    db_value_t bound[2];
    size_t i;
    db_status_t status;
    for (i = 0; i < 2; i++) {
        db_value_clear(&bound[i]);
        if (!d->system_programs[i]) continue;
        status = db_eval(s, d->system_programs[i], NULL, &bound[i]);
        if (status != DB_OK) return status;
        if (bound[i].type == DB_TIMESTAMP_TZ) {
            bound[i].type = DB_TIMESTAMP;
            bound[i].zone = 0;
        }
        /* NULL keeps no version, another type fails: keep_versions says. */
        if (bound[i].type != DB_DATE && bound[i].type != DB_TIMESTAMP) return DB_OK;
    }
    if (d->system_time == SYSTEM_TIME_BETWEEN && d->symmetric && db_compare_values(&bound[0], &bound[1]) > 0)
        bound[0] = bound[1];
    d->time_arm->pushed_after = bound[0];
    d->time_arm->pushed_after_column = d->time_column;
    d->time_arm->pushed_has_after = 1;
    return DB_OK;
}

/* A table function with an SQL/PSM body: its routine runs with the call's
 * arguments, and each row it returns (RETURN NEXT, RETURN QUERY) is one of
 * the derived table's, assigned to its RETURNS TABLE. */
static db_status_t materialize_routine(db_stmt_t *s, db_derived_t *d, size_t offset)
{
    db_value_t args[DB_MAX_COLUMNS];
    db_derived_sink_t sink;
    db_status_t status;
    size_t i;
    int empty;
    status = bind_table_call(s, d, offset, &empty, args);
    if (status != DB_OK) return status;
    if (empty) { d->ready = 1; return DB_OK; }
    if (d->table && !ds_vec_size(&d->table->rows)) d->table->rows_in_blocks = 1;
    sink.db = s->db;
    sink.d = d;
    sink.offset = offset;
    status = db_table_function_run(s, d->call, args, derived_row, &sink);
    for (i = 0; i < d->call->count; i++) db_value_release(s->db, &args[i]);
    if (status != DB_OK) {
        if (status != DB_CANCELLED && status != DB_NOMEM) db_function_error(s->db, d->call->name, offset);
        clear_source(s->db, d);
        return status;
    }
    tag_derived(d);
    d->ready = 1;
    return DB_OK;
}

static db_status_t materialize_source(db_stmt_t *s, db_derived_t *d, size_t offset)
{
    db_status_t status;
    db_page_scan_stats_t pages;
    const db_batch_t *batch;
    db_derived_sink_t sink;
    if (d->ready || d->merged) return DB_OK;
    if (d->recursive) return materialize_recursive(s, d);
    if (d->match) return db_match_materialize(s, d);
    if (d->reach) return db_reach_materialize(s, d);
    if (d->file) return db_copy_read(s, d);
    if (d->call && d->call->psm) return materialize_routine(s, d, offset);
    if (d->call) {
        int empty;
        status = bind_table_call(s, d, offset, &empty, NULL);
        if (status != DB_OK) return status;
        if (empty) { d->ready = 1; return DB_OK; }
    }
    if (d->time_arm) {
        status = time_bound(s, d);
        if (status != DB_OK) return status;
    }
    /* A WITH query that changes data runs once an execution. */
    d->ran = 1;
    status = db_raw_bits(d->query, DB_RAW_REALS | DB_RAW_VALUES);
    if (status == DB_OK) status = db_execute_at(d->query, &s->clock_value);
    if (status == DB_OK && d->query->delta == DELTA_FINAL) {
        status = db_check_final(d->query, offset);
        if (status != DB_OK) db_reset_keep(d->query);
    }
    if (status != DB_OK) {
        if (d->time_arm) d->time_arm->pushed_has_after = 0;
        return status;
    }
    d->exists = 0;
    /* Its rows go together (clear_source): from blocks, unless versions
     * are dropped one by one. */
    if (d->table && !d->system_time && !ds_vec_size(&d->table->rows)) d->table->rows_in_blocks = 1;
    if (d->kind != SOURCE_EXISTS && d->table && ds_vec_size(&d->table->columns) == d->query->batch.column_count) {
        sink.db = s->db;
        sink.d = d;
        sink.offset = offset;
        d->query->sink = derived_row;
        d->query->sink_user = &sink;
    }
    while ((status = db_next(d->query, &batch)) == DB_ROW) {
        if (d->kind == SOURCE_EXISTS) {
            d->exists = 1;
            status = DB_DONE;
            break;
        }
        if (d->kind == SOURCE_SCALAR && ds_vec_size(&d->table->rows)) {
            status = db_fail(s->db, DB_CONSTRAINT, offset, "scalar subquery returned multiple rows");
            break;
        }
        status = append_derived(d, batch);
        if (status != DB_OK) break;
    }
    d->query->sink = NULL;
    d->query->sink_user = NULL;
    /* Arms open as their rows are fetched: the bound held until now. */
    if (d->time_arm) d->time_arm->pushed_has_after = 0;
    db_page_scan_stats(d->query, &pages);
    db_add_page_stats(&s->page_stats, &pages);
    db_reset_keep(d->query);
    if (status != DB_DONE) return status;
    if (d->system_time) {
        status = keep_versions(s, d);
        if (status != DB_OK) return status;
    }
    tag_derived(d);
    if (d->loop_column) {
        size_t i;
        db_value_t *row;
        for (i = 0; i < ds_vec_size(&d->table->rows); i++) {
            row = db_slot(d->table, i)->stored;
            if (row && row[d->loop_column - 1].type == DB_BOOLEAN && row[d->loop_column - 1].u.basic.integer) {
                clear_source(s->db, d);
                return db_fail_state(s->db, "22000", DB_CONSTRAINT, offset, "CONNECT BY loop in user data");
            }
        }
    }
    d->ready = 1;
    return DB_OK;
}

static int compare_subquery_rows(const void *a, const void *b)
{
    return db_compare_values(((const db_row_slot_t *)a)->stored, ((const db_row_slot_t *)b)->stored);
}

/* Equal keys occupy [lower, upper) after the NULL prefix. Two bounds
 * suffice for all six comparisons, including duplicates and mixed numerics. */
static size_t query_bound(db_derived_t *d, const db_value_t *key, int upper)
{
    size_t lo, hi, mid;
    int cmp;
    if (d->int_keys && key->type == DB_INTEGER) {
        long k;
        k = key->u.basic.integer;
        lo = 0;
        hi = d->int_count;
        while (lo < hi) {
            mid = lo + (hi - lo) / 2;
            if (d->int_keys[mid] < k || (upper && d->int_keys[mid] == k)) lo = mid + 1;
            else hi = mid;
        }
        return lo;
    }
    lo = d->nulls;
    hi = ds_vec_size(&d->table->rows);
    while (lo < hi) {
        mid = lo + (hi - lo) / 2;
        cmp = db_compare_values(db_slot(d->table, mid)->stored, key);
        if (cmp < 0 || (!cmp && upper)) lo = mid + 1;
        else hi = mid;
    }
    return lo - d->nulls;
}

/* UNIQUE (query): true when no two rows without a NULL are equal, found
 * by sorting those rows on all columns. Returns -1 when out of memory. */
typedef struct unique_row {
    const db_value_t *row;
    size_t width;
} unique_row_t;

static int compare_unique_rows(const void *a, const void *b)
{
    const unique_row_t *x, *y;
    size_t i;
    int c;
    x = (const unique_row_t *)a;
    y = (const unique_row_t *)b;
    for (i = 0; i < x->width; i++) {
        c = db_compare_values(&x->row[i], &y->row[i]);
        if (c) return c;
    }
    return 0;
}

static int unique_rows(db_derived_t *d)
{
    unique_row_t *rows;
    const db_value_t *row;
    size_t i, j, n, count, width;
    int unique;
    count = ds_vec_size(&d->table->rows);
    width = ds_vec_size(&d->table->columns);
    if (count < 2) return 1;
    rows = (unique_row_t *)db_alloc(d->query->db, count * sizeof(*rows));
    if (!rows) return -1;
    for (i = n = 0; i < count; i++) {
        row = db_slot(d->table, i)->stored;
        for (j = 0; j < width && row[j].type != DB_NULL; j++) {}
        if (j < width) continue;
        rows[n].row = row;
        rows[n++].width = width;
    }
    qsort(rows, n, sizeof(*rows), compare_unique_rows);
    unique = 1;
    for (i = 1; unique && i < n; i++)
        if (!compare_unique_rows(&rows[i - 1], &rows[i])) unique = 0;
    db_free(d->query->db, rows);
    return unique;
}

static db_status_t prepare_subquery(db_stmt_t *s, db_derived_t *d, size_t offset)
{
    size_t count;
    db_status_t status;
    if (!d->ready) {
        status = materialize_source(s, d, offset);
        if (status != DB_OK) return status;
        if (d->row_width) {
            /* Rows without a NULL are hashed for exact matches; the others
             * are counted, as only they (or a NULL operand) leave UNKNOWN. */
            size_t columns[DB_MAX_COLUMNS], i, j;
            db_index_t *ix;
            db_value_t *row;
            for (j = 0; j < d->row_width; j++) columns[j] = j;
            status = db_index_new(s->db, d->table, "", columns, d->row_width, NULL, &ix);
            if (status != DB_OK) return status;
            if (ds_vec_push(&d->table->indexes, &ix) != DS_OK) {
                db_index_free(s->db, ix);
                return db_alloc_error(s->db);
            }
            d->nulls = 0;
            for (i = 0; i < ds_vec_size(&d->table->rows); i++) {
                row = db_slot(d->table, i)->stored;
                for (j = 0; j < d->row_width && row[j].type != DB_NULL; j++) {}
                if (j < d->row_width) d->nulls++;
            }
        } else if (d->kind == SOURCE_UNIQUE) {
            d->exists = unique_rows(d);
            if (d->exists < 0) return db_alloc_error(s->db);
        } else if (d->kind == SOURCE_ANY || d->kind == SOURCE_ALL) {
            count = ds_vec_size(&d->table->rows);
            d->sorted_collation = ((db_column_t *)ds_vec_at(&d->table->columns, 0))->collation;
            if (count > 1)
                qsort(ds_vec_data(&d->table->rows), count, sizeof(db_row_slot_t), compare_subquery_rows);
            d->nulls = 0;
            while (d->nulls < count && db_slot(d->table, d->nulls)->stored->type == DB_NULL)
                d->nulls++;
            /* INTEGER values search as plain longs. */
            if (count - d->nulls > 8) {
                size_t i;
                for (i = d->nulls; i < count && db_slot(d->table, i)->stored->type == DB_INTEGER; i++) {}
                if (i == count) {
                    d->int_keys = (long *)db_alloc(s->db, (count - d->nulls) * sizeof(long));
                    if (!d->int_keys) return db_alloc_error(s->db);
                    for (i = d->nulls; i < count; i++)
                        d->int_keys[i - d->nulls] = db_slot(d->table, i)->stored->u.basic.integer;
                    d->int_count = count - d->nulls;
                    /* Keys within 64K values: one bit each answers IN. */
                    d->int_base = d->int_keys[0];
                    d->int_span = (unsigned long)d->int_keys[d->int_count - 1] - (unsigned long)d->int_base;
                    if (d->int_span < 65536UL) {
                        d->int_span++;
                        d->int_bits = (unsigned char *)db_calloc(s->db, (d->int_span + 7) / 8, 1);
                        if (!d->int_bits) return db_alloc_error(s->db);
                        for (i = 0; i < d->int_count; i++) {
                            unsigned long bit;
                            bit = (unsigned long)d->int_keys[i] - (unsigned long)d->int_base;
                            d->int_bits[bit / 8] |= (unsigned char)(1U << (bit % 8));
                        }
                    }
                }
            }
        }
    }
    return DB_OK;
}

/* The enclosing statement typed the subquery's outer operands. A change
 * makes the subquery check its programs again before it next runs. */
/* Retype the subquery's programs with its outer types and settle result
 * columns whose types depended on them. Errors surface on execution. */
static int recheck_programs(db_stmt_t *q);

/* FROM items of q that read its outer references learn their types now,
 * in order: a LATERAL item reads the columns of those before it, so q's
 * programs are typed again after each. */
static void retype_nested(db_stmt_t *q)
{
    db_value_t types[DB_MAX_COLUMNS];
    db_join_t *join;
    size_t i, k;
    if (q->left_programs) {
        for (k = 0; k < q->left_derived->correlated; k++) {
            db_value_clear(&types[k]);
            types[k].u.basic.integer = q->left_programs[k]->type;
            types[k].zone = (short)q->left_programs[k]->small;
        }
        db_correlate_types(q->left_derived, types);
        (void)recheck_programs(q);
    }
    for (i = 0; i < ds_vec_size(&q->joins); i++) {
        join = (db_join_t *)ds_vec_at(&q->joins, i);
        if (!join->lateral_refs || !join->lateral) continue;
        for (k = 0; k < join->derived->correlated; k++) {
            db_value_clear(&types[k]);
            types[k].u.basic.integer = join->lateral[k]->type;
            types[k].zone = (short)join->lateral[k]->small;
        }
        db_correlate_types(join->derived, types);
        (void)recheck_programs(q);
    }
}

static int recheck_programs(db_stmt_t *q)
{
    size_t i;
    for (i = 0; i < ds_vec_size(&q->programs); i++) {
        if (db_check_program(q, *(db_program_t **)ds_vec_at(&q->programs, i), 0) != DB_OK) {
            db_clear_error(q->db);
            return 0;
        }
    }
    return 1;
}

/* Types settle from the outside in: a derived table's columns that read
 * outer references are typed once its enclosing statement types them,
 * and so are the FROM items inside it that read them further. */
static void retype_correlated(db_derived_t *d)
{
    db_stmt_t *q;
    db_column_t *column;
    db_projection_t *p;
    size_t i;
    int type;
    q = d->query;
    if (!recheck_programs(q)) return;
    if (q->series && q->series->type == DB_UNKNOWN) {
        /* A series of the rows before it: their bounds' types settle its
         * (an INTEGER series when they stay unknown, as parameters do). */
        db_series_settle(q);
        if (!recheck_programs(q)) return;
    }
    retype_nested(q);
    if (!recheck_programs(q)) return;
    /* A VALUES query's columns unify its rows' types, outer ones now known. */
    if (q->values_query && db_values_types(q) != DB_OK) { db_clear_error(q->db); return; }
    for (i = 0; d->table && i < ds_vec_size(&d->table->columns) && i < ds_vec_size(&q->projections); i++) {
        column = (db_column_t *)ds_vec_at(&d->table->columns, i);
        if ((int)column->type != DB_UNKNOWN) continue;
        p = (db_projection_t *)ds_vec_at(&q->projections, i);
        type = q->values_query ? p->values_type : p->program->type;
        if (type != DB_UNKNOWN && type != DB_NULL && type != DB_PAIR) {
            column->type = (db_type_t)type;
            if (type == DB_DECIMAL) column->precision = 0;
            if (db_is_temporal(type) && type != DB_DATE) column->precision = 6;
            column->smallint = (type == DB_INTEGER || type == DB_ARRAY + DB_INTEGER) &&
                               db_result_small(q, i) == DB_SMALL_YES;
            if (type == DB_TEXT || type == DB_ARRAY + DB_TEXT)
                column->pg_type = (unsigned char)db_small_pg(db_result_small(q, i));
            if (db_pg_ranged(column->pg_type)) column->collation = db_range_collation(column->pg_type);
        }
    }
}

/* A compound's inputs that read its outer references learn their types,
 * and then the compound's columns. */
static void retype_compound(db_derived_t *d)
{
    db_value_t types[DB_MAX_COLUMNS];
    db_stmt_t *q;
    db_derived_t *a;
    db_column_t *column;
    db_projection_t *p;
    size_t i, k;
    int type;
    q = d->query;
    if (!recheck_programs(q)) return;
    for (a = q->sources; a; a = a->next) {
        if (!a->arm_programs) continue;
        for (k = 0; k < a->correlated; k++) {
            db_value_clear(&types[k]);
            types[k].u.basic.integer = a->arm_programs[k]->type;
            types[k].zone = (short)a->arm_programs[k]->small;
        }
        db_correlate_types(a, types);
    }
    if (db_set_types(q, q->compound) != DB_OK) { db_clear_error(q->db); return; }
    if (!recheck_programs(q)) return;
    for (i = 0; d->table && i < ds_vec_size(&d->table->columns) && i < ds_vec_size(&q->projections); i++) {
        column = (db_column_t *)ds_vec_at(&d->table->columns, i);
        if ((int)column->type != DB_UNKNOWN) continue;
        p = (db_projection_t *)ds_vec_at(&q->projections, i);
        type = p->program->type;
        if (type != DB_UNKNOWN && type != DB_NULL && type != DB_PAIR) {
            column->type = (db_type_t)type;
            if (type == DB_DECIMAL) column->precision = 0;
            if (db_is_temporal(type) && type != DB_DATE) column->precision = 6;
            column->smallint = (type == DB_INTEGER || type == DB_ARRAY + DB_INTEGER) &&
                               db_result_small(q, i) == DB_SMALL_YES;
            if (type == DB_TEXT || type == DB_ARRAY + DB_TEXT)
                column->pg_type = (unsigned char)db_small_pg(db_result_small(q, i));
            if (db_pg_ranged(column->pg_type)) column->collation = db_range_collation(column->pg_type);
        }
    }
}

void db_correlate_types(db_derived_t *d, const db_value_t *types)
{
    db_outer_ref_t *ref;
    size_t i;
    int type, small, changed;
    /* A table function's columns are declared; its arguments' types settle. */
    if (d->call_args) { db_correlate_types(d->call_args, types); return; }
    changed = 0;
    for (i = 0; i < d->correlated; i++) {
        ref = (db_outer_ref_t *)ds_vec_at(&d->query->outer_refs, i);
        type = (int)types[i].u.basic.integer;
        /* The type stack's zone: whether it is SMALLINT, or of which
         * PostgreSQL type (db_check_program). */
        small = types[i].zone == DB_SMALL_YES || db_small_pg(types[i].zone) ? types[i].zone : DB_SMALL_NO;
        if (type == DB_NULL || (type == ref->type && small == ref->small)) continue;
        ref->type = type;
        ref->small = small;
        d->query->binding_types_valid = 0;
        changed = 1;
    }
    if ((changed || (d->query->series && d->query->series->type == DB_UNKNOWN)) && !d->query->compound)
        retype_correlated(d);
    else if (changed) retype_compound(d);
}

static int same_outer_value(const db_value_t *a, const db_value_t *b)
{
    if (a->type != b->type) return 0;
    if (a->type == DB_NULL) return 1;
    if (db_is_string(a->type))
        return a->u.basic.text.size == b->u.basic.text.size &&
               !memcmp(a->u.basic.text.data, b->u.basic.text.data, a->u.basic.text.size);
    return db_compare_values(a, b) == 0;
}

/* A query whose programs call nothing that may give another value for the
 * same inputs: no RANDOM, UUIDs, sequences or SQL-invoked routines. */
static int deterministic_query(const db_stmt_t *q, size_t depth)
{
    const db_program_t *program;
    const db_instruction_t *code;
    const db_derived_t *d;
    size_t i, j, n;
    if (!q || depth > 16) return 0;
    for (i = 0; i < ds_vec_size((ds_vec_t *)&q->programs); i++) {
        program = *(db_program_t **)ds_vec_at((ds_vec_t *)&q->programs, i);
        code = (const db_instruction_t *)DB_VDATA(&program->code);
        n = DB_VSIZE(&program->code);
        for (j = 0; j < n; j++) {
            if (code[j].op == OP_RANDOM || code[j].op == OP_UUID || code[j].op == OP_NEXTVAL ||
                code[j].op == OP_CURRVAL || code[j].op == OP_SETVAL || code[j].op == OP_CALL ||
                code[j].op == OP_SET_CONFIG || code[j].op == OP_CURRENT_SETTING || code[j].op == OP_ADVISORY ||
                code[j].op == OP_RAISE_ERROR ||
                (code[j].op == OP_CQL && db_cql_volatile((int)code[j].value.u.basic.integer)) ||
                (code[j].op == OP_CONTRIB && db_contrib_volatile((int)code[j].value.u.basic.integer))) return 0;
            if (code[j].op == OP_SUBQUERY && !deterministic_query(code[j].value.u.query->query, depth + 1)) return 0;
        }
    }
    for (d = q->sources; d; d = d->next)
        if (d->call || !deterministic_query(d->query, depth + 1)) return 0;
    return 1;
}

static int calls_writer(const db_stmt_t *q, size_t depth)
{
    const db_program_t *program;
    const db_instruction_t *code;
    const db_derived_t *d;
    size_t i, j, n;
    if (!q) return 0;
    if (depth > 32) return 1;
    for (i = 0; i < ds_vec_size((ds_vec_t *)&q->programs); i++) {
        program = *(db_program_t **)ds_vec_at((ds_vec_t *)&q->programs, i);
        code = (const db_instruction_t *)DB_VDATA(&program->code);
        n = DB_VSIZE(&program->code);
        for (j = 0; j < n; j++) {
            if (code[j].op == OP_CALL) {
                const db_call_t *call;
                call = code[j].value.u.call;
                if (call->writes || (call->body && calls_writer(call->body->query, depth + 1))) return 1;
            }
            if (code[j].op == OP_SUBQUERY && calls_writer(code[j].value.u.query->query, depth + 1)) return 1;
        }
    }
    for (d = q->sources; d; d = d->next)
        if ((d->call && d->call->writes) || calls_writer(d->query, depth + 1)) return 1;
    return 0;
}

int db_calls_writer(db_stmt_t *q)
{
    if (!q->writer_calls) q->writer_calls = calls_writer(q, 0) ? 2 : 1;
    return q->writer_calls == 2;
}

/* A statement that calls no SQL-invoked routine, which might change the
 * tables a subquery reads between two of its rows. */
static int calls_nothing(const db_stmt_t *q)
{
    const db_program_t *program;
    const db_instruction_t *code;
    size_t i, j, n;
    for (i = 0; i < ds_vec_size((ds_vec_t *)&q->programs); i++) {
        program = *(db_program_t **)ds_vec_at((ds_vec_t *)&q->programs, i);
        code = (const db_instruction_t *)DB_VDATA(&program->code);
        n = DB_VSIZE(&program->code);
        for (j = 0; j < n; j++) if (code[j].op == OP_CALL) return 0;
    }
    return 1;
}

/* Outer values that name their result: equal ones are the same value. */
static int memo_keys(const db_value_t *values, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++) {
        if (values[i].type == DB_TEXT ? values[i].zone || values[i].u.basic.integer :
            values[i].type != DB_INTEGER && values[i].type != DB_BIGINT && values[i].type != DB_NULL &&
            values[i].type != DB_BOOLEAN && values[i].type != DB_DATE) return 0;
    }
    return 1;
}

/* An earlier result for these outer values, when the subquery is
 * deterministic and its outer values repeat often enough to pay. */
static db_status_t memo_find(db_stmt_t *s, db_derived_t *d, const db_value_t *values, db_value_t *out, int *hit)
{
    db_value_t *found;
    db_status_t status;
    *hit = 0;
    if (d->memo_state >= 2 || !memo_keys(values, d->correlated)) return DB_OK;
    if (!d->memo_state) {
        /* Only a query's: a write's subqueries may read what it changes. */
        if (s->kind != ST_SELECT || !calls_nothing(s) || !deterministic_query(d->query, 0)) {
            d->memo_state = 3;
            return DB_OK;
        }
        d->memo = (db_map_t *)db_alloc(s->db, sizeof(*d->memo));
        if (!d->memo) return db_alloc_error(s->db);
        status = db_tuple_map_db(s->db, d->memo, &d->correlated, sizeof(db_value_t), DB_MAP_ROLE_OTHER);
        if (status != DB_OK) { db_free(s->db, d->memo); d->memo = NULL; return status; }
        d->memo_state = 1;
    }
    found = (db_value_t *)db_map_get(d->memo, values);
    if (found) {
        *out = *found;
        d->memo_hits++;
        *hit = 1;
        return DB_OK;
    }
    /* Mostly new values: the map costs more than it saves. */
    if (++d->memo_misses > 512 && d->memo_hits < d->memo_misses) d->memo_state = 2;
    return DB_OK;
}

static db_status_t memo_keep(db_stmt_t *s, db_derived_t *d, const db_value_t *values, const db_value_t *result)
{
    db_value_t key[DB_MAX_COLUMNS], value;
    db_status_t status;
    if (d->memo_state != 1 || !memo_keys(values, d->correlated) || db_map_size(d->memo) >= 65536 ||
        (db_is_string(result->type) && result->u.basic.text.size > 4096)) return DB_OK;
    memcpy(key, values, d->correlated * sizeof(*key));
    value = *result;
    status = db_hold_text(s->db, key, d->correlated, &d->memo_text);
    if (status == DB_OK) status = db_hold_text(s->db, &value, 1, &d->memo_text);
    if (status != DB_OK) return status;
    if (db_map_insert(d->memo, key, &value) != DS_OK) return db_alloc_error(s->db);
    return DB_OK;
}

/* Re-execute a correlated subquery only when its outer values change.
 * The subquery owns copies, so its OP_OUTER leaves outlive the outer row. */
static db_status_t correlate(db_stmt_t *s, db_derived_t *d, const db_value_t *values)
{
    db_outer_ref_t *ref;
    db_value_t copy;
    size_t i;
    if (d->call_args) {
        /* New argument values run the table function's body again. */
        db_status_t status;
        if (!d->ready) d->call_args->ready = 0;
        status = correlate(s, d->call_args, values);
        if (status == DB_OK && !d->call_args->ready) clear_source(s->db, d);
        return status;
    }
    if (d->ready) {
        for (i = 0; i < d->correlated; i++) {
            ref = (db_outer_ref_t *)ds_vec_at(&d->query->outer_refs, i);
            if (!same_outer_value(&ref->value, &values[i])) break;
        }
        if (i == d->correlated) return DB_OK;
    }
    clear_source(s->db, d);
    for (i = 0; i < d->correlated; i++) {
        ref = (db_outer_ref_t *)ds_vec_at(&d->query->outer_refs, i);
        copy = values[i];
        if (db_is_string(copy.type)) {
            char *data;
            data = (char *)db_alloc(s->db, copy.u.basic.text.size + 1);
            if (!data) return db_alloc_error(s->db);
            memcpy(data, values[i].u.basic.text.data, copy.u.basic.text.size);
            copy.u.basic.text.data = data;
        }
        db_value_release(s->db, &ref->value);
        ref->value = copy;
    }
    return DB_OK;
}

/* A set operation's input that reads names around the compound: their
 * current values, before it runs. */
db_status_t db_correlate_arm(db_stmt_t *owner, db_stmt_t *arm)
{
    db_value_t values[DB_MAX_COLUMNS];
    db_derived_t *d;
    size_t i;
    db_status_t status;
    for (d = owner->sources; d && d->query != arm; d = d->next) {}
    if (!d || !d->arm_programs) return DB_OK;
    for (i = 0; i < d->correlated; i++) {
        status = db_eval(owner, d->arm_programs[i], NULL, &values[i]);
        if (status != DB_OK) return status;
    }
    d->ready = 0;
    return correlate(owner, d, values);
}

/* The first FROM item, a derived table reading enclosing queries. */
static db_status_t enclosed_source(db_stmt_t *s)
{
    db_value_t values[DB_MAX_COLUMNS];
    size_t i;
    db_status_t status;
    for (i = 0; i < s->left_derived->correlated; i++) {
        status = db_eval(s, s->left_programs[i], NULL, &values[i]);
        if (status != DB_OK) return status;
    }
    status = correlate(s, s->left_derived, values);
    if (status == DB_OK) status = materialize_source(s, s->left_derived, 0);
    return status;
}

/* A LATERAL join's input for the current joined prefix. */
/* A keyed join's derived table for the current prefix: filled again,
 * with the prefix's value pushed into its arms, when that value differs
 * from the last one (rows come grouped by key often enough). */
db_status_t db_keyed_source(db_stmt_t *s, db_join_t *join)
{
    db_pushdown_t *pd;
    const db_value_t *v;
    size_t i;
    db_status_t status;
    v = &s->joined_row[join->keyed_column];
    if (join->keyed_has_last && v->type == join->keyed_last.type &&
        (v->type == DB_NULL || db_compare_values(v, &join->keyed_last) == 0)) return DB_OK;
    pd = join->keyed;
    pd->bound[0] = *v;
    for (i = 0; i < pd->arm_count; i++) {
        pd->arms[i]->pushed_values = pd->bound;
        pd->arms[i]->pushed_count = 1;
        pd->arms[i]->pushed_column = pd->columns[i];
    }
    db_drop_join_hash(s->db, join);
    clear_source(s->db, join->derived);
    status = materialize_source(s, join->derived, 0);
    for (i = 0; i < pd->arm_count; i++) {
        pd->arms[i]->pushed_values = NULL;
        pd->arms[i]->pushed_count = 0;
    }
    if (status != DB_OK) {
        join->keyed_has_last = 0;
        return status;
    }
    join->keyed_last = *v;
    join->keyed_has_last = 1;
    return DB_OK;
}

db_status_t db_lateral_source(db_stmt_t *s, db_join_t *join)
{
    db_value_t values[DB_MAX_COLUMNS];
    size_t i;
    db_status_t status;
    for (i = 0; i < join->derived->correlated; i++) {
        status = db_eval(s, join->lateral[i], s->joined_row, &values[i]);
        if (status != DB_OK) return status;
    }
    status = correlate(s, join->derived, values);
    if (status == DB_OK) status = materialize_source(s, join->derived, 0);
    return status;
}

/* (a, b, ...) IN (query) under SQL's three-valued logic: TRUE when a row
 * equals the operand, UNKNOWN when none does but one could (a NULL on
 * either side, every other column equal), else FALSE. */
static db_status_t row_membership(db_derived_t *d, const db_value_t *argument, db_value_t *out)
{
    db_index_t *ix;
    db_value_t *row;
    size_t columns[DB_MAX_COLUMNS], count, i, j, w;
    int nulls;
    w = d->row_width;
    count = ds_vec_size(&d->table->rows);
    out->type = DB_BOOLEAN;
    out->u.basic.integer = 0;
    if (!count) return DB_OK;
    for (j = nulls = 0; j < w; j++) {
        columns[j] = j;
        if (argument[j].type == DB_NULL) nulls = 1;
    }
    ix = *(db_index_t **)ds_vec_at(&d->table->indexes, 0);
    if (!nulls && db_index_key_usable(d->table, columns, w, argument)) {
        if (db_index_find(d->query->db, ix, d->table, argument, NULL, 0)) {
            out->u.basic.integer = 1;
            return DB_OK;
        }
        if (!d->nulls) return DB_OK;
    }
    for (i = 0; i < count; i++) {
        row = db_slot(d->table, i)->stored;
        for (j = 0; j < w; j++)
            if (row[j].type != DB_NULL && argument[j].type != DB_NULL && db_compare_values(&argument[j], &row[j]))
                break;
        if (j < w) continue;
        for (j = 0; j < w && row[j].type != DB_NULL && argument[j].type != DB_NULL; j++) {}
        if (j == w) {
            out->u.basic.integer = 1;
            return DB_OK;
        }
        out->type = DB_NULL;
    }
    return DB_OK;
}

/* The match predicate (8.13): never unknown. SIMPLE is true when the row
 * has a NULL, PARTIAL and FULL when it is all NULL, and FULL is false when
 * it has some; otherwise a row of the query must equal the row (PARTIAL:
 * in its non-NULL values), exactly one with UNIQUE. */
static db_status_t row_match(db_derived_t *d, const db_value_t *argument, db_value_t *out)
{
    db_index_t *ix;
    db_value_t *row;
    size_t columns[DB_MAX_COLUMNS], count, i, j, w, nulls, matches;
    w = d->row_width;
    count = ds_vec_size(&d->table->rows);
    out->type = DB_BOOLEAN;
    out->u.basic.integer = 1;
    for (j = nulls = 0; j < w; j++) {
        columns[j] = j;
        if (argument[j].type == DB_NULL) nulls++;
    }
    if (nulls && (d->match_type == 1 || nulls == w)) return DB_OK;
    out->u.basic.integer = 0;
    if (nulls && d->match_type == 3) return DB_OK;
    ix = *(db_index_t **)ds_vec_at(&d->table->indexes, 0);
    if (!nulls && !d->match_unique && db_index_key_usable(d->table, columns, w, argument)) {
        out->u.basic.integer = db_index_find(d->query->db, ix, d->table, argument, NULL, 0) != 0;
        return DB_OK;
    }
    for (i = matches = 0; i < count && matches < 2; i++) {
        row = db_slot(d->table, i)->stored;
        for (j = 0; j < w; j++)
            if (argument[j].type != DB_NULL && db_compare_values(&argument[j], &row[j])) break;
        if (j == w) matches++;
    }
    out->u.basic.integer = d->match_unique ? matches == 1 : matches != 0;
    return DB_OK;
}

db_status_t db_subquery(db_stmt_t *s, db_derived_t *d, const db_value_t *argument,
                        size_t offset, db_value_t *out)
{
    db_status_t status;
    db_value_t tagged;
    const db_value_t *outer;
    size_t count, valid, matches;
    int all, memo;
    memo = 0;
    outer = NULL;
    if (d->correlated) {
        outer = argument + (d->row_width ? d->row_width : d->kind == SOURCE_ANY || d->kind == SOURCE_ALL ? 1 : 0);
        if (((d->kind == SOURCE_SCALAR && !d->row_width) || d->kind == SOURCE_EXISTS) && !d->match_type) {
            /* Outer values seen before, not just the last ones: their result. */
            int hit;
            status = memo_find(s, d, outer, out, &hit);
            if (status != DB_OK || hit) return status;
            memo = d->memo_state == 1;
        }
        status = correlate(s, d, outer);
        if (status != DB_OK) return status;
    }
    status = prepare_subquery(s, d, offset);
    if (status != DB_OK) return status;
    count = ds_vec_size(&d->table->rows);
    if (d->match_type) return row_match(d, argument, out);
    if (d->row_width && d->kind == SOURCE_SCALAR) {
        /* No row compares as a row of NULLs. */
        db_value_t nulls[DB_MAX_COLUMNS];
        int result;
        memset(nulls, 0, sizeof(nulls));
        result = db_row_test(argument, count ? db_slot(d->table, 0)->stored : nulls, d->row_width, d->comparison);
        if (result >= 0) {
            out->type = DB_BOOLEAN;
            out->u.basic.integer = result;
        }
        return DB_OK;
    }
    if (d->row_width) return row_membership(d, argument, out);
    if (d->kind == SOURCE_SCALAR) {
        if (count) *out = db_slot(d->table, 0)->stored[d->field];
        /* The next outer row replaces the subquery's rows. */
        if (count && d->correlated && db_is_string(out->type) && out->u.basic.text.size) {
            char *data;
            data = (char *)db_text_alloc(s, out->u.basic.text.size);
            if (!data) return db_alloc_error(s->db);
            memcpy(data, out->u.basic.text.data, out->u.basic.text.size);
            out->u.basic.text.data = data;
        }
        return memo ? memo_keep(s, d, outer, out) : DB_OK;
    }
    if (d->kind == SOURCE_EXISTS || d->kind == SOURCE_UNIQUE) {
        out->type = DB_BOOLEAN;
        out->u.basic.integer = d->exists;
        return memo ? memo_keep(s, d, outer, out) : DB_OK;
    }
    if (d->kind == SOURCE_ARRAY || d->kind == SOURCE_MULTISET) {
        /* The rows' values, in the query's order (6.38, 6.41). */
        db_value_t *elements;
        size_t i;
        int type;
        type = ((db_column_t *)ds_vec_at(&d->table->columns, 0))->type;
        type = (d->kind == SOURCE_ARRAY ? DB_ARRAY : DB_MULTISET) + (type == DB_UNKNOWN ? DB_NULL : type);
        elements = (db_value_t *)db_alloc(s->db, (count + 1) * sizeof(*elements));
        if (!elements) return db_alloc_error(s->db);
        for (i = 0; i < count; i++) elements[i] = db_slot(d->table, i)->stored[0];
        status = db_collection_build(s, offset, type, elements, count, out);
        db_free(s->db, elements);
        return status;
    }
    all = d->kind == SOURCE_ALL;
    if (count && argument->type == DB_NULL) return DB_OK;
    if (db_zone_mixed(argument->type, ((db_column_t *)ds_vec_at(&d->table->columns, 0))->type)) {
        /* A datetime beside rows of the other kind (with or without a
         * time zone): the argument as theirs, through the session's zone. */
        status = db_zone_as(s->db, argument, ((db_column_t *)ds_vec_at(&d->table->columns, 0))->type, offset, &tagged);
        if (status != DB_OK) return status;
        argument = &tagged;
    }
    if (argument->type == DB_TEXT && (db_collation_tag(argument) || d->sorted_collation)) {
        int tag, want;
        tag = db_collation_tag(argument);
        want = tag ? tag & 0x7F : ((db_column_t *)ds_vec_at(&d->table->columns, 0))->collation;
        if (want != d->sorted_collation) sort_subquery(d, want);
        tagged = *argument;
        tagged.zone = (short)(want ? DB_COLLATE_TAG | want : 0);
        argument = &tagged;
    }
    valid = count - d->nulls;
    if (d->int_bits && argument->type == DB_INTEGER && d->comparison == OP_EQ && !all) {
        matches = db_int_member(d, argument->u.basic.integer);
        if (d->nulls && !matches) return DB_OK;
        out->type = DB_BOOLEAN;
        out->u.basic.integer = matches != 0;
        return DB_OK;
    }
    if (d->int_keys && argument->type == DB_INTEGER && d->comparison == OP_EQ && !all) {
        /* IN over INTEGERs: one search finds whether the value is there. */
        size_t lo, hi, mid;
        long k;
        k = argument->u.basic.integer;
        lo = 0;
        hi = d->int_count;
        while (lo < hi) {
            mid = lo + (hi - lo) / 2;
            if (d->int_keys[mid] < k) lo = mid + 1;
            else hi = mid;
        }
        matches = lo < d->int_count && d->int_keys[lo] == k;
        if (d->nulls && !matches) return DB_OK;
        out->type = DB_BOOLEAN;
        out->u.basic.integer = matches != 0;
        return DB_OK;
    }
    switch (d->comparison) {
    case OP_LT: matches = valid - query_bound(d, argument, 1); break;
    case OP_LE: matches = valid - query_bound(d, argument, 0); break;
    case OP_GT: matches = query_bound(d, argument, 0); break;
    case OP_GE: matches = query_bound(d, argument, 1); break;
    default:
        matches = query_bound(d, argument, 1) - query_bound(d, argument, 0);
        if (d->comparison == OP_NE) matches = valid - matches;
        break;
    }
    /* A definite match decides ANY. A definite mismatch decides ALL.
     * Otherwise a NULL comparison leaves the result unknown. */
    if (d->nulls && (all ? matches == valid : !matches)) return DB_OK;
    out->type = DB_BOOLEAN;
    out->u.basic.integer = all ? matches == valid : matches != 0;
    return DB_OK;
}

/* An SQL-invoked function: assign the arguments to its parameters and
 * evaluate the body's expression in its own statement, whose subqueries
 * materialize and correlate as in any query; the caller clears them when
 * it finishes. The value moves to the caller's row text. */
db_status_t db_call_function(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    const db_call_t *call;
    db_stmt_t *q;
    db_parameter_t *parameter;
    db_value_t value;
    db_status_t status;
    size_t i;
    call = ins->value.u.call;
    db_value_clear(out);
    db_value_clear(&value);
    if (call->null_input)
        for (i = 0; i < call->count; i++) if (args[i].type == DB_NULL) return DB_OK;
    if (call->psm) {
        /* SQL/PSM: the arguments as the parameters' types, then the body. */
        db_value_t values[DB_MAX_COLUMNS];
        status = DB_OK;
        for (i = 0; i < call->count; i++) db_value_clear(&values[i]);
        for (i = 0; status == DB_OK && i < call->count; i++) {
            if (args[i].type != DB_NULL) status = db_copy_cell(s->db, &call->types[i], &args[i], &values[i]);
            if (status == DB_OK && call->domains && call->domains[i])
                status = db_domain_check(call->domains[i], &values[i]);
        }
        if (status == DB_OK) status = db_function_run(s, (db_call_t *)call, values, &value);
        for (i = 0; i < call->count; i++) db_value_release(s->db, &values[i]);
        if (status == DB_OK) {
            *out = value;
            if (db_is_string(value.type)) {
                char *data;
                data = value.u.basic.text.size ? (char *)db_text_alloc(s, value.u.basic.text.size) : NULL;
                if (value.u.basic.text.size && !data) status = db_alloc_error(s->db);
                else if (data) memcpy(data, value.u.basic.text.data, value.u.basic.text.size);
                out->u.basic.text.data = data ? data : (char *)"";
                db_value_release(s->db, &value);
                if (status != DB_OK) db_value_clear(out);
            }
        }
        if (status != DB_OK && status != DB_CANCELLED) db_function_error(s->db, call->name, ins->offset);
        return status;
    }
    q = call->body->query;
    for (i = 0; i < call->count; i++) {
        status = db_copy_cell(s->db, &call->types[i], &args[i], &value);
        if (status != DB_OK) {
            db_function_error(s->db, call->name, ins->offset);
            return status;
        }
        if (call->domains && call->domains[i]) {
            status = db_domain_check(call->domains[i], &value);
            if (status != DB_OK) {
                db_value_release(s->db, &value);
                s->db->error.offset = ins->offset;
                return status;
            }
        }
        /* Parameters are typed as declared, so a new value needs no recheck. */
        parameter = (db_parameter_t *)ds_vec_at(&q->parameters, i);
        db_value_release(s->db, &parameter->value);
        parameter->value = value;
        parameter->bound = 1;
    }
    q->clock_value = s->clock_value;
    status = db_eval(q, ((db_projection_t *)ds_vec_at(&q->projections, 0))->program, NULL, out);
    if (status == DB_OK && db_is_string(out->type) && out->u.basic.text.size) {
        char *data;
        data = (char *)db_text_alloc(s, out->u.basic.text.size);
        if (data) memcpy(data, out->u.basic.text.data, out->u.basic.text.size);
        else status = db_alloc_error(s->db);
        out->u.basic.text.data = data;
    }
    clear_text_chunks(q);
    if (status != DB_OK) {
        db_value_clear(out);
        if (status != DB_CANCELLED) db_function_error(s->db, call->name, ins->offset);
    }
    return status;
}

/* CREATE [OR REPLACE] FUNCTION: a catalog entry like a view's, its text
 * checked by compiling the body. Replacing drops the old one first. */
static int begin_implicit(db_t *db);
static db_status_t end_implicit(db_t *db, int implicit, size_t mark, db_status_t status);

/* Whether two routines have the same parameters (T341): procedures as
 * many, functions as many of the same types. */
static int same_parameters(const db_signature_t *a, const db_signature_t *b)
{
    size_t i;
    if (a->procedure != b->procedure || a->count != b->count) return 0;
    for (i = 0; !a->procedure && i < a->count; i++)
        if (a->types[i].type != b->types[i].type) return 0;
    return 1;
}

/* DROP FUNCTION or PROCEDURE name [(types)] with overloads (T341): the
 * one of the kind with these parameters, or the only one of the kind;
 * table_name NULL when IF EXISTS finds none. */
static db_status_t drop_overload(db_stmt_t *s)
{
    db_t *db;
    db_signature_t *sig;
    db_table_t **entry;
    db_scope_t scope;
    char key[64], chosen[64];
    const char *k;
    size_t i;
    unsigned n, matches;
    db_status_t status;
    db = s->db;
    if (!db->overloads && !s->drop_typed) return DB_OK;
    sig = (db_signature_t *)db_alloc(db, sizeof(*sig));
    if (!sig) return db_alloc_error(db);
    status = DB_OK;
    matches = 0;
    chosen[0] = '\0';
    for (n = 1; status == DB_OK && n <= DB_MAX_OVERLOADS; n++) {
        if (n == 1) k = s->table_name;
        else if (db->overloads && db_overload_key(s->table_name, n, key)) k = key;
        else break;
        entry = (db_table_t **)ds_rh_map_get(&db->catalog, &k);
        if (!entry || !db_is_function(*entry) || db_is_procedure(*entry) != s->drop_procedure) continue;
        if (s->drop_typed) {
            db_scope_enter(db, &scope, (*entry)->name);
            status = db_function_signature(db, (*entry)->view_text, sig);
            db_scope_leave(db, &scope);
            if (status != DB_OK || sig->count != s->drop_type_count) continue;
            for (i = 0; i < sig->count && sig->types[i].type == s->drop_types[i].type; i++) {}
            if (i < sig->count) continue;
        }
        if (!matches++) strcpy(chosen, k);
    }
    db_free(db, sig);
    if (status != DB_OK) return status;
    if (matches > 1) return db_fail(db, DB_CONSTRAINT, 0, "the routine is overloaded: name its parameter types");
    if (!matches) {
        if (s->if_exists) { s->table_name = NULL; return DB_OK; }
        return s->drop_typed ? db_fail(db, DB_NOT_FOUND, 0, "no routine of the name takes these parameters") : DB_OK;
    }
    s->table_name = db_arena_copy(s, chosen, strlen(chosen));
    return s->table_name ? DB_OK : db_alloc_error(db);
}

/* CREATE of a routine whose name a routine has (T341): the routine with
 * the same parameters is the one OR REPLACE replaces, and CREATE finds
 * taken; any other makes a new overload, name#n. */
static db_status_t overload_key(db_stmt_t *s, db_table_t ***found)
{
    db_t *db;
    db_signature_t *mine, *theirs;
    db_table_t **entry;
    db_scope_t scope;
    char key[64];
    const char *k;
    unsigned n, spare;
    db_status_t status;
    db = s->db;
    mine = (db_signature_t *)db_alloc(db, sizeof(*mine));
    theirs = (db_signature_t *)db_alloc(db, sizeof(*theirs));
    if (!mine || !theirs) {
        db_free(db, mine);
        db_free(db, theirs);
        return db_alloc_error(db);
    }
    db_scope_enter(db, &scope, s->table_name);
    status = db_function_signature(db, s->view_text, mine);
    db_scope_leave(db, &scope);
    spare = 0;
    for (n = 1; status == DB_OK && n <= DB_MAX_OVERLOADS; n++) {
        if (n == 1) k = s->table_name;
        else if (db_overload_key(s->table_name, n, key)) k = key;
        else break;
        entry = (db_table_t **)ds_rh_map_get(&db->catalog, &k);
        if (!entry) {
            if (!spare && n > 1) spare = n;
            continue;
        }
        if (!db_is_function(*entry)) continue;
        db_scope_enter(db, &scope, (*entry)->name);
        status = db_function_signature(db, (*entry)->view_text, theirs);
        db_scope_leave(db, &scope);
        if (status == DB_OK && same_parameters(mine, theirs)) {
            *found = entry;
            if (n > 1) {
                s->table_name = db_arena_copy(s, key, strlen(key));
                if (!s->table_name) status = db_alloc_error(db);
            }
            db_free(db, mine);
            db_free(db, theirs);
            return status;
        }
    }
    if (status == DB_OK && !spare) status = db_fail(db, DB_LIMIT, 0, "too many overloads of the routine");
    if (status == DB_OK && db_overload_key(s->table_name, spare, key)) {
        s->table_name = db_arena_copy(s, key, strlen(key));
        if (!s->table_name) status = db_alloc_error(db);
        *found = NULL;
        db->overloads = 1;
    }
    db_free(db, mine);
    db_free(db, theirs);
    return status;
}

static db_status_t create_function(db_stmt_t *s)
{
    db_t *db;
    db_change_t entry, *record;
    db_table_t **found;
    db_scope_t scope;
    db_status_t status;
    size_t mark;
    int domain, implicit;
    db = s->db;
    mark = ds_vec_size(&db->journal);
    domain = !strncmp(s->view_text, "DOMAIN ", 7);
    found = (db_table_t **)ds_rh_map_get(&db->catalog, &s->table_name);
    if (found && db_is_function(*found) &&
        (!strncmp(s->view_text, "FUNCTION ", 9) || !strncmp(s->view_text, "PROCEDURE ", 10))) {
        /* Overloading (T341): which routine of the name this is. */
        status = overload_key(s, &found);
        if (status != DB_OK) return status;
    }
    if (found && s->owner_change && db_is_schema(*found)) {
        /* ALTER SCHEMA ... OWNER TO: its owner, or the database owner. */
        db_status_t status;
        status = db_check_owner(db, s->table_name);
        if (status != DB_OK) return status;
    } else if (found && s->or_replace && db_is_trigger(*found) && !strncmp(s->view_text, "TRIGGER ", 8)) {
        /* CREATE OR REPLACE TRIGGER: the key is the same table's trigger (sql.c). */
    } else if (found && domain && !db_is_function(*found) && !db_is_trigger(*found) && !db_is_schema(*found) &&
               !db_is_module(*found) && !db_is_assertion(*found) && (!s->or_replace || !db_is_domain(*found))) {
        /* A type of the name: a domain's, an enumerated or composite
         * type's, a table's or a view's row type, as PostgreSQL's. */
        char message[120];
        sprintf(message, "type \"%.63s\" already exists", db_bare_name((*found)->name));
        return db_fail_state(db, "42710", DB_CONSTRAINT, 0, message);
    } else if (found && (!s->or_replace || (domain ? !db_is_domain(*found) : !db_is_function(*found) ||
                  db_is_procedure(*found) != !strncmp(s->view_text, "PROCEDURE ", 10))))
        return db_fail(db, DB_CONSTRAINT, 0, db_is_procedure(*found) ? "procedure already exists" :
                       db_is_function(*found) ? "function already exists" :
                       db_is_trigger(*found) ? "trigger already exists" :
                       db_is_schema(*found) ? "schema already exists" :
                       db_is_module(*found) ? "module already exists" :
                       db_is_domain(*found) ? "domain already exists" :
                       db_is_assertion(*found) ? "assertion already exists" :
                       s->or_replace ? "not a function; cannot replace it" : "table already exists");
    if (found && db_is_function(*found)) {
        /* A module's routine changes with its module. */
        char module[64];
        if (db_routine_module(*found, module) && (!db->defining_module || strcmp(module, db->defining_module)))
            return db_fail(db, DB_CONSTRAINT, 0, "a module's routine is replaced or dropped with its module");
    }
    if (!strncmp(s->view_text, "TRIGGER ", 8)) {
        /* A trigger's table is a base table, or a view for INSTEAD OF; its
         * statements must compile. */
        const char *subject;
        db_table_t **t;
        subject = ((db_column_t *)ds_vec_at(&s->columns, 0))->name;
        t = (db_table_t **)ds_rh_map_get(&db->catalog, &subject);
        if (!t) return db_fail(db, DB_NOT_FOUND, 0, "unknown table");
        if ((*t)->sequence || db_is_function(*t) || db_is_trigger(*t) || db_is_domain(*t) || db_is_assertion(*t) ||
            db_is_schema(*t) || db_is_module(*t))
            return db_fail(db, DB_TYPE, 0, "a trigger's table must be a base table");
        if ((*t)->temporary)
            return db_fail(db, DB_TYPE, 0, "a view, trigger or assertion cannot read a temporary table");
        db_scope_enter(db, &scope, s->table_name);
        db->defining = 1;
        status = db_trigger_validate(db, s->view_text, *t);
        db->defining = 0;
        db_scope_leave(db, &scope);
        if (status != DB_OK) return status;
    }
    memset(&entry, 0, sizeof(entry));
    if (found) {
        entry.kind = ST_DROP;
        if (ds_vec_push(&db->journal, &entry) != DS_OK) return db_alloc_error(db);
        record = (db_change_t *)ds_vec_back(&db->journal);
        status = db_edit_schema(db, record, s->table_name, NULL, NULL);
        if (status != DB_OK) { ds_vec_pop(&db->journal, NULL); return status; }
    }
    /* A schema's elements run in it, in one transaction with it. */
    implicit = s->schema_element_count ? begin_implicit(db) : 0;
    entry.kind = ST_CREATE;
    if (ds_vec_push(&db->journal, &entry) != DS_OK) { status = db_alloc_error(db); goto done; }
    record = (db_change_t *)ds_vec_back(&db->journal);
    status = journal_create(s, record, 1);
    if (status != DB_OK) { ds_vec_pop(&db->journal, NULL); goto done; }
    record->table->view_text = db_copy(db, s->view_text, strlen(s->view_text));
    if (!record->table->view_text) status = db_alloc_error(db);
    else if (db_is_trigger(record->table)) db->has_triggers = 1;
    else if (db_is_function(record->table) && !domain) {
        /* Its statements must compile; it may call itself. */
        db->defining = 1;
        status = db_procedure_check(db, record->table->name, record->table->view_text);
        db->defining = 0;
    } else if (db_is_assertion(record->table)) {
        /* The database must satisfy a new assertion. */
        db->has_assertions = 1;
        db->defining = 1;
        status = db_assertion_holds(db, record->table);
        db->defining = 0;
    } else if (db_is_schema(record->table)) {
        if (s->schema_element_count) status = db_create_schema_elements(s);
    } else if (db_is_module(record->table)) {
        /* Its routines, in its schema, each marked as the module's. */
        const char *saved;
        saved = db->defining_module;
        db->defining_module = record->table->name;
        status = db_create_schema_elements(s);
        db->defining_module = saved;
    } else if (domain) {
        /* Columns of the domain take its new default; stored values must
         * satisfy constraints it gains. */
        status = db_domain_refresh(db);
        if (status == DB_OK && s->domain_validate) status = db_domain_validate(db, record->table);
    }
done:
    if (implicit) return end_implicit(db, implicit, mark, status);
    if (status == DB_OK && !db->transaction) status = db_finish_transaction(db);
    if (status != DB_OK) db_undo_to(db, mark);
    return status;
}

/* ALTER TABLE t {DISABLE | ENABLE [REPLICA | ALWAYS]} TRIGGER {name | ALL
 * | USER}: each trigger's stored text with the state after its order
 * (trigger.c), replaced as CREATE OR REPLACE TRIGGER replaces it, all in
 * one transaction. */
db_status_t db_trigger_state_set(db_stmt_t *s, db_table_t *t)
{
    db_t *db;
    db_table_t *trigger, **list;
    db_stmt_t *scratch;
    db_column_t column;
    const void *key;
    void *value;
    const char *name, *text, *rest;
    char *changed, order[24];
    size_t cursor, count, i, n, room, mark;
    int state, implicit;
    db_status_t status;
    db = s->db;
    state = s->rare->trigger_state;
    name = s->rare->trigger_name;
    count = 0;
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        trigger = *(db_table_t **)value;
        if (db_is_trigger(trigger) && !strcmp(((db_column_t *)ds_vec_at(&trigger->columns, 0))->name, t->name))
            count++;
    }
    list = (db_table_t **)db_calloc(db, count ? count : 1, sizeof(*list));
    if (!list) return db_alloc_error(db);
    room = count;
    count = 0;
    cursor = 0;
    while (count < room && ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        const char *bare;
        trigger = *(db_table_t **)value;
        if (!db_is_trigger(trigger) || strcmp(((db_column_t *)ds_vec_at(&trigger->columns, 0))->name, t->name))
            continue;
        bare = db_bare_name(trigger->name);
        if (name && (db_trigger_name_length(trigger->name) != strlen(name) || strncmp(bare, name, strlen(name))))
            continue;
        list[count++] = trigger;
    }
    if (name && !count) {
        char message[200];
        db_free(db, list);
        sprintf(message, "trigger \"%.60s\" for table \"%.60s\" does not exist", name, db_bare_name(t->name));
        return db_fail_state(db, "42704", DB_NOT_FOUND, 0, message);
    }
    mark = ds_vec_size(&db->journal);
    implicit = begin_implicit(db);
    status = DB_OK;
    for (i = 0; status == DB_OK && i < count; i++) {
        text = list[i]->view_text;
        if (db_trigger_state(text) == state) continue;
        /* TRIGGER, the comment of its order and state, the definition. */
        rest = text + 8;
        if (!strncmp(rest, "/*", 2) && strstr(rest, "*/")) rest = strstr(rest, "*/") + 2;
        while (*rest == ' ') rest++;
        if (state == 'O') sprintf(order, "/*%lu*/ ", db_trigger_order(text));
        else sprintf(order, "/*%lu%c*/ ", db_trigger_order(text), state);
        status = db_statement_new(db, &scratch);
        if (status != DB_OK) break;
        n = strlen(rest);
        changed = (char *)db_arena_alloc(scratch, 8 + strlen(order) + n + 1);
        scratch->table_name = db_arena_copy(scratch, list[i]->name, strlen(list[i]->name));
        memset(&column, 0, sizeof(column));
        column.name = db_arena_copy(scratch, t->name, strlen(t->name));
        column.type = DB_INTEGER;
        if (!changed || !scratch->table_name || !column.name || ds_vec_push(&scratch->columns, &column) != DS_OK)
            status = db_alloc_error(db);
        else {
            strcpy(changed, "TRIGGER ");
            strcat(changed, order);
            strcat(changed, rest);
            scratch->view_text = changed;
            scratch->or_replace = 1;
            status = create_function(scratch);
        }
        db_finalize(scratch);
    }
    db_free(db, list);
    /* Statements and kept trigger sets read the states again. */
    db->ddl_serial++;
    return end_implicit(db, implicit, mark, status);
}

/* ALTER TABLE t ALTER CONSTRAINT name [NOT] DEFERRABLE [INITIALLY ...]:
 * the foreign key dropped and added again with its new deferral, in one
 * transaction (its rows checked again). Another kind of constraint is
 * refused, as in PostgreSQL 17 (42809). */
db_status_t db_alter_constraint(db_stmt_t *s, db_table_t *t)
{
    db_t *db;
    db_foreign_key_t *fk;
    db_sql_text_t drop, add;
    const char *name;
    char message[200];
    size_t i, mark;
    int deferral, implicit;
    db_status_t status;
    db = s->db;
    name = s->rare->altered_constraint;
    deferral = s->rare->constraint_deferral & 3;
    fk = NULL;
    for (i = 0; i < ds_vec_size(&t->foreign_keys); i++)
        if (!strcmp((*(db_foreign_key_t **)ds_vec_at(&t->foreign_keys, i))->name, name))
            fk = *(db_foreign_key_t **)ds_vec_at(&t->foreign_keys, i);
    if (!fk) {
        sprintf(message, db_has_constraint(t, name) ?
                "constraint \"%.63s\" of relation \"%.63s\" is not a foreign key constraint" :
                "constraint \"%.63s\" of relation \"%.63s\" does not exist", name, db_bare_name(t->name));
        return db_has_constraint(t, name) ? db_fail_state(db, "42809", DB_CONSTRAINT, 0, message) :
                                            db_fail_state(db, "42704", DB_NOT_FOUND, 0, message);
    }
    if (fk->deferrable == (deferral & 1) && fk->initially_deferred == (deferral >> 1)) return DB_OK;
    memset(&drop, 0, sizeof(drop));
    memset(&add, 0, sizeof(add));
    drop.db = add.db = db;
    status = db_foreign_key_redefine(db, t->name, t, fk, deferral, &drop, &add);
    mark = ds_vec_size(&db->journal);
    implicit = begin_implicit(db);
    if (status == DB_OK) status = db_sql_run_text(db, &drop, 1, NULL, NULL);
    if (status == DB_OK) status = db_sql_run_text(db, &add, 1, NULL, NULL);
    db_free(db, drop.data);
    db_free(db, add.data);
    return end_implicit(db, implicit, mark, status);
}

/* CREATE SCHEMA's elements, in order, in the new schema (11.1): names
 * they create or read without a schema are the new schema's first. The
 * caller's transaction undoes the schema with them on failure. */
db_status_t db_create_schema_elements(db_stmt_t *s)
{
    db_scope_t scope;
    size_t i;
    db_status_t status;
    status = DB_OK;
    db_scope_enter(s->db, &scope, s->table_name);
    for (i = 0; status == DB_OK && i < s->schema_element_count; i++)
        status = run_sql(s->db, s->schema_elements[i]);
    db_scope_leave(s->db, &scope);
    return status;
}

/* Whether key names an object of a schema that no longer exists. */
static int schema_missing(db_t *db, const char *key)
{
    size_t n;
    n = db_schema_length(key);
    /* A session's temporary namespace has no schema object. */
    if (n > 8 && !strncmp(key, "pg_temp_", 8)) return 0;
    return n && key[n + 1] && !db_schema_exists(db, key, n);
}

/* The statement that drops one object of a schema, by its key. */
static char *schema_object_drop(db_t *db, const db_table_t *t)
{
    const char *verb;
    char *sql;
    verb = db_is_trigger(t) ? "DROP TRIGGER " : db_is_assertion(t) ? "DROP ASSERTION " :
           db_is_module(t) ? "DROP MODULE " : db_is_procedure(t) ? "DROP PROCEDURE " :
           db_is_function(t) ? "DROP FUNCTION " :
           db_is_domain(t) ? (db_is_composite(t) || db_enum_labels(db, t->name) ? "DROP TYPE " : "DROP DOMAIN ") :
           t->sequence ? "DROP SEQUENCE " : t->view_text ? "DROP VIEW " :
           db_is_foreign_table(db, t->name) ? "DROP FOREIGN TABLE " : "DROP TABLE ";
    sql = (char *)db_alloc(db, strlen(verb) + 2 * strlen(t->name) + 16);
    if (!sql) return NULL;
    strcpy(sql, verb);
    quoted(sql + strlen(sql), t->name);
    if (!strcmp(verb, "DROP VIEW ") || !strcmp(verb, "DROP TABLE ") || !strcmp(verb, "DROP FOREIGN TABLE "))
        strcat(sql, " CASCADE");
    return sql;
}

/* Which objects go first: triggers and assertions name tables, views read
 * them, functions and domains serve them. */
static int drop_rank(const db_table_t *t)
{
    if (db_is_trigger(t) || db_is_assertion(t)) return 0;
    if (t->view_text && !db_is_function(t) && !db_is_domain(t)) return 1;
    if (!t->view_text && !t->sequence) return 2;
    return 3;
}

/* DROP SCHEMA (11.2): RESTRICT refuses a schema that has objects; CASCADE
 * drops each as DROP ... CASCADE would, so what depends on it elsewhere
 * goes too, then the schema, all in one transaction. An object another
 * still needs (a domain a column has, a table a foreign key references)
 * waits for a later round; one that never goes fails the statement. */
db_status_t db_drop_schema(db_stmt_t *stmt)
{
    db_t *db;
    db_table_t **found, *t;
    db_change_t entry, *record;
    const void *key;
    void *value;
    char **names, *sql, message[160];
    size_t cursor, count, i, length, mark, left;
    int implicit, progress, rank;
    db_status_t status;
    db = stmt->db;
    found = (db_table_t **)ds_rh_map_get(&db->catalog, &stmt->table_name);
    if (!found || !db_is_schema(*found)) return db_fail(db, DB_NOT_FOUND, 0, "unknown schema");
    length = strlen(stmt->table_name);
    count = 0;
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        t = *(db_table_t **)value;
        if (strlen(t->name) > length && !strncmp(t->name, stmt->table_name, length) && !db_history_name(t->name))
            count++;
    }
    if (count && stmt->drop_behavior != DROP_CASCADE) {
        sprintf(message, "schema %.*s is not empty; use DROP SCHEMA ... CASCADE", (int)(length - 1),
                stmt->table_name);
        return db_fail(db, DB_CONSTRAINT, 0, message);
    }
    names = count ? (char **)db_calloc(db, count, sizeof(char *)) : NULL;
    if (count && !names) return db_alloc_error(db);
    i = 0;
    cursor = 0;
    status = DB_OK;
    while (i < count && ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        t = *(db_table_t **)value;
        if (strlen(t->name) > length && !strncmp(t->name, stmt->table_name, length) && !db_history_name(t->name)) {
            names[i] = db_copy(db, t->name, strlen(t->name));
            if (!names[i++]) status = db_alloc_error(db);
        }
    }
    mark = ds_vec_size(&db->journal);
    implicit = status == DB_OK ? begin_implicit(db) : 0;
    left = count;
    db->matview_writes++;
    while (status == DB_OK && left) {
        progress = 0;
        for (rank = 0; status == DB_OK && rank < 4; rank++) {
            for (i = 0; status == DB_OK && i < count; i++) {
                if (!names[i]) continue;
                key = names[i];
                found = (db_table_t **)ds_rh_map_get(&db->catalog, &key);
                if (found && drop_rank(*found) != rank) continue;
                sql = found ? schema_object_drop(db, *found) : NULL;
                if (found && !sql) { status = db_alloc_error(db); break; }
                if (sql) {
                    status = run_sql(db, sql);
                    db_free(db, sql);
                    if (status == DB_NOMEM) break;
                    if (status != DB_OK) { status = DB_OK; continue; }
                }
                /* Dropped now, or already with something it depended on. */
                db_free(db, names[i]);
                names[i] = NULL;
                left--;
                progress = 1;
            }
        }
        if (status == DB_OK && !progress) status = db->error.code != DB_OK ? db->error.code :
            db_fail(db, DB_CONSTRAINT, 0, "an object of the schema cannot be dropped");
    }
    db->matview_writes--;
    if (status == DB_OK && count) status = db_matview_forget_schema(db, stmt->table_name);
    if (status == DB_OK) status = db_comment_forget_schema(db, stmt->table_name);
    /* The schema's own privileges go with it. */
    if (status == DB_OK && db_auth_present(db)) status = db_auth_rename(db, stmt->table_name, NULL, NULL);
    if (status == DB_OK) {
        db_clear_error(db);
        memset(&entry, 0, sizeof(entry));
        entry.kind = ST_DROP;
        if (ds_vec_push(&db->journal, &entry) != DS_OK) status = db_alloc_error(db);
        else {
            record = (db_change_t *)ds_vec_back(&db->journal);
            status = db_edit_schema(db, record, stmt->table_name, NULL, NULL);
            if (status != DB_OK) ds_vec_pop(&db->journal, NULL);
        }
    }
    for (i = 0; i < count; i++) db_free(db, names[i]);
    db_free(db, names);
    if (implicit) return end_implicit(db, implicit, mark, status);
    if (status != DB_OK) db_undo_to(db, mark);
    return status;
}

/* DROP MODULE (SQL/PSM P001): its routines, RESTRICT refusing when
 * something still uses one, then the module, all or nothing. */
db_status_t db_drop_module(db_stmt_t *stmt)
{
    db_t *db;
    db_table_t **found, *t;
    db_change_t entry, *record;
    const void *key;
    void *value;
    char **names, *sql, module[64];
    const char *saved;
    size_t cursor, count, i, mark;
    int implicit;
    db_status_t status;
    db = stmt->db;
    found = (db_table_t **)ds_rh_map_get(&db->catalog, &stmt->table_name);
    if (!found) return stmt->if_exists ? DB_OK : db_fail(db, DB_NOT_FOUND, 0, "unknown module");
    if (!db_is_module(*found)) return db_fail(db, DB_CONSTRAINT, 0, "not a module");
    count = 0;
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        t = *(db_table_t **)value;
        if (db_routine_module(t, module) && !strcmp(module, stmt->table_name)) count++;
    }
    names = count ? (char **)db_calloc(db, count, sizeof(char *)) : NULL;
    if (count && !names) return db_alloc_error(db);
    status = DB_OK;
    i = 0;
    cursor = 0;
    while (status == DB_OK && i < count && ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        t = *(db_table_t **)value;
        if (!db_routine_module(t, module) || strcmp(module, stmt->table_name)) continue;
        sql = (char *)db_alloc(db, 2 * strlen(t->name) + 40);
        if (!sql) { status = db_alloc_error(db); break; }
        strcpy(sql, db_is_procedure(t) ? "DROP PROCEDURE " : "DROP FUNCTION ");
        quoted(sql + strlen(sql), t->name);
        if (stmt->drop_behavior == DROP_RESTRICT) strcat(sql, " RESTRICT");
        names[i++] = sql;
    }
    mark = ds_vec_size(&db->journal);
    implicit = status == DB_OK ? begin_implicit(db) : 0;
    saved = db->dropping_module;
    db->dropping_module = stmt->table_name;
    for (i = 0; status == DB_OK && i < count; i++) status = run_sql(db, names[i]);
    db->dropping_module = saved;
    if (status == DB_OK) {
        memset(&entry, 0, sizeof(entry));
        entry.kind = ST_DROP;
        if (ds_vec_push(&db->journal, &entry) != DS_OK) status = db_alloc_error(db);
        else {
            record = (db_change_t *)ds_vec_back(&db->journal);
            status = db_edit_schema(db, record, stmt->table_name, NULL, NULL);
            if (status != DB_OK) ds_vec_pop(&db->journal, NULL);
        }
    }
    for (i = 0; i < count; i++) db_free(db, names[i]);
    db_free(db, names);
    if (implicit) return end_implicit(db, implicit, mark, status);
    if (status != DB_OK) db_undo_to(db, mark);
    return status;
}

/* Use the ordinary CREATE and INSERT journal records under one statement
 * mark. A failed source or commit removes both, preserving earlier writes. */
static db_status_t create_from_query(db_stmt_t *s)
{
    db_t *db;
    db_table_t *table;
    db_change_t entry, *record;
    db_status_t status;
    size_t i, mark;
    db = s->db;
    mark = ds_vec_size(&db->journal);
    if (s->or_replace && ds_rh_map_contains(&db->catalog, &s->table_name)) {
        db_table_t **found;
        found = (db_table_t **)ds_rh_map_get(&db->catalog, &s->table_name);
        if (!(*found)->view_text) return db_fail(db, DB_CONSTRAINT, 0, "not a view; cannot replace a table");
        if (db_is_function(*found)) return db_fail(db, DB_CONSTRAINT, 0, "a function; cannot replace it with a view");
        /* The old view is dropped by its own journal entry, before the new one. */
        memset(&entry, 0, sizeof(entry));
        entry.kind = ST_DROP;
        if (ds_vec_push(&db->journal, &entry) != DS_OK) return db_alloc_error(db);
        record = (db_change_t *)ds_vec_back(&db->journal);
        status = db_edit_schema(db, record, s->table_name, NULL, NULL);
        if (status != DB_OK) { ds_vec_pop(&db->journal, NULL); return status; }
    }
    if (ds_rh_map_contains(&db->catalog, &s->table_name))
        return db_fail(db, DB_CONSTRAINT, 0, "table already exists");
    status = db_raw_bits(s->insert_source, DB_RAW_REALS | DB_RAW_VALUES);
    if (status == DB_OK && s->no_data) status = check_execution(s->insert_source);
    else if (status == DB_OK) status = db_execute_at(s->insert_source, &s->clock_value);
    if (status != DB_OK) goto done;
    for (i = 0; i < s->insert_width; i++) {
        db_column_t *column;
        column = (db_column_t *)ds_vec_at(&s->columns, i);
        /* A decimal whose scale depends on the rows is unconstrained
         * NUMERIC, as in PostgreSQL: each row keeps its value's scale. */
        if (result_column(s->insert_source, i, column) && column->type == DB_DECIMAL)
            column->precision = column->scale = 0;
        if (column->type == DB_NULL) column->type = DB_TEXT;
    }
    /* WITH (primary_key = ...): its columns are NOT NULL. */
    for (i = 0; i < ds_vec_size(&s->unique_defs); i++) {
        const db_unique_def_t *u;
        size_t k;
        u = (const db_unique_def_t *)ds_vec_at(&s->unique_defs, i);
        for (k = 0; u->primary && k < u->count; k++)
            if (u->index[k] < ds_vec_size(&s->columns))
                ((db_column_t *)ds_vec_at(&s->columns, u->index[k]))->not_null = 1;
    }
    memset(&entry, 0, sizeof(entry));
    entry.kind = ST_CREATE;
    if (ds_vec_push(&db->journal, &entry) != DS_OK) {
        status = db_alloc_error(db); goto done;
    }
    record = (db_change_t *)ds_vec_back(&db->journal);
    status = journal_create(s, record, 1);
    if (status != DB_OK) { ds_vec_pop(&db->journal, NULL); goto done; }
    table = record->table;
    if (s->view_text) {
        table->view_text = db_copy(db, s->view_text, strlen(s->view_text));
        if (!table->view_text) { status = db_alloc_error(db); goto done; }
    }
    if (!s->no_data) {
        entry.kind = ST_INSERT;
        entry.table = table;
        entry.name = table->name;
        if (ds_vec_push(&db->journal, &entry) != DS_OK) {
            status = db_alloc_error(db); goto done;
        }
        record = (db_change_t *)ds_vec_back(&db->journal);
        status = insert_rows(s, table, record);
        if (status != DB_OK || !s->changes) ds_vec_pop(&db->journal, NULL);
        else record->count = s->changes;
    }
    if (status == DB_OK && ds_rh_map_insert(&db->catalog, &table->name, &table) != DS_OK)
        status = db_alloc_error(db);
    if (status == DB_OK) db_note_name(db, table->name);
done:
    db_reset(s->insert_source);
    if (status == DB_OK && !db->transaction) status = db_finish_transaction(db);
    if (status != DB_OK) {
        db_undo_to(db, mark);
        s->changes = 0;
    }
    return status;
}

static int has_column(db_t *db, const char *table, const char *column)
{
    db_table_t **found;
    size_t i;
    found = (db_table_t **)ds_rh_map_get(&db->catalog, &table);
    if (!found) return 0;
    for (i = 0; i < ds_vec_size(&(*found)->columns); i++)
        if (!strcmp(((db_column_t *)ds_vec_at(&(*found)->columns, i))->name, column)) return 1;
    return 0;
}

/* ALTER SEQUENCE, or ALTER TABLE ... ALTER COLUMN on an identity column.
 * The journal keeps the prior definition; values already handed out stay
 * used after a rollback. */
static db_status_t alter_sequence(db_stmt_t *stmt, db_change_t *record)
{
    db_t *db;
    db_table_t **found, *t, *alias;
    db_sequence_t *target, next;
    db_column_t *column;
    db_status_t status;
    db = stmt->db;
    found = (db_table_t **)ds_rh_map_get(&db->catalog, &stmt->table_name);
    alias = NULL;
    if (!found && !stmt->identity_target) {
        /* PostgreSQL's name of an identity's sequence (a serial column's
         * table_column_seq, or its SEQUENCE NAME), as NEXTVAL takes it. */
        alias = db_identity_sequence(db, stmt->table_name);
        if (alias) found = &alias;
    }
    if (!found) return db_fail(db, DB_NOT_FOUND, 0, stmt->identity_target ? "unknown table" : "unknown sequence");
    t = *found;
    if (stmt->identity_target) {
        column = t->identity ? (db_column_t *)ds_vec_at(&t->columns, t->identity_column) : NULL;
        if (!column || strcmp(column->name, stmt->identity_target))
            return db_fail(db, DB_CONSTRAINT, 0, "column is not an identity column");
        target = t->identity;
    } else if (alias) {
        if (stmt->sequence_def->has_type)
            return db_fail(db, DB_TYPE, 0, "a column's sequence keeps the column's type");
        target = t->identity;
    } else {
        if (!t->sequence) return db_fail(db, DB_TYPE, 0, "not a sequence");
        target = t->sequence;
    }
    /* From the last value handed out, not a shared range's end. */
    db_sequence_settle(db, t);
    status = db_sequence_define(db, &next, stmt->sequence_def, target);
    if (status != DB_OK) return status;
    record->saved = db_sequence_copy(db, target);
    if (!record->saved) return db_alloc_error(db);
    record->table = t;
    record->name = t->name;
    /* restart_identity holds the prior ALWAYS flag for undo. */
    record->restart_identity = t->identity_always;
    *target = next;
    if (stmt->identity_always >= 0 && stmt->identity_target) {
        t->identity_always = stmt->identity_always;
        t->version = ++db->layout_epoch;
    }
    stmt->changes = 0;
    return DB_OK;
}

static db_status_t column_needed(db_t *db, const char *table, const char *column);

static db_status_t alter_table_columns(db_stmt_t *stmt, db_change_t *record)
{
    db_column_t *definition;
    db_table_t **found;
    db_value_t fill;
    int owned;
    owned = 0;
    definition = ds_vec_size(&stmt->columns) ? (db_column_t *)ds_vec_at(&stmt->columns, 0) : NULL;
    if (stmt->kind == ST_DROP_COLUMN) {
        found = (db_table_t **)ds_rh_map_get(&stmt->db->catalog, &stmt->table_name);
        if (found && db_check_mentions(stmt, *found, stmt->old_column))
            return db_fail(stmt->db, DB_CONSTRAINT, 0, "column is used by a CHECK constraint");
        if (found && db_generated_mentions(stmt, *found, stmt->old_column) == 1)
            return column_needed(stmt->db, stmt->table_name, stmt->old_column);
        if (found && db_generated_mentions(stmt, *found, stmt->old_column))
            return db_fail(stmt->db, DB_CONSTRAINT, 0, "column is used by an index on an expression");
    }
    db_value_clear(&fill);
    if (definition && (definition->clock_default == 1 || db_uuid_time_default(definition)) &&
        stmt->kind == ST_ADD_COLUMN) {
        /* A UUID default: rebuild gives each row its own. */
        db_status_t status;
        status = db_computed_default(stmt, definition, &fill);
        if (status != DB_OK) return status;
    }
    else if (definition && db_expression_default(definition) && stmt->kind == ST_ADD_COLUMN) {
        /* Existing rows take the expression's value, computed once now. */
        db_status_t status;
        found = (db_table_t **)ds_rh_map_get(&stmt->db->catalog, &stmt->table_name);
        if (found && !(*found)->view_text && ds_vec_size(&(*found)->rows) != (*found)->holes) {
            status = db_default_text_value(stmt->db, stmt->table_name, definition, &fill);
            if (status != DB_OK) return status;
            owned = 1;
        }
    }
    else if (definition && definition->has_default && stmt->kind == ST_ADD_COLUMN)
        fill = definition->default_value;
    if (definition && definition->domain && stmt->kind == ST_ADD_COLUMN) {
        /* Existing rows take the fill value, which must satisfy the domain. */
        db_table_t **domain;
        db_stmt_t *rules;
        db_value_t cell;
        db_status_t status;
        const char *key;
        key = definition->domain;
        domain = (db_table_t **)ds_rh_map_get(&stmt->db->catalog, &key);
        found = (db_table_t **)ds_rh_map_get(&stmt->db->catalog, &stmt->table_name);
        status = domain ? DB_OK : db_fail(stmt->db, DB_NOT_FOUND, 0, "unknown domain");
        if (status == DB_OK && found && !(*found)->view_text && ds_vec_size(&(*found)->rows) != (*found)->holes) {
            status = db_copy_cell(stmt->db, definition, &fill, &cell);
            if (status == DB_OK) {
                status = db_domain_rules(stmt->db, *domain, &rules);
                if (status == DB_OK) {
                    status = db_domain_check(rules, &cell);
                    db_finalize(rules);
                }
                db_value_release(stmt->db, &cell);
            }
        }
        if (status != DB_OK) {
            if (owned) db_value_release(stmt->db, &fill);
            return status;
        }
    }
    if (!definition || !definition->clock_default || stmt->kind != ST_ADD_COLUMN) db_value_clear(&fill);
    {
        db_status_t status;
        status = db_alter_columns(stmt->db, record, stmt->table_name, stmt->old_column, definition,
                                  stmt->alter_action, fill.type != DB_NULL ? &fill : NULL);
        if (owned && status == DB_OK && record->shape) record->shape->fill_owned = 1;
        else if (owned) db_value_release(stmt->db, &fill);
        if (status == DB_OK && stmt->kind == ST_ADD_COLUMN && ds_vec_size(&stmt->generated_defs)) {
            status = db_add_generated(stmt->db, record,
                                      ((db_generated_def_t *)ds_vec_at(&stmt->generated_defs, 0))->text);
            if (status != DB_OK) {
                /* The added column goes again, with its expression. */
                db_undo_columns(stmt->db, record);
                db_finish_columns(stmt->db, record, 0);
            }
        }
        return status;
    }
}

static size_t exact_row_slot(db_table_t *table, const db_value_t *bound);

/* The events a MERGE's clauses can cause, and its updates' SET columns. */
int db_merge_events(const db_stmt_t *s, unsigned char *assigned)
{
    const db_merge_clause_t *c;
    size_t i, j;
    int events;
    events = 0;
    for (i = 0; i < ds_vec_size(&s->merge_clauses); i++) {
        c = (const db_merge_clause_t *)ds_vec_at((ds_vec_t *)&s->merge_clauses, i);
        if (c->action == MERGE_INSERT) events |= DB_EVENT_INSERT;
        else if (c->action == MERGE_DELETE) events |= DB_EVENT_DELETE;
        else if (c->action == MERGE_UPDATE) {
            events |= DB_EVENT_UPDATE;
            for (j = 0; j < c->count; j++) assigned[c->targets[j] / 8] |= (unsigned char)(1 << (c->targets[j] % 8));
        }
    }
    return events;
}

/* The first WHEN clause of the row's kind (1 matched, 0 not matched,
 * MERGE_BY_SOURCE) whose condition is TRUE. */
static db_merge_clause_t *merge_clause(db_stmt_t *s, const db_batch_t *b, size_t r, int matched,
                                       db_status_t *status)
{
    db_merge_clause_t *c;
    db_value_t value;
    size_t i;
    for (i = 0; i < ds_vec_size(&s->merge_clauses); i++) {
        c = (db_merge_clause_t *)ds_vec_at(&s->merge_clauses, i);
        if (c->matched != matched) continue;
        if (c->condition == DB_NONE) return c;
        *status = db_vector_cell(s->db, &b->columns[c->condition], r, &value);
        if (*status != DB_OK) return NULL;
        if (value.type != DB_NULL && value.u.basic.integer) return c;
    }
    return NULL;
}

/* A new or updated target row with owned cells, defaults, a generated
 * key when an insert omits it, NOT NULL and CHECK; DB_DONE and none when
 * a BEFORE trigger leaves the row out. */
static db_status_t merge_row(db_stmt_t *s, const db_merge_clause_t *c, const db_batch_t *b, size_t r,
                             const db_value_t *before, db_key_t *next_key, db_value_t **out)
{
    db_table_t *t;
    db_column_t *col;
    db_value_t values[DB_MAX_COLUMNS], *row;
    unsigned char set[DB_MAX_COLUMNS];
    size_t i, width;
    db_status_t status;
    t = s->table;
    width = ds_vec_size(&t->columns);
    *out = NULL;
    memset(set, 0, sizeof(set));
    /* The columns the clause names take their values below, a DEFAULT's
     * computed once (a sequence's next value, a random number). */
    for (i = 0; !before && i < c->count; i++) set[c->targets[i]] = 2;
    for (i = 0; i < width; i++) {
        col = (db_column_t *)ds_vec_at(&t->columns, i);
        if (before) values[i] = before[i];
        else if (set[i] == 2) db_value_clear(&values[i]);
        else if (col->clock_default) {
            status = db_computed_default(s, col, &values[i]);
            if (status != DB_OK) return status;
        } else if (col->has_default) values[i] = col->default_value;
        else db_value_clear(&values[i]);
    }
    memset(set, 0, sizeof(set));
    for (i = 0; i < c->count; i++) {
        if (c->defaults[i]) {
            /* DEFAULT: the column's default; identity and keys are generated below. */
            col = (db_column_t *)ds_vec_at(&t->columns, c->targets[i]);
            if (col->clock_default) {
                status = db_computed_default(s, col, &values[c->targets[i]]);
                if (status != DB_OK) return status;
            } else if (col->has_default) values[c->targets[i]] = col->default_value;
            else db_value_clear(&values[c->targets[i]]);
            if (before && t->identity && c->targets[i] == t->identity_column) {
                status = db_sequence_next(s->db, t, t->identity, &values[t->identity_column]);
                if (status != DB_OK) return status;
            }
            continue;
        }
        status = db_vector_cell(s->db, &b->columns[c->first + i], r, &values[c->targets[i]]);
        if (status != DB_OK) return status;
        set[c->targets[i]] = 1;
    }
    if (!before && t->identity && !set[t->identity_column]) {
        status = db_sequence_next(s->db, t, t->identity, &values[t->identity_column]);
        if (status != DB_OK) return status;
        set[t->identity_column] = 1;
    }
    if (!before && t->primary != DB_NONE && !set[t->primary] &&
        !((db_column_t *)ds_vec_at(&t->columns, t->primary))->has_default) {
        status = db_next_key(s->db, t, next_key, &values[t->primary]);
        if (status != DB_OK) return status;
    }
    row = (db_value_t *)db_calloc(s->db, width, sizeof(*row));
    if (!row) return db_alloc_error(s->db);
    for (i = 0; i < width; i++) {
        /* Generated columns are computed below, NOT NULL then. */
        if (ds_vec_size(&t->generated) && db_is_generated(t, i)) continue;
        status = db_copy_cell(s->db, (db_column_t *)ds_vec_at(&t->columns, i), &values[i], &row[i]);
        if (status != DB_OK) { db_row_destroy(s->db, row, width); return status; }
    }
    if (s->triggers) {
        unsigned char assigned[DB_MAX_COLUMNS / 8];
        memset(assigned, 0, sizeof(assigned));
        for (i = 0; i < c->count; i++) assigned[c->targets[i] / 8] |= (unsigned char)(1 << (c->targets[i] % 8));
        /* DB_DONE: a trigger left the row out, or as it is. */
        status = db_trigger_before_row_skip(s, before ? DB_EVENT_UPDATE : DB_EVENT_INSERT, assigned, before, row);
        if (status != DB_OK) { db_row_destroy(s->db, row, width); return status; }
    }
    if (ds_vec_size(&s->generated)) {
        status = db_generate(s, row);
        if (status != DB_OK) { db_row_destroy(s->db, row, width); return status; }
    }
    if (DB_HAS_CHECKS(s)) {
        status = db_check_row(s, row);
        if (status != DB_OK) { db_row_destroy(s->db, row, width); return status; }
    }
    *out = row;
    return DB_OK;
}

/* Apply UPDATE or DELETE edits and hand the change to the journal, whose
 * capacity was reserved. On failure the edits stay unapplied. */
static db_status_t merge_edits(db_t *db, db_change_t *change)
{
    db_status_t status;
    if (!ds_vec_size(&change->items)) return DB_OK;
    status = db_apply_edits(db, change, 0);
    if (status != DB_OK) return status;
    change->count = ds_vec_size(&change->items);
    ds_vec_push(&db->journal, change);
    ds_vec_init(&change->items, sizeof(db_edit_t), &db->context);
    return DB_OK;
}

/* Checked rows into t, as one INSERT entry of the journal: the keys, the
 * UNIQUE maps and indexes. The entry takes the rows; on failure the
 * caller keeps them. */
db_status_t db_publish_rows(db_t *db, db_table_t *t, ds_vec_t *rows)
{
    db_change_t change;
    ds_rh_map_t keys;
    ds_rh_map_config_t config;
    db_value_t *row;
    db_key_t key;
    size_t i, count, position;
    db_status_t status;
    count = ds_vec_size(rows);
    if (!count) return DB_OK;
    status = DB_OK;
    if (t->primary != DB_NONE) {
        db_key_config(db, &config);
        if (ds_rh_map_init(&keys, &config, 0) != DS_OK) return db_alloc_error(db);
        for (i = 0; status == DB_OK && i < count; i++) {
            row = *(db_value_t **)ds_vec_at(rows, i);
            db_primary_key(&row[t->primary], &key);
            if (db_keymap_contains(&t->index, &key) || ds_rh_map_contains(&keys, &key))
                status = db_primary_violation(db, t, &row[t->primary]);
            else if (ds_rh_map_insert(&keys, &key, &i) != DS_OK) status = db_alloc_error(db);
        }
        ds_rh_map_destroy(&keys);
        if (status != DB_OK) return status;
    }
    if (ds_vec_size(&t->uniques)) {
        status = db_unique_check(db, t, rows, 0);
        if (status != DB_OK) return status;
    }
    if (count > DB_ROW_ID_MAX - t->last_id) return db_fail(db, DB_LIMIT, 0, "row count overflow");
    position = ds_vec_size(&t->rows);
    if (!reserve_rows(db, t, position + count) ||
        (t->primary != DB_NONE && !reserve_keys(db, t, db_keymap_size(&t->index) + count)))
        return db_alloc_error(db);
    status = db_unique_reserve(db, t, count);
    if (status != DB_OK) return status;
    /* The keys before the rows: a run of keys may need memory. */
    for (i = 0; t->primary != DB_NONE && i < count; i++) {
        ds_status_t ds_status;
        row = *(db_value_t **)ds_vec_at(rows, i);
        db_primary_key(&row[t->primary], &key);
        ds_status = db_keymap_insert(&t->index, &key, position + i);
        if (ds_status != DS_OK) {
            while (i-- > 0) {
                row = *(db_value_t **)ds_vec_at(rows, i);
                db_primary_key(&row[t->primary], &key);
                db_keymap_remove(&t->index, &key, NULL);
            }
            return ds_status == DS_ERR_ALLOC ? db_alloc_error(db) :
                   db_fail(db, DB_ERROR, 0, "reserved index insertion failed");
        }
    }
    ds_vec_resize(&t->rows, position + count, NULL);
    for (i = 0; i < count; i++) {
        db_row_slot_t *slot;
        row = *(db_value_t **)ds_vec_at(rows, i);
        slot = db_slot(t, position + i);
        slot->stored = row;
        slot->id = ++t->last_id;
        if (t->primary != DB_NONE) {
            db_primary_key(&row[t->primary], &key);
            db_note_key(db, t, &key);
        }
        db_unique_publish(db, t, row, position + i);
    }
    memset(&change, 0, sizeof(change));
    change.kind = ST_INSERT;
    change.table = t;
    change.name = t->name;
    change.first = position;
    change.count = count;
    change.items = *rows;
    ds_vec_push(&db->journal, &change);
    ds_vec_init(rows, sizeof(db_value_t *), &db->context);
    t->write_serial++;
    t->append_serial++;
    return DB_OK;
}

static db_status_t merge_inserts(db_stmt_t *s, ds_vec_t *rows)
{
    db_status_t status;
    size_t mark;
    mark = ds_vec_size(&s->db->journal);
    status = db_publish_rows(s->db, s->table, rows);
    if (status == DB_OK && ds_vec_size(&s->db->journal) > mark)
        ((db_change_t *)ds_vec_back(&s->db->journal))->made_by = s;
    return status;
}

/* UPDATE or DELETE ... FOR PORTION OF: what lies outside the bounds of
 * each changed row's period, [start, FROM) and [TO, end), is inserted as
 * rows with the old values, after the change at `mark`, as INSERT does:
 * BEFORE INSERT triggers, generated columns, then the constraints. */
static db_status_t portion_leftovers(db_stmt_t *stmt, size_t mark)
{
    db_t *db;
    db_table_t *t;
    db_change_t *e;
    db_edit_t *edit;
    ds_vec_t rows;
    db_value_t *row;
    const db_value_t *cell;
    size_t i, side, c, width, replaced;
    db_status_t status;
    db = stmt->db;
    t = stmt->table;
    width = ds_vec_size(&t->columns);
    e = (db_change_t *)ds_vec_at(&db->journal, mark);
    ds_vec_init(&rows, sizeof(db_value_t *), &db->context);
    status = DB_OK;
    for (i = 0; status == DB_OK && i < ds_vec_size(&e->items); i++) {
        edit = (db_edit_t *)ds_vec_at(&e->items, i);
        for (side = 0; status == DB_OK && side < 2; side++) {
            if (side ? db_compare_values(&stmt->portion_values[1], &edit->before[t->period_end]) >= 0 :
                       db_compare_values(&edit->before[t->period_start], &stmt->portion_values[0]) >= 0) continue;
            /* Before the bounds the row ends at FROM; after them it starts at TO. */
            replaced = side ? t->period_start : t->period_end;
            row = (db_value_t *)db_calloc(db, width, sizeof(*row));
            if (!row) { status = db_alloc_error(db); break; }
            for (c = 0; status == DB_OK && c < width; c++) {
                cell = c == replaced ? &stmt->portion_values[side] : &edit->before[c];
                status = db_copy_cell(db, (db_column_t *)ds_vec_at(&t->columns, c), cell, &row[c]);
            }
            if (status == DB_OK && ds_vec_push(&rows, &row) != DS_OK) status = db_alloc_error(db);
            if (status != DB_OK) { db_row_destroy(db, row, width); break; }
            if (stmt->triggers) status = db_trigger_before_row(stmt, DB_EVENT_INSERT, NULL, NULL, row);
            if (status == DB_OK && ds_vec_size(&stmt->generated)) status = db_generate(stmt, row);
            if (status == DB_OK && DB_HAS_CHECKS(stmt)) status = db_check_row(stmt, row);
        }
    }
    if (status == DB_OK) status = merge_inserts(stmt, &rows);
    for (i = 0; i < ds_vec_size(&rows); i++) db_row_destroy(db, *(db_value_t **)ds_vec_at(&rows, i), width);
    ds_vec_destroy(&rows);
    return status;
}

/* One pass over `source LEFT JOIN target`, staging every action, then
 * updates, deletes and inserts as journal entries under one mark. */
/* A returned row of MERGE: RETURNING's source columns (its outer
 * references) are the query row's while the row is made, and none after
 * it, as the query's batch holds them. */
static db_status_t merge_return(db_stmt_t *s, const db_batch_t *b, size_t r, const db_value_t *row)
{
    db_outer_ref_t *ref;
    size_t i, count;
    db_status_t status;
    count = s->rare ? s->rare->returning_count : 0;
    status = DB_OK;
    for (i = 0; status == DB_OK && i < count; i++) {
        ref = (db_outer_ref_t *)ds_vec_at(&s->outer_refs, i);
        status = db_vector_cell(s->db, &b->columns[s->rare->returning_columns[i]], r, &ref->value);
    }
    if (status == DB_OK) status = db_return_row(s, row);
    for (i = 0; i < count; i++) db_value_clear(&((db_outer_ref_t *)ds_vec_at(&s->outer_refs, i))->value);
    return status;
}

static db_status_t execute_merge(db_stmt_t *s)
{
    db_t *db;
    db_table_t *t;
    db_stmt_t *q;
    const db_batch_t *b;
    db_change_t updates, deletes;
    db_under_way_t under_way;
    ds_vec_t inserts;
    db_merge_clause_t *c;
    db_edit_t edit;
    db_value_t rid, *row;
    db_key_t next_key;
    unsigned char *touched;
    size_t r, pos, mark, own, width, changes, source;
    int kind, keep;
    db_status_t status;
    db = s->db;
    t = s->table;
    q = s->insert_source;
    source = s->rare ? s->rare->merge_source : 0;
    width = ds_vec_size(&t->columns);
    mark = ds_vec_size(&db->journal);
    memset(&updates, 0, sizeof(updates));
    memset(&deletes, 0, sizeof(deletes));
    updates.kind = ST_UPDATE; deletes.kind = ST_DELETE;
    updates.table = deletes.table = t;
    updates.made_by = deletes.made_by = s;
    updates.name = deletes.name = t->name;
    ds_vec_init(&updates.items, sizeof(db_edit_t), &db->context);
    ds_vec_init(&deletes.items, sizeof(db_edit_t), &db->context);
    ds_vec_init(&inserts, sizeof(db_value_t *), &db->context);
    if (t->has_key_high) next_key = t->key_high;
    else memset(&next_key, 0, sizeof(next_key));
    touched = (unsigned char *)db_calloc(db, ds_vec_size(&t->rows) + 1, 1);
    if (!touched) return db_alloc_error(db);
    status = ds_vec_reserve(&db->journal, mark + 3) == DS_OK ? DB_OK : db_alloc_error(db);
    if (status == DB_OK) status = db_raw_bits(q, DB_RAW_REALS | DB_RAW_VALUES);
    keep = status == DB_OK ? keeps_rows(s) : 0;
    if (keep < 0) status = db->error.code;
    db_change_starts(db, t, 0, &under_way);
    if (status == DB_OK) status = keep ? execute_kept(q, &s->clock_value) : db_execute_at(q, &s->clock_value);
    while (status == DB_OK && (status = db_next(q, &b)) == DB_ROW) {
        status = DB_OK;
        for (r = 0; r < b->row_count && status == DB_OK; r++) {
            if (DB_INTERRUPTED(db)) { status = DB_CANCELLED; break; }
            status = db_vector_cell(db, &b->columns[0], r, &rid);
            if (status != DB_OK) break;
            pos = rid.type == DB_NULL ? DB_NONE : exact_row_slot(t, &rid);
            kind = pos != DB_NONE;
            if (source) {
                /* A target row no source row matched: the FULL JOIN's. */
                status = db_vector_cell(db, &b->columns[source], r, &rid);
                if (status != DB_OK) break;
                if (rid.type == DB_NULL) {
                    if (pos == DB_NONE) continue;
                    kind = MERGE_BY_SOURCE;
                }
            }
            c = merge_clause(s, b, r, kind, &status);
            if (status != DB_OK) break;
            if (!c || c->action == MERGE_NOTHING) continue;
            /* As in SQL:2023, a cardinality violation: one target row
             * would be changed for two source rows. */
            if (c->action != MERGE_INSERT) {
                if (touched[pos]) {
                    status = db_fail(db, DB_CONSTRAINT, 0, "MERGE cannot change a target row twice");
                    break;
                }
                touched[pos] = 1;
            }
            if (c->action == MERGE_INSERT) {
                status = merge_row(s, c, b, r, NULL, &next_key, &row);
                if (status == DB_DONE) { status = DB_OK; continue; }
                if (status == DB_OK && ds_vec_push(&inserts, &row) != DS_OK) {
                    db_row_destroy(db, row, width);
                    status = db_alloc_error(db);
                }
                /* A delta table's rows; inserts take the next identifiers. */
                if (status == DB_OK && s->returning && s->delta != DELTA_OLD) {
                    s->left_id = t->last_id + ds_vec_size(&inserts);
                    if (s->rare) s->rare->merge_action = MERGE_INSERT;
                    status = merge_return(s, b, r, row);
                }
                continue;
            }
            edit.position = pos;
            /* The row changes: the slot's own, back in memory (evict.c). */
            status = db_row_load(db, t, db_slot(t, pos), &edit.before);
            if (status != DB_OK) break;
            edit.after = NULL;
            if (c->action == MERGE_UPDATE) status = merge_row(s, c, b, r, edit.before, &next_key, &edit.after);
            else if (s->triggers) status = db_trigger_before_row_skip(s, DB_EVENT_DELETE, NULL, edit.before, NULL);
            if (status == DB_DONE) {
                /* A trigger left the row as it is. */
                status = DB_OK;
                continue;
            }
            if (status == DB_OK &&
                ds_vec_push(c->action == MERGE_UPDATE ? &updates.items : &deletes.items, &edit) != DS_OK) {
                db_row_destroy(db, edit.after, width);
                status = db_alloc_error(db);
            }
            /* RETURNING (no delta table): a deleted row as it was too. */
            if (status == DB_OK && s->returning &&
                (s->delta == DELTA_OLD || s->delta == DELTA_NONE || c->action == MERGE_UPDATE)) {
                s->left_id = db_slot(t, pos)->id;
                if (s->rare) s->rare->merge_action = (int)c->action;
                status = merge_return(s, b, r, s->delta == DELTA_OLD || c->action == MERGE_DELETE ? edit.before :
                                      edit.after);
            }
        }
    }
    if (status == DB_DONE) status = DB_OK;
    db_reset_keep(q);
    db_free(db, touched);
    {
        unsigned char all[DB_MAX_COLUMNS / 8];
        memset(all, 0, sizeof(all));
        db_merge_events(s, all);
        memcpy(updates.assigned, all, sizeof(all));
    }
    changes = ds_vec_size(&updates.items) + ds_vec_size(&deletes.items) + ds_vec_size(&inserts);
    /* Its entries follow those its triggers' and functions' statements
     * journaled, and its checks walk them on. */
    own = ds_vec_size(&db->journal);
    if (status == DB_OK && ds_vec_reserve(&db->journal, own + 3) != DS_OK) status = db_alloc_error(db);
    /* Deletes first, so updated and inserted keys may reuse deleted ones. */
    if (status == DB_OK) status = merge_edits(db, &deletes);
    if (status == DB_OK) status = merge_edits(db, &updates);
    if (status == DB_OK) status = merge_inserts(s, &inserts);
    db_change_made(db, &under_way);
    if (status == DB_OK && db_references_involved(db, t)) status = db_enforce_references(db, own);
    if (status == DB_OK) status = db_check_overlaps(db, own);
    if (status == DB_OK) status = db_version_history(db, own);
    if (status == DB_OK && !db->transaction) status = db_finish_transaction(db);
    if (status != DB_OK) db_undo_to(db, mark);
    else s->changes = changes;
    db_release_change(db, &updates, 0);
    ds_vec_destroy(&deletes.items);
    {
        size_t i;
        for (i = 0; i < ds_vec_size(&inserts); i++)
            db_row_destroy(db, *(db_value_t **)ds_vec_at(&inserts, i), width);
        ds_vec_destroy(&inserts);
    }
    return status;
}

/* A system-versioned table's history is changed only by the engine, its
 * name is reserved, and the table's columns stay those of its history.
 * DROP and RENAME of such a table name its history in *history. */
static db_status_t versioning_rules(db_stmt_t *stmt, db_table_t **history)
{
    db_t *db;
    db_table_t **found;
    const char *key;
    db = stmt->db;
    *history = NULL;
    /* A history takes ordinary indexes, which the engine keeps with it. */
    if (stmt->kind == ST_CREATE_INDEX && stmt->table_name && db_history_name(stmt->table_name)) {
        if (stmt->index_unique)
            return db_fail(db, DB_CONSTRAINT, 0, "a history keeps every version of a key: its indexes are not unique");
        return DB_OK;
    }
    if ((stmt->table_name && db_history_name(stmt->table_name)) ||
        (stmt->kind == ST_RENAME_TABLE && stmt->new_name && db_history_name(stmt->new_name)))
        return db_fail(db, DB_CONSTRAINT, 0, "names ending in $history belong to the histories of system-versioned tables");
    /* A versioned table's rows change as any table's: no rule below is a row's. */
    if (stmt->kind == ST_INSERT || stmt->kind == ST_UPDATE || stmt->kind == ST_DELETE || stmt->kind == ST_MERGE)
        return DB_OK;
    key = stmt->table_name;
    found = key ? (db_table_t **)ds_rh_map_get(&db->catalog, &key) : NULL;
    if (!found || !db_versioned(*found, NULL, NULL)) return DB_OK;
    if (db_column_edit(stmt->kind) || stmt->kind == ST_RENAME_COLUMN || stmt->kind == ST_TRUNCATE)
        return db_fail(db, DB_CONSTRAINT, 0, "a system-versioned table's columns cannot change, nor can it be truncated");
    if (stmt->kind == ST_DROP || stmt->kind == ST_RENAME_TABLE) {
        *history = db_history_table(db, *found);
        if (!*history) return db_fail(db, DB_CORRUPT, 0, "a system-versioned table has no history table");
    }
    return DB_OK;
}

/* CREATE TABLE ... WITH SYSTEM VERSIONING, journaled at mark: its history,
 * with the same columns and no keys, defaults, domains or versioning. */
static db_status_t create_history(db_t *db, size_t mark)
{
    db_change_t entry, *record;
    db_table_t *t;
    db_column_t columns[DB_MAX_COLUMNS];
    char name[DB_MAX_VERSIONED_NAME + 16];
    size_t i, width;
    db_status_t status;
    t = ((db_change_t *)ds_vec_at(&db->journal, mark))->table;
    width = ds_vec_size(&t->columns);
    for (i = 0; i < width; i++) {
        columns[i] = *(db_column_t *)ds_vec_at(&t->columns, i);
        columns[i].primary = 0;
        columns[i].has_default = columns[i].clock_default = columns[i].domain_default = 0;
        columns[i].domain = NULL;
    }
    if (!db_history_table_name(name, t->name))
        return db_fail(db, DB_LIMIT, 0, "a system-versioned table's name has at most 55 bytes");
    memset(&entry, 0, sizeof(entry));
    entry.kind = ST_CREATE;
    ds_vec_init(&entry.items, sizeof(char *), &db->context);
    if (ds_vec_resize(&entry.items, width, NULL) != DS_OK || ds_vec_push(&db->journal, &entry) != DS_OK) {
        ds_vec_destroy(&entry.items);
        return db_alloc_error(db);
    }
    record = (db_change_t *)ds_vec_back(&db->journal);
    status = db_create_table(db, name, columns, width, NULL, 0, &record->table);
    if (status != DB_OK) {
        ds_vec_destroy(&record->items);
        ds_vec_pop(&db->journal, NULL);
        return status;
    }
    record->name = record->table->name;
    for (i = 0; i < width; i++)
        *(char **)ds_vec_at(&record->items, i) = ((db_column_t *)ds_vec_at(&record->table->columns, i))->name;
    return DB_OK;
}

/* DROP or RENAME of a system-versioned table, done: the same for its history. */
static db_status_t follow_history(db_stmt_t *stmt, db_table_t *history)
{
    db_t *db;
    db_change_t entry, *record;
    char name[DB_MAX_VERSIONED_NAME + 16], old[DB_MAX_VERSIONED_NAME + 16];
    db_status_t status;
    db = stmt->db;
    strcpy(old, history->name);
    if (stmt->kind == ST_RENAME_TABLE && !db_history_table_name(name, stmt->new_name))
        return db_fail(db, DB_LIMIT, 0, "a system-versioned table's name has at most 55 bytes");
    memset(&entry, 0, sizeof(entry));
    entry.kind = stmt->kind;
    if (ds_vec_push(&db->journal, &entry) != DS_OK) return db_alloc_error(db);
    record = (db_change_t *)ds_vec_back(&db->journal);
    status = db_edit_schema(db, record, old, NULL, stmt->kind == ST_RENAME_TABLE ? name : NULL);
    if (status != DB_OK) ds_vec_pop(&db->journal, NULL);
    return status;
}

static db_status_t written_changes(db_stmt_t *stmt);

/* A frame over the running one (its variables shown) refusing what
 * refuses says, or what that one refuses when it refuses more (a STABLE
 * function's, a statement changing the schema's); frame_back leaves it. */
static void frame_over(db_t *db, db_frame_t *f, int refuses)
{
    int running;
    running = db->frame ? db->frame->refuses : 0;
    if (db->frame) *f = *db->frame;
    else memset(f, 0, sizeof(*f));
    f->refuses = running == DB_FRAME_NONVOLATILE || running == DB_FRAME_READS || running == DB_FRAME_SCHEMA ||
                 running == DB_FRAME_LEFTOVERS ? running : refuses;
    f->change = 1;
    f->over = db->frame;
    db->frame = f;
}

static void frame_back(db_t *db, db_frame_t *f)
{
    if (!f->change) return;
    f->change = 0;
    db->frame = f->over;
}

/* While the rows change, the table is held (check_execution), and what
 * the change runs (its BEFORE triggers, the functions it calls) may
 * change data, not the schema. */
void db_change_starts(db_t *db, db_table_t *t, int inserting, db_under_way_t *u)
{
    frame_over(db, &u->frame, DB_FRAME_DURING);
    u->table = t;
    u->inserting = inserting;
    if (!t) return;
    if (inserting) t->inserting++;
    else t->changing++;
}

void db_change_made(db_t *db, db_under_way_t *u)
{
    if (!u->frame.change) return;
    if (u->table && u->inserting) u->table->inserting--;
    else if (u->table) u->table->changing--;
    frame_back(db, &u->frame);
}

static db_status_t write_changes(db_stmt_t *stmt)
{
    db_t *db;
    db_status_t status;
    int rows;
    db = stmt->db;
    if (stmt->kind != ST_INSERT && stmt->kind != ST_UPDATE && stmt->kind != ST_DELETE && stmt->kind != ST_MERGE)
        db->ddl_serial++;
    /* The rows change: the table's mirror is stale before, and after. */
    rows = stmt->kind == ST_INSERT || stmt->kind == ST_UPDATE || stmt->kind == ST_DELETE ||
           stmt->kind == ST_MERGE || stmt->kind == ST_TRUNCATE;
    /* An INSERT's own bumps are appends: its upserts and the statements
     * of its triggers bump on their own, as edits. */
    if (stmt->table) {
        stmt->table->write_serial++;
        if (stmt->kind == ST_INSERT) stmt->table->append_serial++;
    }
    status = written_changes(stmt);
    if (rows && stmt->table) {
        stmt->table->write_serial++;
        if (stmt->kind == ST_INSERT) stmt->table->append_serial++;
    }
    return status;
}

static db_status_t written_changes(db_stmt_t *stmt)
{
    db_t *db;
    db_change_t entry, *record;
    db_under_way_t under_way;
    db_status_t status;
    size_t mark, own;
    int references, overlaps, portion, versions, rows, journaled;
    db_table_t *history;
    db = stmt->db;
    status = versioning_rules(stmt, &history);
    if (status != DB_OK) return status;
    if (stmt->kind == ST_MERGE) return execute_merge(stmt);
    if (stmt->upsert) {
        /* Its checks run within: a cycle of actions back to its table waits. */
        db_change_starts(db, stmt->table, 0, &under_way);
        status = insert_rows(stmt, stmt->table, NULL);
        db_change_made(db, &under_way);
        return status;
    }
    /* A statement prepared before its schema was dropped creates nothing. */
    if ((stmt->kind == ST_CREATE && stmt->table_name && schema_missing(db, stmt->table_name)) ||
        (stmt->kind == ST_RENAME_TABLE && stmt->new_name && schema_missing(db, stmt->new_name)))
        return db_fail(db, DB_NOT_FOUND, 0, "unknown schema");
    if (stmt->kind == ST_CREATE && stmt->if_not_exists && ds_rh_map_contains(&db->catalog, &stmt->table_name))
        return DB_OK;
    if (stmt->kind == ST_DROP_INDEX && !stmt->table) return DB_OK;
    if (stmt->kind == ST_CREATE_INDEX && stmt->if_not_exists) {
        db_table_t *owner;
        db_unique_t *u;
        if (db_index_named(db, ((db_unique_def_t *)ds_vec_at(&stmt->unique_defs, 0))->name, &owner, &u) || u)
            return DB_OK;
    }
    if (stmt->kind == ST_CREATE && stmt->insert_source) return create_from_query(stmt);
    if (stmt->kind == ST_CREATE && stmt->view_text) return create_function(stmt);
    if (stmt->kind == ST_DROP && stmt->if_exists &&
        !ds_rh_map_contains(&db->catalog, &stmt->table_name)) return DB_OK;
    if (stmt->kind == ST_DROP && stmt->drop_trigger && !ds_rh_map_contains(&db->catalog, &stmt->table_name)) {
        char message[128];
        sprintf(message, "trigger \"%.*s\" does not exist", (int)db_trigger_name_length(stmt->table_name),
                db_bare_name(stmt->table_name));
        return db_fail_state(db, "42704", DB_NOT_FOUND, 0, message);
    }
    if (stmt->kind == ST_DROP && stmt->drop_domain && !ds_rh_map_contains(&db->catalog, &stmt->table_name)) {
        /* DROP DOMAIN and DROP TYPE: PostgreSQL's 42704. */
        char message[128];
        sprintf(message, "type \"%.63s\" does not exist", db_bare_name(stmt->table_name));
        return db_fail_state(db, "42704", DB_NOT_FOUND, 0, message);
    }
    if (stmt->drop_schema) return db_drop_schema(stmt);
    if (stmt->drop_module) return db_drop_module(stmt);
    if (stmt->if_column && ds_rh_map_contains(&db->catalog, &stmt->table_name) &&
        has_column(db, stmt->table_name, stmt->kind == ST_ADD_COLUMN ?
                   ((db_column_t *)ds_vec_at(&stmt->columns, 0))->name : stmt->old_column) ==
        (stmt->kind == ST_ADD_COLUMN)) return DB_OK;
    if (stmt->kind == ST_TRUNCATE && !ds_vec_size(&stmt->table->rows) &&
        (!stmt->restart_identity || !stmt->table->last_id)) return DB_OK;
    if (stmt->kind == ST_DROP_CONSTRAINT && stmt->identity_add < 0 && stmt->if_exists) {
        /* DROP IDENTITY IF EXISTS: nothing to do for an ordinary column. */
        size_t i;
        for (i = 0; i < ds_vec_size(&stmt->table->columns); i++)
            if (!strcmp(((db_column_t *)ds_vec_at(&stmt->table->columns, i))->name, stmt->identity_target)) break;
        if (i < ds_vec_size(&stmt->table->columns) && !(stmt->table->identity && stmt->table->identity_column == i))
            return DB_OK;
    } else if (stmt->kind == ST_DROP_CONSTRAINT && stmt->if_exists &&
               !db_has_constraint(stmt->table, stmt->constraint_name)) return DB_OK;
    if (stmt->kind == ST_ALTER_COLUMN && stmt->alter_action == 6 && stmt->if_exists) {
        /* DROP EXPRESSION IF EXISTS: nothing to do for an ordinary column. */
        db_table_t **owner;
        size_t i;
        owner = (db_table_t **)ds_rh_map_get(&db->catalog, &stmt->table_name);
        for (i = 0; owner && i < ds_vec_size(&(*owner)->columns); i++)
            if (!strcmp(((db_column_t *)ds_vec_at(&(*owner)->columns, i))->name, stmt->old_column)) break;
        if (owner && i < ds_vec_size(&(*owner)->columns) && !db_is_generated(*owner, i)) return DB_OK;
    }
    if (stmt->table_name && (stmt->kind == ST_TRUNCATE || stmt->kind == ST_DROP || stmt->kind == ST_ADD_COLUMN ||
                             stmt->kind == ST_DROP_COLUMN || stmt->kind == ST_ALTER_COLUMN ||
                             stmt->kind == ST_RENAME_COLUMN || stmt->kind == ST_RENAME_TABLE ||
                             stmt->kind == ST_ADD_CONSTRAINT || stmt->kind == ST_DROP_CONSTRAINT)) {
        /* Rows waiting for a deferrable key's check: PostgreSQL's pending
         * trigger events, which these wait out. */
        db_table_t **owner;
        char message[160];
        owner = (db_table_t **)ds_rh_map_get(&db->catalog, &stmt->table_name);
        if (owner && db_unique_waiting(*owner)) {
            sprintf(message, "cannot %s \"%.63s\" because it has pending trigger events",
                    stmt->kind == ST_TRUNCATE ? "TRUNCATE" : stmt->kind == ST_DROP ? "DROP TABLE" : "ALTER TABLE",
                    db_bare_name((*owner)->name));
            return db_fail_state(db, "55006", DB_STATE, 0, message);
        }
    }
    status = db_graph_dependency(stmt);
    if (status != DB_OK) return status;
    memset(&entry, 0, sizeof(entry));
    entry.restart_identity = stmt->restart_identity;
    entry.kind = stmt->kind;
    entry.table = stmt->table;
    if (entry.table != NULL) {
        entry.name = entry.table->name;
        entry.first = ds_vec_size(&entry.table->rows);
    }
    record = &entry;
    entry.unjournaled = 1;
    entry.made_by = stmt;
    /* Referential checks and actions work on journal entries, and a
     * failure must undo the statement: journal it even in autocommit. */
    references = (stmt->kind == ST_INSERT || stmt->kind == ST_UPDATE || stmt->kind == ST_DELETE) &&
                 db_references_involved(db, stmt->table);
    /* So do WITHOUT OVERLAPS keys, checked when the change is complete,
     * and deferrable keys, whose rows wait for the end of it. */
    overlaps = (stmt->kind == ST_INSERT || stmt->kind == ST_UPDATE) &&
               (db_has_overlaps(stmt->table) || db_has_deferrable(stmt->table));
    /* And FOR PORTION OF, whose leftovers follow the change. */
    portion = stmt->portion_name != NULL;
    /* And system versioning: replaced rows go to the history, which is
     * created, dropped and renamed with its table. */
    versions = ((stmt->kind == ST_UPDATE || stmt->kind == ST_DELETE) && db_versioned(stmt->table, NULL, NULL)) ||
               (stmt->kind == ST_CREATE && stmt->system_versioning) || history != NULL;
    mark = ds_vec_size(&db->journal);
    /* A change of rows is journaled once its rows are stored: what it runs
     * meanwhile (its BEFORE triggers, the functions it calls) journals its
     * own changes first, so the statement's checks walk its entry on. */
    rows = stmt->kind == ST_INSERT || stmt->kind == ST_UPDATE || stmt->kind == ST_DELETE;
    journaled = db->transaction || db->live != NULL || references || overlaps || portion || versions;
    if (journaled) entry.unjournaled = 0;
    if (journaled && !rows) {
        if (ds_vec_push(&db->journal, &entry) != DS_OK) return db_alloc_error(db);
        record = (db_change_t *)ds_vec_back(&db->journal);
    }
    if (stmt->kind == ST_DROP && stmt->drop_function && !stmt->drop_specific) {
        /* Overloads (T341): the routine the name and types mean. */
        status = drop_overload(stmt);
        if (status != DB_OK || !stmt->table_name) {
            if (record != &entry) ds_vec_pop(&db->journal, NULL);
            return status;
        }
    }
    if (db_schema_edit(stmt->kind) || stmt->kind == ST_TRUNCATE) {
        db_table_t **found;
        const char *problem, *user, *column, *function, *assertion, *check_user;
        char message[256];
        found = (db_table_t **)ds_rh_map_get(&db->catalog, &stmt->table_name);
        problem = NULL;
        function = assertion = check_user = NULL;
        if (found && (stmt->kind == ST_DROP || stmt->kind == ST_RENAME_TABLE) && !db_is_assertion(*found) &&
            !db_is_trigger(*found) && !db_is_function(*found) && !db_is_domain(*found) && !db_is_schema(*found) &&
            !db_is_module(*found)) {
            /* Assertions name the tables and views they read, and so do
             * other tables' CHECKs with subqueries. */
            status = db_assertion_user(db, (*found)->name, &assertion);
            if (status == DB_OK && !assertion)
                status = db_check_user(db, (*found)->name, stmt->kind == ST_RENAME_TABLE, &check_user);
            if (status != DB_OK) {
                if (record != &entry) ds_vec_pop(&db->journal, NULL);
                return status;
            }
        }
        if (found && stmt->drop_domain && db_is_domain(*found)) {
            status = db_domain_function(db, (*found)->name, &function);
            if (status != DB_OK) {
                if (record != &entry) ds_vec_pop(&db->journal, NULL);
                return status;
            }
        }
        if (found && stmt->kind == ST_DROP && stmt->drop_function && stmt->drop_behavior != DROP_CASCADE &&
            db_is_function(*found)) {
            /* A trigger function its triggers execute stays (PostgreSQL's 2BP01). */
            const char *trigger;
            status = db_trigger_function_user(db, (*found)->name, &trigger);
            if (status == DB_OK && trigger) {
                sprintf(message, "function %.*s is used by trigger %.*s; use DROP FUNCTION ... CASCADE",
                        (int)db_routine_name_length(db_bare_name((*found)->name)), db_bare_name((*found)->name),
                        (int)db_trigger_name_length(trigger), db_bare_name(trigger));
                status = db_fail_state(db, "2BP01", DB_CONSTRAINT, 0, message);
            }
            if (status != DB_OK) {
                if (record != &entry) ds_vec_pop(&db->journal, NULL);
                return status;
            }
        }
        if (found && db_is_schema(*found))
            problem = stmt->kind == ST_DROP ? "a schema; use DROP SCHEMA" : "a schema is not a table";
        else if (found && db_is_module(*found))
            problem = stmt->kind == ST_DROP ? "a module; use DROP MODULE" : "a module is not a table";
        else if (found && stmt->kind == ST_DROP && db_is_function(*found) && !db->dropping_module) {
            char module[64];
            if (db_routine_module(*found, module)) problem = "a module's routine is replaced or dropped with its module";
        }
        if (problem) {}
        else if (found && stmt->kind == ST_DROP && stmt->drop_trigger != db_is_trigger(*found))
            problem = stmt->drop_trigger ? "not a trigger" : "a trigger; use DROP TRIGGER";
        else if (found && db_is_trigger(*found) && stmt->kind != ST_DROP)
            problem = "a trigger is not a table";
        else if (found && stmt->kind == ST_DROP && stmt->drop_function != db_is_function(*found))
            problem = stmt->drop_function ? (stmt->drop_procedure ? "not a procedure" : "not a function") :
                      db_is_procedure(*found) ? "a procedure; use DROP PROCEDURE" : "a function; use DROP FUNCTION";
        else if (found && stmt->kind == ST_DROP && stmt->drop_procedure != db_is_procedure(*found))
            problem = stmt->drop_procedure ? "not a procedure" : "a procedure; use DROP PROCEDURE";
        else if (found && stmt->kind == ST_DROP &&
                 (!stmt->drop_domain != !db_is_domain(*found) ||
                  (stmt->drop_domain == 1 && (db_is_composite(*found) || db_enum_labels(db, (*found)->name))))) {
            /* DROP DOMAIN drops a domain, DROP TYPE any type. */
            if (stmt->drop_domain) {
                sprintf(message, "\"%.63s\" is not a %s", db_bare_name((*found)->name),
                        stmt->drop_domain == 1 ? "domain" : "type");
                if (record != &entry) ds_vec_pop(&db->journal, NULL);
                return db_fail_state(db, "42809", DB_TYPE, 0, message);
            }
            if (db_is_composite(*found)) {
                /* A composite type is a relation of PostgreSQL's catalog. */
                sprintf(message, "\"%.63s\" is not a %s", db_bare_name((*found)->name),
                        stmt->drop_view && !stmt->drop_function && !stmt->drop_trigger && !stmt->drop_assertion ?
                        "view" : stmt->drop_sequence ? "sequence" : "table");
                if (record != &entry) ds_vec_pop(&db->journal, NULL);
                return db_fail_state(db, "42809", DB_TYPE, 0, message);
            }
            problem = db_enum_labels(db, (*found)->name) ? "a type; use DROP TYPE" : "a domain; use DROP DOMAIN";
        }
        else if (found && db_is_domain(*found) && stmt->kind != ST_DROP)
            problem = "a domain is not a table";
        else if (found && stmt->kind == ST_DROP && stmt->drop_assertion != db_is_assertion(*found))
            problem = stmt->drop_assertion ? "not an assertion" : "an assertion; use DROP ASSERTION";
        else if (found && db_is_assertion(*found) && stmt->kind != ST_DROP)
            problem = "an assertion is not a table";
        else if (assertion) {
            sprintf(message, "%.63s is used by assertion %.63s", (*found)->name, assertion);
            problem = message;
        }
        else if (check_user) {
            sprintf(message, "%.63s is used by CHECK constraint %.63s", (*found)->name, check_user);
            problem = message;
        }
        else if (found && stmt->kind == ST_DROP && stmt->drop_view != ((*found)->view_text != NULL))
            problem = stmt->drop_view ? "not a view; use DROP TABLE" : "a view; use DROP VIEW";
        else if (found && stmt->kind == ST_DROP && stmt->drop_sequence != ((*found)->sequence != NULL))
            problem = stmt->drop_sequence ? "not a sequence" : "a sequence; use DROP SEQUENCE";
        else if (found && (*found)->sequence && (stmt->kind == ST_RENAME_COLUMN || stmt->kind == ST_TRUNCATE))
            problem = "a sequence has no columns or rows";
        else if (found && db_is_function(*found) && stmt->kind != ST_DROP)
            problem = db_is_procedure(*found) ? "a procedure is not a table" : "a function is not a table";
        else if (found && stmt->drop_domain && db_domain_used(db, (*found)->name, &user, &column)) {
            /* PostgreSQL's 2BP01, the column that depends on the type
             * its detail. */
            char detail[320];
            db_table_t **owner;
            const char *owner_key;
            owner_key = user;
            owner = (db_table_t **)ds_rh_map_get(&db->catalog, &owner_key);
            /* Names as PostgreSQL gives them: outside public, with the schema. */
            sprintf(message, "cannot drop type %.63s because other objects depend on it", (*found)->name);
            sprintf(detail, "column %.63s of %s %.63s depends on type %.63s", column,
                    owner && db_is_composite(*owner) ? "composite type" : "table", user, (*found)->name);
            if (record != &entry) ds_vec_pop(&db->journal, NULL);
            return db_fail_detail(db, "2BP01", DB_CONSTRAINT, 0, message, detail);
        } else if (found && (*found)->sequence && (stmt->kind == ST_DROP || stmt->kind == ST_RENAME_TABLE) &&
                   db_sequence_used(db, (*found)->name, &user, &column)) {
            sprintf(message, "sequence %.63s is used by the default of column %.63s of table %.63s",
                    (*found)->name, column, user);
            problem = message;
        } else if (function) {
            sprintf(message, "domain %.63s is used by function %.63s", (*found)->name, function);
            problem = message;
        }
        else if (found && (*found)->view_text &&
                 (stmt->kind == ST_RENAME_COLUMN || stmt->kind == ST_TRUNCATE))
            problem = "views cannot be altered or truncated";
        else if (found && stmt->kind == ST_RENAME_COLUMN && db_check_mentions(stmt, *found, stmt->old_column))
            problem = "column is used by a CHECK constraint";
        else if (found && stmt->kind == ST_RENAME_COLUMN && db_generated_mentions(stmt, *found, stmt->old_column))
            problem = db_generated_mentions(stmt, *found, stmt->old_column) == 2 ?
                      "column is used by an index on an expression" : "column is used by a generated column";
        if (problem) {
            if (record != &entry) ds_vec_pop(&db->journal, NULL);
            return db_fail(db, DB_CONSTRAINT, 0, problem);
        }
    }
    if (stmt->kind == ST_CREATE)
        status = journal_create(stmt, record, record != &entry);
    else if (stmt->kind == ST_ALTER_SEQUENCE) status = alter_sequence(stmt, record);
    else if (stmt->kind == ST_ADD_CONSTRAINT) status = db_add_constraint(stmt, record);
    else if (stmt->kind == ST_DROP_CONSTRAINT) status = db_drop_constraint(stmt, record);
    else if (stmt->kind == ST_CREATE_INDEX) status = db_create_index(stmt, record);
    else if (stmt->kind == ST_DROP_INDEX) status = db_drop_index(stmt, record);
    else if (db_column_edit(stmt->kind)) status = alter_table_columns(stmt, record);
    else if (db_schema_edit(stmt->kind))
        status = db_edit_schema(db, record, stmt->table_name, stmt->old_column, stmt->new_name);
    else if (stmt->kind == ST_TRUNCATE) {
        status = db_truncate_table(db, record);
        if (status == DB_OK)
            stmt->changes = ds_vec_size(&record->retired->rows) - record->retired->holes;
    } else {
        /* An INSERT's rows wait apart until they are stored, as other rows
         * of its table change; an UPDATE's or DELETE's edits hold it. */
        db_change_starts(db, stmt->table, stmt->kind == ST_INSERT, &under_way);
        status = stmt->kind == ST_INSERT ? insert_rows(stmt, stmt->table, record) : db_mutate(stmt, record);
        db_change_made(db, &under_way);
    }
    if (status != DB_OK) {
        if (record != &entry) ds_vec_pop(&db->journal, NULL);
        /* What its triggers and functions changed goes with it. */
        if (ds_vec_size(&db->journal) > mark) db_undo_to(db, mark);
        return status;
    }
    own = ds_vec_size(&db->journal);
    if (journaled && rows) {
        if (ds_vec_push(&db->journal, &entry) != DS_OK) {
            /* Its rows are stored: the entry takes them back. */
            entry.count = stmt->changes;
            db_undo_rows(db, &entry);
            if (ds_vec_size(&db->journal) > mark) db_undo_to(db, mark);
            stmt->changes = 0;
            return db_alloc_error(db);
        }
        record = (db_change_t *)ds_vec_back(&db->journal);
    }
    if (stmt->kind == ST_CREATE && stmt->system_versioning) status = create_history(db, mark);
    else if (history) status = follow_history(stmt, history);
    if (status != DB_OK) {
        db_undo_to(db, mark);
        return status;
    }
    record->count = stmt->changes;
    if ((stmt->kind == ST_INSERT || stmt->kind == ST_UPDATE || stmt->kind == ST_DELETE) && !stmt->changes) {
        db_release_change(db, record, 1);
        if (record != &entry) ds_vec_pop(&db->journal, NULL);
        return DB_OK;
    }
    if (references || overlaps || portion || versions) {
        /* Its leftovers' BEFORE triggers change no data: the change is
         * journaled, its checks are next. */
        if (portion) {
            db_frame_t leftovers;
            frame_over(db, &leftovers, DB_FRAME_LEFTOVERS);
            status = portion_leftovers(stmt, own);
            frame_back(db, &leftovers);
        }
        if (status == DB_OK && references) status = db_enforce_references(db, own);
        if (status == DB_OK) status = db_check_overlaps(db, own);
        if (status == DB_OK) status = db_version_history(db, own);
        if (status != DB_OK) {
            db_undo_to(db, mark);
            stmt->changes = 0;
            return status;
        }
    }
    if (record == &entry) {
        /* An update in place leaves no edits: the statement's count. */
        if (status == DB_OK && record->table && (record->kind == ST_UPDATE || record->kind == ST_DELETE)) {
            if (record->kind == ST_UPDATE) record->table->stat_updated += stmt->changes;
            else record->table->stat_deleted += stmt->changes;
        } else if (status == DB_OK) db_count_change(record);
        db_release_change(db, record, 1);
    }
    if ((db->live != NULL || references || overlaps || portion || versions) && !db->transaction) {
        status = db_finish_transaction(db);
        if (status != DB_OK) db_undo_to(db, 0);
    }
    /* An unjournaled autocommit change commits here: ON COMMIT DELETE ROWS. */
    if (status == DB_OK && !db->transaction && stmt->table && stmt->table->on_commit_delete &&
        !stmt->table->detached && record == &entry)
        db_clear_table(db, stmt->table);
    return status;
}

/* The triggers on a table: DROP TABLE drops them, RENAME TABLE renames
 * the subject column they carry. Journaled, after the table's own change. */
/* prefix "name", with the name's quotes doubled: name has at most 63 bytes. */
static void quote_identifier(char *out, const char *prefix, const char *name)
{
    const char *c;
    strcpy(out, prefix);
    out += strlen(out);
    *out++ = '"';
    for (c = name; *c; c++) {
        *out++ = *c;
        if (*c == '"') *out++ = '"';
    }
    *out++ = '"';
    *out = '\0';
}

/* DROP SEQUENCE ... CASCADE: the column defaults that draw from it go
 * first, as ALTER COLUMN ... DROP DEFAULT would drop them. */
static db_status_t drop_sequence_defaults(db_stmt_t *stmt)
{
    db_t *db;
    db_change_t entry, *record;
    db_column_t none;
    const char *table, *column;
    char table_key[64], column_name[64];
    db_status_t status;
    db = stmt->db;
    while (db_sequence_used(db, stmt->table_name, &table, &column)) {
        if (strlen(table) >= sizeof(table_key) || strlen(column) >= sizeof(column_name))
            return db_fail(db, DB_LIMIT, 0, "name too long");
        strcpy(table_key, table);
        strcpy(column_name, column);
        memset(&entry, 0, sizeof(entry));
        entry.kind = ST_ALTER_COLUMN;
        if (ds_vec_push(&db->journal, &entry) != DS_OK) return db_alloc_error(db);
        record = (db_change_t *)ds_vec_back(&db->journal);
        memset(&none, 0, sizeof(none));
        none.name = column_name;
        status = db_alter_columns(db, record, table_key, column_name, &none, 2, NULL);
        if (status != DB_OK) {
            ds_vec_pop(&db->journal, NULL);
            return status;
        }
    }
    return DB_OK;
}

/* DROP TABLE ... CASCADE, before the table goes: the foreign keys of other
 * tables that reference it, and the assertions that mention it. */
static db_status_t cascade_before(db_stmt_t *stmt)
{
    db_t *db;
    db_table_t **found, *t, *other;
    db_change_t entry, *record;
    const char *key, *assertion;
    const void *k;
    void *v;
    size_t cursor, i;
    db_status_t status;
    db = stmt->db;
    key = stmt->table_name;
    found = (db_table_t **)ds_rh_map_get(&db->catalog, &key);
    if (!found) return DB_OK;
    t = *found;
    if (t->sequence) return drop_sequence_defaults(stmt);
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &k, &v)) {
        other = *(db_table_t **)v;
        if (other == t) continue;
        for (i = 0; i < ds_vec_size(&other->foreign_keys); i++) {
            if ((*(db_foreign_key_t **)ds_vec_at(&other->foreign_keys, i))->parent != t) continue;
            memset(&entry, 0, sizeof(entry));
            if (ds_vec_push(&db->journal, &entry) != DS_OK) return db_alloc_error(db);
            record = (db_change_t *)ds_vec_back(&db->journal);
            status = db_drop_foreign_key(db, other, i--, record);
            if (status != DB_OK) {
                ds_vec_pop(&db->journal, NULL);
                return status;
            }
        }
    }
    for (;;) {
        status = db_assertion_user(db, t->name, &assertion);
        if (status != DB_OK || !assertion) return status;
        memset(&entry, 0, sizeof(entry));
        entry.kind = ST_DROP;
        if (ds_vec_push(&db->journal, &entry) != DS_OK) return db_alloc_error(db);
        record = (db_change_t *)ds_vec_back(&db->journal);
        status = db_edit_schema(db, record, assertion, NULL, NULL);
        if (status != DB_OK) {
            ds_vec_pop(&db->journal, NULL);
            return status;
        }
    }
}

/* One journaled change made by a drop function; popped again on failure. */
static db_change_t *push_change(db_t *db)
{
    db_change_t entry;
    memset(&entry, 0, sizeof(entry));
    entry.kind = ST_DROP_CONSTRAINT;
    if (ds_vec_push(&db->journal, &entry) != DS_OK) return NULL;
    return (db_change_t *)ds_vec_back(&db->journal);
}

static db_status_t column_dependents(db_stmt_t *stmt);
static db_status_t write_changes(db_stmt_t *stmt);

/* DROP COLUMN ... CASCADE: the generated columns that read the column go
 * first, each with its own constraints and indexes, as PostgreSQL's. */
static db_status_t drop_generated_readers(db_stmt_t *stmt)
{
    db_table_t **found;
    const db_generated_t *g;
    const db_column_t *c;
    char *dropped, *name;
    size_t i;
    db_status_t status;
    dropped = stmt->old_column;
    status = DB_OK;
    for (;;) {
        found = (db_table_t **)ds_rh_map_get(&stmt->db->catalog, &stmt->table_name);
        if (!found || (*found)->view_text) break;
        name = NULL;
        for (i = 0; !name && i < ds_vec_size(&(*found)->generated); i++) {
            g = (const db_generated_t *)ds_vec_at(&(*found)->generated, i);
            c = (const db_column_t *)ds_vec_at(&(*found)->columns, g->column);
            if (db_hidden_column(c) || !strcmp(c->name, dropped) || !db_text_mentions(stmt, g->text, dropped)) continue;
            name = db_arena_copy(stmt, c->name, strlen(c->name));
            if (!name) status = db_alloc_error(stmt->db);
        }
        if (!name) break;
        stmt->old_column = name;
        status = column_dependents(stmt);
        if (status == DB_OK) status = write_changes(stmt);
        stmt->old_column = dropped;
        if (status != DB_OK) break;
    }
    return status;
}

/* DROP CONSTRAINT ... CASCADE, before the key goes: the foreign keys
 * that need it, of any table. */
static db_status_t key_dependents(db_stmt_t *stmt)
{
    db_t *db;
    db_table_t **found, *t, *child;
    db_unique_t *u;
    db_change_t *record;
    const char *key;
    char pk[72];
    size_t i, at;
    db_status_t status;
    db = stmt->db;
    key = stmt->table_name;
    found = (db_table_t **)ds_rh_map_get(&db->catalog, &key);
    if (!found || !stmt->constraint_name) return DB_OK;
    t = *found;
    u = NULL;
    for (i = 0; i < ds_vec_size(&t->uniques); i++) {
        u = *(db_unique_t **)ds_vec_at(&t->uniques, i);
        if (!u->index && !strcmp(u->name, stmt->constraint_name)) break;
    }
    if (i == ds_vec_size(&t->uniques)) {
        u = NULL;
        if (t->primary == DB_NONE) return DB_OK;
        db_primary_name(t, pk);
        if (strcmp(pk, stmt->constraint_name)) return DB_OK;
    }
    while (db_key_dependent(db, t, u, &child, &at)) {
        record = push_change(db);
        if (!record) return db_alloc_error(db);
        status = db_drop_foreign_key(db, child, at, record);
        if (status != DB_OK) { ds_vec_pop(&db->journal, NULL); return status; }
    }
    return DB_OK;
}

/* PostgreSQL's 2BP01 for DROP COLUMN without CASCADE: something outside
 * the table's own constraints and indexes needs the column. */
static db_status_t column_needed(db_t *db, const char *table, const char *column)
{
    char message[200];
    sprintf(message, "cannot drop column %.63s of table %.63s because other objects depend on it", column,
            db_bare_name(table));
    return db_fail_state(db, "2BP01", DB_CONSTRAINT, 0, message);
}

/* DROP COLUMN, before the column goes, as PostgreSQL's: the table's own
 * CHECK constraints that read it, its identity, its keys (the primary
 * key, UNIQUE and EXCLUDE constraints) and indexes that hold it and its
 * foreign keys on it go with it; other tables' foreign keys that
 * reference it need CASCADE, which drops them too (2BP01 without). */
static db_status_t column_dependents(db_stmt_t *stmt)
{
    db_t *db;
    db_table_t **found, *t, *other, *saved;
    db_change_t *record;
    const char *key;
    char *saved_name, pk[72];
    const void *k;
    void *v;
    size_t cursor, i, j, column;
    int uses, referenced;
    db_status_t status;
    db = stmt->db;
    key = stmt->table_name;
    found = (db_table_t **)ds_rh_map_get(&db->catalog, &key);
    if (!found || (*found)->view_text) return DB_OK;
    t = *found;
    for (column = 0; column < ds_vec_size(&t->columns); column++)
        if (!strcmp(((db_column_t *)ds_vec_at(&t->columns, column))->name, stmt->old_column)) break;
    if (column == ds_vec_size(&t->columns)) return DB_OK;
    /* Foreign keys that reference the column, then this table's own. */
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &k, &v)) {
        other = *(db_table_t **)v;
        for (i = 0; i < ds_vec_size(&other->foreign_keys); i++) {
            db_foreign_key_t *fk;
            fk = *(db_foreign_key_t **)ds_vec_at(&other->foreign_keys, i);
            for (uses = referenced = 0, j = 0; j < fk->count; j++) {
                if (fk->parent == t && fk->parent_columns[j] == column) referenced = 1;
                if (other == t && fk->columns[j] == column) uses = 1;
            }
            if (!uses && !referenced) continue;
            if (other != t && stmt->drop_behavior != DROP_CASCADE) return column_needed(db, t->name, stmt->old_column);
            record = push_change(db);
            if (!record) return db_alloc_error(db);
            status = db_drop_foreign_key(db, other, i--, record);
            if (status != DB_OK) { ds_vec_pop(&db->journal, NULL); return status; }
        }
    }
    saved = stmt->table;
    saved_name = stmt->constraint_name;
    stmt->table = t;
    status = DB_OK;
    for (i = 0; status == DB_OK && i < ds_vec_size(&t->checks); i++) {
        db_check_t *check;
        check = (db_check_t *)ds_vec_at(&t->checks, i);
        db->allocation_error = DB_OK;
        if (!db_text_mentions(stmt, check->text, stmt->old_column)) continue;
        if (db->allocation_error != DB_OK) { status = db_alloc_error(db); break; }
        record = push_change(db);
        if (!record) { status = db_alloc_error(db); break; }
        stmt->constraint_name = check->name;
        status = db_drop_constraint(stmt, record);
        if (status != DB_OK) ds_vec_pop(&db->journal, NULL);
        else i--;
    }
    if (status == DB_OK && t->identity && t->identity_column == column) {
        /* An identity column: its generator goes first (DROP IDENTITY). */
        char *target;
        int add;
        record = push_change(db);
        if (!record) status = db_alloc_error(db);
        else {
            target = stmt->identity_target;
            add = stmt->identity_add;
            stmt->identity_target = stmt->old_column;
            stmt->identity_add = -1;
            status = db_drop_constraint(stmt, record);
            stmt->identity_target = target;
            stmt->identity_add = add;
            if (status != DB_OK) ds_vec_pop(&db->journal, NULL);
        }
    }
    if (status == DB_OK && t->primary == column) {
        /* The INTEGER primary key's column: the key goes first. */
        record = push_change(db);
        if (!record) status = db_alloc_error(db);
        else {
            db_primary_name(t, pk);
            stmt->constraint_name = pk;
            status = db_drop_constraint(stmt, record);
            if (status != DB_OK) ds_vec_pop(&db->journal, NULL);
        }
    }
    for (i = 0; status == DB_OK && i < ds_vec_size(&t->uniques); i++) {
        db_unique_t *u;
        u = *(db_unique_t **)ds_vec_at(&t->uniques, i);
        for (uses = 0, j = 0; j < u->count; j++) if (u->columns[j] == column) uses = 1;
        for (j = 0; j < u->include_count; j++) if (u->include[j] == column) uses = 1;
        if (!uses) continue;
        record = push_change(db);
        if (!record) { status = db_alloc_error(db); break; }
        stmt->constraint_name = u->name;
        status = u->index ? db_drop_index(stmt, record) : db_drop_constraint(stmt, record);
        if (status != DB_OK) ds_vec_pop(&db->journal, NULL);
        else i--;
    }
    for (i = 0; status == DB_OK && i < ds_vec_size(&t->indexes); i++) {
        db_index_t *ix;
        ix = *(db_index_t **)ds_vec_at(&t->indexes, i);
        for (uses = 0, j = 0; j < ix->count; j++) if (ix->columns[j] == column) uses = 1;
        if (!uses) continue;
        record = push_change(db);
        if (!record) { status = db_alloc_error(db); break; }
        stmt->constraint_name = ix->name;
        status = db_drop_index(stmt, record);
        if (status != DB_OK) ds_vec_pop(&db->journal, NULL);
        else i--;
    }
    stmt->table = saved;
    stmt->constraint_name = saved_name;
    return status;
}

/* Whether a catalog entry needs something the journal entries from mark
 * dropped: a view that no longer compiles, a trigger whose subject went or
 * whose statements no longer compile. Both must mention a dropped name. */
static int dependent(db_t *db, db_table_t *t, size_t mark, const char **dropped)
{
    db_change_t *e;
    db_table_t **subject;
    db_stmt_t *s;
    const char *key;
    char sql[160];
    size_t i;
    int mentioned;
    db_status_t status;
    *dropped = NULL;
    if (!t->view_text || db_is_function(t) || db_is_domain(t) || db_is_assertion(t) || db_is_schema(t) ||
        db_is_module(t) || t->sequence) return 0;
    status = db_statement_new(db, &s);
    if (status != DB_OK) return -1;
    mentioned = 0;
    db->allocation_error = DB_OK;
    for (i = mark; !mentioned && i < ds_vec_size(&db->journal); i++) {
        e = (db_change_t *)ds_vec_at(&db->journal, i);
        if ((e->kind == ST_DROP || e->kind == ST_DROP_COLUMN) && e->table &&
            db_text_mentions(s, t->view_text, e->table->name)) {
            mentioned = 1;
            *dropped = e->table->name;
        }
    }
    if (db->allocation_error != DB_OK) {
        db_finalize(s);
        return -1;
    }
    if (db_is_trigger(t)) {
        key = ((db_column_t *)ds_vec_at(&t->columns, 0))->name;
        subject = (db_table_t **)ds_rh_map_get(&db->catalog, &key);
        if (!subject) {
            /* Its subject was dropped: triggers go with their tables and views. */
            db_finalize(s);
            *dropped = key;
            return 1;
        }
        db_finalize(s);
        if (!mentioned) return 0;
        {
            db_scope_t scope;
            db_scope_enter(db, &scope, t->name);
            status = db_trigger_validate(db, t->view_text, *subject);
            db_scope_leave(db, &scope);
        }
        /* Running out of memory says nothing of the dependency. */
        return status == DB_NOMEM || status == DB_LIMIT ? -1 : status != DB_OK;
    }
    db_finalize(s);
    if (!mentioned) return 0;
    quote_identifier(sql, "SELECT * FROM ", t->name);
    status = db_prepare(db, sql, &s);
    if (status == DB_OK) db_finalize(s);
    return status == DB_NOMEM || status == DB_LIMIT ? -1 : status != DB_OK;
}

/* DROP TABLE or VIEW ... RESTRICT or CASCADE, journaled from mark: the
 * views and triggers that need what was dropped are refused (RESTRICT)
 * or dropped too, until none is left. */
static db_status_t drop_dependents(db_stmt_t *stmt, size_t mark)
{
    db_t *db;
    db_table_t *t = NULL;
    db_change_t entry, *record;
    const char *dropped;
    const void *k;
    void *v;
    size_t cursor;
    char message[192];
    int found;
    db_status_t status;
    db = stmt->db;
    do {
        found = 0;
        cursor = 0;
        while (!found && ds_rh_map_next(&db->catalog, &cursor, &k, &v)) {
            t = *(db_table_t **)v;
            found = dependent(db, t, mark, &dropped);
            if (found < 0) return db_alloc_error(db);
        }
        if (!found) return DB_OK;
        if (stmt->drop_behavior != DROP_CASCADE && stmt->kind == ST_DROP_COLUMN)
            return column_needed(db, stmt->table_name, stmt->old_column);
        if (stmt->drop_behavior != DROP_CASCADE) {
            sprintf(message, "%s %.63s depends on %.63s; use DROP ... CASCADE",
                    db_is_trigger(t) ? "trigger" : "view", t->name, dropped);
            return db_fail(db, DB_CONSTRAINT, 0, message);
        }
        memset(&entry, 0, sizeof(entry));
        entry.kind = ST_DROP;
        if (ds_vec_push(&db->journal, &entry) != DS_OK) return db_alloc_error(db);
        record = (db_change_t *)ds_vec_back(&db->journal);
        status = db_edit_schema(db, record, t->name, NULL, NULL);
        if (status != DB_OK) {
            ds_vec_pop(&db->journal, NULL);
            return status;
        }
    } while (found);
    return DB_OK;
}

static db_status_t carry_triggers(db_stmt_t *stmt, const char *subject)
{
    db_t *db;
    db_change_t entry, *record;
    char **names;
    size_t cursor, count, i;
    const void *key;
    void *value;
    db_table_t *t;
    db_status_t status;
    db = stmt->db;
    count = 0;
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        t = *(db_table_t **)value;
        if (db_is_trigger(t) && !strcmp(((db_column_t *)ds_vec_at(&t->columns, 0))->name, subject)) count++;
    }
    if (!count) return DB_OK;
    names = (char **)db_alloc(db, count * sizeof(*names));
    if (!names) return db_alloc_error(db);
    count = 0;
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        t = *(db_table_t **)value;
        if (db_is_trigger(t) && !strcmp(((db_column_t *)ds_vec_at(&t->columns, 0))->name, subject))
            names[count++] = t->name;
    }
    status = DB_OK;
    for (i = 0; i < count && status == DB_OK; i++) {
        memset(&entry, 0, sizeof(entry));
        entry.kind = stmt->kind == ST_DROP ? ST_DROP : ST_RENAME_COLUMN;
        if (ds_vec_push(&db->journal, &entry) != DS_OK) { status = db_alloc_error(db); break; }
        record = (db_change_t *)ds_vec_back(&db->journal);
        status = db_edit_schema(db, record, names[i], stmt->kind == ST_DROP ? NULL : subject,
                                stmt->kind == ST_DROP ? NULL : stmt->new_name);
        if (status != DB_OK) ds_vec_pop(&db->journal, NULL);
    }
    db_free(db, names);
    return status;
}

/* Run a statement in a transaction of its own when none is open, so the
 * changes triggers make commit or roll back with it. */
static int begin_implicit(db_t *db)
{
    if (db->transaction) return 0;
    db->transaction = 1;
    db->txn_stamp = ++db->transaction_serial;
    db_constraint_modes_end(db);
    db->pinned = db->doomed = 0;
    return 1;
}

static db_status_t end_implicit(db_t *db, int implicit, size_t mark, db_status_t status)
{
    if (implicit) {
        if (status == DB_OK && db->settings[DB_SETTING_INCREMENTAL_MAINTENANCE]) status = db_ivm_flush(db);
        if (status == DB_OK) status = db_check_deferred(db, NULL);
        if (status == DB_OK) status = db_check_assertions(db, 0, 1, NULL);
        if (status == DB_OK) status = db_finish_transaction(db);
        if (status != DB_OK) {
            db_undo_to(db, 0);
            ds_vec_clear(&db->savepoints);
            db->transaction = 0;
            db->read_only = 0;
            db_settings_end(db, 0);
        }
    } else if (status != DB_OK) db_undo_to(db, mark);
    return status;
}

/* A data change with triggers runs in a transaction of its own when none
 * is open, so the triggers' changes commit or roll back with it. */
/* A change of rows of the view: compute every OLD and NEW row first, as
 * the statement's sources must be read before anything is written, then
 * fire the view's INSTEAD OF triggers for each. UPDATE and DELETE read the
 * view as the statement's derived table; INSERT builds view rows from its
 * VALUES or query. */
typedef struct instead_row {
    db_value_t *old_row, *new_row;
} instead_row_t;

static db_status_t instead_collect(db_stmt_t *stmt, ds_vec_t *pending)
{
    db_t *db;
    db_table_t *t;
    db_value_t values[DB_MAX_COLUMNS];
    db_column_t *column;
    db_target_t *target;
    db_program_t *program;
    const db_batch_t *batch;
    instead_row_t item;
    size_t i, j, width, count, source_row, slot;
    db_status_t status;
    db_copy_t *copy;
    db = stmt->db;
    t = stmt->table;
    copy = NULL;
    width = ds_vec_size(&t->columns);
    count = stmt->kind != ST_INSERT ? ds_vec_size(&t->rows) :
            stmt->default_values ? 1 : ds_vec_size(&stmt->write_exprs) / stmt->insert_width;
    batch = NULL;
    source_row = 0;
    status = DB_OK;
    if (stmt->insert_source) {
        status = source_start(stmt, &copy);
        for (j = 0; status == DB_OK && j < stmt->insert_width; j++) {
            target = ds_vec_size(&stmt->targets) ? (db_target_t *)ds_vec_at(&stmt->targets, j) : NULL;
            column = (db_column_t *)ds_vec_at(&t->columns, target ? target->column : j);
            if (stmt->insert_source->vectors[j].type != DB_NULL &&
                !db_can_store_type(stmt->insert_source->vectors[j].type, column->type))
                status = db_fail(db, DB_TYPE, 0, "SELECT type differs from INSERT target");
        }
    }
    for (i = 0; status == DB_OK; i++) {
        if (DB_INTERRUPTED(db)) { status = DB_CANCELLED; break; }
        if (stmt->insert_source) {
            if (!batch || source_row == batch->row_count) {
                status = source_next(stmt, copy, &batch);
                if (status == DB_DONE) { status = DB_OK; break; }
                if (status != DB_ROW) break;
                status = DB_OK;
                source_row = 0;
            }
        } else if (i == count) break;
        item.old_row = item.new_row = NULL;
        if (stmt->kind != ST_INSERT) {
            item.old_row = db_row_get(db, t, db_slot(t, i));
            if (!item.old_row) continue;
            if (stmt->predicate) {
                status = db_test(stmt, stmt->predicate, item.old_row);
                if (status == DB_DONE) { status = DB_OK; continue; }
                if (status != DB_ROW) break;
                status = DB_OK;
            }
        }
        if (stmt->kind != ST_DELETE) {
            memset(values, 0, sizeof(values));
            if (item.old_row) memcpy(values, item.old_row, width * sizeof(values[0]));
            for (j = 0; status == DB_OK && j < (stmt->kind == ST_UPDATE ? ds_vec_size(&stmt->targets) :
                                                 stmt->insert_width); j++) {
                target = ds_vec_size(&stmt->targets) ? (db_target_t *)ds_vec_at(&stmt->targets, j) : NULL;
                slot = target ? target->column : j;
                if (batch) status = db_vector_cell(db, &batch->columns[j], source_row, &values[slot]);
                else {
                    program = *(db_program_t **)ds_vec_at(&stmt->programs,
                                                         stmt->kind == ST_UPDATE ? j : i * stmt->insert_width + j);
                    status = db_eval(stmt, program, item.old_row, &values[slot]);
                }
            }
            if (batch) source_row++;
            if (status != DB_OK) break;
            item.new_row = (db_value_t *)db_calloc(db, width, sizeof(*item.new_row));
            if (!item.new_row) { status = db_alloc_error(db); break; }
            for (j = 0; status == DB_OK && j < width; j++)
                status = db_copy_cell(db, (db_column_t *)ds_vec_at(&t->columns, j), &values[j], &item.new_row[j]);
            if (status != DB_OK) { db_row_destroy(db, item.new_row, width); break; }
        }
        if (ds_vec_push(pending, &item) != DS_OK) {
            if (item.new_row) db_row_destroy(db, item.new_row, width);
            status = db_alloc_error(db);
        }
    }
    if (stmt->insert_source) db_reset(stmt->insert_source);
    if (copy) db_copy_close(db, copy);
    return status;
}

static db_status_t instead_rows(db_stmt_t *stmt)
{
    db_t *db;
    ds_vec_t pending;
    instead_row_t *item;
    size_t i, width;
    db_status_t status;
    db = stmt->db;
    width = ds_vec_size(&stmt->table->columns);
    ds_vec_init(&pending, sizeof(instead_row_t), &db->context);
    status = instead_collect(stmt, &pending);
    for (i = 0; status == DB_OK && i < ds_vec_size(&pending); i++) {
        if (DB_INTERRUPTED(db)) { status = DB_CANCELLED; break; }
        item = (instead_row_t *)ds_vec_at(&pending, i);
        status = db_trigger_instead(stmt, stmt->instead, item->old_row, item->new_row);
        if (status == DB_OK && stmt->returning)
            status = db_return_row(stmt, item->new_row ? item->new_row : item->old_row);
    }
    if (status == DB_OK) stmt->changes = ds_vec_size(&pending);
    for (i = 0; i < ds_vec_size(&pending); i++) {
        item = (instead_row_t *)ds_vec_at(&pending, i);
        if (item->new_row) db_row_destroy(db, item->new_row, width);
    }
    ds_vec_destroy(&pending);
    return status;
}

static db_status_t execute_instead(db_stmt_t *stmt)
{
    db_t *db;
    db_status_t status;
    size_t mark;
    int implicit;
    db = stmt->db;
    if (db->trigger_depth >= DB_MAX_TRIGGER_DEPTH) return db_fail(db, DB_LIMIT, 0, "triggers nested too deeply");
    status = db_trigger_begin(stmt);
    if (status != DB_OK) return status;
    implicit = begin_implicit(db);
    mark = ds_vec_size(&db->journal);
    db->trigger_depth++;
    stmt->changes = 0;
    status = instead_rows(stmt);
    db->trigger_depth--;
    status = end_implicit(db, implicit, mark, status);
    db_trigger_finish(stmt, status);
    if (status != DB_OK) stmt->changes = 0;
    return status;
}

static db_status_t execute_changes(db_stmt_t *stmt);

/* Assertions are checked when the outermost data change ends, and that
 * no row of a ledger table changed or went (ledger.c): the change runs
 * in a transaction of its own when none is open. */
static db_status_t execute_write(db_stmt_t *stmt)
{
    db_t *db;
    db_status_t status;
    size_t mark;
    int implicit, ledger;
    db = stmt->db;
    if (db->trigger_depth || (stmt->kind != ST_INSERT && stmt->kind != ST_UPDATE && stmt->kind != ST_DELETE &&
        stmt->kind != ST_MERGE && stmt->kind != ST_TRUNCATE))
        return execute_changes(stmt);
    /* What could reach a ledger table's rows: the statement's own table,
     * a MERGE, a trigger or a foreign key's action. */
    ledger = db_ledger_present(db) && (stmt->kind == ST_MERGE || db->has_triggers || db->foreign_keys ||
                                       !stmt->table || db_is_ledger(db, stmt->table));
    /* Incremental views are kept inside the statement's transaction, and
     * the changes of the functions it calls go with it. */
    if (!db->has_assertions && !ledger && !db_ivm_present(db) && !db_calls_writer(stmt) &&
        !(stmt->insert_source && db_calls_writer(stmt->insert_source)))
        return execute_changes(stmt);
    implicit = begin_implicit(db);
    mark = ds_vec_size(&db->journal);
    status = execute_changes(stmt);
    if (status == DB_OK && ledger) status = db_ledger_check(db, mark);
    if (status == DB_OK && db->has_assertions) status = db_check_assertions(db, mark, 0, NULL);
    return end_implicit(db, implicit, mark, status);
}

/* Where a change's own journal entries begin, from mark: at its first,
 * as the statements its BEFORE triggers and functions ran journal theirs
 * before; the end when it changed no row, mark for a change of the
 * schema. */
static size_t own_entries(const db_stmt_t *stmt, size_t mark)
{
    const db_t *db;
    size_t i, end;
    db = stmt->db;
    end = ds_vec_size((ds_vec_t *)&db->journal);
    if (!stmt->table || (stmt->kind != ST_INSERT && stmt->kind != ST_UPDATE && stmt->kind != ST_DELETE &&
                         stmt->kind != ST_MERGE))
        return mark;
    for (i = mark; i < end; i++)
        if (((const db_change_t *)ds_vec_at((ds_vec_t *)&db->journal, i))->made_by == stmt) return i;
    return end;
}

/* The statement's changes, then the incremental views that read what
 * they changed (incremental.c), before any AFTER trigger. */
static db_status_t write_kept(db_stmt_t *stmt)
{
    db_t *db;
    db_status_t status;
    size_t mark;
    db = stmt->db;
    if (!db_ivm_present(db) || !db->transaction) return write_changes(stmt);
    mark = ds_vec_size(&db->journal);
    status = write_changes(stmt);
    if (status == DB_OK) status = db_ivm_keep(db, own_entries(stmt, mark));
    return status;
}

static db_status_t execute_changes(db_stmt_t *stmt)
{
    db_t *db;
    db_status_t status;
    size_t mark, own;
    int implicit;
    db = stmt->db;
    if (stmt->view_table && (stmt->instead || db->has_triggers)) {
        /* Triggers created or dropped since prepare may change who does it. */
        int instead;
        instead = db_view_instead(db, stmt->view_name, stmt->kind == ST_INSERT ? DB_EVENT_INSERT :
                                  stmt->kind == ST_UPDATE ? DB_EVENT_UPDATE : DB_EVENT_DELETE, &status);
        if (status != DB_OK) return status;
        if (instead != (stmt->instead != 0))
            return db_fail(db, DB_STATE, 0, "the view's INSTEAD OF triggers changed; prepare again");
        if (instead) return execute_instead(stmt);
    }
    if (stmt->kind == ST_DROP_CONSTRAINT && stmt->drop_behavior == DROP_CASCADE) {
        implicit = begin_implicit(db);
        mark = ds_vec_size(&db->journal);
        status = key_dependents(stmt);
        if (status == DB_OK) status = write_changes(stmt);
        return end_implicit(db, implicit, mark, status);
    }
    if (stmt->kind == ST_DROP_COLUMN) {
        /* Views and triggers that need the column are refused or dropped. */
        implicit = begin_implicit(db);
        mark = ds_vec_size(&db->journal);
        status = stmt->drop_behavior == DROP_CASCADE ? drop_generated_readers(stmt) : DB_OK;
        if (status == DB_OK) status = column_dependents(stmt);
        if (status == DB_OK) status = write_changes(stmt);
        if (status == DB_OK) status = drop_dependents(stmt, mark);
        return end_implicit(db, implicit, mark, status);
    }
    if ((db->has_triggers && ((stmt->kind == ST_DROP && !stmt->drop_sequence) || stmt->kind == ST_RENAME_TABLE)) ||
        (stmt->kind == ST_DROP && stmt->drop_behavior)) {
        char subject[64];
        if (strlen(stmt->table_name) >= sizeof(subject)) return write_changes(stmt);
        strcpy(subject, stmt->table_name);
        implicit = begin_implicit(db);
        mark = ds_vec_size(&db->journal);
        status = stmt->drop_behavior == DROP_CASCADE ? cascade_before(stmt) : DB_OK;
        if (status == DB_OK) status = write_changes(stmt);
        if (status == DB_OK && db->has_triggers &&
            (stmt->kind == ST_RENAME_TABLE || !ds_rh_map_contains(&db->catalog, &stmt->table_name)))
            status = carry_triggers(stmt, subject);
        if (status == DB_OK && stmt->drop_behavior) status = drop_dependents(stmt, mark);
        return end_implicit(db, implicit, mark, status);
    }
    if (!db_triggers_possible(stmt)) return write_kept(stmt);
    status = db_trigger_begin(stmt);
    if (status != DB_OK) return status;
    if (!db_trigger_relevant(stmt)) {
        /* None fires: the statement runs without them, kept meanwhile. */
        struct db_trigger_set *set;
        set = stmt->triggers;
        stmt->triggers = NULL;
        status = write_kept(stmt);
        stmt->triggers = set;
        db_trigger_finish(stmt, status);
        return status;
    }
    if (db->trigger_depth >= DB_MAX_TRIGGER_DEPTH) {
        db_trigger_finish(stmt, DB_LIMIT);
        return db_fail(db, DB_LIMIT, 0, "triggers nested too deeply");
    }
    implicit = begin_implicit(db);
    mark = ds_vec_size(&db->journal);
    db->trigger_depth++;
    status = db_trigger_statement(stmt, 1);
    own = ds_vec_size(&db->journal);
    if (status == DB_OK) status = write_changes(stmt);
    /* Its own entries: those of its triggers' statements came first. */
    if (status == DB_OK) own = own_entries(stmt, own);
    if (status == DB_OK && db_ivm_present(db)) status = db_ivm_keep(db, own);
    if (status == DB_OK) status = db_trigger_after(stmt, own);
    db->trigger_depth--;
    status = end_implicit(db, implicit, mark, status);
    db_trigger_finish(stmt, status);
    if (status != DB_OK) stmt->changes = 0;
    return status;
}

static db_status_t batch_create(db_stmt_t *stmt)
{
    size_t i;
    size_t count;
    size_t capacity;
    db_vector_t *vector;
    db_projection_t *projection;
    db_type_t type;
    count = stmt->explain_only ? 1 : ds_vec_size(&stmt->projections);
    capacity = stmt->point_columns ? 1 : stmt->batch_capacity;
    if (stmt->vectors && (stmt->vector_count != count || stmt->vector_capacity != capacity)) release_vectors(stmt);
    stmt->batch.column_count = count;
    if (stmt->vectors == NULL) {
        stmt->vectors = (db_vector_t *)db_calloc(stmt->db, count, sizeof(*stmt->vectors));
        if (stmt->vectors == NULL) return db_alloc_error(stmt->db);
        stmt->vector_count = count;
        stmt->vector_capacity = capacity;
    }
    stmt->batch.columns = stmt->vectors;
    for (i = 0; i < count; i++) {
        vector = &stmt->vectors[i];
        projection = (db_projection_t *)ds_vec_at(&stmt->projections, i);
        type = stmt->explain_only ? DB_TEXT : (db_type_t)(stmt->values_query ? projection->values_type : projection->program->type);
        if (vector->type != type ||
            (vector->reals != NULL) != (type == DB_DOUBLE && (stmt->raw_doubles & DB_RAW_REALS)) ||
            slots_differ(stmt, vector)) {
            db_free(stmt->db, (void *)vector->integers);
            db_free(stmt->db, (void *)vector->texts);
            db_free(stmt->db, (void *)vector->reals);
            vector->integers = NULL; vector->texts = NULL; vector->reals = NULL;
        }
        vector->type = type;
        if (vector->valid == NULL)
            vector->valid = (unsigned char *)db_calloc(stmt->db, capacity, 1);
        if (vector->valid == NULL) return db_alloc_error(stmt->db);
        if (type == DB_DOUBLE && (stmt->raw_doubles & DB_RAW_REALS)) {
            if (vector->reals == NULL)
                vector->reals = (double *)db_calloc(stmt->db, capacity, sizeof(double));
            if (vector->reals == NULL) return db_alloc_error(stmt->db);
        } else if (db_is_wide(vector->type) || db_is_temporal(vector->type) || vector->type == DB_DOUBLE ||
            db_is_any_interval(vector->type)) {
            if (!vector->texts) vector->texts = slot_views(stmt, vector->type, capacity);
            if (!vector->texts) return db_alloc_error(stmt->db);
            /* A BIGINT is also a long where a long holds 64 bits. */
            if (vector->type == DB_BIGINT && sizeof(long) >= 8 && !vector->integers)
                vector->integers = (long *)db_calloc(stmt->db, capacity, sizeof(long));
            if (vector->type == DB_BIGINT && sizeof(long) >= 8 && !vector->integers) return db_alloc_error(stmt->db);
        } else if (db_is_string(vector->type)) {
            if (vector->texts == NULL)
                vector->texts = (db_text_t *)db_calloc(stmt->db, capacity, sizeof(db_text_t));
            if (vector->texts == NULL) return db_alloc_error(stmt->db);
        } else if (vector->type != DB_NULL) {
            if (vector->integers == NULL)
                vector->integers = (long *)db_calloc(stmt->db, capacity, sizeof(long));
            if (vector->integers == NULL) return db_alloc_error(stmt->db);
        }
    }
    return DB_OK;
}

/* A dynamic result set's rows, a batch at a time, from the rows the
 * procedure left: they stay the statement's until it resets. */
static db_status_t result_batch(db_stmt_t *stmt, const db_batch_t **out)
{
    const db_result_set_t *rs;
    db_vector_t *vector;
    size_t i, j, n, capacity;
    rs = current_result(stmt);
    capacity = stmt->db->config.batch_rows ? stmt->db->config.batch_rows : 1;
    if (stmt->vectors && (stmt->vector_count != rs->width || stmt->vector_capacity != capacity))
        release_vectors(stmt);
    if (!stmt->vectors && rs->width) {
        stmt->vectors = (db_vector_t *)db_calloc(stmt->db, rs->width, sizeof(*stmt->vectors));
        if (!stmt->vectors) return db_alloc_error(stmt->db);
        stmt->vector_count = rs->width;
        stmt->vector_capacity = capacity;
    }
    for (i = 0; i < rs->width; i++) {
        vector = &stmt->vectors[i];
        if (vector->type != rs->types[i] || slots_differ(stmt, vector)) {
            db_free(stmt->db, (void *)vector->integers);
            db_free(stmt->db, (void *)vector->texts);
            vector->integers = NULL;
            vector->texts = NULL;
        }
        vector->type = rs->types[i];
        if (!vector->valid) vector->valid = (unsigned char *)db_calloc(stmt->db, capacity, 1);
        if (!vector->valid) return db_alloc_error(stmt->db);
        if (db_is_wide(vector->type) || db_is_temporal(vector->type) || vector->type == DB_DOUBLE ||
            db_is_any_interval(vector->type)) {
            if (!vector->texts) vector->texts = slot_views(stmt, vector->type, capacity);
            if (!vector->texts) return db_alloc_error(stmt->db);
            if (vector->type == DB_BIGINT && sizeof(long) >= 8 && !vector->integers)
                vector->integers = (long *)db_calloc(stmt->db, capacity, sizeof(long));
            if (vector->type == DB_BIGINT && sizeof(long) >= 8 && !vector->integers) return db_alloc_error(stmt->db);
        } else if (db_is_string(vector->type)) {
            if (!vector->texts) vector->texts = (db_text_t *)db_calloc(stmt->db, capacity, sizeof(db_text_t));
            if (!vector->texts) return db_alloc_error(stmt->db);
        } else if (vector->type != DB_NULL) {
            if (!vector->integers) vector->integers = (long *)db_calloc(stmt->db, capacity, sizeof(long));
            if (!vector->integers) return db_alloc_error(stmt->db);
        }
    }
    for (n = 0; n < capacity && stmt->result_row < rs->count; n++, stmt->result_row++)
        for (j = 0; j < rs->width; j++)
            db_store_vector_value(stmt->db, &stmt->vectors[j], n, &rs->rows[stmt->result_row][j]);
    stmt->batch.columns = stmt->vectors;
    stmt->batch.column_count = rs->width;
    stmt->batch.row_count = n;
    if (!n) {
        stmt->state = ST_DONE;
        return DB_DONE;
    }
    *out = &stmt->batch;
    return DB_ROW;
}

db_status_t db_next_result(db_stmt_t *stmt)
{
    if (stmt == NULL) return DB_ERROR;
    db_clear_error(stmt->db);
    if (stmt->kind != ST_CALL || (stmt->state != ST_RUNNING && stmt->state != ST_DONE) ||
        stmt->result_index >= stmt->result_count) {
        if (stmt->kind == ST_CALL && stmt->state == ST_RUNNING) {
            release_guard(stmt);
            stmt->state = ST_DONE;
        }
        return DB_DONE;
    }
    if (!stmt->result_index) release_guard(stmt);
    stmt->result_index++;
    stmt->result_row = 0;
    stmt->state = ST_RUNNING;
    return DB_OK;
}

static db_status_t bound_count(db_stmt_t *stmt, size_t index, size_t *out)
{
    db_parameter_t *p;
    if (!index) return DB_OK;
    p = (db_parameter_t *)ds_vec_at(&stmt->parameters, index-1);
    if (!p->bound) return db_fail(stmt->db, DB_STATE, 0, "row count parameter is not bound");
    if (p->value.type != DB_INTEGER)
        return db_fail(stmt->db, DB_TYPE, 0, "row count requires INTEGER");
    if (p->value.u.basic.integer < 0 || (unsigned long)p->value.u.basic.integer > DB_NONE)
        return db_fail(stmt->db, DB_RANGE, 0, "row count outside supported range");
    *out = (size_t)p->value.u.basic.integer;
    return DB_OK;
}

static db_value_t bound_value(db_stmt_t *s, const db_expr_t *expr)
{
    if (expr->op == OP_PARAM)
        return ((db_parameter_t *)ds_vec_at(&s->parameters, expr->index))->value;
    if (expr->op == OP_OUTER)
        return ((db_outer_ref_t *)ds_vec_at(&s->outer_refs, expr->index))->value;
    if (expr->op == OP_VARIABLE) return *db_variable(s->db, expr->index);
    return expr->value;
}

static int compare_intervals(const void *lhs, const void *rhs)
{
    unsigned long a, b;
    a = ((const unsigned long *)lhs)[0];
    b = ((const unsigned long *)rhs)[0];
    return (a > b) - (a < b);
}

/* A paged secondary range or IN list's intervals of posting codes
 * (plan.c's secondary_choose), each execution: a bound without a code in
 * the column (NULL, or another type) leaves the scan to the WHERE. Open
 * ends and INTEGERs past 32 bits are clipped; an empty range reads
 * nothing. A strict bound moves past its code only where codes are the
 * values; elsewhere its code's rows are read and checked. A code that
 * may be one off (a DECIMAL beside a DOUBLE) widens by one. Overlapping
 * intervals merge. */
static db_status_t secondary_intervals(db_stmt_t *s)
{
    const db_expr_t *term, *item;
    unsigned long *pairs;
    size_t count, k, n, column;
    db_value_t v;
    db_status_t status;
    long lo, hi, code, first, last;
    int exact, found;
    term = s->page_secondary;
    column = s->page_secondary_column;
    count = term->op == OP_IN ? term->index : 1;
    pairs = (unsigned long *)db_alloc(s->db, (count ? count : 1) * 2 * sizeof(unsigned long));
    if (!pairs) return db_alloc_error(s->db);
    n = 0;
    if (term->op == OP_BETWEEN) {
        if (!db_disk_secondary_ordered(s->table, column)) goto scan;
        lo = -2147483647L - 1;
        hi = 2147483647L;
        if (term->left) {
            v = bound_value(s, term->left);
            found = db_disk_secondary_code(s->table, column, &v, &code, &exact);
            if (!found) goto scan;
            /* x > bound is x >= bound + 1. */
            if (found == 2) code--;
            else if (exact && (term->value.u.basic.integer & 1) && code < LONG_MAX) code++;
            else if (exact && (term->value.u.basic.integer & 1)) code = lo, hi = lo - 1;
            if (code > lo) lo = code;
        }
        if (term->right) {
            v = bound_value(s, term->right);
            found = db_disk_secondary_code(s->table, column, &v, &code, &exact);
            if (!found) goto scan;
            if (found == 2) code++;
            else if (exact && (term->value.u.basic.integer & 2) && code > LONG_MIN) code--;
            else if (exact && (term->value.u.basic.integer & 2)) code = lo - 1;
            if (code < hi) hi = code;
        }
        if (lo <= hi && lo <= 2147483647L && hi >= -2147483647L - 1) {
            pairs[0] = db_disk_secondary_key(lo);
            pairs[1] = db_disk_secondary_key(hi);
            n = 1;
        }
    } else {
        for (item = term->left, k = 0; item && k < count; item = item->next, k++) {
            v = bound_value(s, item);
            if (v.type == DB_NULL) continue;
            found = db_disk_secondary_code(s->table, column, &v, &code, &exact);
            if (!found) goto scan;
            first = found == 2 ? code - 1 : code;
            last = found == 2 ? code + 1 : code;
            if (first < -2147483647L - 1) first = -2147483647L - 1;
            if (last > 2147483647L) last = 2147483647L;
            if (first > last) continue;
            pairs[2 * n] = db_disk_secondary_key(first);
            pairs[2 * n + 1] = db_disk_secondary_key(last);
            n++;
        }
        qsort(pairs, n, 2 * sizeof(unsigned long), compare_intervals);
        for (k = 0, count = 0; k < n; k++)
            if (count && pairs[2 * k] <= pairs[2 * count - 1]) {
                if (pairs[2 * k + 1] > pairs[2 * count - 1]) pairs[2 * count - 1] = pairs[2 * k + 1];
            } else {
                pairs[2 * count] = pairs[2 * k];
                pairs[2 * count + 1] = pairs[2 * k + 1];
                count++;
            }
        n = count;
    }
    status = db_disk_seek_secondary_intervals(s, pairs, n);
    db_free(s->db, pairs);
    return status;
scan:
    db_free(s->db, pairs);
    return DB_OK;
}

static int compare_slots(const void *lhs,const void *rhs)
{
    size_t a=*(const size_t *)lhs, b=*(const size_t *)rhs;
    return (a>b)-(a<b);
}

/* Return the first slot >= bound, or > bound when after_equal is set.
 * Compare exact numeric values so fractional and out-of-range bounds work. */
static size_t row_id_boundary(db_table_t *table, const db_value_t *bound, int after_equal)
{
    size_t low, high, mid;
    int cmp;
    db_value_t id;
    low = 0;
    high = ds_vec_size(&table->rows);
    if (bound->type == DB_INTEGER && table->last_id == high) {
        long number;
        number = bound->u.basic.integer;
        if (number <= 0) return 0;
        if ((unsigned long)number > high) return high;
        return (size_t)number - (after_equal ? 0 : 1);
    }
    while (low < high) {
        mid = low + (high-low)/2;
        id = db_row_id_value(db_slot(table, mid)->id);
        cmp = db_compare_values(&id, bound);
        if (cmp < 0 || (!cmp && after_equal)) low = mid + 1;
        else high = mid;
    }
    return low;
}

/* A lower bound can land on a deleted slot or on the next larger ID. */
static size_t exact_row_slot(db_table_t *table, const db_value_t *bound)
{
    size_t pos;
    db_value_t id;
    if (bound->type == DB_NULL) return DB_NONE;
    if (bound->type == DB_INTEGER && table->last_id == ds_vec_size(&table->rows)) {
        long number;
        number = bound->u.basic.integer;
        if (number <= 0 || (unsigned long)number > table->last_id) return DB_NONE;
        pos = (size_t)number - 1;
        return db_slot(table, pos)->stored ? pos : DB_NONE;
    }
    pos = row_id_boundary(table, bound, 0);
    if (pos == ds_vec_size(&table->rows) || !db_slot(table, pos)->stored) return DB_NONE;
    id = db_row_id_value(db_slot(table, pos)->id);
    return db_compare_values(&id, bound) == 0 ? pos : DB_NONE;
}

size_t db_exact_row_slot(db_table_t *table, const db_value_t *bound)
{
    return exact_row_slot(table, bound);
}

/* A key value's slot. A DOUBLE equals the integer it rounds from: none
 * for a fraction, and from 2^53 on several neighbours, read by a scan the
 * WHERE decides (scan_fallback). */
static size_t resident_point_slot(db_stmt_t *s, const db_value_t *value)
{
    db_key_t key;
    size_t *slot;
    int found;
    if (s->lookup_row_id) return exact_row_slot(s->table, value);
    found = db_probe_key(value, &key);
    if (found < 0) s->scan_fallback = 1;
    if (found <= 0) return DB_NONE;
    slot = db_keymap_get(&s->table->index, &key);
    return slot ? *slot : DB_NONE;
}

/* Resident probes return row slots. Paged probes return candidate blocks
 * whose rows must still pass the original predicate. */
static size_t probe_slot(db_stmt_t *s, const db_value_t *v)
{
    db_key_t key;
    size_t *slot, pos;
    int found;
    if (v->type == DB_NULL) return DB_NONE;
    if (s->probe_row_id) {
        if (!s->table->disk) return exact_row_slot(s->table, v);
        pos = db_disk_boundary(s->db, s->table, v, 0, 0);
        return pos < db_disk_boundary(s->db, s->table, v, 1, 0) ? pos : DB_NONE;
    }
    found = db_probe_key(v, &key);
    if (found < 0) s->scan_fallback = 1;
    if (found <= 0) return DB_NONE;
    if (s->table->disk) {
        db_value_t exact;
        if (v->type != DB_DOUBLE) return db_disk_key_block(s->table, v);
        db_decode_bigint(&key, &exact);
        return db_disk_key_block(s->table, &exact);
    }
    slot = db_keymap_get(&s->table->index, &key);
    return slot ? *slot : DB_NONE;
}

static void unique_slots(db_stmt_t *s)
{
    size_t i, unique;
    if (s->probe_count < 2) return;
    qsort(s->probe_slots, s->probe_count, sizeof(size_t), compare_slots);
    unique = 1;
    for (i = 1; i < s->probe_count; i++)
        if (s->probe_slots[i] != s->probe_slots[unique-1])
            s->probe_slots[unique++] = s->probe_slots[i];
    s->probe_count = unique;
}

static int compare_probe_values(const void *a, const void *b)
{
    return db_compare_values((const db_value_t *)a, (const db_value_t *)b);
}

static int run_operand(db_stmt_t *s, const db_expr_t *expr, db_program_t *program, db_value_t *out);

/* A key list's values for one run: an IN list's, each bound or computed
 * (programs[i], NULL for bound), or the elements of the array that
 * = ANY reads, decoded once. */
typedef struct list_values {
    const db_expr_t *next;
    db_program_t **programs;
    size_t place;
    db_value_t *elements;
    size_t count, at;
    int array;
} list_values_t;

/* 0 when an array cannot be read this run (its evaluation fails, or the
 * value is no array): the probe leaves the WHERE to every row. */
static int list_open(db_stmt_t *s, list_values_t *l, const db_expr_t *first, db_program_t **programs, int array)
{
    db_value_t v;
    memset(l, 0, sizeof(*l));
    l->programs = programs;
    l->array = array;
    if (!array) {
        l->next = first;
        return 1;
    }
    if (!run_operand(s, first, programs ? programs[0] : NULL, &v)) return 0;
    /* A NULL array finds nothing, as = ANY of it is never true. */
    if (v.type == DB_NULL) return 1;
    if (!db_is_collection(v.type) || db_collection_unpack(s->db, &v, &l->elements, &l->count) != DB_OK) {
        db_clear_error(s->db);
        return 0;
    }
    return 1;
}

/* The next value into *out: 1, or 0 when the list is done (*failed when
 * a computed value's evaluation fails). An array's text elements point
 * into it, a computed value's text is good until the next one. */
static int list_next(db_stmt_t *s, list_values_t *l, db_value_t *out, int *failed)
{
    *failed = 0;
    if (l->array) {
        if (l->at >= l->count) return 0;
        *out = l->elements[l->at++];
        return 1;
    }
    if (!l->next) return 0;
    if (!run_operand(s, l->next, l->programs ? l->programs[l->place] : NULL, out)) {
        *failed = 1;
        return 0;
    }
    l->next = l->next->next;
    l->place++;
    return 1;
}

static void list_close(db_stmt_t *s, list_values_t *l)
{
    db_free(s->db, l->elements);
    l->elements = NULL;
}

/* Room in a key list's slots (list_slots) for n more than probe_count. */
static int list_room(db_stmt_t *s, size_t n)
{
    size_t *bigger, want;
    if (s->probe_slots == s->rare->list_slots && n <= s->rare->list_room - s->probe_count) return 1;
    if (n > DB_NONE / sizeof(size_t) / 2 - s->probe_count) return 0;
    want = 2 * (s->probe_count + n) + 16;
    bigger = (size_t *)db_alloc(s->db, want * sizeof(size_t));
    if (!bigger) {
        db_clear_error(s->db);
        return 0;
    }
    if (s->probe_count) memcpy(bigger, s->probe_slots, s->probe_count * sizeof(size_t));
    db_free(s->db, s->rare->list_slots);
    s->rare->list_slots = s->probe_slots = bigger;
    s->rare->list_room = want;
    return 1;
}

/* A resident table's key list with arrays among its entries: each entry's
 * keys (an array's elements) probed, the slots into list_slots. A value
 * that cannot be read, or no room, reads every row (scan_fallback). */
static db_status_t probe_member_arrays(db_stmt_t *s)
{
    list_values_t l;
    db_value_t v;
    db_program_t *program;
    size_t i, slot;
    int failed;
    s->probe_count = 0;
    if (!list_room(s, s->probe_keys)) goto every_row;
    for (i = 0; i < s->probe_keys; i++) {
        program = s->rare->member_programs ? s->rare->member_programs[i] : NULL;
        if (!s->rare->member_arrays[i]) {
            if (!run_operand(s, s->probe_list[i], program, &v)) goto every_row;
            /* SERIALIZABLE holds each key listed (ssi.c). */
            if (s->db->ssi && !s->probe_row_id) db_ssi_read_primary(s->db, s->table, &v);
            slot = probe_slot(s, &v);
            if (slot == DB_NONE) continue;
            if (!list_room(s, 1)) goto every_row;
            s->probe_slots[s->probe_count++] = slot;
            continue;
        }
        if (!list_open(s, &l, s->probe_list[i], s->rare->member_programs ? s->rare->member_programs + i : NULL, 1))
            goto every_row;
        failed = 0;
        while (!failed && list_next(s, &l, &v, &failed)) {
            if (DB_INTERRUPTED(s->db)) {
                list_close(s, &l);
                return DB_CANCELLED;
            }
            if (s->db->ssi && !s->probe_row_id) db_ssi_read_primary(s->db, s->table, &v);
            slot = probe_slot(s, &v);
            if (slot == DB_NONE) continue;
            if (!list_room(s, 1)) failed = 1;
            else s->probe_slots[s->probe_count++] = slot;
        }
        list_close(s, &l);
        if (failed) goto every_row;
    }
    unique_slots(s);
    if (s->db->ssi && !s->probe_row_id) s->ssi_keyed = 2;
    return DB_OK;
every_row:
    s->scan_fallback = 1;
    s->probe_count = 0;
    return DB_OK;
}

static db_status_t probe_membership(db_stmt_t *s)
{
    db_value_t v;
    db_status_t status;
    size_t i, slot;
    s->probe_count = 0;
    s->probe_value_count = 0;
    if (db_disk_indexed(s->table)) {
        s->range_active = 0;
        if (s->probe_keys > db_disk_count(s->table)) return DB_OK;
        for (i = 0; i < s->probe_keys; i++) {
            if (DB_INTERRUPTED(s->db)) return DB_CANCELLED;
            v = bound_value(s, s->probe_list[i]);
            status = db_disk_probe_id(s, &v, &slot);
            if (status == DB_DONE) continue;
            if (status != DB_ROW) return status;
            s->probe_slots[s->probe_count++] = slot;
        }
        unique_slots(s);
        s->range_active = 1;
        return DB_OK;
    }
    /* A paged table's blocks are read at the listed keys (block_window). */
    if (s->table->disk && !s->probe_row_id && !s->probe_values)
        s->probe_values = (db_value_t *)db_arena_alloc(s, s->probe_keys * sizeof(db_value_t));
    if (s->rare && s->rare->member_arrays) {
        /* Arrays among the entries (= ANY's): their elements, as many as
         * they hold, into list_slots. */
        for (i = 0; i < s->probe_keys && !s->rare->member_arrays[i]; i++) {}
        if (i < s->probe_keys) return probe_member_arrays(s);
    }
    for (i = 0; i < s->probe_keys; i++) {
        if (!run_operand(s, s->probe_list[i], s->rare && s->rare->member_programs ? s->rare->member_programs[i] :
                         NULL, &v)) {
            /* A computed key that fails: every row, the WHERE meeting
             * the failure. */
            s->scan_fallback = 1;
            s->probe_count = 0;
            return DB_OK;
        }
        /* SERIALIZABLE holds each key listed (ssi.c). */
        if (s->db->ssi && !s->probe_row_id) db_ssi_read_primary(s->db, s->table, &v);
        slot = probe_slot(s, &v);
        if (slot == DB_NONE) continue;
        s->probe_slots[s->probe_count++] = slot;
        if (s->probe_values && s->table->disk && !s->probe_row_id) s->probe_values[s->probe_value_count++] = v;
    }
    if (s->probe_value_count > 1)
        qsort(s->probe_values, s->probe_value_count, sizeof(db_value_t), compare_probe_values);
    unique_slots(s);
    if (s->db->ssi && !s->probe_row_id) s->ssi_keyed = 2;
    return DB_OK;
}

/* Delay until first fetch so LIMIT 0 and empty inputs never evaluate the
 * subquery. A scan remains valid if a candidate array would be too large. */
static int index_text_slots(db_stmt_t *s, db_index_t *ix, db_expr_t *match, size_t range,
                            size_t *count, int *exact);
static size_t intersect_slots(size_t *out, size_t count, const size_t *other, size_t n);
static int over_budget(db_stmt_t *s, int source, size_t rows);

static db_status_t probe_query(db_stmt_t *s)
{
    db_derived_t *d;
    db_status_t status;
    db_value_t *v, *previous;
    size_t rows, count, i, slot, distinct;
    s->query_probed = 1;
    rows = s->table->disk ? db_disk_count(s->table) :
           ds_vec_size(&s->table->rows) - s->table->holes;
    if (!rows) return DB_OK;
    if (s->profile) s->profile->access = "scan";
    d = s->probe_query->value.u.query;
    status = prepare_subquery(s, d, s->probe_query->offset);
    if (status != DB_OK) return status;
    count = ds_vec_size(&d->table->rows);
    distinct = 0;
    previous = NULL;
    for (i = 0; i < count; i++) {
        if (DB_INTERRUPTED(s->db)) return DB_CANCELLED;
        v = db_slot(d->table, i)->stored;
        if (v->type == DB_NULL || (previous && !db_compare_values(previous, v))) continue;
        previous = v;
        if (++distinct > rows) return DB_OK;
    }
    if (distinct) {
        if (distinct > DB_NONE / sizeof(size_t)) return DB_OK;
        s->probe_slots = (size_t *)db_alloc(s->db, distinct * sizeof(size_t));
        if (!s->probe_slots) { db_clear_error(s->db); return DB_OK; }
    }
    previous = NULL;
    s->probe_count = 0;
    for (i = 0; i < count; i++) {
        if (DB_INTERRUPTED(s->db)) return DB_CANCELLED;
        v = db_slot(d->table, i)->stored;
        if (v->type == DB_NULL || (previous && !db_compare_values(previous, v))) continue;
        previous = v;
        if (db_disk_indexed(s->table)) {
            status = db_disk_probe_id(s, v, &slot);
            if (status == DB_DONE) continue;
            if (status != DB_ROW) return status;
        } else slot = probe_slot(s, v);
        if (slot != DB_NONE) s->probe_slots[s->probe_count++] = slot;
    }
    unique_slots(s);
    s->range_active = 1;
    /* Scalar equality and AND still run their full predicates. */
    s->probe_exact = !s->table->disk && !ds_vec_size(&s->joins) && s->where == s->probe_query;
    if (s->profile) {
        s->profile->access = db_disk_indexed(s->table) ? "indexed row IDs" :
                             s->table->disk ? "page ranges" : "row slots";
        s->profile->candidates = s->probe_count;
    }
    /* hybrid_search: text postings narrow the subquery's rows when they
     * are not much broader; both lists are sorted, and every row left is
     * still rechecked. */
    if (s->filter_text && s->db->settings[DB_SETTING_HYBRID_SEARCH] && s->probe_count > 16) {
        size_t n, cap;
        int exact;
        cap = s->probe_count > (DB_NONE - 16) / 4 ? DB_NONE : 4 * s->probe_count + 16;
        if (index_text_slots(s, s->filter_text_index, s->filter_text, cap, &n, &exact)) {
            s->search_stats.text_candidates = n;
            if (!over_budget(s, DB_SOURCE_TEXT, n) && n <= cap) {
                s->probe_count = intersect_slots(s->probe_slots, s->probe_count, s->index_slots, n);
                s->probe_exact = 0;
                s->search_stats.text_used = 1;
                s->search_stats.candidates = s->probe_count;
            }
        } else if (s->db->error.code == DB_CANCELLED) return DB_CANCELLED;
        else db_clear_error(s->db);
    }
    return DB_OK;
}

#define KEY_RANGE_PROBES 64

/* Subtract the stored signed keys in their little-endian representation.
 * A nonzero high byte proves the span is too wide for enumeration. */
static size_t key_distance(const db_key_t *first, const db_key_t *last)
{
    size_t i, low;
    int difference, borrow;
    low = 0;
    borrow = 0;
    for (i = 0; i < sizeof(first->bytes); i++) {
        difference = (int)last->bytes[i] - (int)first->bytes[i] - borrow;
        borrow = difference < 0;
        if (borrow) difference += 256;
        if (!i) low = (size_t)difference;
        else if (difference) return 256;
    }
    return low;
}

static void advance_key(db_key_t *key)
{
    size_t i;
    for (i = 0; i < sizeof(key->bytes); i++)
        if (++key->bytes[i]) break;
}

/* The rows an automatic index addresses: a paged table's resident copy. */
static db_table_t *auto_input(db_stmt_t *s)
{
    return s->left_copy ? s->left_copy : s->table;
}

/* A key cell as the automatic index compares it: under its collation. */
static const db_value_t *auto_cell(const db_stmt_t *s, const db_value_t *cell, db_value_t *copy)
{
    if (!s->auto_collation || cell->type != DB_TEXT) return cell;
    *copy = *cell;
    copy->zone = (short)(DB_COLLATE_TAG | s->auto_collation);
    return copy;
}

static int compare_auto(const void *a, const void *b, void *user)
{
    db_stmt_t *s;
    db_value_t x, y;
    const db_value_t *p, *q;
    size_t i;
    int cmp;
    s = (db_stmt_t *)user;
    p = db_row_get(s->db, auto_input(s), db_slot(auto_input(s), *(const size_t *)a));
    q = db_row_get(s->db, auto_input(s), db_slot(auto_input(s), *(const size_t *)b));
    cmp = db_compare_values(auto_cell(s, &p[s->auto_column], &x), auto_cell(s, &q[s->auto_column], &y));
    for (i = 0; !cmp && i < s->auto_extra; i++) cmp = db_compare_values(&p[s->auto_columns[i]], &q[s->auto_columns[i]]);
    return cmp;
}

/* The collation `column = value` compares under: an explicit one, else
 * the left operand's, else the right's. */
static int auto_wanted(const db_stmt_t *s, const db_value_t *value)
{
    int column, tag;
    column = ((db_column_t *)ds_vec_at((ds_vec_t *)&s->table->columns, s->auto_column))->collation;
    if (column) column |= 0x100;
    tag = db_collation_tag(value);
    if (tag & DB_COLLATE_EXPLICIT) return tag & 0x7F;
    if (s->auto_column_left) return column ? column & 0x7F : tag & 0x7F;
    return tag ? tag & 0x7F : column & 0x7F;
}

/* INTEGER keys: a stable radix sort of (key, slot) pairs by the key's
 * 32 bits, sign bit flipped, one byte per pass. */
static db_status_t radix_auto(db_stmt_t *s, size_t *slots, size_t n, size_t column)
{
    unsigned long *keys, *key_scratch;
    size_t *slot_scratch, count[256], i, pass, total, c;
    db_table_t *input;
    input = auto_input(s);
    keys = (unsigned long *)db_alloc(s->db, 2 * n * sizeof(unsigned long));
    slot_scratch = (size_t *)db_alloc(s->db, n * sizeof(size_t));
    if (!keys || !slot_scratch) {
        db_free(s->db, keys);
        db_free(s->db, slot_scratch);
        return db_alloc_error(s->db);
    }
    key_scratch = keys + n;
    for (i = 0; i < n; i++)
        keys[i] = ((unsigned long)db_row_get(s->db, input, db_slot(input, slots[i]))[column].u.basic.integer ^
                   0x80000000UL) & 0xFFFFFFFFUL;
    for (pass = 0; pass < 4; pass++) {
        unsigned long *from_keys, *to_keys;
        size_t *from_slots, *to_slots;
        from_keys = pass % 2 ? key_scratch : keys;
        to_keys = pass % 2 ? keys : key_scratch;
        from_slots = pass % 2 ? slot_scratch : slots;
        to_slots = pass % 2 ? slots : slot_scratch;
        memset(count, 0, sizeof(count));
        for (i = 0; i < n; i++) count[(from_keys[i] >> (8 * pass)) & 255]++;
        for (i = total = 0; i < 256; i++) { c = count[i]; count[i] = total; total += c; }
        for (i = 0; i < n; i++) {
            c = count[(from_keys[i] >> (8 * pass)) & 255]++;
            to_keys[c] = from_keys[i];
            to_slots[c] = from_slots[i];
        }
    }
    db_free(s->db, keys);
    db_free(s->db, slot_scratch);
    return DB_OK;
}

/* The further keys of the automatic index are INTEGER columns. */
static int auto_integers(const db_stmt_t *s)
{
    size_t k;
    for (k = 0; k < s->auto_extra; k++)
        if (((db_column_t *)ds_vec_at((ds_vec_t *)&s->table->columns, s->auto_columns[k]))->type != DB_INTEGER) return 0;
    return 1;
}

/* A plain EXISTS query on one table whose automatic index decides it:
 * existence alone is fetched (db_fetch_select), and nothing but the
 * index's key and the other WHERE terms can drop a row. */
static int exists_shape(const db_stmt_t *q)
{
    return q->existence_only && q->kind == ST_SELECT && q->table && !ds_vec_size(&q->joins) && !q->compound &&
           !q->left_derived && !q->series && !q->info && !q->grouped && !q->distinct && !q->values_query &&
           !q->windowed && !ds_vec_size(&q->aggregates) && !q->limit_parameter && !q->offset_parameter &&
           !q->percent && !q->offset && q->limit && !q->sample_filter && q->auto_value && !q->auto_extra &&
           q->auto_value->op == OP_OUTER && !q->auto_program &&
           ((db_column_t *)ds_vec_at(&q->table->columns, q->auto_column))->type == DB_INTEGER;
}

int db_exists_indexable(const db_derived_t *d)
{
    return d->query && exists_shape(d->query) &&
           db_auto_filter_exact(d->query->predicate, d->query->auto_column, d->query->auto_value->index);
}

/* EXISTS for one outer INTEGER: 1 or 0 from the exact automatic index,
 * -1 while it is not built (the query runs and builds it). */
int db_auto_exists(const db_derived_t *d, const db_value_t *key)
{
    const db_stmt_t *q;
    db_table_t *input;
    size_t lo, hi, mid, column;
    long k;
    q = d->query;
    if (!q->auto_exact || !q->auto_slots) return -1;
    if (key->type == DB_NULL) return 0;
    if (key->type != DB_INTEGER) return -1;
    input = (db_table_t *)(q->left_copy ? q->left_copy : q->table);
    column = q->auto_column;
    k = key->u.basic.integer;
    lo = 0;
    hi = q->auto_count;
    while (lo < hi) {
        mid = lo + (hi - lo) / 2;
        if (db_row_get(q->db, input, db_slot(input, q->auto_slots[mid]))[column].u.basic.integer < k) lo = mid + 1;
        else hi = mid;
    }
    return lo < q->auto_count &&
           db_row_get(q->db, input, db_slot(input, q->auto_slots[lo]))[column].u.basic.integer == k;
}

/* Stable: equal keys keep increasing slot order, as a plain scan would. */
static db_status_t build_auto_index(db_stmt_t *s)
{
    db_value_t *row;
    db_program_t *filter;
    db_table_t *input;
    db_column_t *column;
    size_t i, n, *slots, *scratch;
    db_status_t status;
    int exact;
    if (s->table->disk && !s->left_copy) {
        status = db_disk_copy_rows(s, &s->left_copy);
        if (status != DB_OK) return status;
    }
    input = auto_input(s);
    n = ds_vec_size(&input->rows);
    slots = (size_t *)db_alloc(s->db, (n ? n : 1) * sizeof(size_t));
    if (!slots) return db_alloc_error(s->db);
    /* The index holds only the rows the filter can pass for some outer
     * row: its uncorrelated terms decide here, once per execution. */
    filter = s->predicate && !ds_vec_size(&s->joins) ? s->predicate : NULL;
    /* Exact when every other term decides each row here. */
    exact = filter && exists_shape(s) && db_auto_filter_exact(filter, s->auto_column, s->auto_value->index);
    for (i = n = 0; i < ds_vec_size(&input->rows); i++) {
        int pass;
        size_t k;
        /* The index reads its rows again: evicted ones come back. */
        row = db_row_get(s->db, input, db_slot(input, i));
        if (!row || row[s->auto_column].type == DB_NULL) continue;
        /* An equality never holds for NULL. */
        for (k = 0; k < s->auto_extra && row[s->auto_columns[k]].type != DB_NULL; k++) {}
        if (k < s->auto_extra) continue;
        pass = !filter ? 1 : exact ? db_must_pass(s, filter, row) : db_may_pass(s, filter, row);
        if (pass < 0) exact = 0;
        if (pass) slots[n++] = i;
    }
    column = (db_column_t *)ds_vec_at(&s->table->columns, s->auto_column);
    s->auto_collation = column->type == DB_TEXT ? column->collation : 0;
    if (n > 32 && column->type == DB_INTEGER && auto_integers(s)) {
        /* Stable passes from the last key to the first sort by all. */
        size_t k;
        for (k = s->auto_extra; k > 0; k--) {
            status = radix_auto(s, slots, n, s->auto_columns[k - 1]);
            if (status != DB_OK) { db_free(s->db, slots); return status; }
        }
        status = radix_auto(s, slots, n, s->auto_column);
        if (status != DB_OK) { db_free(s->db, slots); return status; }
    } else if (n > 1) {
        scratch = (size_t *)db_alloc(s->db, n * sizeof(size_t));
        if (!scratch) { db_free(s->db, slots); return db_alloc_error(s->db); }
        ds_merge_sort(slots, n, sizeof(size_t), compare_auto, s, scratch);
        db_free(s->db, scratch);
    }
    s->auto_slots = slots;
    s->auto_count = n;
    s->auto_exact = exact;
    return DB_OK;
}

/* The first slot whose keys are at or (after set) past values[0 ..
 * width - 1], the first key's and then the further ones'. */
static size_t auto_bound(db_stmt_t *s, const db_value_t *values, size_t width, int after)
{
    size_t low, high, mid, k;
    db_value_t copy;
    const db_value_t *row;
    int cmp;
    low = 0; high = s->auto_count;
    while (low < high) {
        const db_value_t *x, *y;
        mid = low + (high - low) / 2;
        row = db_row_get(s->db, auto_input(s), db_slot(auto_input(s), s->auto_slots[mid]));
        x = &row[s->auto_column];
        /* INTEGERs, the usual keys, directly. */
        if (x->type == DB_INTEGER && values[0].type == DB_INTEGER)
            cmp = (x->u.basic.integer > values[0].u.basic.integer) - (x->u.basic.integer < values[0].u.basic.integer);
        else cmp = db_compare_values(auto_cell(s, x, &copy), &values[0]);
        for (k = 1; !cmp && k < width; k++) {
            x = &row[s->auto_columns[k - 1]];
            y = &values[k];
            cmp = x->type == DB_INTEGER && y->type == DB_INTEGER ?
                  (x->u.basic.integer > y->u.basic.integer) - (x->u.basic.integer < y->u.basic.integer) :
                  db_compare_values(x, y);
        }
        if (cmp < 0 || (after && cmp == 0)) low = mid + 1;
        else high = mid;
    }
    return low;
}

/* The residual WHERE still runs on each candidate. */
static db_status_t probe_auto_index(db_stmt_t *s)
{
    db_value_t value, values[4];
    size_t first, width, k;
    db_status_t status;
    s->range_active = 0;
    if (s->auto_unavailable) return DB_OK;
    if (!s->auto_slots) {
        status = build_auto_index(s);
        /* A paged table too large to copy is scanned instead. */
        if ((status == DB_LIMIT || status == DB_NOMEM) && s->table->disk) {
            db_clear_error(s->db);
            if (s->left_copy) { db_table_destroy(s->db, s->left_copy); s->left_copy = NULL; }
            s->auto_unavailable = 1;
            return DB_OK;
        }
        if (status != DB_OK) return status;
    }
    if (s->auto_program) {
        status = db_eval(s, s->auto_program, NULL, &value);
        if (status != DB_OK) return status;
    } else value = bound_value(s, s->auto_value);
    /* A datetime of the other kind (with or without a time zone) probes as
     * the column holds them. */
    status = db_zone_as(s->db, &value, ((db_column_t *)ds_vec_at(&s->table->columns, s->auto_column))->type, 0,
                        &value);
    if (status != DB_OK) return status;
    if (value.type == DB_TEXT && (s->auto_collation || value.zone)) {
        /* Strings compare under the equality's collation: sort under it. */
        int want;
        want = auto_wanted(s, &value);
        if (want != s->auto_collation && s->auto_count > 1) {
            size_t *scratch;
            s->auto_collation = want;
            scratch = (size_t *)db_alloc(s->db, s->auto_count * sizeof(size_t));
            if (!scratch) return db_alloc_error(s->db);
            ds_merge_sort(s->auto_slots, s->auto_count, sizeof(size_t), compare_auto, s, scratch);
            db_free(s->db, scratch);
        }
        s->auto_collation = want;
        value.zone = (short)(want ? DB_COLLATE_TAG | want : 0);
    }
    s->range_active = 1;
    s->probe_exact = 0;
    s->probe_count = 0;
    s->probe_slots = s->auto_slots;
    if (value.type == DB_NULL) return DB_OK;
    /* The further keys narrow the range while their values compare as the
     * stored cells do; a string under a collation stops them. */
    values[0] = value;
    for (width = 1; width <= s->auto_extra; width++) {
        k = width - 1;
        if (s->auto_programs[k]) {
            status = db_eval(s, s->auto_programs[k], NULL, &values[width]);
            if (status != DB_OK) return status;
        } else values[width] = bound_value(s, s->auto_values[k]);
        status = db_zone_as(s->db, &values[width],
                            ((db_column_t *)ds_vec_at(&s->table->columns, s->auto_columns[k]))->type, 0, &values[width]);
        if (status != DB_OK) return status;
        if (values[width].type == DB_NULL) return DB_OK;
        if (values[width].type == DB_TEXT && values[width].zone) break;
    }
    first = auto_bound(s, values, width, 0);
    s->probe_slots = s->auto_slots + first;
    s->probe_count = auto_bound(s, values, width, 1) - first;
    return DB_OK;
}

/* Whether a UNIQUE key's probe decides the WHERE (plan.c's key_exact):
 * its rows need no other test, the table's own and alone, as a group's
 * HAVING reads it. */
static int probe_decides(const db_stmt_t *s)
{
    return s->rare && s->rare->key_exact && !s->table->disk && !ds_vec_size(&s->joins) &&
           !(s->group_input && s->having);
}

/* Room for n more slots after the probe's count in index_slots. */
static db_status_t index_room(db_stmt_t *s, size_t n)
{
    size_t *bigger, want;
    if (n <= s->index_capacity - s->probe_count) return DB_OK;
    if (n > DB_NONE / sizeof(size_t) / 2 - s->probe_count) return db_fail(s->db, DB_LIMIT, 0, "too many index matches");
    want = 2 * (s->probe_count + n);
    bigger = (size_t *)db_alloc(s->db, want * sizeof(size_t));
    if (!bigger) return db_alloc_error(s->db);
    if (s->probe_count) memcpy(bigger, s->index_slots, s->probe_count * sizeof(size_t));
    db_free(s->db, s->index_slots);
    s->index_slots = s->probe_slots = bigger;
    s->index_capacity = want;
    return DB_OK;
}

/* A deferrable key's rows that wait while another row holds it (unique.c):
 * candidates too. */
static db_status_t probe_extras(db_stmt_t *s, const db_value_t *key)
{
    size_t n;
    db_status_t status;
    if (!s->unique_probe->deferrable || !ds_vec_size(&s->unique_probe->extras)) return DB_OK;
    n = db_unique_extras_matching(s->db, s->table, s->unique_probe, key, NULL, 0);
    if (!n) return DB_OK;
    status = index_room(s, n);
    if (status != DB_OK) return status;
    s->probe_count += db_unique_extras_matching(s->db, s->table, s->unique_probe, key, s->index_slots + s->probe_count,
                                                n);
    return DB_OK;
}

/* An IN list on one key column (plan_index): the slots of each value's
 * key, the other cells in key; NULLs match nothing. A value whose key the
 * map or index cannot answer leaves the scan to read every row. */
static db_status_t probe_index_list(db_stmt_t *s, const size_t *columns, size_t count, db_value_t *key)
{
    list_values_t l;
    const size_t *slot;
    db_status_t status;
    size_t i, n, at;
    int failed, scan;
    at = s->rare->in_key;
    for (i = 0; i < count; i++)
        if (i != at && key[i].type == DB_NULL) return DB_OK;
    if (!list_open(s, &l, s->rare->in_values, s->rare->list_programs, s->rare->in_array)) {
        s->range_active = 0;
        return DB_OK;
    }
    scan = 0;
    status = DB_OK;
    /* A computed value is used before the next is computed. */
    while (!scan && status == DB_OK && list_next(s, &l, &key[at], &failed)) {
        if (key[at].type == DB_NULL) continue;
        if (!db_index_key_usable(s->table, columns, count, key)) {
            scan = 1;
            break;
        }
        if (s->unique_probe) {
            for (i = 0; i < count; i++)
                if (db_collation_tag(&key[i]) && (db_collation_tag(&key[i]) & 0x7F) != s->unique_probe->collations[i])
                    break;
            if (i < count) {
                scan = 1;
                break;
            }
            db_unique_tag(s->unique_probe, key);
        }
        /* SERIALIZABLE holds each key probed. */
        if (s->db->ssi) db_ssi_read_key(s->db, s->table, db_ssi_list(columns, count), db_tuple_hash(key, count));
        if (s->unique_probe) {
            slot = (const size_t *)db_map_get(&s->unique_probe->map, key);
            status = slot ? index_room(s, 1) : DB_OK;
            if (slot && status == DB_OK) s->index_slots[s->probe_count++] = *slot;
            if (status == DB_OK) status = probe_extras(s, key);
            continue;
        }
        n = db_index_find(s->db, s->index_probe, s->table, key, s->index_slots + s->probe_count,
                          s->index_capacity - s->probe_count);
        if (n > s->index_capacity - s->probe_count) {
            status = index_room(s, n);
            if (status != DB_OK) break;
            n = db_index_find(s->db, s->index_probe, s->table, key, s->index_slots + s->probe_count,
                              s->index_capacity - s->probe_count);
        }
        s->probe_count += n;
    }
    list_close(s, &l);
    if (status != DB_OK) return status;
    if (scan || failed) {
        /* A value the map or index cannot answer, or one that cannot be
         * computed: every row, the WHERE deciding. */
        s->range_active = 0;
        s->probe_count = 0;
        return DB_OK;
    }
    if (s->db->ssi) s->ssi_keyed = 2;
    unique_slots(s);
    if (s->unique_probe) s->probe_exact = probe_decides(s);
    return DB_OK;
}

/* Candidates from a UNIQUE map or a secondary index, in slot order. A key
 * whose hash could disagree with the stored cells falls back to a scan,
 * as does a computed value whose evaluation fails (the WHERE then meets
 * the failure). */
static db_status_t probe_index(db_stmt_t *s)
{
    db_value_t key[DB_MAX_COLUMNS];
    const size_t *columns, *slot;
    size_t count, i, n;
    columns = s->unique_probe ? s->unique_probe->columns : s->index_probe->columns;
    count = s->unique_probe ? s->unique_probe->count : s->index_probe->count;
    s->range_active = s->probe_exact = 0;
    s->probe_count = 0;
    for (i = 0; i < count; i++) {
        db_program_t *program;
        program = s->rare && s->rare->key_programs ? s->rare->key_programs[i] : NULL;
        if (!s->index_keys[i]) db_value_clear(&key[i]);
        else if (!program) key[i] = bound_value(s, s->index_keys[i]);
        else {
            /* Its text kept apart from the next evaluation's. */
            if (!run_operand(s, s->index_keys[i], program, &key[i])) return DB_OK;
            if (db_is_string(key[i].type) && key[i].u.basic.text.size) {
                char *copy;
                copy = (char *)db_text_alloc(s, key[i].u.basic.text.size);
                if (!copy) return db_alloc_error(s->db);
                memcpy(copy, key[i].u.basic.text.data, key[i].u.basic.text.size);
                key[i].u.basic.text.data = copy;
            }
        }
    }
    if (!s->rare || !s->rare->in_values) {
        if (!db_index_key_usable(s->table, columns, count, key)) return DB_OK;
    }
    if (!s->index_slots) {
        s->index_slots = (size_t *)db_alloc(s->db, 16 * sizeof(size_t));
        if (!s->index_slots) return db_alloc_error(s->db);
        s->index_capacity = 16;
    }
    s->probe_slots = s->index_slots;
    s->range_active = 1;
    if (s->rare && s->rare->in_values) return probe_index_list(s, columns, count, key);
    /* SERIALIZABLE holds the key probed (a NULL in it reads no row). */
    s->ssi_keyed = 2;
    for (i = 0; i < count; i++) if (key[i].type == DB_NULL) return DB_OK;
    s->ssi_keyed = 0;
    if (s->db->ssi && !(s->unique_probe && s->unique_probe->collated)) {
        s->ssi_keyed = 1;
        s->ssi_list = db_ssi_list(columns, count);
        s->ssi_hash = db_tuple_hash(key, count);
    }
    if (s->unique_probe) {
        /* The map finds keys under the columns' collations, no other. */
        for (i = 0; i < count; i++)
            if (db_collation_tag(&key[i]) && (db_collation_tag(&key[i]) & 0x7F) != s->unique_probe->collations[i]) {
                s->range_active = 0;
                s->ssi_keyed = 0;
                return DB_OK;
            }
        db_unique_tag(s->unique_probe, key);
        slot = (const size_t *)db_map_get(&s->unique_probe->map, key);
        if (slot) s->index_slots[s->probe_count++] = *slot;
        if (s->unique_probe->deferrable && ds_vec_size(&s->unique_probe->extras)) {
            db_status_t status;
            status = probe_extras(s, key);
            if (status != DB_OK) return status;
            unique_slots(s);
        }
        s->probe_exact = probe_decides(s);
        return DB_OK;
    }
    n = db_index_find(s->db, s->index_probe, s->table, key, s->index_slots, s->index_capacity);
    if (n > s->index_capacity) {
        size_t *bigger;
        if (n > DB_NONE / sizeof(size_t)) return db_fail(s->db, DB_LIMIT, 0, "too many index matches");
        bigger = (size_t *)db_alloc(s->db, n * sizeof(size_t));
        if (!bigger) return db_alloc_error(s->db);
        db_free(s->db, s->index_slots);
        s->index_slots = s->probe_slots = bigger;
        s->index_capacity = n;
        n = db_index_find(s->db, s->index_probe, s->table, key, s->index_slots, s->index_capacity);
    }
    s->probe_count = n;
    if (n > 1) qsort(s->index_slots, n, sizeof(size_t), compare_slots);
    return DB_OK;
}

/* A bitmap OR (plan.c): each term's slots into a roaring bitmap from
 * DSA, then the union in slot order; the scan reads those rows and checks
 * the WHERE again. A term its index cannot answer for these values (a
 * type it does not hold, a collation), or a union past half the rows,
 * leaves the scan to read every row. */
static db_status_t bitmap_add(ds_roaring_t *bits, size_t slot, int *usable)
{
    ds_status_t rc;
    if (slot > 0xffffffffUL) {
        *usable = 0;
        return DB_OK;
    }
    rc = ds_roaring_add(bits, (unsigned long)slot);
    return rc == DS_OK || rc == DS_EXISTS ? DB_OK : DB_NOMEM;
}

static db_status_t probe_bitmap(db_stmt_t *s)
{
    ds_roaring_t bits;
    db_table_t *t;
    size_t k, i, n, first, end, live, capacity, *found;
    unsigned long card, x, value;
    int usable;
    db_status_t status;
    t = s->table;
    s->range_active = s->probe_exact = 0;
    s->probe_count = 0;
    live = ds_vec_size(&t->rows) - t->holes;
    ds_roaring_init(&bits, &s->db->context);
    found = NULL;
    capacity = 0;
    usable = 1;
    status = DB_OK;
    for (k = 0; k < s->bitmap_count && usable && status == DB_OK; k++) {
        const db_bitmap_term_t *term;
        db_value_t lo, hi;
        term = &s->bitmap_terms[k];
        if (!term->range) {
            for (i = 0; i < term->key_count && usable && status == DB_OK; i++) {
                db_value_t v;
                v = bound_value(s, term->keys[i]);
                if (v.type == DB_NULL) continue;
                if (!db_index_key_usable(t, &term->column, 1, &v)) {
                    usable = 0;
                    break;
                }
                if (term->primary) {
                    db_key_t key;
                    size_t *slot;
                    if (v.type != DB_INTEGER && v.type != DB_BIGINT) {
                        usable = 0;
                        break;
                    }
                    if (!db_primary_key(&v, &key)) continue;
                    slot = db_keymap_get(&t->index, &key);
                    if (slot) status = bitmap_add(&bits, *slot, &usable);
                } else if (term->unique) {
                    const size_t *slot;
                    if (db_collation_tag(&v)) {
                        usable = 0;
                        break;
                    }
                    db_unique_tag(term->unique, &v);
                    slot = (const size_t *)db_map_get(&term->unique->map, &v);
                    if (slot) status = bitmap_add(&bits, *slot, &usable);
                } else {
                    size_t j;
                    n = db_index_find(s->db, term->index, t, &v, found, capacity);
                    if (n > capacity) {
                        db_free(s->db, found);
                        capacity = n * 2;
                        found = (size_t *)db_alloc(s->db, capacity * sizeof(size_t));
                        if (!found) {
                            status = db_alloc_error(s->db);
                            break;
                        }
                        n = db_index_find(s->db, term->index, t, &v, found, capacity);
                    }
                    for (j = 0; j < n && status == DB_OK; j++) status = bitmap_add(&bits, found[j], &usable);
                }
            }
        } else {
            db_value_clear(&lo);
            db_value_clear(&hi);
            if (term->low) lo = bound_value(s, term->low);
            if (term->high) hi = bound_value(s, term->high);
            if ((term->low && lo.type == DB_NULL) || (term->high && hi.type == DB_NULL)) continue;
            if ((term->low && !db_index_key_usable(t, &term->column, 1, &lo)) ||
                (term->high && !db_index_key_usable(t, &term->column, 1, &hi))) {
                usable = 0;
                break;
            }
            if (term->primary) {
                const db_key_t *keys;
                size_t *slot;
                if ((term->low && lo.type != DB_INTEGER && lo.type != DB_BIGINT) ||
                    (term->high && hi.type != DB_INTEGER && hi.type != DB_BIGINT) ||
                    db_key_order_ready(s->db, t) != DB_OK) {
                    db_clear_error(s->db);
                    usable = 0;
                    break;
                }
                first = term->low ? db_key_order_find(t, &lo, term->low_open, 0) : 0;
                end = term->high ? db_key_order_find(t, &hi, term->high_open, 1) : ds_vec_size(&t->key_order->keys);
                keys = (const db_key_t *)ds_vec_data(&t->key_order->keys);
                for (i = first; i < end && status == DB_OK && usable; i++) {
                    slot = db_keymap_get(&t->index, &keys[i]);
                    if (slot) status = bitmap_add(&bits, *slot, &usable);
                }
            } else {
                size_t j, count;
                status = db_index_order_ready(s->db, t, term->index);
                if (status != DB_OK) break;
                first = term->low ? db_index_order_find(term->index, &lo, term->low_open, 0) : 0;
                end = term->high ? db_index_order_find(term->index, &hi, term->high_open, 1) :
                      db_index_order_size(term->index);
                count = 0;
                if (first < end) status = db_index_order_slots(s->db, t, term->index, first, end, &found, &capacity, &count);
                for (j = 0; j < count && status == DB_OK; j++) status = bitmap_add(&bits, found[j], &usable);
            }
        }
        if (ds_roaring_cardinality(&bits) > live / 2) usable = 0;
    }
    db_free(s->db, found);
    if (status == DB_NOMEM) status = db_alloc_error(s->db);
    if (status != DB_OK || !usable) {
        ds_roaring_destroy(&bits);
        return status;
    }
    card = ds_roaring_cardinality(&bits);
    if (card > s->index_capacity || !s->index_slots) {
        db_free(s->db, s->index_slots);
        s->index_capacity = card ? (size_t)card : 1;
        s->index_slots = (size_t *)db_alloc(s->db, s->index_capacity * sizeof(size_t));
        if (!s->index_slots) {
            s->index_capacity = 0;
            ds_roaring_destroy(&bits);
            return db_alloc_error(s->db);
        }
    }
    for (i = 0, x = 0; i < (size_t)card && ds_roaring_next(&bits, x, &value) == DS_OK; i++) {
        s->index_slots[i] = (size_t)value;
        x = value + 1;
    }
    ds_roaring_destroy(&bits);
    s->probe_slots = s->index_slots;
    s->probe_count = i;
    s->range_active = 1;
    return DB_OK;
}

/* Room for n candidate slots of a key range; 0 when memory is short. */
static int reserve_key_slots(db_stmt_t *s, size_t n)
{
    size_t capacity;
    if (n <= s->key_slot_capacity && s->probe_slots) return 1;
    capacity = n < KEY_RANGE_PROBES ? KEY_RANGE_PROBES : n;
    db_free(s->db, s->probe_slots);
    s->key_slot_capacity = 0;
    s->probe_slots = (size_t *)db_calloc(s->db, capacity, sizeof(size_t));
    if (!s->probe_slots) { db_clear_error(s->db); return 0; }
    s->key_slot_capacity = capacity;
    return 1;
}

/* The operands admitted by key_range_operand. Never cache a parameter's
 * value across executions. */
static int key_operand(db_stmt_t *s, const db_expr_t *expr, db_value_t *out)
{
    db_value_t a, b;
    if (expr->op == OP_ADD || expr->op == OP_SUB) {
        a = bound_value(s, expr->left);
        b = bound_value(s, expr->right);
        return db_integer_offset(expr->op, &a, &b, out);
    }
    *out = bound_value(s, expr);
    return 1;
}

/* The bounds of the statement's primary-key range for this run: 0 when it
 * cannot use the ordered key view, -1 when the range is empty. */
static int key_bounds(db_stmt_t *s, db_value_t *lo, db_value_t *hi)
{
    db_value_t swap;
    lo->type = hi->type = DB_NULL;
    /* Check both before declaring a range empty on a NULL endpoint. */
    if (s->page_key_lower && !key_operand(s, s->page_key_lower, lo)) return 0;
    if (s->page_key_upper && !key_operand(s, s->page_key_upper, hi)) return 0;
    if (s->page_key_lower) {
        if (lo->type == DB_NULL) return -1;
        if (!db_is_numeric(lo->type)) return 0;
    }
    if (s->page_key_upper) {
        if (hi->type == DB_NULL) return -1;
        if (!db_is_numeric(hi->type)) return 0;
    }
    if (s->page_key_lower && s->page_key_upper && db_compare_values(lo, hi) > 0) {
        if (!s->page_key_symmetric) return -1;
        swap = *lo; *lo = *hi; *hi = swap;
    }
    return 1;
}

/* The positions of the ordered key view inside the statement's bounds. */
static void key_positions(db_stmt_t *s, const db_value_t *lo, const db_value_t *hi,
                          size_t *first, size_t *end)
{
    db_key_order_t *o;
    o = s->table->key_order;
    *first = s->page_key_lower ? db_key_order_find(s->table, lo, s->page_lo_open, 0) : 0;
    *end = s->page_key_upper ? db_key_order_find(s->table, hi, s->page_hi_open, 1) : ds_vec_size(&o->keys);
    if (*end < *first) *end = *first;
}

/* A longer or one-sided key range: collect the live slots of the keys in
 * range when they are at most half the table; a scan reads fewer cells
 * otherwise. Keys ascend, so rows inserted in key order already give
 * ascending slots; other slots are sorted unless key order is wanted. */
static void slice_key_range(db_stmt_t *s, const db_value_t *lo, const db_value_t *hi)
{
    db_table_t *t;
    const db_key_t *keys;
    size_t first, end, i, live, *slot;
    int sorted;
    t = s->table;
    if (db_key_order_ready(s->db, t) != DB_OK) { db_clear_error(s->db); return; }
    key_positions(s, lo, hi, &first, &end);
    live = db_keymap_size(&t->index);
    if (end - first > KEY_RANGE_PROBES && end - first > live / 2) return;
    if (!reserve_key_slots(s, end - first)) return;
    keys = (const db_key_t *)ds_vec_data(&t->key_order->keys);
    sorted = 1;
    for (i = first; i < end; i++) {
        slot = db_keymap_get(&t->index, &keys[i]);
        if (!slot) continue;
        if (s->probe_count && *slot < s->probe_slots[s->probe_count - 1]) sorted = 0;
        s->probe_slots[s->probe_count++] = *slot;
    }
    if (!sorted && !s->key_order_plan)
        qsort(s->probe_slots, s->probe_count, sizeof(size_t), compare_slots);
    s->range_active = 1;
}

static void probe_key_range(db_stmt_t *s)
{
    db_value_t lo, hi;
    db_key_t first, last;
    size_t i, count, *slot;
    int exact, sorted, usable;
    s->range_active = s->probe_exact = 0;
    s->probe_count = 0;
    usable = key_bounds(s, &lo, &hi);
    if (usable < 0) {
        s->range_active = 1;
        return;
    }
    if (!usable) return;
    if (!s->page_key_lower || !s->page_key_upper ||
        !db_primary_key(&lo, &first) || !db_primary_key(&hi, &last)) {
        slice_key_range(s, &lo, &hi);
        return;
    }
    count = key_distance(&first, &last) + 1;
    if (s->page_lo_open) { advance_key(&first); count--; }
    if (s->page_hi_open && count) count--;
    if (count > KEY_RANGE_PROBES || count > ds_vec_size(&s->table->rows)) {
        slice_key_range(s, &lo, &hi);
        return;
    }
    if (count && !reserve_key_slots(s, KEY_RANGE_PROBES)) return;
    sorted = 1;
    for (i = 0; i < count; i++) {
        slot = db_keymap_get(&s->table->index, &first);
        if (slot) {
            if (s->probe_count && *slot < s->probe_slots[s->probe_count - 1]) sorted = 0;
            s->probe_slots[s->probe_count++] = *slot;
        }
        advance_key(&first);
    }
    /* Keys inserted in order usually occupy ascending slots already. */
    if (s->probe_count > 1 && !sorted)
        qsort(s->probe_slots, s->probe_count, sizeof(size_t), compare_slots);
    /* Conjunctions may contain additional conditions beyond the chosen bounds. */
    exact = s->where && !(s->group_input && s->having) &&
            (s->where->op == OP_BETWEEN || s->where->op == OP_BETWEEN_SYMMETRIC);
    s->range_active = 1;
    s->probe_exact = exact && !ds_vec_size(&s->joins);
}

/* ORDER BY the primary key under a row limit: walk the ordered key view
 * from the near end of the key range; the output operator stops once the
 * limit is met. Returns 0 to fall back to a scan. */
static int start_key_cursor(db_stmt_t *s)
{
    db_value_t lo, hi;
    int usable;
    s->key_cursor = 0;
    if (s->table->disk) return 0;
    s->range_active = s->probe_exact = 0;
    s->probe_count = 0;
    usable = key_bounds(s, &lo, &hi);
    if (!usable) return 0;
    if (usable > 0 && db_key_order_ready(s->db, s->table) != DB_OK) {
        db_clear_error(s->db);
        return 0;
    }
    s->key_first = s->key_end = 0;
    if (usable > 0) key_positions(s, &lo, &hi, &s->key_first, &s->key_end);
    s->key_cursor = s->key_order_plan;
    return 1;
}

/* Slots ascending: few by insertion, more by a radix sort on the bytes
 * the largest uses, through scratch room for n more (qsort without it). */
static void sort_slots(db_t *db, size_t *slots, size_t n)
{
    size_t i, j, v, top, *from, *to, *swap, *scratch, count[256];
    unsigned shift;
    if (n <= 48) {
        for (i = 1; i < n; i++) {
            v = slots[i];
            for (j = i; j > 0 && slots[j - 1] > v; j--) slots[j] = slots[j - 1];
            slots[j] = v;
        }
        return;
    }
    scratch = (size_t *)db_alloc(db, n * sizeof(size_t));
    if (!scratch) {
        db_clear_error(db);
        qsort(slots, n, sizeof(size_t), compare_slots);
        return;
    }
    top = 0;
    for (i = 0; i < n; i++) if (slots[i] > top) top = slots[i];
    from = slots;
    to = scratch;
    for (shift = 0; shift < sizeof(size_t) * 8 && (top >> shift) != 0; shift += 8) {
        memset(count, 0, sizeof(count));
        for (i = 0; i < n; i++) count[(from[i] >> shift) & 255]++;
        for (i = 0, v = 0; i < 256; i++) {
            j = count[i];
            count[i] = v;
            v += j;
        }
        for (i = 0; i < n; i++) to[count[(from[i] >> shift) & 255]++] = from[i];
        swap = from;
        from = to;
        to = swap;
    }
    if (from != slots) memcpy(slots, from, n * sizeof(size_t));
    db_free(db, scratch);
}

/* Whether a bound cuts an index's ordered view where the WHERE's
 * comparison of the column with it would: the comparison the view sorts
 * by (db_compare_values) is then the WHERE's. */
static int view_bound(const db_table_t *t, size_t column, const db_value_t *v)
{
    const db_column_t *col;
    int a, b;
    if (v->type == DB_NULL) return 1;
    if (v->type == DB_TEXT && v->zone) return 0;
    col = (const db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, column);
    a = col->type;
    b = v->type;
    if (a == b) return 1;
    if ((a == DB_INTEGER || a == DB_BIGINT || a == DB_DECIMAL || a == DB_DOUBLE) &&
        (b == DB_INTEGER || b == DB_BIGINT || b == DB_DECIMAL || b == DB_DOUBLE)) return 1;
    return (a == DB_DATE || a == DB_TIMESTAMP) && (b == DB_DATE || b == DB_TIMESTAMP);
}

int db_index_bound_usable(const db_table_t *t, size_t column, const db_value_t *v)
{
    return view_bound(t, column, v);
}

/* An operand fixed for one run: a bound value, or a computed one's
 * program evaluated, its result good until the next evaluation. 0 when
 * the evaluation fails, its error cleared: a scan meets it again. */
static int run_operand(db_stmt_t *s, const db_expr_t *expr, db_program_t *program, db_value_t *out)
{
    if (!program) {
        *out = bound_value(s, expr);
        return 1;
    }
    if (db_eval(s, program, NULL, out) != DB_OK) {
        db_clear_error(s->db);
        return 0;
    }
    return 1;
}

/* LIKE's literal prefix (the pattern's bytes before its first unescaped
 * % or _) and the least string above every string it begins: into *lo
 * and *hi (hi NULL when there is none). 0 when there is no prefix, or
 * when LIKE would refuse the pattern or escape, which a scan then shows. */
static int like_bounds(db_stmt_t *s, db_value_t *lo, db_value_t *hi, int *has_hi)
{
    db_value_t pattern, escape;
    size_t n, m, size;
    char *buf;
    int esc;
    /* The escape first: the pattern's text is read before another run. */
    esc = s->db->text_mode & DB_TEXT_LIKE_BACKSLASH ? '\\' : -1;
    if (s->range_like->left->next->next) {
        if (!run_operand(s, s->range_like->left->next->next, s->like_escape_program, &escape)) return 0;
        if (escape.type != DB_TEXT || escape.zone || escape.u.basic.text.size != 1) return 0;
        esc = (unsigned char)escape.u.basic.text.data[0];
    }
    if (!run_operand(s, s->range_like->left->next, s->like_pattern_program, &pattern)) return 0;
    if (pattern.type != DB_TEXT || pattern.zone) return 0;
    size = pattern.u.basic.text.size;
    if (2 * size + 2 > s->like_room) {
        char *bigger;
        bigger = (char *)db_alloc(s->db, 2 * size + 2);
        if (!bigger) {
            db_clear_error(s->db);
            return 0;
        }
        db_free(s->db, s->like_bounds);
        s->like_bounds = bigger;
        s->like_room = 2 * size + 2;
    }
    buf = s->like_bounds;
    n = db_like_prefix(pattern.u.basic.text.data, size, esc, buf);
    if (!n || n == DB_NONE) return 0;
    memset(lo, 0, sizeof(*lo));
    lo->type = DB_TEXT;
    lo->u.basic.text.data = buf;
    lo->u.basic.text.size = n;
    memcpy(buf + n, buf, n);
    for (m = n; m > 0 && (unsigned char)buf[n + m - 1] == 0xFF; m--) {}
    *has_hi = m > 0;
    if (m) {
        buf[n + m - 1] = (char)((unsigned char)buf[n + m - 1] + 1);
        *hi = *lo;
        hi->u.basic.text.data = buf + n;
        hi->u.basic.text.size = m;
    }
    return 1;
}

/* A range bound's value for this run: a computed one evaluated, its text
 * copied apart (side 0 lower, 1 upper). 0 when it fails, for a scan to
 * report the failure as the WHERE meets it. */
static int range_bound(db_stmt_t *s, int side, db_value_t *out)
{
    db_program_t *program;
    program = side ? s->range_upper_program : s->range_lower_program;
    if (!run_operand(s, side ? s->range_upper : s->range_lower, program, out)) return 0;
    if (program && db_is_string(out->type)) {
        size_t size;
        size = out->u.basic.text.size;
        if (size + 1 > s->bound_room[side]) {
            char *bigger;
            bigger = (char *)db_alloc(s->db, size + 1);
            if (!bigger) {
                db_clear_error(s->db);
                return 0;
            }
            db_free(s->db, s->bound_text[side]);
            s->bound_text[side] = bigger;
            s->bound_room[side] = size + 1;
        }
        if (size) memcpy(s->bound_text[side], out->u.basic.text.data, size);
        out->u.basic.text.data = s->bound_text[side];
    }
    return 1;
}

/* The positions of an index's ordered view this run reads: between the
 * WHERE's bounds when the range is on that index, else all of them.
 * 0 when the view cannot serve. A bound of another type keeps the values
 * equal to it, which the WHERE then judges; *exact tells whether the
 * positions hold just the rows inside the bounds. A LIKE prefix's window
 * is never exact, as the WHERE still judges the rest of the pattern; an
 * IN list's index is read whole here (index_in_slots gathers the list). */
/* A bound of a column's type, or an integer of an integer column's: the
 * view compares them as the WHERE does, so the window is what it keeps. */
static int exact_kind(int bound, int column)
{
    return bound == column || ((bound == DB_INTEGER || bound == DB_BIGINT) &&
                               (column == DB_INTEGER || column == DB_BIGINT));
}

/* A prefix range's equalities' values (EP01), each of its column's kind:
 * 0 when one cannot bound the view; *null when one is NULL (no row has
 * it), *same unless one is of another type. */
static int prefix_values(db_stmt_t *s, const db_index_t *ix, db_value_t *bounds, int *null, int *same)
{
    size_t k;
    *null = 0;
    *same = 1;
    for (k = 0; k < s->rare->prefix; k++) {
        bounds[k] = bound_value(s, s->rare->equal[k]);
        if (!view_bound(s->table, ix->columns[k], &bounds[k])) return 0;
        if (bounds[k].type == DB_NULL) *null = 1;
        else if (!exact_kind(bounds[k].type,
                             ((const db_column_t *)ds_vec_at(&s->table->columns, ix->columns[k]))->type))
            *same = 0;
    }
    return 1;
}

/* A prefix range's window: the pairs equal to the equalities' values in
 * the first prefix keys, and inside lo and hi in the next (past its NULLs
 * when the range has only an upper bound; all of it with no bound). */
static int prefix_window(db_stmt_t *s, const db_index_t *ix, const db_value_t *lo, const db_value_t *hi,
                         size_t *first, size_t *end, int *exact)
{
    db_value_t bounds[DSADB_ORDER_KEYS_MAX];
    const db_column_t *col;
    size_t prefix;
    int null, same;
    prefix = s->rare->prefix;
    if (!prefix_values(s, ix, bounds, &null, &same)) return 0;
    col = (const db_column_t *)ds_vec_at(&s->table->columns, ix->columns[prefix]);
    if (null || (s->range_lower && lo->type == DB_NULL) || (s->range_upper && hi->type == DB_NULL)) {
        *first = *end = 0;
        *exact = 1;
        return 1;
    }
    if (s->range_lower) {
        bounds[prefix] = *lo;
        *first = db_index_order_find_prefix(ix, bounds, prefix + 1,
                                            s->range_lower_open && exact_kind(lo->type, col->type), 0);
        if (!exact_kind(lo->type, col->type)) same = 0;
    } else if (s->range_upper) {
        db_value_clear(&bounds[prefix]);
        *first = db_index_order_find_prefix(ix, bounds, prefix + 1, 1, 0);
    } else *first = db_index_order_find_prefix(ix, bounds, prefix, 0, 0);
    if (s->range_upper) {
        bounds[prefix] = *hi;
        *end = db_index_order_find_prefix(ix, bounds, prefix + 1,
                                          s->range_upper_open && exact_kind(hi->type, col->type), 1);
        if (!exact_kind(hi->type, col->type)) same = 0;
    } else *end = db_index_order_find_prefix(ix, bounds, prefix, 0, 1);
    if (*first > *end) *first = *end;
    *exact = same;
    return 1;
}

static int index_window(db_stmt_t *s, db_index_t *ix, size_t *first, size_t *end, int *exact)
{
    const db_column_t *col;
    db_value_t lo, hi;
    size_t column;
    int ranged;
    /* An IN list's windows and a text search's candidates are gathered
     * apart: their index's order is whole. */
    ranged = s->range_index == ix && !s->range_in && !s->range_text;
    *exact = 0;
    /* A prefix range's bounds are on the column after its equalities. */
    column = ix->columns[ranged ? DB_RANGE_PREFIX(s) : 0];
    col = (const db_column_t *)ds_vec_at(&s->table->columns, column);
    lo.type = hi.type = DB_NULL;
    if (ranged && s->range_lower && (!range_bound(s, 0, &lo) || !view_bound(s->table, column, &lo)))
        return 0;
    if (ranged && s->range_upper && (!range_bound(s, 1, &hi) || !view_bound(s->table, column, &hi)))
        return 0;
    if (db_index_order_ready(s->db, s->table, ix) != DB_OK) {
        db_clear_error(s->db);
        return 0;
    }
    *first = 0;
    *end = db_index_order_size(ix);
    if (!ranged) return 1;
    if (DB_RANGE_PREFIX(s)) return prefix_window(s, ix, &lo, &hi, first, end, exact);
    if (s->range_like) {
        int has_hi;
        if (!like_bounds(s, &lo, &hi, &has_hi)) return 0;
        *first = db_index_order_find(ix, &lo, 0, 0);
        if (has_hi) *end = db_index_order_find(ix, &hi, 1, 1);
        if (*first > *end) *first = *end;
        return 1;
    }
    if (s->range_in) return 0;
    /* A comparison with NULL keeps no row. */
    if ((s->range_lower && lo.type == DB_NULL) || (s->range_upper && hi.type == DB_NULL)) {
        *first = *end = 0;
        *exact = 1;
        return 1;
    }
    *exact = (!s->range_lower || exact_kind(lo.type, col->type)) && (!s->range_upper || exact_kind(hi.type, col->type));
    *first = s->range_lower ?
        db_index_order_find(ix, &lo, s->range_lower_open && exact_kind(lo.type, col->type), 0) :
        db_index_order_values(ix);
    if (s->range_upper) *end = db_index_order_find(ix, &hi, s->range_upper_open && exact_kind(hi.type, col->type), 1);
    if (*first > *end) *first = *end;
    return 1;
}

/* MIN (last: MAX) of an index's first column over the rows a global
 * aggregate reads, from its view's edge: every row without a WHERE, or
 * the window of bounds the WHERE is exactly. DB_DONE when the view cannot
 * answer, for the rows to answer instead. */
db_status_t db_index_extreme(db_stmt_t *s, db_index_t *ix, int last, db_value_t *out)
{
    size_t first, end, slot;
    int exact;
    if (s->table->disk || s->lookup || s->lookup_row_id || s->probe_list || s->probe_query || s->key_range ||
        s->lower_id || s->upper_id || s->index_probe || s->unique_probe) return DB_DONE;
    if (s->predicate) {
        if (s->range_index != ix || !s->range_index_decides || s->range_in || s->range_like || s->range_text ||
            !index_window(s, ix, &first, &end, &exact) || !exact) return DB_DONE;
        if (first < db_index_order_values(ix)) first = db_index_order_values(ix);
    } else {
        if (db_index_order_ready(s->db, s->table, ix) != DB_OK) {
            db_clear_error(s->db);
            return DB_DONE;
        }
        first = db_index_order_values(ix);
        end = db_index_order_size(ix);
    }
    slot = db_index_order_edge(s->table, ix, first, end, last);
    if (slot == DB_NONE) {
        db_value_clear(out);
        return DB_OK;
    }
    *out = db_row_get(s->db, s->table, db_slot(s->table, slot))[ix->columns[0]];
    return DB_OK;
}

/* col IN (values): each value's rows from the view, in slot order and
 * each once, into index_slots. 0 when the view cannot serve, or when they
 * are much of the table. */
static int index_in_slots(db_stmt_t *s, size_t live, size_t *count, int *exact)
{
    db_index_t *ix;
    const db_column_t *col;
    const db_expr_t *arg;
    list_values_t l;
    db_value_t v;
    size_t first, end, n, i, k;
    int array, failed, served;
    ix = s->range_index;
    col = (const db_column_t *)ds_vec_at(&s->table->columns, ix->columns[0]);
    /* col = ANY (array): the array's elements are the list. */
    array = s->range_in->op == OP_ANY_ARRAY;
    if (!s->in_programs && !array)
        for (arg = s->range_in->left->next; arg; arg = arg->next) {
            v = bound_value(s, arg);
            if (!view_bound(s->table, ix->columns[0], &v)) return 0;
        }
    if (db_index_order_ready(s->db, s->table, ix) != DB_OK) {
        db_clear_error(s->db);
        return 0;
    }
    *exact = s->range_index_decides;
    n = 0;
    if (!list_open(s, &l, s->range_in->left->next, s->in_programs, array)) return 0;
    served = 1;
    /* Each value is looked up before the next is computed. */
    while (list_next(s, &l, &v, &failed)) {
        if (!view_bound(s->table, ix->columns[0], &v)) {
            served = 0;
            break;
        }
        /* NULL among the values finds no row. */
        if (v.type == DB_NULL) continue;
        if (v.type != col->type) *exact = 0;
        first = db_index_order_find(ix, &v, 0, 0);
        end = db_index_order_find(ix, &v, 0, 1);
        if (n + (end - first) > live / 3 + 16 ||
            db_index_order_slots(s->db, s->table, ix, first, end, &s->index_slots, &s->index_capacity, &n) !=
            DB_OK) {
            db_clear_error(s->db);
            served = 0;
            break;
        }
    }
    list_close(s, &l);
    if (!served || failed) return 0;
    sort_slots(s->db, s->index_slots, n);
    for (i = k = 0; i < n; i++)
        if (!k || s->index_slots[k - 1] != s->index_slots[i]) s->index_slots[k++] = s->index_slots[i];
    *count = k;
    return 1;
}

/* A range on a secondary index's first column (bounds, an IN list or a
 * LIKE prefix), ORDER BY one under a row limit, or both. A range's rows
 * come as candidates in slot order, as a scan would read them; an order comes through a cursor (index_cursor),
 * which the output stops once no later row can enter the result. Given a
 * range of k rows and a walk in another order expected to read
 * keep * rows / k of them, the cheaper is taken. Returns 1 when one is. */
/* col @@ query: the rows a text index finds for the query, a superset of
 * the matches, into index_slots in slot order, each once. 0 when the
 * index cannot narrow them. */
static int index_text_slots(db_stmt_t *s, db_index_t *ix, db_expr_t *match, size_t range,
                            size_t *count, int *exact)
{
    db_value_t query;
    size_t n, i, k;
    int found;
    *exact = 0;
    if (!run_operand(s, match->left->next, s->text_query_program, &query)) return 0;
    /* @@ with NULL keeps no row. */
    if (query.type == DB_NULL) {
        *count = 0;
        *exact = s->range_index_decides;
        return 1;
    }
    if (match->op != OP_TS_MATCH) {
        /* A JSONB index's candidates, in slot order already. */
        if (!db_json_candidates(s, ix, match->op, &query, count, &found)) return 0;
        *exact = found && s->range_index_decides;
        return 1;
    }
    /* Under ORDER BY the key ascending, the first rows in key order. */
    if (!db_text_candidates(s, ix, &query, &n, &found,
                            !s->filter_text && s->key_order_plan > 0 && s->keep && s->range_index_decides ? s->keep : DB_NONE,
                            range))
        return 0;
    *exact = found && s->range_index_decides;
    /* Documents in key order are often rows in slot order already. */
    for (i = 1; i < n && s->index_slots[i - 1] < s->index_slots[i]; i++) {}
    k = n;
    if (i < n) {
        sort_slots(s->db, s->index_slots, n);
        for (i = k = 0; i < n; i++)
            if (!k || s->index_slots[k - 1] != s->index_slots[i]) s->index_slots[k++] = s->index_slots[i];
    }
    *count = k;
    return 1;
}

/* Intersect complete, sorted slot lists, overwriting only the
 * consumed prefix. Never truncate either stream at LIMIT. */
static size_t intersect_slots(size_t *out, size_t count, const size_t *other, size_t n)
{
    size_t i, j, kept;
    i = j = kept = 0;
    while (i < count && j < n) {
        if (out[i] < other[j]) i++;
        else if (other[j] < out[i]) j++;
        else {
            out[kept++] = out[i++];
            j++;
        }
    }
    return kept;
}

/* The first probe is already in slot order. Use one bit per slot between
 * its extremes when the words fit the cost of a second slot list. A small
 * floor keeps a handful of scattered candidates cheap on a broad point
 * query. A failed optional allocation leaves the old list path available. */
static ds_bitset_t *slot_mask(db_stmt_t *s, size_t count, size_t budget)
{
    size_t span, words;
    db_status_t saved;
    ds_bitset_t *mask;
    span = s->index_slots[count - 1] - s->index_slots[0];
    if (span == DB_NONE) return NULL;
    words = span / (CHAR_BIT * sizeof(unsigned long)) + 1;
    if (words > budget / sizeof(unsigned long) ||
        words > db_memory_room(s->db) / sizeof(unsigned long)) return NULL;
    saved = s->db->allocation_error;
    mask = ds_bitset_create(span + 1, &s->db->context);
    if (!mask) s->db->allocation_error = saved;
    return mask;
}

/* Compact only after the second probe completes. The first list supplies
 * order and uniqueness, including when a changed point replaces a hit. */
static db_status_t intersect_mask(db_stmt_t *s, size_t n, ds_bitset_t *mask, size_t *count)
{
    size_t base, i, kept;
    base = s->index_slots[0];
    for (i = kept = 0; i < n; ++i) {
        if (DB_INTERRUPTED(s->db)) return DB_CANCELLED;
        if (ds_bitset_test(mask, s->index_slots[i] - base))
            s->index_slots[kept++] = s->index_slots[i];
    }
    *count = kept;
    return DB_OK;
}

/* Mark current pairs only. DB_DONE keeps the text prefix unchanged for
 * the sorted-list fallback. Never convert cancellation into a new probe. */
static db_status_t mark_range(db_stmt_t *s, size_t first, size_t end, size_t *count)
{
    db_index_cursor_t cursor;
    ds_bitset_t *mask;
    db_status_t status;
    size_t pos, base;
    int got;
    mask = slot_mask(s, *count, (end - first) * sizeof(size_t));
    if (!mask) return DB_DONE;
    base = s->index_slots[0];
    db_index_cursor_open(s->range_index, &cursor, first, end, 0, 1);
    while ((got = db_index_cursor_next(s->table, s->range_index, &cursor, &pos)) > 0) {
        if (DB_INTERRUPTED(s->db)) {
            ds_bitset_destroy(mask);
            return DB_CANCELLED;
        }
        if (pos >= base && pos - base < mask->num_bits) ds_bitset_set(mask, pos - base);
    }
    status = got < 0 ? DB_DONE : intersect_mask(s, *count, mask, count);
    ds_bitset_destroy(mask);
    return status;
}

/* candidate_budget: one source may supply at most that many rows. Over
 * it the source is turned away, the first such one is reported, and the
 * statement reads the table or a cheaper source instead. Every list is
 * rechecked by the WHERE, so turning one away never changes an answer. */
static int over_budget(db_stmt_t *s, int source, size_t rows)
{
    size_t budget;
    budget = (size_t)s->db->settings[DB_SETTING_CANDIDATE_BUDGET];
    if (!budget || rows <= budget) return 0;
    if (!s->search_stats.budget_source) {
        s->search_stats.budget_source = source;
        s->search_stats.budget_rows = rows;
    }
    return 1;
}

/* A small complete set can be cheaper to recheck than the next index
 * is to probe. Never derive this bound from the page size or OFFSET. */
#define MAX_DIRECT_RECHECK 16

typedef struct spatial_probe {
    db_spatial_window_t window;
    enum { POINT_UNREAD, POINT_DECODED, POINT_UNAVAILABLE, POINT_ALL, POINT_USED } state;
    size_t small;
} spatial_probe_t;

/* The rows a window query's text search can match at most, from the
 * index's term counts: DB_NONE when they cannot tell. */
static size_t hybrid_text_rows(db_stmt_t *s)
{
    db_value_t query;
    if (!s->filter_text || s->filter_text->op != OP_TS_MATCH || !s->filter_text_index) return DB_NONE;
    if (!run_operand(s, s->filter_text->left->next, s->text_query_program, &query)) {
        if (s->db->error.code != DB_CANCELLED) db_clear_error(s->db);
        return DB_NONE;
    }
    if (query.type == DB_NULL) return 0;
    return db_text_frequency(s, s->filter_text_index, &query);
}

/* What rechecking rows candidates costs, in index entries: each row's
 * WHERE (hybrid_recheck_cost entries), after the point step a list past
 * small rows meets when there is one (stepped): its hits read (a cold
 * tree's build among them), then the share of the rows it leaves; with
 * hybrid_point_step cost (by_cost: the tree is cold) only when that is
 * the cheaper. */
static double hybrid_recheck(double rows, double row_cost, int stepped, double hits, double share, size_t small,
                             int by_cost)
{
    double direct, step;
    direct = rows * row_cost;
    if (!stepped || rows <= (double)small) return direct;
    step = hits + share * rows * row_cost;
    return by_cost && direct < step ? direct : step;
}

/* The point window's share of the points, from the tree's extent or the
 * one it had (an eighth at least: points cluster, so a small box may
 * still hold many). When no extent tells: an eighth too by cost, so that
 * a list long enough builds the tree a step can then read; every point
 * otherwise (hybrid_point_step always, as before). 1 when the window was
 * not read. */
static double point_share(db_stmt_t *s, const spatial_probe_t *probe, int by_cost)
{
    double share;
    if (probe->state != POINT_DECODED) return 1.0;
    share = db_spatial_share(s, &probe->window);
    if (share < 0.0 && !by_cost) return 1.0;
    return share < 0.125 ? 0.125 : share;
}

/* What a point step reads before its list's rows are rechecked, in index
 * entries: the window's share of the points, after building the tree
 * when it is cold (every point read, less what earlier steps the build
 * kept from saving: rent until the rent paid reaches the price, then
 * buy, which costs at most twice what knowing the future would). */
static double point_hits(db_stmt_t *s, double share, double live)
{
    double build;
    if (db_spatial_built(s)) return share * live;
    build = live - s->spatial_index->space_missed;
    return share * live + (build > 0.0 ? build : 0.0);
}

/* The candidate list a ranged window query reads, by what each costs in
 * index entries read: the range's entries, the text posting's (its
 * length from the index's term counts) or both, then the rows they
 * leave to recheck (the two lists' overlap between independent and
 * nested). A list
 * past the point trial's size meets a point step, unless the window
 * holds every point: when a warm tree tells, the window's share of the
 * points' extent is the share of the points it reads and of the rows it
 * leaves (an eighth at least: points cluster, so a small box may still
 * hold many); otherwise it may read every point and leave every row.
 * HYBRID_AUTO when the posting's length is not known: the usual rules
 * choose. */
static int hybrid_by_cost(db_stmt_t *s, spatial_probe_t *probe, size_t range, size_t live)
{
    size_t df;
    double row_cost, share, hits, overlap, cost_range, cost_text, cost_both;
    int stepped, by_cost;
    df = hybrid_text_rows(s);
    if (df == DB_NONE) return HYBRID_AUTO;
    row_cost = (double)s->db->settings[DB_SETTING_HYBRID_RECHECK_COST];
    stepped = s->spatial_index && probe->state != POINT_ALL && probe->state != POINT_UNAVAILABLE;
    by_cost = stepped && s->db->settings[DB_SETTING_HYBRID_POINT_STEP] == POINT_STEP_COST;
    share = stepped ? point_share(s, probe, by_cost) : 1.0;
    hits = by_cost ? point_hits(s, share, (double)live) : share * (double)live;
    /* Between independent lists and one inside the other: the
     * geometric mean of the two, since terms and prices correlate. */
    overlap = live ? sqrt((double)df * (double)range / (double)live * (double)(df < range ? df : range)) : 0.0;
    cost_range = (double)range + hybrid_recheck((double)range, row_cost, stepped, hits, share, probe->small, by_cost);
    cost_text = (double)df + hybrid_recheck((double)df, row_cost, stepped, hits, share, probe->small, by_cost);
    cost_both = (double)df + (double)range +
                hybrid_recheck(overlap, row_cost, stepped, hits, share, probe->small, by_cost);
    if (cost_both < cost_text && cost_both < cost_range) return HYBRID_INTERSECT;
    return cost_text <= cost_range ? HYBRID_TEXT : HYBRID_RANGE;
}

/* hybrid_candidates where a window query's range and text search decide
 * its candidates (auto elsewhere). */
static int hybrid_forced(const db_stmt_t *s)
{
    if (!s->filter_text || !s->db->settings[DB_SETTING_HYBRID_SEARCH] || s->key_order_plan || s->order_index)
        return HYBRID_AUTO;
    return (int)s->db->settings[DB_SETTING_HYBRID_CANDIDATES];
}

/* Probe selective ranges alone. For broader ranges the text index can
 * serve alone, or in conjunction with a reasonably sized ordered range.
 * A failed attempt to grow leaves the complete text prefix intact.
 * forced: HYBRID_TEXT or HYBRID_INTERSECT, or HYBRID_AUTO to choose. */
static db_status_t hybrid_slots(db_stmt_t *s, int ranged, size_t first, size_t end, size_t live, int forced)
{
    size_t n, range, total;
    int exact, both;
    db_status_t status;
    db_search_stats_t *stats;
    stats = &s->search_stats;
    range = ranged ? end - first : live;
    if (ranged) stats->range_candidates = range;
    if (ranged && range <= 16 && !forced) return DB_DONE;
    if (!index_text_slots(s, s->filter_text_index, s->filter_text,
                          ranged && range <= live / 3 + 16 && !forced ? range : DB_NONE, &n, &exact))
        return s->db->error.code == DB_CANCELLED ? DB_CANCELLED : DB_DONE;
    stats->text_candidates = n;
    if (over_budget(s, DB_SOURCE_TEXT, n)) return DB_DONE;
    /* A much smaller range is cheaper than carrying a broad posting. */
    if (ranged && range < n / 4 && range <= live / 3 + 16 && !forced) return DB_DONE;
    both = forced ? forced == HYBRID_INTERSECT : range <= live / 3 + 16 && range / 4 <= n;
    if (ranged && n && both && range <= DB_NONE / sizeof(size_t) - n) {
        total = n;
        status = mark_range(s, first, end, &n);
        if (status == DB_CANCELLED) return status;
        if (status == DB_OK) stats->range_used = 1;
        else if (db_index_order_slots(s->db, s->table, s->range_index, first, end, &s->index_slots,
                                      &s->index_capacity, &total) == DB_OK) {
            if (total - n > 1) sort_slots(s->db, s->index_slots + n, total - n);
            n = intersect_slots(s->index_slots, n, s->index_slots + n, total - n);
            stats->range_used = 1;
        } else db_clear_error(s->db);
    }
    stats->text_used = 1;
    stats->candidates = n;
    s->probe_slots = s->index_slots;
    s->probe_count = n;
    s->range_active = 1;
    s->probe_exact = 0;
    return DB_OK;
}

/* The query's point window, and whether a warm tree's extent shows it
 * holds every point (checked when covers). */
static db_status_t spatial_window(db_stmt_t *s, spatial_probe_t *probe, int covers)
{
    db_value_t value;
    if (!run_operand(s, s->spatial_window, s->spatial_program, &value) ||
        !db_spatial_decode(s, &value, &probe->window) ||
        (s->spatial_radius &&
         (!run_operand(s, s->spatial_radius, s->spatial_radius_program, &value) ||
          !db_spatial_expand(&probe->window, &value)))) {
        if (s->db->error.code == DB_CANCELLED) return DB_CANCELLED;
        db_clear_error(s->db);
        probe->state = POINT_UNAVAILABLE;
        return DB_OK;
    }
    probe->state = covers && db_spatial_covers_all(s, &probe->window) ? POINT_ALL : POINT_DECODED;
    return DB_OK;
}

/* A bounded probe starts with no other candidates. On overflow discard
 * the entire prefix and let the usual plan intersect complete lists. */
static db_status_t spatial_access(db_stmt_t *s, int *taken, spatial_probe_t *probe, size_t limit)
{
    size_t direct[DB_HYBRID_PROBE_MAX];
    db_spatial_result_t hits;
    size_t *slots, n, kept, budget;
    db_status_t status;
    if (*taken) {
        size_t recheck;
        recheck = (size_t)s->db->settings[DB_SETTING_HYBRID_SPATIAL_RECHECK_ROWS];
        /* start_index_access supplied a complete slot list, not top-k.
         * On a tiny list it is cheaper to evaluate the full WHERE than
         * to build a cold tree or materialize all hits in a wide window.
         * Do not turn a probe that decides its range into a spatial hit. */
        if (recheck && s->range_active && s->probe_count && s->probe_count <= recheck) {
            s->probe_exact = 0;
            return DB_OK;
        }
    }
    if (probe->state == POINT_UNREAD) {
        status = spatial_window(s, probe, limit != 0);
        if (status != DB_OK || probe->state != POINT_DECODED) return status;
    }
    if (*taken && !limit && s->db->settings[DB_SETTING_HYBRID_POINT_STEP] == POINT_STEP_COST) {
        /* A complete list meets a cold tree's window only when building
         * the tree, reading the window and the rows the step leaves cost
         * less than rechecking every row (never on an unknown share). A
         * built tree's step is cheap: always taken. */
        double live, rows, share, row_cost;
        live = (double)(ds_vec_size(&s->table->rows) - s->table->holes);
        rows = (double)s->probe_count;
        row_cost = (double)s->db->settings[DB_SETTING_HYBRID_RECHECK_COST];
        share = point_share(s, probe, 1);
        if (db_spatial_built(s)) s->spatial_index->space_missed = 0.0;
        if (point_hits(s, share, live) + share * rows * row_cost >= rows * row_cost) {
            /* What a built tree's step would have saved counts toward
             * building it. */
            double saved;
            saved = rows * row_cost - share * (live + rows * row_cost);
            if (!db_spatial_built(s) && saved > 0.0) s->spatial_index->space_missed += saved;
            s->probe_exact = 0;
            return DB_OK;
        }
        s->spatial_index->space_missed = 0.0;
    }
    if (limit) {
        size_t cap;
        cap = (size_t)s->db->settings[DB_SETTING_HYBRID_PROBE_LIMIT];
        if (!cap) return DB_OK;  /* Still allow the extent check above. */
        if (limit > cap) limit = cap;
    }
    memset(&hits, 0, sizeof(hits));
    ds_vec_init(&hits.slots, sizeof(size_t), &s->db->context);
    if (limit) {
        hits.bounded = direct;
        hits.limit = limit;
    } else if (*taken) {
        budget = s->probe_count * sizeof(size_t);
        hits.base = s->index_slots[0];
        hits.mask = slot_mask(s, s->probe_count, budget < 4096 ? 4096 : budget);
    }
    status = DB_OK;
    if (!db_spatial_candidates(s, &probe->window, &hits)) {
        if (s->db->error.code == DB_CANCELLED) status = DB_CANCELLED;
        else db_clear_error(s->db);
        if (hits.mask) ds_bitset_destroy(hits.mask);
        ds_vec_destroy(&hits.slots);
        return status;
    }
    slots = limit ? direct : (size_t *)ds_vec_data(&hits.slots);
    n = hits.count;
    if (over_budget(s, DB_SOURCE_POINT, n)) {
        /* Keep any earlier list; the WHERE still tests the point. */
        if (hits.mask) ds_bitset_destroy(hits.mask);
        ds_vec_destroy(&hits.slots);
        probe->state = POINT_UNAVAILABLE;
        return DB_OK;
    }
    if (!hits.mask && n > 1) sort_slots(s->db, slots, n);
    if (hits.mask) {
        kept = 0;
        if (n) status = intersect_mask(s, s->probe_count, hits.mask, &kept);
        ds_bitset_destroy(hits.mask);
        if (status != DB_OK) {
            ds_vec_destroy(&hits.slots);
            return status;
        }
    } else if (*taken) kept = intersect_slots(s->index_slots, s->probe_count, slots, n);
    else {
        if (s->index_capacity < n) {
            size_t *p;
            p = (size_t *)db_alloc(s->db, n * sizeof(*p));
            if (!p) {
                ds_vec_destroy(&hits.slots);
                db_clear_error(s->db);
                return DB_OK;
            }
            db_free(s->db, s->index_slots);
            s->index_slots = p;
            s->index_capacity = n;
        }
        kept = n;
        if (n) memcpy(s->index_slots, slots, n * sizeof(*slots));
    }
    ds_vec_destroy(&hits.slots);
    probe->state = POINT_USED;
    s->search_stats.spatial_used = 1;
    s->search_stats.spatial_candidates = n;
    s->search_stats.candidates = kept;
    s->probe_count = kept;
    s->probe_slots = s->index_slots;
    s->range_active = 1;
    s->probe_exact = 0;
    *taken = 1;
    return DB_OK;
}

/* The ordered read's cursor over a window of the order index: a prefix
 * range's (EP01) reads the column after its equalities in order, its
 * NULLs ending inside the window where its NULL bound does; ORDER BY one
 * of the equalities' columns, the same in every pair, any order. */
static void order_cursor(db_stmt_t *s, size_t first, size_t end)
{
    db_value_t bounds[DSADB_ORDER_KEYS_MAX];
    size_t prefix, values;
    int null, same;
    prefix = s->order_index == s->range_index ? DB_RANGE_PREFIX(s) : 0;
    if (!prefix) {
        db_index_cursor_open(s->order_index, &s->icursor, first, end, s->index_order_plan < 0, s->index_nulls_first);
        return;
    }
    if (!s->rare->order_next || !prefix_values(s, s->order_index, bounds, &null, &same) || null) {
        db_index_cursor_open_at(s->order_index, &s->icursor, first, first, end, 0, 1, 1);
        return;
    }
    db_value_clear(&bounds[prefix]);
    values = db_index_order_find_prefix(s->order_index, bounds, prefix + 1, 1, 0);
    db_index_cursor_open_at(s->order_index, &s->icursor, first, values, end, s->index_order_plan < 0,
                            s->index_nulls_first, (int)prefix + 1);
}

static db_status_t start_index_access(db_stmt_t *s, int *taken, spatial_probe_t *probe)
{
    size_t first, end, live, k, n, order_first, order_end, limit;
    int ranged, ordered, exact, order_exact, forced, chosen;
    db_status_t status;
    *taken = 0;
    chosen = HYBRID_AUTO;
    s->index_cursor = 0;
    s->range_active = s->probe_exact = 0;
    s->probe_count = 0;
    if (s->table->disk) return DB_OK;
    forced = hybrid_forced(s);
    if (forced == HYBRID_SCAN) return DB_OK;
    live = ds_vec_size(&s->table->rows) - s->table->holes;
    first = end = 0;
    exact = order_exact = 0;
    if (s->windowed && s->spatial_index && s->range_index &&
        s->db->settings[DB_SETTING_HYBRID_SEARCH] && live >= 1024) {
        probe->small = live / 256;
        if (probe->small > MAX_DIRECT_RECHECK) probe->small = MAX_DIRECT_RECHECK;
    }
    if (s->range_in) {
        /* An IN list's rows, gathered now into index_slots. */
        ranged = index_in_slots(s, live, &k, &exact);
        if (ranged && over_budget(s, DB_SOURCE_IN, k)) ranged = exact = 0;
        if (!ranged) k = live;
    } else {
        ranged = s->range_index && !s->range_text &&
                 index_window(s, s->range_index, &first, &end, &exact);
        exact = exact && s->range_index_decides;
        if (ranged && over_budget(s, DB_SOURCE_RANGE, end - first)) ranged = exact = 0;
        k = ranged ? end - first : live;
        /* The ordered view gives a cheap upper bound before fetching
         * slots. Avoid a point trial against an already narrow range. */
        /* A forced list still learns that the box holds every point. */
        if (forced && probe->small && db_spatial_warm(s)) {
            status = spatial_window(s, probe, 1);
            if (status != DB_OK) return status;
        }
        if (probe->small && k > probe->small && !forced && db_spatial_warm(s)) {
            limit = k / 32;
            if (!limit) limit = 1;
            if (limit > live / 256) limit = live / 256;
            status = spatial_access(s, taken, probe, limit);
            if (status != DB_OK || *taken) {
                if (ranged) s->search_stats.range_candidates = k;
                return status;
            }
        }
        if (s->range_text) {
            ranged = index_text_slots(s, s->range_index, s->range_text, DB_NONE, &k, &exact);
            if (!ranged && s->db->error.code == DB_CANCELLED) return DB_CANCELLED;
            if (ranged && over_budget(s, DB_SOURCE_TEXT, k)) ranged = exact = 0;
            if (!ranged) k = live;
        }
    }
    /* When the entire table is in the box, a very selective ordered
     * range can go straight to recheck without fetching a posting. */
    if (s->filter_text && s->db->settings[DB_SETTING_HYBRID_SEARCH] && forced != HYBRID_RANGE &&
        !s->key_order_plan && !s->order_index) {
        chosen = forced;
        /* On a small table the lists cost little whichever is read: the
         * rules below choose, as the point trial waits for 1,024 rows. */
        if (!chosen && ranged && !s->range_in && !s->range_text && live >= 1024) {
            /* The point window's share of the points, when a warm tree
             * tells (the trial above may have read it), where the trial
             * would run: a window query over 1,024 rows or more. */
            if (probe->state == POINT_UNREAD && probe->small && s->spatial_index) {
                status = spatial_window(s, probe, db_spatial_warm(s));
                if (status != DB_OK) return status;
            }
            chosen = hybrid_by_cost(s, probe, k, live);
            if (s->db->error.code == DB_CANCELLED) return DB_CANCELLED;
        }
    }
    if (s->filter_text && s->db->settings[DB_SETTING_HYBRID_SEARCH] && forced != HYBRID_RANGE &&
        chosen != HYBRID_RANGE && (chosen || !(probe->state == POINT_ALL && k <= 128 && k <= live / 128)) &&
        !s->key_order_plan && !s->order_index) {
        status = hybrid_slots(s, ranged, first, end, live, chosen);
        if (status != DB_DONE) {
            *taken = status == DB_OK;
            return status;
        }
    }
    ordered = s->keep && s->order_index != NULL;
    /* Without a row limit too, a range of the order index read through
     * it (a window of at most a third of the rows), where ORDER BY is its
     * one key alone: its rows come in that order, so none is sorted after
     * (order_done, below). */
    if (!ordered && s->order_index && ranged && s->order_index == s->range_index && !s->range_in &&
        !s->range_text && k <= live / 3 + 16 && ds_vec_size(&s->order) == 1 && !s->distinct &&
        !s->sorted_distinct && !s->windowed && !s->grouped && !s->percent && !s->with_ties && !s->offset)
        ordered = 1;
    if (ordered && ranged && (s->order_index != s->range_index || s->range_in || s->range_text) &&
        ((double)k * (double)k < (double)s->keep * (double)live || (s->range_text && exact)))
        ordered = 0;
    if (ordered) {
        if (ranged && s->order_index == s->range_index && !s->range_in && !s->range_text) {
            order_first = first;
            order_end = end;
            order_exact = exact;
        } else if (!index_window(s, s->order_index, &order_first, &order_end, &order_exact)) ordered = 0;
        else order_exact = !s->where;
    }
    if (ordered) {
        order_cursor(s, order_first, order_end);
        s->index_cursor = 1;
        s->key_cursor = s->index_order_plan;
        s->range_active = 0;
        s->probe_count = 0;
        /* Rows inside exact bounds pass a WHERE the bounds decide. */
        s->probe_exact = order_exact && s->where;
        s->order_done = ds_vec_size(&s->order) == 1 && !s->distinct && !s->sorted_distinct && !s->windowed &&
                        !s->grouped && !s->percent && !s->with_ties;
        *taken = 1;
        return DB_OK;
    }
    if (!ranged) return DB_OK;
    /* The primary key order walks fewer rows, or the range holds much of
     * the table, which a scan reads faster in slot order. */
    /* Exact text candidates need no row read to judge: sorting them for a
     * row limit costs less than walking rows in key order. */
    if (s->key_order_plan && s->keep && (double)k * (double)k >= (double)s->keep * (double)live &&
        !(s->range_text && exact)) return DB_OK;
    /* A scan reads much of a table faster in slot order; a text search's
     * candidates are each judged as a scan would, so fewer is cheaper. */
    /* A proven vector filter interval avoids interpreting a long IN
     * list on every row. The candidate budget still takes precedence. */
    if (k > live / 3 + 16 && !s->range_text && forced != HYBRID_RANGE &&
        !(exact && s->distance_order && !s->range_in && s->where && s->where->op == OP_IN)) return DB_OK;
    n = k;
    if (!s->range_in && !s->range_text) {
        n = 0;
        status = db_index_order_slots(s->db, s->table, s->range_index, first, end, &s->index_slots,
                                      &s->index_capacity, &n);
        if (status != DB_OK) {
            db_clear_error(s->db);
            return DB_OK;
        }
        sort_slots(s->db, s->index_slots, n);
    }
    if (s->range_text) {
        s->search_stats.text_used = 1;
        s->search_stats.text_candidates = n;
    } else {
        s->search_stats.range_used = 1;
        s->search_stats.range_candidates = n;
    }
    s->search_stats.candidates = n;
    s->probe_slots = s->index_slots;
    s->probe_count = n;
    s->range_active = 1;
    s->probe_exact = exact;
    *taken = 1;
    return DB_OK;
}

/* The query box is valid only for this execution. A rebind, snapshot
 * change or retry must reconsider both the bounds and the candidate cost. */
static db_status_t start_search_access(db_stmt_t *s, int *taken)
{
    spatial_probe_t probe;
    db_status_t status;
    probe.state = POINT_UNREAD;
    probe.small = 0;
    if (s->spatial_index) s->range_active = s->probe_exact = 0;
    if (s->range_index || s->order_index) {
        status = start_index_access(s, taken, &probe);
        if (status != DB_OK) return status;
    }
    if (hybrid_forced(s) == HYBRID_SCAN) return DB_OK;
    if (!s->spatial_index || !s->db->settings[DB_SETTING_HYBRID_SEARCH] ||
        probe.state == POINT_UNAVAILABLE || probe.state == POINT_USED) return DB_OK;
    if (*taken && (!s->range_active || s->probe_count <= probe.small)) return DB_OK;
    if (probe.state == POINT_ALL) {
        /* All candidate slots are point hits. With no prior list the
         * ordinary scan already supplies every row in slot order. */
        if (*taken) {
            s->search_stats.spatial_used = 1;
            s->search_stats.spatial_candidates = ds_vec_size(&s->table->rows) - s->table->holes;
            s->probe_exact = 0;
        }
        return DB_OK;
    }
    return spatial_access(s, taken, &probe, 0);
}

/* The rows a period index offers for [period_low, period_high]; the
 * scan stays whole when the values are of another type, the tree cannot
 * be had, or it offers over half the rows or the candidate budget. */
static db_status_t period_access(db_stmt_t *s, int *taken)
{
    const db_column_t *col;
    db_value_t low, high;
    size_t n, k, i, live;
    if (s->pushed_active) {
        s->range_active = s->probe_exact = 0;
        s->probe_count = 0;
        s->pushed_active = 0;
    }
    if (!s->table || s->table->disk) return DB_OK;
    col = (const db_column_t *)ds_vec_at(&s->table->columns, s->rare->period_index->columns[0]);
    if (!run_operand(s, s->rare->period_low, NULL, &low) || !run_operand(s, s->rare->period_high, NULL, &high)) {
        db_clear_error(s->db);
        return DB_OK;
    }
    live = ds_vec_size(&s->table->rows) - s->table->holes;
    n = 0;
    if (low.type == DB_NULL || high.type == DB_NULL) {
        /* No row's period meets NULL: nothing to read. */
    } else {
        if (low.type != col->type || high.type != col->type) return DB_OK;
        if (db_compare_values(&low, &high) > 0) {
            db_value_t swap;
            swap = low; low = high; high = swap;
        }
        if (!db_period_candidates(s, s->table, s->rare->period_index, &low, &high, live / 2 + 16, &s->index_slots,
                                  &s->index_capacity, &n)) return DB_OK;
    }
    s->search_stats.period_candidates = n;
    if (over_budget(s, DB_SOURCE_PERIOD, n)) return DB_OK;
    sort_slots(s->db, s->index_slots, n);
    for (i = k = 0; i < n; i++)
        if (!k || s->index_slots[k - 1] != s->index_slots[i]) s->index_slots[k++] = s->index_slots[i];
    s->probe_slots = s->index_slots;
    s->probe_count = k;
    s->range_active = 1;
    s->probe_exact = 0;
    s->pushed_active = 1;
    s->search_stats.period_used = 1;
    s->search_stats.candidates = k;
    if (s->profile) {
        s->profile->access = "period index";
        s->profile->candidates = k;
    }
    *taken = 1;
    return DB_OK;
}

/* A derived query's arm given pushed values (db_pushdown_t): the rows
 * that hold one, from the table's key or an ordered index on the column,
 * as candidates in slot order; every one still meets the arm's WHERE.
 * Values of another type than a key's, or that an index cannot compare,
 * leave the scan whole, as do more candidates than `limit` (DB_NONE:
 * half the rows). */
static db_status_t pushed_access(db_stmt_t *s, int *taken, size_t limit)
{
    db_table_t *t;
    db_index_t *ix;
    const db_column_t *col;
    const db_value_t *v;
    size_t i, j, n, k, first, end, slot, live;
    if (s->pushed_active) {
        s->range_active = s->probe_exact = 0;
        s->probe_count = 0;
        s->pushed_active = 0;
    }
    t = s->table;
    if ((!s->pushed_count && !s->pushed_has_after && !s->pushed_range) || !t || t->disk) return DB_OK;
    live = ds_vec_size(&t->rows) - t->holes;
    if (limit == DB_NONE || limit > live / 2 + 16) limit = live / 2 + 16;
    if (s->pushed_count > limit) return DB_OK;
    n = 0;
    if (s->pushed_range) {
        /* The rows between pushed bounds: from an ordered index on the
         * column, or an INTEGER key's values one by one when they are few. */
        const db_value_t *lower, *upper;
        lower = s->pushed_range & DB_PUSHED_LOWER ? &s->pushed_values[0] : NULL;
        upper = s->pushed_range & DB_PUSHED_UPPER ? &s->pushed_values[1] : NULL;
        if ((lower && !view_bound(t, s->pushed_column, lower)) || (upper && !view_bound(t, s->pushed_column, upper)))
            return DB_OK;
        col = (const db_column_t *)ds_vec_at(&t->columns, s->pushed_column);
        for (ix = NULL, j = 0; j < ds_vec_size(&t->indexes); j++) {
            ix = *(db_index_t **)ds_vec_at(&t->indexes, j);
            if (ix->count && ix->columns[0] == s->pushed_column && DB_MAP_KIND(ix->options.order) != DB_ORDER_NONE)
                break;
            ix = NULL;
        }
        if ((lower && lower->type == DB_NULL) || (upper && upper->type == DB_NULL)) {
            /* A comparison with NULL holds of no row. */
        } else if (ix) {
            if (db_index_order_ready(s->db, t, ix) != DB_OK) {
                db_clear_error(s->db);
                return DB_OK;
            }
            first = lower ? db_index_order_find(ix, lower, (s->pushed_range & DB_PUSHED_LOWER_OPEN) != 0, 0) : 0;
            end = upper ? db_index_order_find(ix, upper, (s->pushed_range & DB_PUSHED_UPPER_OPEN) != 0, 1) :
                  db_index_order_size(ix);
            if (end > db_index_order_size(ix)) end = db_index_order_size(ix);
            if (first < end) {
                if (end - first > limit) return DB_OK;
                if (db_index_order_slots(s->db, t, ix, first, end, &s->index_slots, &s->index_capacity, &n) !=
                    DB_OK) {
                    db_clear_error(s->db);
                    return DB_OK;
                }
            }
        } else if (t->primary == s->pushed_column && col->type == DB_INTEGER && lower && upper &&
                   lower->type == DB_INTEGER && upper->type == DB_INTEGER) {
            long from, to, key;
            from = lower->u.basic.integer + ((s->pushed_range & DB_PUSHED_LOWER_OPEN) ? 1 : 0);
            to = upper->u.basic.integer - ((s->pushed_range & DB_PUSHED_UPPER_OPEN) ? 1 : 0);
            if (from <= to) {
                if ((unsigned long)(to - from) >= limit) return DB_OK;
                if (s->index_capacity < (size_t)(to - from) + 1) {
                    size_t *grown;
                    grown = (size_t *)db_alloc(s->db, ((size_t)(to - from) + 1) * sizeof(size_t));
                    if (!grown) { db_clear_error(s->db); return DB_OK; }
                    db_free(s->db, s->index_slots);
                    s->index_slots = grown;
                    s->index_capacity = (size_t)(to - from) + 1;
                }
                for (key = from;; key++) {
                    db_value_t probe;
                    db_value_clear(&probe);
                    probe.type = DB_INTEGER;
                    probe.u.basic.integer = key;
                    slot = probe_slot(s, &probe);
                    if (slot != DB_NONE) s->index_slots[n++] = slot;
                    if (key == to) break;
                }
            }
        } else return DB_OK;
    } else if (!s->pushed_count) {
        /* Rows whose column is above a bound, from an ordered index. */
        for (ix = NULL, j = 0; j < ds_vec_size(&t->indexes); j++) {
            ix = *(db_index_t **)ds_vec_at(&t->indexes, j);
            if (ix->count && ix->columns[0] == s->pushed_after_column &&
                DB_MAP_KIND(ix->options.order) != DB_ORDER_NONE) break;
            ix = NULL;
        }
        if (!ix || !view_bound(t, s->pushed_after_column, &s->pushed_after)) return DB_OK;
        col = (const db_column_t *)ds_vec_at(&t->columns, s->pushed_after_column);
        if (db_index_order_ready(s->db, t, ix) != DB_OK) {
            db_clear_error(s->db);
            return DB_OK;
        }
        first = db_index_order_find(ix, &s->pushed_after, s->pushed_after.type == col->type, 0);
        end = db_index_order_size(ix);
        if (first > end) first = end;
        if (end - first > limit) return DB_OK;
        if (db_index_order_slots(s->db, t, ix, first, end, &s->index_slots, &s->index_capacity, &n) != DB_OK) {
            db_clear_error(s->db);
            return DB_OK;
        }
    } else if (t->primary == s->pushed_column) {
        col = (const db_column_t *)ds_vec_at(&t->columns, s->pushed_column);
        for (i = 0; i < s->pushed_count; i++)
            if (s->pushed_values[i].type != DB_NULL && (s->pushed_values[i].type != col->type ||
                (s->pushed_values[i].type == DB_TEXT && s->pushed_values[i].zone))) return DB_OK;
        if (s->index_capacity < s->pushed_count) {
            size_t *grown;
            grown = (size_t *)db_alloc(s->db, s->pushed_count * sizeof(size_t));
            if (!grown) { db_clear_error(s->db); return DB_OK; }
            db_free(s->db, s->index_slots);
            s->index_slots = grown;
            s->index_capacity = s->pushed_count;
        }
        for (i = 0; i < s->pushed_count; i++) {
            slot = probe_slot(s, &s->pushed_values[i]);
            if (slot != DB_NONE) s->index_slots[n++] = slot;
        }
    } else {
        for (ix = NULL, j = 0; j < ds_vec_size(&t->indexes); j++) {
            ix = *(db_index_t **)ds_vec_at(&t->indexes, j);
            if (ix->count && ix->columns[0] == s->pushed_column && DB_MAP_KIND(ix->options.order) != DB_ORDER_NONE)
                break;
            ix = NULL;
        }
        if (!ix) return DB_OK;
        for (i = 0; i < s->pushed_count; i++)
            if (!view_bound(t, s->pushed_column, &s->pushed_values[i])) return DB_OK;
        if (db_index_order_ready(s->db, t, ix) != DB_OK) {
            db_clear_error(s->db);
            return DB_OK;
        }
        for (i = 0; i < s->pushed_count; i++) {
            v = &s->pushed_values[i];
            if (v->type == DB_NULL) continue;
            first = db_index_order_find(ix, v, 0, 0);
            end = db_index_order_find(ix, v, 0, 1);
            if (n + (end - first) > limit) return DB_OK;
            if (db_index_order_slots(s->db, t, ix, first, end, &s->index_slots, &s->index_capacity, &n) != DB_OK) {
                db_clear_error(s->db);
                return DB_OK;
            }
        }
    }
    sort_slots(s->db, s->index_slots, n);
    for (i = k = 0; i < n; i++)
        if (!k || s->index_slots[k - 1] != s->index_slots[i]) s->index_slots[k++] = s->index_slots[i];
    if (!s->key_range) s->probe_slots = s->index_slots;
    else if (k) {
        /* A key range's statement owns probe_slots, which a reset frees. */
        if (!reserve_key_slots(s, k)) return DB_OK;
        memcpy(s->probe_slots, s->index_slots, k * sizeof(size_t));
    }
    s->probe_count = k;
    s->range_active = 1;
    s->probe_exact = 0;
    s->pushed_active = 1;
    if (s->profile) {
        s->profile->access = "pushed key";
        s->profile->candidates = k;
    }
    *taken = 1;
    return DB_OK;
}

/* Match the literal integer interval rule for indexed IN lists at
 * execution too. An unsigned difference handles both INTEGER extremes.
 * Larger spans keep the general cost comparison. This only chooses
 * between access paths. The original predicate is always preserved. */
static int bound_vector_interval(db_stmt_t *s)
{
    const db_expr_t *e;
    const db_column_t *c;
    db_value_t v;
    long lo, hi;
    unsigned long width, i;
    unsigned char seen[512];
    int found;
    if (!s->range_index || !s->range_in || s->in_programs) return 0;
    c = (const db_column_t *)ds_vec_at(&s->table->columns, s->range_index->columns[0]);
    if (c->type != DB_INTEGER) return 0;
    found = 0;
    lo = hi = 0;
    for (e = s->range_in->left->next; e; e = e->next) {
        if (e->op != OP_PARAM && e->op != OP_LITERAL) return 0;
        v = bound_value(s, e);
        if (v.type == DB_NULL) continue;
        if (v.type != DB_INTEGER) return 0;
        if (!found || v.u.basic.integer < lo) lo = v.u.basic.integer;
        if (!found || v.u.basic.integer > hi) hi = v.u.basic.integer;
        found = 1;
    }
    width = (unsigned long)hi - (unsigned long)lo;
    if (!found || width >= sizeof(seen)) return 0;
    memset(seen, 0, sizeof(seen));
    for (e = s->range_in->left->next; e; e = e->next) {
        v = bound_value(s, e);
        if (v.type != DB_NULL) seen[(unsigned long)v.u.basic.integer - (unsigned long)lo] = 1;
    }
    for (i = 0; i <= width; i++) if (!seen[i]) return 0;
    return 1;
}

/* ORDER BY a vector distance LIMIT n through an HNSW index (plan.c's
 * vector_index): the rows the graph finds nearest the query vector are
 * the candidates the top-N weighs, each read and ranked by its exact
 * distance. With a WHERE, the search widens until n of them meet it. The
 * statement reads every row as before when that would weigh a quarter of
 * the graph, when the graph proposes fewer rows than n, when the graph
 * cannot answer the query vector, or when rows it does not hold could
 * rank among the first (NULL vectors under NULLS FIRST, vectors it cannot
 * hold). */
static db_status_t vector_access(db_stmt_t *s, int *taken)
{
    db_index_t *ix;
    const db_order_t *key;
    const db_expr_t *e, *a, *b;
    const db_value_t *row;
    db_row_holder_t held;
    db_value_t query;
    double *values;
    size_t count, window, ef, n, i, passed, live;
    int usable;
    db_status_t status;
    if (s->pushed_active) {
        s->range_active = s->probe_exact = 0;
        s->probe_count = 0;
        s->pushed_active = 0;
    }
    window = s->keep;
    if (!s->db->settings[DB_SETTING_VECTOR_INDEX_SCANS] || !window || !s->table || s->table->disk ||
        (size_t)s->vector_index > ds_vec_size(&s->table->indexes)) return DB_OK;
    ix = *(db_index_t **)ds_vec_at(&s->table->indexes, (size_t)s->vector_index - 1);
    if ((ix->options.method != DB_METHOD_HNSW && ix->options.method != DB_METHOD_IVFFLAT) || ix->count != 1)
        return DB_OK;
    if (bound_vector_interval(s) ||
        !db_vector_graph_cheaper(s, ix, s->index_probe ? s->index_probe : s->range_index, window))
        return DB_OK;
    key = (const db_order_t *)DB_VDATA(&s->order);
    e = key->expr ? key->expr : ((const db_projection_t *)DB_VDATA(&s->projections))[key->slot].expr;
    a = e->left;
    b = e->right ? e->right : a->next;
    query = bound_value(s, a->op == OP_COLUMN ? b : a);
    status = db_vector_numbers(s->db, &query, &values, &count);
    if (status != DB_OK || !values) {
        /* The full read gives a NULL query's ranks and a bad one's error. */
        db_clear_error(s->db);
        return DB_OK;
    }
    status = db_hnsw_ready(s->db, s->table, ix);
    if (status == DB_CANCELLED) {
        db_free(s->db, values);
        return status;
    }
    if (status != DB_OK) {
        db_free(s->db, values);
        db_clear_error(s->db);
        return DB_OK;
    }
    live = db_hnsw_live(ix);
    {
        /* Rows the graph does not hold: NULL vectors rank first under
         * NULLS FIRST, the ascending default; other ones the full read
         * ranks or reports. */
        size_t nulls, odd;
        db_hnsw_excluded(ix, &nulls, &odd);
        if (odd || (nulls && key->nulls_first)) {
            db_free(s->db, values);
            return DB_OK;
        }
    }
    ef = (size_t)s->db->settings[DB_SETTING_HNSW_EF_SEARCH];
    if (ef < window) ef = window;
    passed = 0;
    for (;;) {
        status = db_hnsw_search(s->db, ix, values, count, ef, &s->index_slots, &s->index_capacity, &n, &usable);
        if (status != DB_OK || !usable) break;
        if (!s->predicate) {
            passed = n;
            break;
        }
        for (i = passed = 0; i < n; i++) {
            memset(&held, 0, sizeof(held));
            row = db_row_peek(s->db, s->table, db_slot(s->table, s->index_slots[i]), &held);
            s->left_id = db_slot(s->table, s->index_slots[i])->id;
            status = row ? db_test(s, s->predicate, row) : DB_DONE;
            db_row_holder_release(s->db, &held);
            if (status == DB_ROW) s->index_slots[passed++] = s->index_slots[i];
            else if (status != DB_DONE) {
                db_free(s->db, values);
                return status;
            }
        }
        status = DB_OK;
        if (passed >= window || n < ef || ef >= live / 4) break;
        ef = ef * 2 < live ? ef * 2 : live;
    }
    db_free(s->db, values);
    if (status != DB_OK) {
        db_clear_error(s->db);
        return DB_OK;
    }
    if (!usable || passed < window) return DB_OK;
    sort_slots(s->db, s->index_slots, passed);
    s->probe_slots = s->index_slots;
    s->probe_count = passed;
    s->range_active = 1;
    s->probe_exact = 0;
    s->pushed_active = 1;
    if (s->profile) {
        s->profile->access = "hnsw index";
        s->profile->candidates = passed;
    }
    *taken = 1;
    return DB_OK;
}

/* The values the statement fixes for a column of a FROM derived table,
 * handed to its arms for this materialization (clear: taken back). */
static void push_values(db_stmt_t *s, const db_derived_t *d, int clear)
{
    db_pushdown_t *pd;
    size_t i;
    for (pd = s->pushdown; pd; pd = pd->next) {
        if (pd->derived != d) continue;
        for (i = 0; !clear && i < pd->count; i++) {
            if (pd->values[i]) pd->bound[i] = bound_value(s, pd->values[i]);
            else db_value_clear(&pd->bound[i]);
        }
        for (i = 0; i < pd->arm_count; i++) {
            pd->arms[i]->pushed_values = clear ? NULL : pd->bound;
            pd->arms[i]->pushed_count = clear || pd->range ? 0 : pd->count;
            pd->arms[i]->pushed_range = clear ? 0 : pd->range;
            pd->arms[i]->pushed_column = pd->columns[i];
        }
    }
}

/* Few rows come before join i: the first input is read by its key or a
 * list of keys, and the joins before i probe a key each. */
static int keyed_inputs_few(db_stmt_t *s, size_t i)
{
    db_join_t *join;
    size_t j;
    if (!s->lookup && !s->lookup_row_id && !s->probe_list) return 0;
    for (j = 0; j < i; j++) {
        join = (db_join_t *)ds_vec_at(&s->joins, j);
        if (join->derived || join->probe == DB_NONE || join->hash_column != DB_NONE) return 0;
    }
    return 1;
}

/* Join i's keyed fill costs less than one whole fill, by the rows known
 * once the first input is read: a probe of each arm per row before
 * (every arm taking the key) against reading every arm's rows, in the
 * engines' cost units (engine.c). The first input is a derived table,
 * filled by now, or a table read whole; the joins between probe a key
 * each, as keyed_inputs_few asks. */
static int keyed_inputs_cheap(db_stmt_t *s, size_t i)
{
    db_join_t *join;
    const db_pushdown_t *pd;
    size_t j, before, whole;
    join = (db_join_t *)ds_vec_at(&s->joins, i);
    pd = join->keyed;
    if (!pd || !pd->arm_count || pd->leaves != pd->arm_count) return 0;
    for (j = 0; j < i; j++) {
        db_join_t *other;
        other = (db_join_t *)ds_vec_at(&s->joins, j);
        if (other->derived || other->probe == DB_NONE || other->hash_column != DB_NONE) return 0;
    }
    if (s->left_derived) {
        if (!s->left_derived->ready || !s->left_derived->table) return 0;
        before = ds_vec_size(&s->left_derived->table->rows);
    } else if (s->table && !s->table->disk) before = ds_vec_size(&s->table->rows);
    else return 0;
    whole = 0;
    for (j = 0; j < pd->arm_count; j++) {
        const db_table_t *t;
        t = pd->arms[j]->table;
        if (!t || t->disk) return 0;
        whole += ds_vec_size(&t->rows);
    }
    return db_cost_keyed_join(s->db, (double)before, (double)pd->arm_count, (double)whole);
}

static db_status_t execute_statement(db_stmt_t *stmt)
{
    if (stmt && stmt->explain_only && stmt->kind != ST_SELECT) {
        /* EXPLAIN of INSERT, UPDATE, DELETE or MERGE: its plan, written
         * nothing. */
        db_status_t status;
        restart_cursor(stmt);
        db_clear_error(stmt->db);
        status = batch_create(stmt);
        if (status != DB_OK) return status;
        stmt->position = 0;
        stmt->state = ST_RUNNING;
        return DB_OK;
    }
    if (stmt && stmt->point_columns && stmt->binding_types_valid && stmt->vectors &&
        !stmt->limit_parameter && !stmt->offset_parameter) {
        db_value_t key;
        restart_cursor(stmt);
        db_clear_error(stmt->db);
        if (db_check_usable(stmt->db) != DB_OK) return stmt->db->error.code;
        if (stmt->table->detached)
            return db_fail(stmt->db, DB_STATE, 0, "table is no longer in the catalog; prepare again");
        if (stmt->table->version != stmt->table_version)
            return db_fail(stmt->db, DB_STATE, 0, "table columns changed; prepare again");
        key = bound_value(stmt, stmt->lookup);
        stmt->point_row = resident_point_slot(stmt, &key);
        if (stmt->scan_fallback) return db_execute_at(stmt, NULL);
        if (stmt->db->transaction) stmt->db->txn_queried = 1;
        if (stmt->db->ssi) {
            if (stmt->lookup_row_id) db_ssi_read_table(stmt->db, stmt->table);
            else db_ssi_read_primary(stmt->db, stmt->table, &key);
        }
        stmt->db->readers++;
        stmt->read_guard = 1;
        stmt->state = ST_RUNNING;
        return DB_OK;
    }
    return db_execute_at(stmt,NULL);
}

static double elapsed_us(const struct timespec *start, const struct timespec *end)
{
    return (double)(end->tv_sec - start->tv_sec) * 1000000.0 +
           (double)(end->tv_nsec - start->tv_nsec) / 1000.0;
}

/* Time setup separately. The caller can wait arbitrarily long before
 * fetching the profile, and that delay is outside the engine. */
static db_status_t execute_profiled(db_stmt_t *stmt);

/* A statement outside a transaction is a transaction of its own: system
 * versioning reads its time again. */
/* pg_stat_user_tables: how a statement reads its tables, by an index
 * (a key, range or probe) or by scanning. */
static void count_reads(db_stmt_t *stmt)
{
    size_t i;
    if (stmt->table && !stmt->table->info && (stmt->kind == ST_SELECT || stmt->kind == ST_UPDATE ||
                                               stmt->kind == ST_DELETE)) {
        db_table_t *t;
        double now;
        t = stmt->table;
        now = db_wall_seconds();
        if (stmt->lookup || stmt->lookup_row_id || stmt->key_range || stmt->lower_id || stmt->upper_id) {
            /* The primary key's own lookups and ranges. */
            t->stat_index_scans++;
            t->stat_index_fetched++;
            t->stat_pk_scans++;
            t->stat_last_index_scan = t->stat_last_pk_scan = now;
        } else if (stmt->range_index || stmt->index_probe || stmt->unique_probe ||
                   (stmt->order_index && stmt->index_order_plan)) {
            db_index_t *ix;
            ix = stmt->range_index ? stmt->range_index : stmt->index_probe ? stmt->index_probe :
                 stmt->unique_probe ? NULL : stmt->order_index;
            t->stat_index_scans++;
            t->stat_index_fetched++;
            t->stat_last_index_scan = now;
            if (ix) {
                ix->stat_scans++;
                ix->stat_last_scan = now;
            } else {
                stmt->unique_probe->stat_scans++;
                stmt->unique_probe->stat_last_scan = now;
            }
        } else {
            t->stat_scans++;
            t->stat_scanned += ds_vec_size(&t->rows) - t->holes;
            t->stat_last_scan = now;
            if (stmt->where && stmt->db->settings[DB_SETTING_INDEX_ADVICE]) db_advice_note(stmt);
        }
    }
    for (i = 0; i < ds_vec_size(&stmt->joins); i++) {
        db_join_t *join;
        join = (db_join_t *)ds_vec_at(&stmt->joins, i);
        if (!join->table || join->table->info) continue;
        if (join->probe != DB_NONE || join->hash_column != DB_NONE) join->table->stat_index_scans++;
        else {
            join->table->stat_scans++;
            join->table->stat_scanned += ds_vec_size(&join->table->rows) - join->table->holes;
        }
    }
}

/* A statement that reads the database as a query does, and so fixes a
 * REPEATABLE READ or SERIALIZABLE transaction's snapshot. */
static int takes_snapshot(const db_stmt_t *stmt)
{
    switch (stmt->kind) {
    case ST_SELECT: case ST_INSERT: case ST_UPDATE: case ST_DELETE: case ST_MERGE: case ST_CALL:
    case ST_DECLARE_CURSOR: case ST_OPEN_CURSOR: case ST_COPY_OUT: case ST_MDX:
        return 1;
    default:
        return 0;
    }
}

/* Statements whose rows other sessions' parked transactions may hold. */
static int writes_rows(const db_stmt_t *stmt)
{
    return stmt->kind == ST_INSERT || stmt->kind == ST_UPDATE || stmt->kind == ST_DELETE || stmt->kind == ST_MERGE ||
           (stmt->kind == ST_SELECT && db_calls_writer((db_stmt_t *)stmt));
}

/* What a commit watch (db_set_commit_watch) sees: rows changed, or a
 * table emptied, dropped, renamed or given other columns. */
static int watched_change(const db_stmt_t *stmt)
{
    return writes_rows(stmt) || stmt->kind == ST_TRUNCATE || db_schema_edit(stmt->kind) || db_column_edit(stmt->kind);
}

/* An autocommit statement whose level is SERIALIZABLE (the next
 * transaction's, else default_transaction_isolation) while serializable
 * transactions run beside it (ssi.c): reads and writes of rows only. */
static int autocommit_serializable(db_t *db, const db_stmt_t *stmt)
{
    int level;
    if (!db->ssi_ready || !ds_vec_size(&db->ssi_xacts) || !db_ssi_wanted(db)) return 0;
    if (stmt->kind != ST_SELECT && stmt->kind != ST_COPY_OUT && !writes_rows(stmt)) return 0;
    level = db->next_isolation ? db->next_isolation : (int)db->settings[DB_SETTING_DEFAULT_ISOLATION];
    return level >= 3;
}

/* A transaction whose changes could not return after it parked
 * (concurrency.c): ROLLBACK ends it; COMMIT ends it as a rollback, with
 * the error; anything else fails. DB_DONE: ROLLBACK, to run. */
static db_status_t doomed_statement(db_stmt_t *stmt)
{
    db_t *db;
    int reason;
    db = stmt->db;
    reason = db->doomed;
    if (stmt->kind == ST_ROLLBACK) return DB_DONE;
    if (stmt->kind == ST_COMMIT) {
        db_undo_to(db, 0);
        ds_vec_clear(&db->savepoints);
        db->transaction = 0;
        db->read_only = 0;
        db->doomed = 0;
        db_settings_end(db, 0);
    }
    return db_fail_state(db, "40001", DB_CONSTRAINT, 0,
                         reason == DB_DOOM_COMMITTED ?
                         "could not serialize access due to concurrent update: another transaction committed a row "
                         "this one wrote (concurrency_control); the transaction must roll back" :
                         reason == DB_DOOM_WOUNDED ?
                         "could not serialize access: an older transaction needed a row this one held "
                         "(deadlock_policy wound_wait); the transaction must roll back" :
                         reason == DB_DOOM_SNAPSHOT ?
                         "could not serialize access: a commit its snapshot cannot see past (a schema change, or "
                         "history past its limit) ended the snapshot (REPEATABLE READ); the transaction must roll back" :
                         reason == DB_DOOM_SERIAL ?
                         "could not serialize access due to read/write dependencies among transactions "
                         "(SERIALIZABLE); the transaction must roll back" :
                         "could not serialize access due to concurrent update; the transaction must roll back");
}

/* pg_stat_statements (stats.c): the entry of an application's statement. */
static db_query_stats_t *stat_entry(db_stmt_t *s)
{
    db_t *db;
    db_query_stats_t *e;
    db = s->db;
    if (s->stat_generation == db->query_stats_generation + 1 && s->stat_entry < db->query_stats_count)
        return &db->query_stats[s->stat_entry];
    e = db_query_stats_entry(db, s->stat_text, s->stat_size);
    if (!e) return NULL;
    s->stat_entry = (size_t)(e - db->query_stats);
    s->stat_generation = db->query_stats_generation + 1;
    return e;
}

/* An execution ends: its whole time counts toward the least, the most
 * and the deviation. */
static void stat_close(db_stmt_t *s)
{
    db_query_stats_t *e;
    if (!s->stat_open) return;
    s->stat_open = 0;
    if (s->stat_generation != s->db->query_stats_generation + 1 || s->stat_entry >= s->db->query_stats_count) return;
    e = &s->db->query_stats[s->stat_entry];
    if (e->calls <= 1 || s->stat_ms < e->minimum) e->minimum = s->stat_ms;
    if (s->stat_ms > e->maximum) e->maximum = s->stat_ms;
    e->squares += s->stat_ms * s->stat_ms;
}

static double stat_ms(const struct timespec *a, const struct timespec *b)
{
    return (double)(b->tv_sec - a->tv_sec) * 1000.0 + (double)(b->tv_nsec - a->tv_nsec) / 1000000.0;
}

static db_status_t execute_statement_tracked(db_stmt_t *stmt);

/* A statement; an integrity error of a data change without its table
 * names the statement's (a NOT NULL cell's, which knows only its
 * column). A DDL statement's table may be gone after its failure. */
static db_status_t execute_named(db_stmt_t *stmt)
{
    db_status_t status;
    status = execute_statement_tracked(stmt);
    if (status == DB_CONSTRAINT && stmt &&
        (stmt->kind == ST_INSERT || stmt->kind == ST_UPDATE || stmt->kind == ST_DELETE || stmt->kind == ST_MERGE))
        db_violation_relation(stmt->db, stmt->table);
    return status;
}

db_status_t db_execute(db_stmt_t *stmt)
{
    struct timespec begin, end;
    db_status_t status;
    db_query_stats_t *e;
    if (!stmt || !stmt->stat_text || stmt->db->execute_depth || !stmt->db->settings[DB_SETTING_TRACK_STATEMENTS] ||
        clock_gettime(CLOCK_MONOTONIC, &begin) != 0)
        return execute_named(stmt);
    stat_close(stmt);
    status = execute_named(stmt);
    /* Failed or waiting statements are not counted (PostgreSQL's way). */
    if (status != DB_OK || clock_gettime(CLOCK_MONOTONIC, &end) != 0) return status;
    e = stat_entry(stmt);
    if (!e) return status;
    stmt->stat_ms = stat_ms(&begin, &end);
    stmt->stat_open = 1;
    e->calls++;
    e->total += stmt->stat_ms;
    if (status == DB_OK) e->rows += (unsigned long)db_changes(stmt);
    return status;
}

/* A replica (hot standby) only reads: a statement that would write the
 * store fails, as on PostgreSQL's standby (25006). Temporary tables are
 * the session's own, so they work (PostgreSQL's standby refuses them). */
static int temporary_only(db_stmt_t *stmt);

static const char *standby_refuses(db_stmt_t *stmt)
{
    if (stmt->explain_only || stmt->db->applying) return NULL;
    switch (stmt->kind) {
    case ST_SELECT: return stmt->lock_mode ? "SELECT FOR UPDATE" : NULL;
    case ST_BEGIN: case ST_COMMIT: case ST_ROLLBACK: case ST_SAVEPOINT: case ST_ROLLBACK_TO: case ST_RELEASE:
    case ST_SET_TRANSACTION: case ST_SET_CONSTRAINTS: case ST_PREPARE: case ST_DEALLOCATE: case ST_SET_ZONE:
    case ST_DISCARD:
    case ST_DECLARE_CURSOR: case ST_OPEN_CURSOR: case ST_CLOSE_CURSOR: case ST_MOVE_CURSOR:
    case ST_SET_AUTHORIZATION: case ST_SET_SCHEMA: case ST_CALL: case ST_LOCK: case ST_MAINTENANCE:
    case ST_COPY_OUT: case ST_CHECKPOINT:
        return NULL;
    default:
        break;
    }
    if (temporary_only(stmt)) return NULL;
    switch (stmt->kind) {
    case ST_INSERT: return "INSERT";
    case ST_UPDATE: return "UPDATE";
    case ST_DELETE: return "DELETE";
    case ST_MERGE: return "MERGE";
    case ST_TRUNCATE: return "TRUNCATE TABLE";
    case ST_CREATE: return "CREATE TABLE";
    case ST_DROP: return "DROP TABLE";
    case ST_DROP_LIST: return !strcmp(stmt->drop_verb, "ALTER TABLE") ? "ALTER TABLE" : "DROP TABLE";
    case ST_VACUUM: return "VACUUM";
    case ST_AUTHORIZATION: return "GRANT";
    case ST_COMMENT: return "COMMENT";
    case ST_CREATE_INDEX: case ST_EXPR_INDEX: return "CREATE INDEX";
    default: return "ALTER TABLE";
    }
}

static db_status_t execute_statement_tracked(db_stmt_t *stmt)
{
    db_status_t status;
    db_cursor_t *moved;
    size_t position, mark, marks;
    unsigned long advisory, ended, notifications;
    int implicit, outside;
    db_t *db;
    if (!stmt) return execute_statement(stmt);
    db = stmt->db;
    if (db->writer && db_paged_undo_check(db) != DB_OK) return db->error.code;
    /* A safe point (evict.c): no row of this statement read yet. */
    if (!db->execute_depth) {
        db->row_fault = DB_OK;
        if (db->buffer_pool_size) db_cache_maintain(db);
    }
    /* pg_stat_database: a statement outside a block is a transaction. */
    outside = !db->transaction && !db->execute_depth;
    ended = db->stat_commits + db->stat_rollbacks;
    /* A SELECT of a data change delta table changes data too. A copy
     * capturing a write (writeset.c) runs that statement, at the top. */
    if (db->reader_copy && !db->applying && (stmt->kind != ST_SELECT || stmt->lock_mode || stmt->has_delta) &&
        !stmt->explain_only &&
        !((db->reader_copy & DB_COPY_WRITES) && !db->execute_depth && !stmt->has_delta && !stmt->current_of &&
          (stmt->kind == ST_INSERT || stmt->kind == ST_UPDATE || stmt->kind == ST_DELETE || stmt->kind == ST_MERGE)))
        return db_reader_refuses(db, "a statement that is not a plain SELECT");
    if (db->standby || db->fenced) {
        const char *what;
        what = standby_refuses(stmt);
        if (what) {
            char message[160];
            if (db->standby) sprintf(message, "cannot execute %s in a read-only transaction", what);
            else sprintf(message, "cannot execute %s: this primary has lost its quorum of members (failover)", what);
            return db_fail_state(db, "25006", DB_STATE, 0, message);
        }
    }
    if (!db->execute_depth) {
        /* SERIALIZABLE (ssi.c): an autocommit read's watch ends here; a
         * read that doomed the transaction takes it out. */
        db_ssi_settle(db);
        if (db->ssi_doom) {
            (void)db_ssi_doomed(db);
            db_clear_error(db);
        }
    }
    /* Beside other sessions' parked transactions (concurrency.c). */
    if (db->transaction && db->doomed && !db->execute_depth) {
        status = doomed_statement(stmt);
        if (status != DB_DONE) return status;
    }
    /* REPEATABLE READ and SERIALIZABLE: the first query takes the
     * transaction's snapshot; BEGIN, SET and the like do not. */
    if (db->snapshot_pending && db->transaction && takes_snapshot(stmt)) {
        status = db_transaction_snapshot(db);
        if (status != DB_OK) return status;
    }
    /* A hidden table made beside them (the replication slots' own, as a
     * slot is created) is one no transaction can have read. */
    if (db->parked && !db_txn_concurrent(stmt) &&
        !(stmt->kind == ST_CREATE && stmt->table_name && stmt->table_name[0] == '.')) {
        db->lock_holder = db_txn_any_parked(db);
        return db_fail_state(db, "55P03", DB_BUSY, 0, "waits for other sessions' transactions to end");
    }
    /* Tables a prepared transaction holds (twophase.c). */
    if (!db->execute_depth && db_prepared_count(db)) {
        db->lock_holder = NULL;
        status = db_prepared_gate(stmt);
        if (status != DB_OK) return status;
    }
    db->lock_holder = NULL;
    if (!stmt->db->function_depth && (stmt->db->progress_interval || stmt->db->settings[DB_SETTING_STATEMENT_TIMEOUT])) {
        /* statement_timeout counts from here (clock() only when it is set:
         * it is a system call). */
        if (stmt->db->settings[DB_SETTING_STATEMENT_TIMEOUT]) stmt->db->statement_started = (unsigned long)clock();
        db_progress_reconfigure(stmt->db);
    }
    moved = NULL;
    position = 0;
    if (stmt->cursor_fetch || stmt->current_of) {
        db_clear_error(stmt->db);
        if (stmt->state == ST_RUNNING) db_reset_keep(stmt);
        if (stmt->cursor_fetch) {
            /* A FETCH that does not run (prepared again, say) does not move. */
            moved = find_cursor(stmt->db, stmt->cursor_name, NULL);
            if (moved) position = moved->position;
        }
        status = bind_cursor(stmt);
        if (status != DB_OK) {
            if (moved) moved->position = position;
            return status;
        }
    }
    if (!stmt->db->transaction && !stmt->db->execute_depth) stmt->db->version_time_set = 0;
    /* A write beside parked transactions runs in a transaction of its
     * own, so a conflict can undo it; so does one a commit watch must see
     * where no live store journals it anyway. */
    implicit = !db->execute_depth &&
               (((db->parked || db_prepared_count(db) || db_snapshot_held(db)) && writes_rows(stmt)) ||
                (!db->live && db_commit_watching(db) && watched_change(stmt))) &&
               begin_implicit(db);
    marks = ds_vec_size(&db->marks);
    advisory = db_advisory_serial(db);
    notifications = db_notify_serial(db);
    /* A serializable statement outside a transaction beside serializable
     * transactions: watched too, a write as a transaction of its own. */
    if (!db->execute_depth && !db->ssi && (implicit || !db->transaction) && autocommit_serializable(db, stmt)) {
        if (writes_rows(stmt) && !implicit) implicit = begin_implicit(db);
        status = db_ssi_begin(db, !implicit);
        if (status != DB_OK) {
            if (implicit) status = end_implicit(db, 1, 0, status);
            return status;
        }
        if (implicit) db->isolation = 3;
    }
    mark = ds_vec_size(&db->journal);
    if (stmt->table && !stmt->table->info)
        stmt->rows_before = (double)(ds_vec_size(&stmt->table->rows) - stmt->table->holes);
    if (!stmt->db->execute_depth) stmt->db->statement_serial++;
    stmt->db->execute_depth++;
    if (stmt->kind == ST_ROLLBACK || stmt->kind == ST_ROLLBACK_TO) {
        stmt->db->memory_reserve++;
        status = execute_profiled(stmt);
        stmt->db->memory_reserve--;
    } else status = execute_profiled(stmt);
    stmt->db->execute_depth--;
    /* An evicted row that could not come back fails the statement. */
    if (!db->execute_depth && db->row_fault != DB_OK) {
        if (status == DB_OK) status = db_row_fault_check(db);
        else db->row_fault = DB_OK;
    }
    /* Counted once it ran: a plan found stale (an index dropped since)
     * points at what is gone. */
    if (status == DB_OK) count_reads(stmt);
    if (status == DB_OK && db->parked && !db->execute_depth && db->transaction && writes_rows(stmt) &&
        ds_vec_size(&db->journal) > mark)
        status = db_txn_conflicts(db, mark);
    /* A trigger's or a cascade's change to a held table counts too. */
    if (status == DB_OK && !db->execute_depth && db_prepared_count(db) && ds_vec_size(&db->journal) > mark)
        status = db_prepared_conflicts(db, mark);
    /* REPEATABLE READ: first updater wins over later commits. */
    if (status == DB_OK && db->hidden && !db->execute_depth && db->transaction && writes_rows(stmt) &&
        ds_vec_size(&db->journal) > mark)
        status = db_snapshot_conflicts(db, mark);
    /* SERIALIZABLE: what the statement wrote against what others read; a
     * read that doomed the transaction fails the statement. */
    if (!db->execute_depth && db->ssi) {
        if (status == DB_OK && ds_vec_size(&db->journal) > mark) db_ssi_writes(db, mark);
        if (db->ssi_doom) {
            db_status_t doomed;
            doomed = db_ssi_doomed(db);
            if (status == DB_OK) status = doomed;
        }
    }
    /* A statement that failed keeps none of the row locks it took; one
     * that waits (it runs again) none of its advisory lock changes. */
    if (status != DB_OK && !db->execute_depth) db_marks_truncate(db, marks);
    if (status == DB_BUSY && !db->execute_depth) db_advisory_undo(db, advisory, 0);
    /* Nor a failed statement's notifications, nor one's that waits. */
    if (status != DB_OK && !db->execute_depth) db_notify_undo(db, notifications);
    if (implicit) status = end_implicit(db, 1, 0, status);
    if (!db->execute_depth) db_advisory_statement_end(db);
    if (status == DB_OK && !db->execute_depth) db_notify_statement_end(db);
    if (status != DB_OK && moved) moved->position = position;
    /* A commit, or a write outside a transaction that returns no rows: a
     * moment to rewrite a store whose log outgrew its data. */
    if (status == DB_OK && db->live && !db->execute_depth && !db->transaction &&
        db->logged_changes >= db->compact_check &&
        (stmt->kind == ST_COMMIT || (writes_rows(stmt) && !db_column_count(stmt))))
        db_maybe_compact(db);
    /* The mode SET TRANSACTION chose lasts for one transaction: an
     * autocommit statement that would start one (4.41.1) uses it up;
     * session, dynamic and declaration statements do not. */
    if (!stmt->db->execute_depth && !stmt->db->transaction &&
        (stmt->kind < ST_BEGIN || stmt->kind == ST_OPEN_CURSOR || stmt->kind == ST_MOVE_CURSOR))
        stmt->db->next_access_mode = stmt->db->next_isolation = 0;
    if (outside && !db->transaction && stmt->kind < ST_BEGIN && status != DB_BUSY &&
        db->stat_commits + db->stat_rollbacks == ended) {
        if (status == DB_OK) {
            db->stat_commits++;
            stmt->stat_committed = 1;
        } else db->stat_rollbacks++;
    }
    if (outside && !db->transaction) db->xid_current = 0;
    return status;
}

/* Fix the clock that CURRENT_TIMESTAMP and system versioning read, or
 * with NULL go back to the system's UTC clock. */
db_status_t db_set_clock(db_t *db, const char *timestamp)
{
    db_value_t value;
    db_status_t status;
    if (!db) return DB_ERROR;
    if (!timestamp) {
        db->clock_fixed = 0;
        return DB_OK;
    }
    /* An ISO timestamp only: no word such as now or epoch. */
    if (*timestamp < '0' || *timestamp > '9') return db_fail(db, DB_RANGE, 0, "invalid or out-of-range ISO date/time");
    status = db_parse_temporal(db, timestamp, strlen(timestamp), DB_TIMESTAMP, 0, &value);
    if (status != DB_OK) return status;
    db->fixed_clock = value.u.temporal;
    db->clock_fixed = 1;
    return DB_OK;
}

static db_status_t execute_profiled(db_stmt_t *stmt)
{
    struct timespec start, end;
    db_status_t status;
    if (!stmt->profile) return execute_statement(stmt);
    stmt->profile->access = stmt->probe_query ? "skipped" : "none";
    stmt->profile->actual = NULL;
    stmt->profile->candidates = 0;
    if (clock_gettime(CLOCK_MONOTONIC, &start) != 0)
        return db_fail(stmt->db, DB_ERROR, 0, "cannot read profiling clock");
    status = execute_statement(stmt);
    if (status != DB_OK) return status;
    if (clock_gettime(CLOCK_MONOTONIC, &end) != 0) {
        db_reset(stmt);
        return db_fail(stmt->db, DB_ERROR, 0, "cannot read profiling clock");
    }
    stmt->profile->setup_us = elapsed_us(&start, &end);
    return DB_OK;
}

db_status_t db_series_step(db_stmt_t *s, db_series_t *g, db_value_t *next)
{
    db_status_t rc;
    rc = db_apply(s->db, OP_ADD, &g->value, &g->interval, 0, next);
    if (rc != DB_OK) return rc;
    if (g->type == DB_DATE && next->type == DB_TIMESTAMP) {
        if (next->u.temporal.second || next->u.temporal.microsecond)
            return db_fail(s->db, DB_TYPE, 0, "a series of dates steps by whole days");
        next->type = DB_DATE;
    }
    db_widen(next, g->type);
    return DB_OK;
}

/* An interval's sign as PostgreSQL compares it with zero: a month as 30
 * days. */
static int interval_sign(const db_value_t *v)
{
    long months, days, micros;
    double total;
    db_pgi_of(v, &months, &days, &micros);
    total = ((double)months * 30.0 + (double)days) * 86400000000.0 + (double)micros;
    return total > 0.0 ? 1 : total < 0.0 ? -1 : 0;
}

/* GENERATE_SERIES (start, stop[, step]) of DATEs or TIMESTAMPs, with a
 * time zone when either end has one (the other read in the session's): a
 * DATE series steps by days (an INTEGER, 1 by default) or by an interval,
 * a TIMESTAMP series by an interval. An infinite start stays as it is,
 * as many times as it is within the bound; before an infinite bound, the
 * end of the years a datetime has is an error, as PostgreSQL's (later)
 * is. */
/* GENERATE_SERIES of NUMERIC bounds or step (PostgreSQL's numeric
 * series): the start as it is, then each value the last plus the step,
 * with the larger of their scales. */
static db_status_t start_numeric_series(db_stmt_t *s, db_series_t *g)
{
    db_value_t v[3], zero;
    db_status_t rc;
    size_t i;
    int empty;
    empty = 0;
    db_value_clear(&v[2]);
    v[2].type = DB_INTEGER;
    v[2].u.basic.integer = 1;
    for (i = 0; i < 3 && g->program[i]; i++) {
        rc = db_eval(s, g->program[i], NULL, &v[i]);
        if (rc != DB_OK) return rc;
        if (v[i].type == DB_NULL) empty = 1;
        else if (!db_is_numeric(v[i].type) || v[i].type == DB_DOUBLE)
            return db_fail(s->db, DB_TYPE, 0, "invalid series argument type");
    }
    g->done = empty;
    if (empty) return DB_OK;
    for (i = 0; i < 3; i++) db_widen(&v[i], DB_DECIMAL);
    db_value_clear(&zero);
    zero.type = DB_INTEGER;
    db_widen(&zero, DB_DECIMAL);
    g->direction = db_compare_values(&v[2], &zero);
    if (!g->direction) return db_fail_state(s->db, "22023", DB_RANGE, 0, "step size cannot equal zero");
    g->value = v[0];
    g->limit = v[1];
    g->interval = v[2];
    g->done = g->direction > 0 ? db_compare_values(&g->value, &g->limit) > 0 :
                                 db_compare_values(&g->value, &g->limit) < 0;
    return DB_OK;
}

static db_status_t start_temporal_series(db_stmt_t *s, db_series_t *g)
{
    db_value_t v[3], next;
    db_status_t rc;
    size_t i;
    int empty;
    if (g->type == DB_DECIMAL) return start_numeric_series(s, g);
    empty = 0;
    db_value_clear(&v[2]);
    v[2].type = DB_INTEGER;
    v[2].u.basic.integer = 1;
    for (i = 0; i < 3 && g->program[i]; i++) {
        rc = db_eval(s, g->program[i], NULL, &v[i]);
        if (rc != DB_OK) return rc;
        if (v[i].type == DB_NULL) empty = 1;
        else if (i < 2 && v[i].type != DB_DATE && v[i].type != DB_TIMESTAMP && v[i].type != DB_TIMESTAMP_TZ)
            return db_fail(s->db, DB_TYPE, 0, "invalid series argument type");
        else if (i < 2) {
            rc = db_widen_zoned(s->db, &v[i], g->type, 0);
            if (rc != DB_OK) return rc;
        }
    }
    g->done = empty;
    if (empty) return DB_OK;
    if (v[2].type == DB_INTEGER && g->type == DB_DATE && (db_infinite(&v[0]) || db_infinite(&v[1]))) {
        /* Days by an infinite end: an interval of days. */
        if (!v[2].u.basic.integer) return db_fail_state(s->db, "22023", DB_RANGE, 0, "step size cannot equal zero");
        rc = db_pgi_set(s->db, 0, v[2].u.basic.integer, 0, 0, &next);
        if (rc != DB_OK) return rc;
        v[2] = next;
    }
    if (v[2].type == DB_INTEGER && g->type == DB_DATE) {
        /* Days, as GENERATE_DATES steps. */
        g->temporal = 0;
        g->current = v[0].u.temporal.day;
        g->stop = v[1].u.temporal.day;
        g->step = v[2].u.basic.integer;
        if (!g->step) return db_fail_state(s->db, "22023", DB_RANGE, 0, "step size cannot equal zero");
        g->done = g->step > 0 ? g->current > g->stop : g->current < g->stop;
        g->temporal = 1;
        g->direction = 0;
        return DB_OK;
    }
    if (v[2].type == DB_TEXT) {
        /* A literal step ('1 day'): an interval, as PostgreSQL reads it. */
        rc = db_pgi_parse(s->db, v[2].u.basic.text.data, v[2].u.basic.text.size, 0, 6, 0, &next);
        if (rc != DB_OK) return rc;
        v[2] = next;
    }
    if (!db_is_any_interval(v[2].type))
        return db_fail(s->db, DB_TYPE, 0, "a series of datetimes steps by an interval");
    g->value = v[0];
    g->limit = v[1];
    g->interval = v[2];
    rc = db_infinite(&g->value) ? DB_RANGE : db_series_step(s, g, &next);
    if (rc == DB_TYPE) return rc;
    if (rc != DB_OK) {
        /* No second value (the first alone, when it is within the bound),
         * or an infinite start: the step's sign. */
        db_clear_error(s->db);
        g->direction = interval_sign(&g->interval);
        if (!g->direction) return db_fail_state(s->db, "22023", DB_RANGE, 0, "step size cannot equal zero");
    } else {
        g->direction = db_compare_values(&next, &g->value);
        if (!g->direction) return db_fail_state(s->db, "22023", DB_RANGE, 0, "step size cannot equal zero");
    }
    g->done = g->direction > 0 ? db_compare_values(&g->value, &g->limit) > 0 :
                                 db_compare_values(&g->value, &g->limit) < 0;
    return DB_OK;
}

static db_status_t start_series(db_stmt_t *s)
{
    db_series_t *g;
    db_value_t v;
    db_status_t rc;
    size_t i;
    int empty;
    long args[3];
    g=s->series;
    db_value_clear(&g->cell[1]);
    g->cell[1].type=DB_BIGINT;
    if (g->temporal) return start_temporal_series(s, g);
    args[0]=args[1]=0; args[2]=1;
    empty=0;
    for (i=0;i<3 && g->program[i];i++) {
        rc=db_eval(s,g->program[i],NULL,&v);
        if (rc!=DB_OK) return rc;
        if (v.type==DB_NULL) empty=1;
        else if (g->type != DB_DATE && (v.type == DB_INTEGER || v.type == DB_BIGINT)) {
            /* INTEGER or BIGINT bounds and steps, within the series' type. */
            if (!db_value_long(&v, &args[i]) ||
                (g->type == DB_INTEGER && (args[i] < DB_INTEGER_MIN || args[i] > DB_INTEGER_MAX)))
                return db_fail_state(s->db, "22003", DB_RANGE, 0, "integer out of range");
        } else if (v.type!=(i==2 ? DB_INTEGER : g->type))
            return db_fail(s->db,DB_TYPE,0,"invalid series argument type");
        else args[i]=v.type==DB_DATE ? v.u.temporal.day : v.u.basic.integer;
    }
    g->current=args[0]; g->stop=args[1]; g->step=args[2];
    if (!empty && !g->step) return db_fail_state(s->db, "22023", DB_RANGE, 0, "step size cannot equal zero");
    g->done=empty || (g->step>0 ? g->current>g->stop : g->current<g->stop);
    return DB_OK;
}

static db_status_t fetch_batch(db_stmt_t *stmt, const db_batch_t **out);

/* A change a READ ONLY transaction may still make (SQL:2023 14.11, 15.x,
 * 11.3): one to temporary tables, which only this session sees and which
 * are never stored. Triggers and foreign keys cannot reach past them. */
static int temporary_only(db_stmt_t *stmt)
{
    db_table_t **found;
    if (stmt->kind == ST_CREATE) return stmt->temporary != 0;
    if (stmt->kind == ST_INSERT || stmt->kind == ST_UPDATE || stmt->kind == ST_DELETE ||
        stmt->kind == ST_MERGE || stmt->kind == ST_TRUNCATE)
        return stmt->table && stmt->table->temporary;
    if (stmt->kind != ST_DROP || stmt->drop_view || stmt->drop_sequence || stmt->drop_function ||
        stmt->drop_trigger || stmt->drop_domain || stmt->drop_assertion) return 0;
    found = (db_table_t **)ds_rh_map_get(&stmt->db->catalog, &stmt->table_name);
    return found ? (*found)->temporary != 0 : stmt->if_exists;
}

/* A query with a data change delta table is one statement: the change and
 * the query succeed or fail together, in a transaction of their own when
 * none is open. The whole result is computed here and fetched back. */
static db_status_t execute_delta(db_stmt_t *stmt, const db_temporal_t *clock)
{
    db_t *db;
    db_derived_t *d;
    const db_batch_t *batch;
    db_status_t status;
    size_t mark;
    int implicit;
    db = stmt->db;
    implicit = begin_implicit(db);
    mark = ds_vec_size(&db->journal);
    for (d = stmt->sources; d; d = d->next) d->ran = 0;
    stmt->delta_running = 1;
    status = db_execute_at(stmt, clock);
    stmt->delta_running = 0;
    /* A query's rows are kept here; a change's RETURNING rows are kept as
     * it makes them, and reading them while adding to them would never
     * end. */
    if (!stmt->returning)
        while (status == DB_OK && (status = fetch_batch(stmt, &batch)) == DB_ROW) status = db_buffer_batch(stmt, batch);
    if (status == DB_DONE) status = DB_OK;
    /* A data-modifying WITH query nothing read runs now, as PostgreSQL
     * runs each once. */
    for (d = stmt->sources; status == DB_OK && d; d = d->next)
        if (d->changes && !d->ran) status = materialize_source(stmt, d, 0);
    status = end_implicit(db, implicit, mark, status);
    if (status != DB_OK) {
        db_reset(stmt);
        return status;
    }
    stmt->buffered = 1;
    stmt->state = ST_RUNNING;
    return DB_OK;
}

static db_status_t fast_insert(db_stmt_t *stmt);

/* SELECT ... FOR UPDATE (concurrency.c): the FROM items a locking clause
 * names (OF), or all of them; each a base table, not on the side of an
 * outer join its rows may be missing from. */
static db_status_t lock_item(db_stmt_t *s, int left, db_join_t *join)
{
    size_t i;
    if (left) {
        if (!s->table || s->left_derived || s->series || s->table->info || s->table->view_text || s->table->disk)
            return db_fail_state(s->db, "0A000", DB_STATE, 0,
                                 "a locking clause cannot be applied to a derived table, a view or a function");
        for (i = 0; i < ds_vec_size(&s->joins); i++) {
            const db_join_t *j;
            j = (const db_join_t *)ds_vec_at(&s->joins, i);
            if (j->kind == JOIN_RIGHT || j->kind == JOIN_FULL)
                return db_fail_state(s->db, "0A000", DB_STATE, 0,
                                     "a locking clause cannot be applied to the nullable side of an outer join");
        }
        s->lock_left = 1;
        return DB_OK;
    }
    if (!join->table || join->derived || join->info || join->table->info || join->table->view_text ||
        join->table->disk)
        return db_fail_state(s->db, "0A000", DB_STATE, 0,
                             "a locking clause cannot be applied to a derived table, a view or a function");
    if (join->kind == JOIN_LEFT || join->kind == JOIN_FULL)
        return db_fail_state(s->db, "0A000", DB_STATE, 0,
                             "a locking clause cannot be applied to the nullable side of an outer join");
    join->lock = 1;
    return DB_OK;
}

static int lock_named(const char *name, const char *alias, const char *table)
{
    return alias ? !strcmp(name, alias) : table && !strcmp(name, db_bare_name(table));
}

static db_status_t lock_targets(db_stmt_t *s)
{
    size_t i, k;
    db_status_t status;
    s->lock_left = 0;
    for (i = 0; i < ds_vec_size(&s->joins); i++) ((db_join_t *)ds_vec_at(&s->joins, i))->lock = 0;
    if (s->lock_all) {
        if (s->table || s->left_derived) {
            status = lock_item(s, 1, NULL);
            if (status != DB_OK) return status;
        }
        for (i = 0; i < ds_vec_size(&s->joins); i++) {
            db_join_t *join;
            join = (db_join_t *)ds_vec_at(&s->joins, i);
            if (join->kind == JOIN_SEMI || join->kind == JOIN_ANTI || join->hidden) continue;
            status = lock_item(s, 0, join);
            if (status != DB_OK) return status;
        }
    }
    for (k = 0; k < s->lock_of_count; k++) {
        const char *name;
        char message[160];
        name = s->lock_of[k];
        if ((s->table || s->left_derived) &&
            lock_named(name, s->alias, s->table_name ? s->table_name : s->table ? s->table->name : NULL)) {
            status = lock_item(s, 1, NULL);
            if (status != DB_OK) return status;
            continue;
        }
        for (i = 0; i < ds_vec_size(&s->joins); i++) {
            db_join_t *join;
            join = (db_join_t *)ds_vec_at(&s->joins, i);
            if (lock_named(name, join->alias, join->name)) break;
        }
        if (i == ds_vec_size(&s->joins)) {
            sprintf(message, "relation \"%.63s\" in a locking clause not found in FROM clause", name);
            return db_fail_state(s->db, "42P01", DB_NOT_FOUND, 0, message);
        }
        status = lock_item(s, 0, (db_join_t *)ds_vec_at(&s->joins, i));
        if (status != DB_OK) return status;
    }
    return DB_OK;
}

/* The query runs whole now, its rows buffered as they are locked: a lock
 * another holds fails the execution before any row is read, so a waiting
 * one (DB_BUSY) runs again later; the locks it took go with it. */
static db_status_t execute_locking(db_stmt_t *stmt, const db_temporal_t *clock)
{
    db_t *db;
    const db_batch_t *batch;
    db_status_t status;
    size_t marks;
    db = stmt->db;
    marks = ds_vec_size(&db->marks);
    /* Locking rows, or calling advisory lock functions (whose waits must
     * come now, while the statement can run again): every row at once. */
    status = stmt->lock_mode ? lock_targets(stmt) : DB_OK;
    if (status != DB_OK) return status;
    stmt->lock_running = 1;
    status = db_execute_at(stmt, clock);
    while (status == DB_OK && (status = fetch_batch(stmt, &batch)) == DB_ROW) status = db_buffer_batch(stmt, batch);
    stmt->lock_running = 0;
    if (status == DB_DONE) status = DB_OK;
    if (status != DB_OK) {
        db_marks_truncate(db, marks);
        db_reset(stmt);
        return status;
    }
    stmt->buffered = 1;
    stmt->state = ST_RUNNING;
    return DB_OK;
}

/* SERIALIZABLE (ssi.c): what the statement reads, held. Its table: the
 * primary key it looked up, the key it probed, else the whole table;
 * INSERT reads its table only to resolve ON CONFLICT. A join's table: the
 * whole of it, unless a primary-key probe reads each row's (select.c).
 * Derived tables hold what their own statements read. */
static int ssi_reads_table(const db_stmt_t *s)
{
    return s->kind == ST_SELECT || s->kind == ST_UPDATE || s->kind == ST_DELETE || s->kind == ST_MERGE ||
           s->kind == ST_COPY_OUT || (s->kind == ST_INSERT && (s->skip_conflict || s->upsert));
}

static void ssi_reads(db_stmt_t *s, const db_value_t *lookup)
{
    db_t *db;
    size_t i;
    db = s->db;
    if (s->table && !s->left_derived && !s->series && ssi_reads_table(s)) {
        /* A probe that read every row (scan_fallback) read the table. */
        if (s->kind == ST_INSERT || s->scan_fallback) db_ssi_read_table(db, s->table);
        else if (lookup && !s->lookup_row_id) db_ssi_read_primary(db, s->table, lookup);
        else if (s->ssi_keyed == 1) db_ssi_read_key(db, s->table, s->ssi_list, s->ssi_hash);
        else if (s->ssi_keyed != 2) db_ssi_read_table(db, s->table);
    }
    for (i = 0; i < ds_vec_size(&s->joins); i++) {
        const db_join_t *join;
        join = (const db_join_t *)ds_vec_at(&s->joins, i);
        if (join->derived || join->lateral_refs || join->info || !join->table) continue;
        if (join->probe != DB_NONE && join->hash_column == DB_NONE && !join->table->disk &&
            join->kind != JOIN_RIGHT && join->kind != JOIN_FULL)
            continue;
        db_ssi_read_table(db, join->table);
    }
}

static db_status_t execute_at(db_stmt_t *stmt, const db_temporal_t *clock);

/* A statement that changes data or the schema as it runs: what it calls
 * may not, as the change is under way. Queries, CALL and the session's
 * statements (transactions, cursors, settings) do not. */
static int changes_as_it_runs(const db_stmt_t *s)
{
    switch (s->kind) {
    case ST_SELECT: case ST_CALL: case ST_COPY_OUT: case ST_MDX:
    case ST_BEGIN: case ST_COMMIT: case ST_ROLLBACK: case ST_SAVEPOINT: case ST_ROLLBACK_TO: case ST_RELEASE:
    case ST_SET_TRANSACTION: case ST_SET_CONSTRAINTS: case ST_PREPARE: case ST_DEALLOCATE: case ST_SET_ZONE:
    case ST_DECLARE_CURSOR: case ST_OPEN_CURSOR: case ST_CLOSE_CURSOR: case ST_MOVE_CURSOR:
    case ST_SET_AUTHORIZATION: case ST_SET_SCHEMA: case ST_DISCARD: case ST_LOCK:
        return 0;
    default:
        return 1;
    }
}

/* Every statement runs here. One that changes data counts among those
 * changing it while it runs, which a function it calls reads (routine.c):
 * its AFTER triggers run with none counted (trigger.c). */
db_status_t db_execute_at(db_stmt_t *stmt, const db_temporal_t *clock)
{
    db_under_way_t under_way;
    db_status_t status;
    int changing, rows;
    if (stmt == NULL) return DB_ERROR;
    changing = changes_as_it_runs(stmt) && stmt->db->changing < 65535;
    if (changing) stmt->db->changing++;
    /* A change of rows: what it runs (its keys' and values' functions, its
     * BEFORE triggers) changes data, not the schema; its table is held
     * while its rows change (write_changes). Under a paged writer, what
     * it runs changes no data. */
    rows = (stmt->kind == ST_INSERT || stmt->kind == ST_UPDATE || stmt->kind == ST_DELETE || stmt->kind == ST_MERGE) &&
           !stmt->db->writer;
    if (rows) db_change_starts(stmt->db, NULL, 0, &under_way);
    status = execute_at(stmt, clock);
    if (rows) db_change_made(stmt->db, &under_way);
    if (changing) stmt->db->changing--;
    return status;
}

static db_status_t execute_at(db_stmt_t *stmt, const db_temporal_t *clock)
{
    size_t i;
    db_value_t value, lookup_value;
    const db_expr_t *lower, *upper;
    db_status_t status;
    int indexed, pushed, looked_up;
    if (stmt == NULL) return DB_ERROR;
    looked_up = 0;
    stmt->ssi_keyed = 0;
    /* A statement that reads or writes a table fixes the transaction's
     * isolation level (SET TRANSACTION comes before it). */
    if (stmt->db->transaction && stmt->table && !stmt->table->info) stmt->db->txn_queried = 1;
    if (!stmt->db->writer && stmt->kind == ST_INSERT && stmt->fast_insert != 2) {
        status = fast_insert(stmt);
        if (status != DB_DONE) return status;
    }
    /* A query that calls a function that may change data runs whole in
     * a transaction of its own (or as one statement of the open one), so
     * the changes commit or roll back with it, as PostgreSQL's do. */
    if ((stmt->has_delta || (stmt->kind == ST_SELECT && db_calls_writer(stmt))) && !stmt->delta_running &&
        !stmt->explain_only)
        return execute_delta(stmt, clock);
    if ((stmt->lock_mode || stmt->advisory_calls) && stmt->kind == ST_SELECT && !stmt->lock_running &&
        !stmt->explain_only)
        return execute_locking(stmt, clock);
    restart_cursor(stmt); db_clear_error(stmt->db);
    if (db_check_usable(stmt->db) != DB_OK) return stmt->db->error.code;
    if (stmt->uses_sample) {
        /* xorshift, seeded from the clock and the database's address. */
        db_t *db;
        db = stmt->db;
        if (!db->random) db->random = ((unsigned long)time(NULL) ^ (unsigned long)(size_t)db) | 1UL;
        db->random ^= (db->random << 13) & 0xFFFFFFFFUL;
        db->random ^= db->random >> 17;
        db->random ^= (db->random << 5) & 0xFFFFFFFFUL;
        stmt->sample_seed = db->random;
    }
    if (clock) stmt->clock_value = *clock;
    else if (!stmt->explain_only && (stmt->uses_clock ||
             (!stmt->no_data && stmt->insert_source && stmt->insert_source->uses_clock))) {
        status = db_read_clock(stmt->db,&stmt->clock_value);
        if (status != DB_OK) goto failed;
    }
    status = check_execution(stmt);
    if (status == DB_OK) status = authorize(stmt);
    /* EXPLAIN (COSTS) estimates by the settings and statistics it runs
     * with, not those it was prepared with. */
    if (status == DB_OK && stmt->explain_only && stmt->explain_costs) status = db_plan_costs(stmt);
    if (status != DB_OK) goto failed;
    if (stmt->kind == ST_MDX) {
        /* Its rows, all of them, as a result set: their columns are the
         * axes' tuples, known once it runs. */
        status = db_mdx_execute(stmt);
        if (status != DB_OK) goto failed;
        stmt->result_index = 1;
        stmt->result_row = 0;
        stmt->state = ST_RUNNING;
        return DB_OK;
    }
    if (!stmt->explain_only) {
        if (stmt->left_derived) {
            if (stmt->pushdown) push_values(stmt, stmt->left_derived, 0);
            status = stmt->left_programs ? enclosed_source(stmt) : materialize_source(stmt, stmt->left_derived, 0);
            if (stmt->pushdown) push_values(stmt, stmt->left_derived, 1);
            if (status != DB_OK) goto failed;
        }
        if (stmt->info) {
            status = db_info_refresh(stmt->db, stmt->table);
            if (status != DB_OK) goto failed;
        }
        for (i = 0; i < ds_vec_size(&stmt->joins); i++) {
            db_join_t *join;
            join = (db_join_t *)ds_vec_at(&stmt->joins, i);
            join->keyed_active = join->keyed && (keyed_inputs_few(stmt, i) || keyed_inputs_cheap(stmt, i));
            join->keyed_has_last = 0;
            if (join->lateral_refs || join->keyed_active) join->lateral_stale = 1;
            else if (join->derived) {
                if (stmt->pushdown) push_values(stmt, join->derived, 0);
                status = materialize_source(stmt, join->derived, 0);
                if (stmt->pushdown) push_values(stmt, join->derived, 1);
                if (status != DB_OK) goto failed;
            }
            if (join->info) {
                status = db_info_refresh(stmt->db, join->table);
                if (status != DB_OK) goto failed;
            }
        }
        if (stmt->series) {
            status=start_series(stmt);
            if (status!=DB_OK) goto failed;
        }
        if (stmt->percent) stmt->limit = DB_NONE;
        status = bound_count(stmt, stmt->limit_parameter, &stmt->limit);
        if (status == DB_OK) status = bound_count(stmt, stmt->offset_parameter, &stmt->offset);
        if (status != DB_OK) goto failed;
    }
    /* The window and the table's size now: heap or full sort. */
    if (stmt->kind == ST_SELECT && !stmt->explain_only) db_plan_select_window(stmt);
    indexed = pushed = 0;
    if (stmt->vector_index && !stmt->explain_only) {
        status = vector_access(stmt, &indexed);
        if (status != DB_OK) goto failed;
        pushed = indexed;
    }
    /* Values pushed into an arm with its own index access: they come
     * first while they hold fewer rows than its index range (when its
     * ordered view is current), or a few; the arm's access otherwise. */
    if (!indexed && (stmt->pushed_count || stmt->pushed_range) && !stmt->explain_only &&
        (stmt->range_index || DB_PERIOD_INDEX(stmt) || stmt->index_probe || stmt->unique_probe || stmt->bitmap_count ||
         stmt->key_range || stmt->lower_id || stmt->upper_id)) {
        size_t limit, first, end;
        int exact;
        limit = stmt->unique_probe ? 4 : 64 + ds_vec_size(&stmt->table->rows) / 256;
        if (stmt->range_index && !stmt->order_index && !stmt->spatial_index && !stmt->table->disk &&
            db_index_order_current(stmt->table, stmt->range_index) &&
            index_window(stmt, stmt->range_index, &first, &end, &exact)) limit = end - first;
        status = pushed_access(stmt, &pushed, limit);
        if (status != DB_OK) goto failed;
        indexed = pushed;
    }
    if (!indexed && (stmt->range_index || stmt->order_index || stmt->spatial_index) && !stmt->explain_only) {
        status = start_search_access(stmt, &indexed);
        if (status != DB_OK) goto failed;
    }
    if (!indexed && DB_PERIOD_INDEX(stmt) && !stmt->explain_only) {
        status = period_access(stmt, &indexed);
        if (status != DB_OK) goto failed;
    }
    if (!indexed && (stmt->pushed_count || stmt->pushed_has_after || stmt->pushed_range || stmt->pushed_active) &&
        !stmt->explain_only) {
        status = pushed_access(stmt, &pushed, DB_NONE);
        if (status != DB_OK) goto failed;
        indexed = pushed;
    }
    /* ORDER BY the primary key alone is then the order rows arrive in. */
    if (indexed) {}
    else if (stmt->key_order_plan && stmt->keep && !stmt->explain_only && start_key_cursor(stmt))
        stmt->order_done = !stmt->distinct && !stmt->sorted_distinct && !stmt->windowed && !stmt->grouped &&
                           !stmt->percent && !stmt->with_ties;
    else if (stmt->key_range && !stmt->explain_only) {
        probe_key_range(stmt);
        if (stmt->profile && stmt->range_active) stmt->profile->actual = " | USED KEY RANGE";
    }
    if (stmt->auto_value && !pushed && !stmt->explain_only) {
        status = probe_auto_index(stmt);
        if (status != DB_OK) goto failed;
    }
    if (stmt->probe_list && !pushed && !stmt->explain_only) {
        status = probe_membership(stmt);
        if (status != DB_OK) goto failed;
    }
    if ((stmt->index_probe || stmt->unique_probe) && !pushed && !stmt->explain_only) {
        status = probe_index(stmt);
        if (status != DB_OK) goto failed;
    }
    if (stmt->bitmap_count && !pushed && !stmt->explain_only) {
        status = probe_bitmap(stmt);
        if (status != DB_OK) goto failed;
    }
    lower = stmt->lookup ? stmt->lookup : stmt->lower_id;
    upper = stmt->lookup ? stmt->lookup : stmt->upper_id;
    if (stmt->symmetric_range && !stmt->lookup && !stmt->explain_only) {
        db_value_t lo, hi;
        lo = bound_value(stmt, lower);
        hi = bound_value(stmt, upper);
        if (lo.type != DB_NULL && hi.type != DB_NULL && db_compare_values(&lo, &hi) > 0) {
            lower = stmt->upper_id;
            upper = stmt->lower_id;
        }
    }
    if (stmt->table && stmt->table->disk && !stmt->explain_only) {
        /* An indexed equality goes straight to the point map. */
        if (stmt->lookup && db_disk_indexed(stmt->table)) lower = upper = NULL;
        if (lower) value = bound_value(stmt, lower);
        stmt->scan_first = db_disk_boundary(stmt->db, stmt->table, lower ? &value : NULL, 0,
                                            !stmt->lookup && stmt->lower_open);
        if (stmt->scan_first == DB_NONE) { status = stmt->db->error.code; goto failed; }
        if (upper) value = bound_value(stmt, upper);
        stmt->scan_end = db_disk_boundary(stmt->db, stmt->table, upper ? &value : NULL, 1,
                                          !stmt->lookup && stmt->upper_open);
        if (stmt->scan_end == DB_NONE) { status = stmt->db->error.code; goto failed; }
        if (stmt->page_key_lower) stmt->page_lo_value = bound_value(stmt, stmt->page_key_lower);
        if (stmt->page_key_upper) stmt->page_hi_value = bound_value(stmt, stmt->page_key_upper);
        if (stmt->page_key_symmetric && stmt->page_lo_value.type != DB_NULL &&
            stmt->page_hi_value.type != DB_NULL &&
            db_compare_values(&stmt->page_lo_value, &stmt->page_hi_value) > 0) {
            value = stmt->page_lo_value;
            stmt->page_lo_value = stmt->page_hi_value;
            stmt->page_hi_value = value;
        }
        db_disk_key_window(stmt);
        if ((stmt->kind == ST_SELECT || (stmt->db->writer &&
            (stmt->kind == ST_UPDATE || stmt->kind == ST_DELETE))) && db_disk_indexed(stmt->table)) {
            if (stmt->lookup) value = bound_value(stmt, stmt->lookup);
            status = stmt->count_blocks ? db_disk_count_keys(stmt) : DB_OK;
            if (status == DB_OK) status = db_disk_seek_point(stmt, stmt->lookup ? &value : NULL);
            if (status == DB_OK && stmt->page_secondary) {
                if (stmt->page_secondary->op == OP_IN || stmt->page_secondary->op == OP_BETWEEN)
                    status = secondary_intervals(stmt);
                else if (stmt->page_secondary->op == OP_TS_MATCH) {
                    /* A query that cannot be read is the scan's to judge. */
                    if (run_operand(stmt, stmt->page_secondary->left->next, stmt->text_query_program, &value))
                        status = db_disk_seek_text(stmt, &value);
                } else {
                    value = bound_value(stmt, stmt->page_secondary);
                    status = db_disk_seek_secondary(stmt, &value);
                }
            }
            if (status != DB_OK) goto failed;
        }
    } else if (stmt->lookup != NULL && !stmt->explain_only) {
        if (stmt->lookup_program) {
            status = db_eval(stmt, stmt->lookup_program, NULL, &value);
            if (status != DB_OK) goto failed;
        } else value = bound_value(stmt, stmt->lookup);
        stmt->point_row = resident_point_slot(stmt, &value);
        lookup_value = value;
        looked_up = 1;
    } else if (!stmt->lookup && (stmt->lower_id || stmt->upper_id) && !stmt->explain_only) {
        stmt->scan_first = 0;
        stmt->scan_end = ds_vec_size(&stmt->table->rows);
        if (lower) {
            value = bound_value(stmt, lower);
            stmt->scan_first = value.type == DB_NULL ? stmt->scan_end :
                row_id_boundary(stmt->table, &value, stmt->lower_open);
        }
        if (upper) {
            value = bound_value(stmt, upper);
            stmt->scan_end = value.type == DB_NULL ? 0 :
                row_id_boundary(stmt->table, &value, !stmt->upper_open);
        }
        if (stmt->scan_first > stmt->scan_end) stmt->scan_first = stmt->scan_end;
    }
    if (stmt->db->ssi && !stmt->explain_only) ssi_reads(stmt, looked_up ? &lookup_value : NULL);
    /* On a dense resident table or an exact list of live slots, the
     * source ordinal equals the output ordinal before projection. */
    if (stmt->offset && stmt->kind == ST_SELECT && !stmt->explain_only && !stmt->windowed &&
        stmt->table && !stmt->table->disk && !stmt->series && !stmt->grouped &&
        !stmt->distinct && !ds_vec_size(&stmt->joins) && !ds_vec_size(&stmt->order) && !stmt->scan_fallback &&
        (stmt->probe_exact || (!stmt->where && !stmt->table->holes))) {
        stmt->position = stmt->offset;
        stmt->matched = stmt->offset;
    }
    if (stmt->kind == ST_CALL) {
        /* All the procedure does, or nothing: its own transaction in
         * autocommit, a statement's undo inside one. */
        size_t mark;
        int implicit;
        status = stmt->returning ? batch_create(stmt) : DB_OK;
        if (status == DB_OK) {
            implicit = begin_implicit(stmt->db);
            mark = ds_vec_size(&stmt->db->journal);
            status = db_call(stmt);
            status = end_implicit(stmt->db, implicit, mark, status);
        }
        if (status == DB_OK && stmt->returning) {
            stmt->state = ST_RUNNING;
            return DB_OK;
        }
        if (status == DB_OK && stmt->result_count) {
            /* No OUT parameters: the first result set is read first. */
            stmt->result_index = 1;
            stmt->state = ST_RUNNING;
            return DB_OK;
        }
    } else if (stmt->kind == ST_MATVIEW || stmt->kind == ST_COMMENT || stmt->kind == ST_COLLATION ||
               stmt->kind == ST_POLICY || stmt->kind == ST_PARTITION || stmt->kind == ST_FOREIGN ||
               stmt->kind == ST_DROP_LIST || stmt->kind == ST_OWNED || stmt->kind == ST_EXPR_INDEX ||
               stmt->kind == ST_ALTER_INDEX || stmt->kind == ST_PROPERTY_GRAPH || stmt->kind == ST_TABLE_STORAGE ||
               stmt->kind == ST_CUBE) {
        /* Its statements commit or roll back together. */
        size_t mark;
        int implicit;
        if ((stmt->kind == ST_PROPERTY_GRAPH || (stmt->kind == ST_CUBE && !(stmt->cube_flags & 4))) &&
            (stmt->db->read_only || (!stmt->db->transaction &&
            (stmt->db->next_access_mode ? stmt->db->next_access_mode == 1 : stmt->db->session_read_only)))) {
            status = db_fail_state(stmt->db, "25006", DB_STATE, 0, stmt->kind == ST_CUBE ?
                                   "cannot change a cube in a read-only transaction" :
                                   "cannot change a property graph in a read-only transaction");
            goto failed;
        }
        implicit = begin_implicit(stmt->db);
        mark = ds_vec_size(&stmt->db->journal);
        status = db_graph_dependency(stmt);
        if (status == DB_OK) status = stmt->kind == ST_PROPERTY_GRAPH ? db_property_graph(stmt) :
                                      stmt->kind == ST_CUBE && (stmt->cube_flags & 16) ? db_graph_type_ddl(stmt) :
                                      stmt->kind == ST_CUBE ? db_cube_ddl(stmt) :
                 stmt->kind == ST_COMMENT ? db_comment(stmt) :
                 stmt->kind == ST_COLLATION ? db_collation_statement(stmt) :
                 stmt->kind == ST_POLICY ? db_policy(stmt) : stmt->kind == ST_PARTITION ? db_partition(stmt) :
                 stmt->kind == ST_FOREIGN ? db_foreign(stmt) : stmt->kind == ST_DROP_LIST ? drop_list(stmt) :
                 stmt->kind == ST_OWNED ? db_owned(stmt) : stmt->kind == ST_EXPR_INDEX ? db_expression_index(stmt) :
                 stmt->kind == ST_ALTER_INDEX ? db_alter_index(stmt) :
                 stmt->kind == ST_TABLE_STORAGE ? db_table_storage_statement(stmt) : db_matview(stmt);
        status = end_implicit(stmt->db, implicit, mark, status);
    } else if (stmt->kind == ST_COPY_OUT) status = db_copy_write(stmt);
    else if (stmt->kind >= ST_BEGIN) status = db_control(stmt);
    else if (stmt->kind != ST_SELECT && !temporary_only(stmt) &&
             (stmt->db->read_only || (!stmt->db->transaction &&
              (stmt->db->next_access_mode ? stmt->db->next_access_mode == 1 : stmt->db->session_read_only)))) {
        status = db_fail(stmt->db, DB_STATE, 0, "cannot write in a READ ONLY transaction");
    } else if (stmt->db->writer && stmt->kind != ST_SELECT) {
        status = db_paged_validate(stmt);
        if (status == DB_OK && stmt->returning) status = batch_create(stmt);
        if (status == DB_OK) status = stmt->kind == ST_INSERT ?
            insert_rows(stmt, stmt->table, NULL) : db_paged_mutate(stmt);
        if (status == DB_OK && stmt->returning) {
            stmt->state = ST_RUNNING;
            return DB_OK;
        }
    } else if (stmt->kind != ST_SELECT) {
        /* Allocate output vectors first: a committed write cannot fail later. */
        status = stmt->returning ? batch_create(stmt) : DB_OK;
        if (status == DB_OK && stmt->probe_query) status = probe_query(stmt);
        if (status == DB_OK && (grants_need(stmt) || db_comment_need(stmt) || on_update_need(stmt) ||
                                policies_need(stmt) || partitions_need(stmt) || foreign_need(stmt) ||
                                db_owned_need(stmt) || db_index_expression_need(stmt) || defaults_need(stmt))) {
            /* The change and its grants', comments', policies', triggers'
             * and partitions', all or nothing. */
            size_t mark;
            int implicit, grants, comments, triggers, policies, partitions, foreign, owned, expressions, defaults;
            grants = grants_need(stmt);
            defaults = defaults_need(stmt);
            comments = db_comment_need(stmt);
            triggers = on_update_need(stmt);
            policies = policies_need(stmt);
            partitions = partitions_need(stmt);
            foreign = foreign_need(stmt);
            owned = db_owned_need(stmt);
            expressions = db_index_expression_need(stmt);
            implicit = begin_implicit(stmt->db);
            mark = ds_vec_size(&stmt->db->journal);
            status = DB_OK;
            /* A partitioned table's partitions (views of it) go first. */
            if (stmt->kind == ST_DROP && stmt->drop_partitions)
                status = db_partition_drop_views(stmt->db, stmt->table_name);
            if (status == DB_OK) status = execute_write(stmt);
            if (status == DB_OK && grants) status = grants_follow(stmt);
            if (status == DB_OK && comments) status = db_comment_follow(stmt);
            if (status == DB_OK && triggers && stmt->on_update_count) status = on_update_follow(stmt);
            if (status == DB_OK && triggers && stmt->deferred_key_count) status = defer_keys(stmt);
            if (status == DB_OK && policies) status = policies_follow(stmt);
            if (status == DB_OK && partitions)
                status = stmt->kind == ST_CREATE ? db_partition_table(stmt) : db_partition_follow(stmt);
            if (status == DB_OK && foreign) status = foreign_follow(stmt);
            if (status == DB_OK && owned) status = db_owned_follow(stmt);
            if (status == DB_OK && expressions) status = db_index_expression_follow(stmt);
            if (status == DB_OK && defaults) status = defaults_follow(stmt);
            status = end_implicit(stmt->db, implicit, mark, status);
        } else if (status == DB_OK) status = execute_write(stmt);
        if (stmt->sources) release_guard(stmt);
        if (status == DB_OK && stmt->returning) {
            stmt->state = ST_RUNNING;
            return DB_OK;
        }
    } else {
        status = stmt->point_columns && stmt->vectors ? DB_OK : batch_create(stmt);
        if (status != DB_OK) goto failed;
        if (reads_shared(stmt)) { stmt->db->readers++; stmt->read_guard = 1; }
        else stmt->read_guard = 2;
        stmt->state = ST_RUNNING;
        return DB_OK;
    }
    if (status != DB_OK) goto failed;
    stmt->state = ST_DONE;
    return DB_OK;
failed:
    /* A paged index seek can allocate a cursor before batch_create. */
    if (!stmt->read_guard && stmt->disk_scan) db_disk_close(stmt);
    db_reset(stmt);
    stmt->state = ST_FAILED;
    return status;
}

/* INSERT ... VALUES of one row naming every column, into a resident
 * table with no defaults to apply, generated or identity columns, checks,
 * unique constraints, indexes, foreign keys, versions or periods; no
 * triggers, deltas, RETURNING or subqueries. */
static int fast_insert_shape(db_stmt_t *stmt)
{
    db_table_t *t;
    const db_target_t *targets;
    size_t j, width;
    t = stmt->table;
    if (stmt->kind != ST_INSERT || !t || !stmt->table_name || stmt->insert_source || stmt->default_values ||
        stmt->upsert || stmt->returning || stmt->skip_conflict || stmt->identity_fill || stmt->auto_key ||
        stmt->default_key ||
        stmt->triggers || stmt->view_table || stmt->portion_name || stmt->has_delta || stmt->delta ||
        stmt->sources || stmt->left_derived || stmt->uses_clock || stmt->uses_sample || stmt->probe_query ||
        stmt->explain_only || DB_HAS_CHECKS(stmt) || ds_vec_size(&stmt->generated) ||
        db_history_name(stmt->table_name))
        return 0;
    width = ds_vec_size(&t->columns);
    if (!width || stmt->insert_width != width || ds_vec_size(&stmt->write_exprs) != width ||
        ds_vec_size(&stmt->programs) < width)
        return 0;
    targets = (const db_target_t *)ds_vec_data(&stmt->targets);
    for (j = 0; targets && j < width; j++)
        if (targets[j].column >= width) return 0;
    return 1;
}

/* Room for needed elements in v, growing it geometrically: a reservation
 * of one more each time would copy the vector each time. */
static int vec_room(ds_vec_t *v, size_t needed)
{
    size_t capacity;
    capacity = ds_vec_capacity(v);
    if (needed <= capacity) return 1;
    capacity = capacity > DB_NONE / 4 ? needed : capacity * 2;
    if (capacity < needed) capacity = needed;
    if (capacity < 8) capacity = 8;
    return ds_vec_reserve(v, capacity) == DS_OK || ds_vec_reserve(v, needed) == DS_OK;
}

/* The journal's last change, when it inserted into t the rows just
 * before position and no savepoint follows it: the next row joins it. */
static db_change_t *insert_to_extend(db_t *db, db_table_t *t, size_t position)
{
    db_change_t *last;
    size_t n;
    n = DB_VSIZE(&db->journal);
    /* Beside parked transactions each statement keeps a change of its
     * own, which a conflict undoes (concurrency.c); and on a copy that
     * captures a write, whose primary applies only the changes past those
     * a block made before (writeset.c). */
    if (!n || db->parked || (db->reader_copy & DB_COPY_WRITES)) return NULL;
    if (DB_VSIZE(&db->savepoints) &&
        ((db_savepoint_t *)DB_VDATA(&db->savepoints) + DB_VSIZE(&db->savepoints) - 1)->change_count > n - 1)
        return NULL;
    last = (db_change_t *)DB_VDATA(&db->journal) + n - 1;
    if (last->kind != ST_INSERT || last->table != t || last->name != t->name || last->shape ||
        last->first + last->count != position || DB_VSIZE(&last->items) != last->count)
        return NULL;
    /* An updatable ledger table's statements each keep their own, which
     * its history is written from as each ends (ledger.c). */
    if (db_ledger_present(db) && db_is_ledger(db, t) == DB_LEDGER_UPDATABLE) return NULL;
    return last;
}

/* One row of fast_insert_shape, as the general path stores it: the same
 * checks before (the statement still valid, privileges, a writable
 * transaction), the same values, NOT NULL and key errors, and the same
 * journal, the row joining the previous INSERT's change when that
 * inserted the rows just before it. DB_DONE: another path must run it. */
static db_status_t fast_insert(db_stmt_t *stmt)
{
    db_t *db;
    db_table_t *t;
    db_column_t *columns;
    db_program_t **programs;
    const db_target_t *targets;
    db_value_t *row, value;
    db_change_t entry, *extend;
    db_row_slot_t *slot;
    db_key_t key;
    size_t width, j, position;
    db_status_t status;
    size_t *hit;
    bool inserted;
    db = stmt->db;
    t = stmt->table;
    memset(&entry, 0, sizeof(entry));
    if (!t) return DB_DONE;
    if (!stmt->fast_insert || stmt->fast_insert_version != t->version) {
        stmt->fast_insert = fast_insert_shape(stmt) ? 1 : 2;
        stmt->fast_insert_version = t->version;
    }
    if (stmt->fast_insert != 1 || db->has_triggers || db->has_assertions || db->trigger_depth ||
        (db->live && (db->uncertain || db->read_store)) || db_ivm_reads(db, t) || db_calls_writer(stmt))
        return DB_DONE;
    /* An updatable ledger table's history is written as a statement ends. */
    if (db_ledger_present(db) && db_is_ledger(db, t) == DB_LEDGER_UPDATABLE) return DB_DONE;
    /* The table as it is now: constraints and indexes come and go. */
    if (t->disk || t->detached || t->on_commit_delete || t->identity || t->sequence || t->view_text || t->info ||
        DB_VSIZE(&t->generated) || DB_VSIZE(&t->uniques) || DB_VSIZE(&t->checks) || DB_VSIZE(&t->indexes) ||
        t->build || DB_VSIZE(&t->foreign_keys) || db_has_overlaps(t) || db_references_involved(db, t))
        return DB_DONE;
    /* The rows change, at the end: a column mirror catches up. */
    t->write_serial++;
    t->append_serial++;
    /* restart_cursor, for a statement that holds nothing from its last run. */
    if (stmt->read_guard || stmt->text_chunks || stmt->buffered || DB_VSIZE(&stmt->returned) ||
        DB_VSIZE(&stmt->final_ids))
        restart_cursor(stmt);
    else {
        stmt->batch.row_count = 0;
        stmt->state = ST_READY;
        stmt->position = stmt->matched = stmt->emitted = stmt->changes = 0;
        stmt->point_row = DB_NONE;
        stmt->cancelled = 0;
    }
    db_clear_error(db);
    if (db_check_usable(db) != DB_OK) return db->error.code;
    status = check_execution(stmt);
    /* authorize's case for INSERT: the statement's privileges. */
    if (status == DB_OK) status = db_check_privileges(stmt);
    if (status == DB_OK && !t->temporary &&
        (db->read_only || (!db->transaction && (db->next_access_mode ? db->next_access_mode == 1 : db->session_read_only))))
        status = db_fail(db, DB_STATE, 0, "cannot write in a READ ONLY transaction");
    if (status != DB_OK) goto failed;
    /* check_execution may have retyped the statement: still this shape? */
    if (stmt->table != t || stmt->fast_insert_version != t->version) return DB_DONE;
    width = DB_VSIZE(&t->columns);
    columns = (db_column_t *)DB_VDATA(&t->columns);
    programs = (db_program_t **)DB_VDATA(&stmt->programs);
    targets = (const db_target_t *)DB_VDATA(&stmt->targets);
    row = (db_value_t *)db_calloc(db, width, sizeof(*row));
    if (!row) { status = db_alloc_error(db); goto failed; }
    for (j = 0; j < width; j++) {
        size_t column;
        column = targets ? targets[j].column : j;
        status = db_eval(stmt, programs[j], NULL, &value);
        if (status == DB_OK) status = db_copy_cell(db, &columns[column], &value, &row[column]);
        if (status != DB_OK) goto discard;
    }
    position = DB_VSIZE(&t->rows);
    if (t->last_id == DB_ROW_ID_MAX || position == DB_NONE) {
        status = db_fail(db, DB_LIMIT, 0, "row count overflow");
        goto discard;
    }
    /* Every allocation before the row is published. A live database
     * journals autocommit rows too: the commit below writes them. */
    extend = NULL;
    if (db->transaction || db->live) {
        extend = insert_to_extend(db, t, position);
        if (extend) {
            if (!vec_room(&extend->items, DB_VSIZE(&extend->items) + 1)) goto memory;
        } else {
            entry.kind = ST_INSERT;
            entry.table = t;
            entry.name = t->name;
            entry.first = position;
            entry.count = 1;
            ds_vec_init(&entry.items, sizeof(db_value_t *), &db->context);
            if (ds_vec_reserve(&entry.items, 1) != DS_OK || !vec_room(&db->journal, DB_VSIZE(&db->journal) + 1))
                goto memory;
        }
    }
    if (!reserve_rows(db, t, position + 1)) goto memory;
    if (t->primary != DB_NONE) {
        if (!reserve_keys(db, t, db_keymap_size(&t->index) + 1)) goto memory;
        db_primary_key(&row[t->primary], &key);
        hit = db_keymap_emplace(&t->index, &key, &inserted);
        if (!hit) goto memory;
        if (!inserted) {
            status = db_primary_violation(db, t, &row[t->primary]);
            goto discard;
        }
        *hit = position;
        db_note_key(db, t, &key);
    }
    /* Published: nothing below can fail. */
    (void)ds_vec_resize(&t->rows, position + 1, NULL);
    slot = db_slot(t, position);
    slot->stored = row;
    slot->id = ++t->last_id;
    db_unique_publish(db, t, row, position);
    if (extend) {
        (void)ds_vec_push(&extend->items, &row);
        extend->count++;
    } else if (db->transaction || db->live) {
        (void)ds_vec_push(&entry.items, &row);
        (void)ds_vec_push(&db->journal, &entry);
    }
    stmt->changes = 1;
    stmt->state = ST_DONE;
    if (db->live && !db->transaction) {
        /* Autocommit, as execute_changes ends it: written and synced, or
         * undone. */
        status = db_finish_transaction(db);
        if (status != DB_OK) {
            db_undo_to(db, 0);
            stmt->changes = 0;
            goto failed;
        }
    }
    return DB_OK;
memory:
    status = db_alloc_error(db);
discard:
    if (entry.items.data) ds_vec_destroy(&entry.items);
    db_row_destroy(db, row, width);
failed:
    db_reset(stmt);
    stmt->state = ST_FAILED;
    return status;
}

db_status_t db_eval_values_row(db_stmt_t *s, size_t index, db_value_t *out)
{
    size_t i, width;
    db_program_t **programs;
    db_status_t status;
    width = s->batch.column_count;
    programs = (db_program_t **)ds_vec_data(&s->programs) + index * width;
    for (i = 0; i < width; i++) {
        status = db_eval(s, programs[i], NULL, out+i);
        if (status != DB_OK) return status;
        status = db_widen_zoned(s->db, out+i, s->vectors[i].type, 0);
        if (status != DB_OK) return status;
    }
    return DB_OK;
}

static db_status_t fetch_values(db_stmt_t *s)
{
    db_value_t row[DB_MAX_COLUMNS];
    db_status_t rc;
    size_t i, width, rows;
    width = s->batch.column_count;
    rows = ds_vec_size(&s->programs) / width;
    if (s->position < s->offset) s->position = s->offset;
    while (s->position < rows && s->emitted < s->limit &&
           s->batch.row_count < s->batch_capacity) {
        if (DB_INTERRUPTED(s->db)) return DB_CANCELLED;
        rc = db_eval_values_row(s, s->position, row);
        if (rc != DB_OK) return rc;
        for (i = 0; i < width; i++)
            db_store_vector_value(s->db, &s->vectors[i], s->batch.row_count, row+i);
        s->position++;
        s->emitted++;
        s->batch.row_count++;
    }
    return s->batch.row_count ? DB_ROW : DB_DONE;
}

static db_status_t fetch_point(db_stmt_t *s)
{
    const db_value_t *row;
    size_t i;
    if (s->position || s->point_row==DB_NONE || s->offset || !s->limit) return DB_DONE;
    /* A lookup by key marks its row for the buffer pool's clock. */
    row = db_row_get(s->db, s->table, db_slot(s->table, s->point_row));
    db_row_mark(s->table, s->point_row);
    for (i=0;i<s->batch.column_count;i++) {
        if (s->point_columns[i] == DB_NONE) {
            db_value_t id;
            id = db_row_id_value(db_slot(s->table, s->point_row)->id);
            db_store_vector_value(s->db, &s->vectors[i], 0, &id);
        } else db_store_vector_value(s->db, &s->vectors[i], 0, &row[s->point_columns[i]]);
    }
    s->position=1;
    s->batch.row_count=1;
    return DB_ROW;
}

/* Returned rows own their cells until the next execute, reset or finalize. */
static db_status_t fetch_returned(db_stmt_t *s)
{
    db_value_t *row;
    size_t i;
    while (s->batch.row_count < s->batch_capacity &&
           s->returned_position < ds_vec_size(&s->returned)) {
        row = *(db_value_t **)ds_vec_at(&s->returned, s->returned_position++);
        for (i = 0; i < s->batch.column_count; i++)
            db_store_vector_value(s->db, &s->vectors[i], s->batch.row_count, &row[i]);
        s->batch.row_count++;
    }
    return s->batch.row_count ? DB_ROW : DB_DONE;
}

static db_status_t fetch_batch(db_stmt_t *stmt, const db_batch_t **out)
{
    db_status_t status;
    if (out != NULL) *out = NULL;
    if (stmt == NULL || out == NULL) return DB_ERROR;
    db_clear_error(stmt->db);
    if (stmt->state == ST_DONE) return DB_DONE;
    if (stmt->state != ST_RUNNING) return db_fail(stmt->db, DB_STATE, 0, "execute a valid statement before fetching");
    if (DB_INTERRUPTED(stmt->db)) { status = DB_CANCELLED; goto failed; }
    if (stmt->cancelled) {
        status = db_fail(stmt->db, DB_CANCELLED, 0, "query cancelled"); goto failed;
    }
    if (stmt->result_index) return result_batch(stmt, out);
    if (!stmt->grouped && !stmt->distinct && !ds_vec_size(&stmt->order) &&
        !ds_vec_size(&stmt->joins) && !stmt->windowed) clear_text_chunks(stmt);
    stmt->batch.row_count = 0;
    if (stmt->explain_only) {
        if (stmt->position++ == 0) {
            ((unsigned char *)stmt->vectors[0].valid)[0] = 1;
            ((db_text_t *)stmt->vectors[0].texts)[0].data = stmt->plan;
            ((db_text_t *)stmt->vectors[0].texts)[0].size = strlen(stmt->plan);
            stmt->batch.row_count = 1; *out = &stmt->batch;
            return DB_ROW;
        }
        release_guard(stmt); stmt->state = ST_DONE; return DB_DONE;
    }
    /* A probe the execution already made (RETURNING's rows, a buffered
     * query's) is not made again. */
    if (stmt->probe_query && !stmt->query_probed && stmt->limit && !stmt->returning && !stmt->buffered) {
        status = probe_query(stmt);
        if (status != DB_OK) goto failed;
    }
    if (stmt->returning || stmt->buffered) status = fetch_returned(stmt);
    else if (stmt->point_columns && !stmt->scan_fallback) status=fetch_point(stmt);
    else if (stmt->values_query && !ds_vec_size(&stmt->order)) status = fetch_values(stmt);
    else status = db_fetch_select(stmt);
    /* An evicted row that could not come back: no row of it goes out. */
    if ((status == DB_ROW || status == DB_DONE) && stmt->db->row_fault != DB_OK)
        status = db_row_fault_check(stmt->db);
    if (status == DB_DONE) {
        release_guard(stmt); stmt->state = ST_DONE;
        return DB_DONE;
    }
    if (status != DB_ROW) goto failed;
    *out = &stmt->batch;
    return DB_ROW;
failed:
    release_guard(stmt); stmt->state = ST_FAILED;
    stmt->batch.row_count = 0;
    return status;
}

/* Profile the ordinary fetch path, including any blocking operators. The
 * caller receives a single independent row after the read guard is released. */
static db_status_t next_profiled(db_stmt_t *s, const db_batch_t **out);

/* pg_stat_database: an autocommit query counted as committed that fails
 * while its rows are read rolled back instead. */
static db_status_t next_counted(db_stmt_t *s, const db_batch_t **out)
{
    db_status_t status;
    status = next_profiled(s, out);
    /* Notifications the rows' functions made, outside a transaction. */
    if (s && status != DB_ROW && status != DB_BUSY) db_notify_rows_done(s->db, status != DB_DONE);
    if (s && s->stat_committed && status != DB_ROW && status != DB_DONE && status != DB_BUSY) {
        s->stat_committed = 0;
        if (s->db->stat_commits) s->db->stat_commits--;
        s->db->stat_rollbacks++;
    } else if (s && status == DB_DONE) s->stat_committed = 0;
    return status;
}

db_status_t db_next(db_stmt_t *s, const db_batch_t **out)
{
    struct timespec begin, end;
    db_status_t status;
    if (!s || !s->stat_open || clock_gettime(CLOCK_MONOTONIC, &begin) != 0) return next_counted(s, out);
    status = next_counted(s, out);
    if (clock_gettime(CLOCK_MONOTONIC, &end) == 0 && s->stat_generation == s->db->query_stats_generation + 1 &&
        s->stat_entry < s->db->query_stats_count) {
        db_query_stats_t *e;
        double ms;
        e = &s->db->query_stats[s->stat_entry];
        ms = stat_ms(&begin, &end);
        e->total += ms;
        s->stat_ms += ms;
        if (status == DB_ROW && out && *out) e->rows += (unsigned long)(*out)->row_count;
    }
    return status;
}

static db_status_t next_profiled(db_stmt_t *s, const db_batch_t **out)
{
    db_profile_t *p;
    const db_batch_t *batch;
    struct timespec begin, end;
    db_status_t status;
    db_page_scan_stats_t pages;
    size_t i;
    unsigned long rows, batches, candidates, matches, scans;
    db_join_t *join;
    double micros;
    if (!s || !out || !s->profile || s->state != ST_RUNNING)
        return fetch_batch(s, out);
    *out = NULL;
    if (clock_gettime(CLOCK_MONOTONIC, &begin) != 0) {
        release_guard(s);
        s->state = ST_FAILED;
        return db_fail(s->db, DB_ERROR, 0, "cannot read profiling clock");
    }
    rows = batches = 0;
    while ((status = fetch_batch(s, &batch)) == DB_ROW) {
        if (batch->row_count > ULONG_MAX - rows) {
            release_guard(s);
            s->state = ST_FAILED;
            return db_fail(s->db, DB_RANGE, 0, "profile row count overflow");
        }
        rows += (unsigned long)batch->row_count;
        batches++;
    }
    if (status != DB_DONE) return status;
    if (clock_gettime(CLOCK_MONOTONIC, &end) != 0) {
        s->state = ST_FAILED;
        return db_fail(s->db, DB_ERROR, 0, "cannot read profiling clock");
    }
    micros = elapsed_us(&begin, &end);
    p = s->profile;
    db_page_scan_stats(s, &pages);
    sprintf(p->numbers[1], "%lu", rows);
    sprintf(p->numbers[2], "%lu", batches);
    sprintf(p->numbers[3], "%.0f", micros);
    sprintf(p->numbers[4], "%lu", pages.page_reads);
    sprintf(p->numbers[5], "%lu", pages.base_rows);
    sprintf(p->numbers[6], "%lu", (unsigned long)s->covered_count);
    candidates = matches = scans = 0;
    for (i = 0; i < ds_vec_size(&s->joins); i++) {
        join = (db_join_t *)ds_vec_at(&s->joins, i);
        if (join->stats.candidates > ULONG_MAX - candidates || join->stats.matches > ULONG_MAX - matches ||
            join->stream_scans > ULONG_MAX - scans) {
            s->state = ST_FAILED;
            return db_fail(s->db, DB_RANGE, 0, "profile join count overflow");
        }
        candidates += (unsigned long)join->stats.candidates;
        matches += (unsigned long)join->stats.matches;
        scans += (unsigned long)join->stream_scans;
    }
    sprintf(p->numbers[7], "%lu", candidates);
    sprintf(p->numbers[8], "%lu", matches);
    sprintf(p->numbers[9], "%lu", s->filtered_prefixes);
    sprintf(p->numbers[10], "%lu", scans);
    sprintf(p->numbers[11], "%.0f", p->setup_us);
    sprintf(p->numbers[12], "%.0f", p->setup_us + micros);
    strcpy(p->numbers[13], p->access);
    sprintf(p->numbers[14], "%lu", (unsigned long)p->candidates);
    /* Hybrid candidates, as db_search_stats reports them (redacted alike). */
    {
        static const char *const sources[] = {"none", "range", "in", "text", "point"};
        db_search_stats_t st;
        db_search_stats(s, &st);
        p->numbers[15][0] = '\0';
        if (st.range_used) strcat(p->numbers[15], "range");
        if (st.text_used) strcat(p->numbers[15], *p->numbers[15] ? "+text" : "text");
        if (st.spatial_used) strcat(p->numbers[15], *p->numbers[15] ? "+point" : "point");
        if (!*p->numbers[15]) strcpy(p->numbers[15], "none");
        sprintf(p->numbers[16], "%lu", (unsigned long)st.range_candidates);
        sprintf(p->numbers[17], "%lu", (unsigned long)st.text_candidates);
        sprintf(p->numbers[18], "%lu", (unsigned long)st.spatial_candidates);
        sprintf(p->numbers[19], "%lu", (unsigned long)st.candidates);
        sprintf(p->numbers[20], "%lu", (unsigned long)st.distance_calls);
        strcpy(p->numbers[21], st.budget_source > 0 && st.budget_source <= DB_SOURCE_POINT ? sources[st.budget_source]
                                                                                          : "none");
        sprintf(p->numbers[22], "%lu", (unsigned long)st.budget_rows);
    }
    p->valid = 1;
    for (i = 0; i < PROFILE_COLUMNS; i++) {
        p->texts[i].data = i ? p->numbers[i] : s->plan;
        p->texts[i].size = strlen(p->texts[i].data);
        p->vectors[i].type = PROFILE_TEXT(i) ? DB_TEXT : DB_BIGINT;
        p->vectors[i].valid = &p->valid;
        p->vectors[i].texts = &p->texts[i];
        p->vectors[i].reals = NULL;
    }
    /* A prepared plan can choose a different input on the next bind.
     * Annotate this execution's result only. */
    if (p->actual) {
        char *plan;
        size_t size;
        size = p->texts[0].size + strlen(p->actual);
        plan = (char *)db_text_alloc(s, size + 1);
        if (!plan) { s->state = ST_FAILED; return db_alloc_error(s->db); }
        strcpy(plan, s->plan);
        strcat(plan, p->actual);
        p->texts[0].data = plan;
        p->texts[0].size = size;
    }
    p->batch.column_count = PROFILE_COLUMNS;
    p->batch.row_count = 1;
    p->batch.columns = p->vectors;
    *out = &p->batch;
    return DB_ROW;
}

db_status_t db_lookup_integers(db_stmt_t *s, const long *keys, size_t count,
                               db_integer_hit_t *out)
{
    return db_lookup_visible(s, keys, count, out, NULL);
}

/* Checks and binds the keys of a batch of point probes. */
static db_status_t point_start(db_stmt_t *s, const long *keys, size_t count)
{
    size_t i;
    db_status_t status;
    if (s->state == ST_RUNNING)
        return db_fail(s->db, DB_BUSY, 0, "reset the cursor before binding");
    status = db_check_usable(s->db);
    if (status != DB_OK) return status;
    if (s->table->detached || s->table_version != s->table->version)
        return db_fail(s->db, DB_STATE, 0, "table definition changed; prepare again");
    for (i = 0; i < count; i++) {
        if (keys[i] < DB_INTEGER_MIN || keys[i] > DB_INTEGER_MAX)
            return db_fail(s->db, DB_RANGE, 0, "INTEGER binding out of range");
        if ((s->limit_parameter || s->offset_parameter) &&
            (keys[i] < 0 || (unsigned long)keys[i] > DB_NONE))
            return db_fail(s->db, DB_RANGE, 0, "row count outside supported range");
    }
    if (!s->db->function_depth && s->db->settings[DB_SETTING_STATEMENT_TIMEOUT]) {
        s->db->statement_started = (unsigned long)clock();
        db_progress_reconfigure(s->db);
    }
    status = db_bind_integer(s, 1, keys[count-1]);
    if (status != DB_OK) return status;
    if (s->table->disk) {
        db_disk_close(s);
        memset(&s->page_stats, 0, sizeof(s->page_stats));
    }
    return DB_OK;
}

static db_status_t point_end(db_stmt_t *s, db_status_t status)
{
    if (s->table->disk) db_disk_close(s);
    if (status != DB_OK) { s->state = ST_FAILED; return status; }
    s->batch.row_count = 0;
    s->cancelled = 0;
    s->state = ST_DONE;
    return DB_OK;
}

/* One probe: the projected cell of the key's visible row, or NULL. A
 * paged cell lives until the next probe. */
static db_status_t point_cell(db_stmt_t *s, long key, const db_kv_visibility_t *visibility,
                              size_t count, const db_value_t **out)
{
    size_t slot;
    db_value_t value;
    const db_value_t *cell;
    *out = NULL;
    if ((s->offset_parameter ? (size_t)key : s->offset) ||
        !(s->limit_parameter ? (size_t)key : s->limit)) return DB_OK;
    if (s->table->disk) return db_disk_point_cell(s, key, visibility, count, out);
    db_value_clear(&value);
    value.type = DB_INTEGER;
    value.u.basic.integer = key;
    slot = resident_point_slot(s, &value);
    if (s->db->ssi) {
        if (s->lookup_row_id) db_ssi_read_table(s->db, s->table);
        else db_ssi_read_primary(s->db, s->table, &value);
    }
    if (slot == DB_NONE) return DB_OK;
    cell = db_row_get(s->db, s->table, db_slot(s->table, slot));
    if (s->db->row_fault != DB_OK) return db_row_fault_check(s->db);
    if (!cell) return DB_OK;
    db_row_mark(s->table, slot);
    if (visibility && !db_kv_visible_row(cell, visibility)) return DB_OK;
    *out = cell + s->point_columns[0];
    return DB_OK;
}

db_status_t db_lookup_visible(db_stmt_t *s, const long *keys, size_t count,
                              db_integer_hit_t *out, const db_kv_visibility_t *visibility)
{
    size_t i;
    const db_value_t *cell;
    db_status_t status;
    if (!s || (count && (!keys || !out))) return DB_ERROR;
    db_clear_error(s->db);
    if (s->integer_point_api != 1)
        return db_fail(s->db, DB_TYPE, 0, "expected a parameterized single-column INTEGER key lookup");
    if (count == 0) return DB_OK;
    status = point_start(s, keys, count);
    if (status != DB_OK) return status;
    for (i = 0; i < count; i++) {
        if (DB_INTERRUPTED(s->db)) { status = DB_CANCELLED; break; }
        if (i && keys[i] == keys[i-1]) { out[i] = out[i-1]; continue; }
        out[i].found = out[i].valid = 0;
        out[i].value = 0;
        status = point_cell(s, keys[i], visibility, count, &cell);
        if (status != DB_OK) break;
        if (!cell) continue;
        out[i].found = 1;
        if (cell->type != DB_NULL) {
            out[i].valid = 1;
            out[i].value = cell->u.basic.integer;
        }
    }
    return point_end(s, status);
}

/* The same probes for a value column of any type: sink sees each key's
 * cell (NULL when absent) before the next probe, or repeat for a key
 * equal to the one before it. */
db_status_t db_lookup_cells(db_stmt_t *s, const long *keys, size_t count,
                            const db_kv_visibility_t *visibility, db_point_sink_t sink, void *arg)
{
    size_t i;
    const db_value_t *cell;
    db_status_t status;
    if (!s || !sink || (count && !keys)) return DB_ERROR;
    db_clear_error(s->db);
    if (!s->integer_point_api)
        return db_fail(s->db, DB_TYPE, 0, "expected a parameterized single-column INTEGER key lookup");
    if (count == 0) return DB_OK;
    status = point_start(s, keys, count);
    if (status != DB_OK) return status;
    for (i = 0; i < count; i++) {
        if (DB_INTERRUPTED(s->db)) { status = DB_CANCELLED; break; }
        if (i && keys[i] == keys[i-1]) {
            status = sink(arg, i, NULL, 1);
            if (status != DB_OK) break;
            continue;
        }
        status = point_cell(s, keys[i], visibility, count, &cell);
        if (status == DB_OK) status = sink(arg, i, cell, 0);
        if (status != DB_OK) break;
    }
    return point_end(s, status);
}

db_status_t db_lookup_integer(db_stmt_t *s, long key, long *value, int *valid)
{
    db_integer_hit_t hit;
    db_status_t rc;
    if (!s || !value || !valid) return DB_ERROR;
    *valid = 0;
    *value = 0;
    rc = db_lookup_integers(s, &key, 1, &hit);
    if (rc != DB_OK) return rc;
    *valid = hit.valid;
    *value = hit.value;
    return hit.found ? DB_ROW : DB_DONE;
}

/* FOREIGN_KEY_CHECKS = 1: each waiting foreign key added, in the order
 * the tables were created; existing rows are checked as ALTER TABLE ...
 * ADD checks them. One that fails stays waiting, with those after it. */
db_status_t db_pending_keys(db_t *db)
{
    char *text;
    const char *key;
    db_status_t status;
    while (ds_vec_size(&db->pending_keys)) {
        /* The table's key, a NUL, then the statement. */
        text = *(char **)ds_vec_at(&db->pending_keys, 0);
        key = text;
        status = ds_rh_map_get(&db->catalog, &key) ? db_sql_run(db, text + strlen(text) + 1, 0, NULL, NULL) : DB_OK;
        if (status != DB_OK) return status;
        ds_vec_erase(&db->pending_keys, 0, NULL);
        db_free(db, text);
    }
    return DB_OK;
}

#undef db_prepare

/* The public entry: MySQL's executable comments, and the escapes and
 * quoting the session's mode asks for, rewritten into standard SQL. */
/* ROLLBACK (to a savepoint, too) or ABORT: what the memory reserve is
 * for. */
int db_ends_transaction(const char *sql)
{
    static const char *const words[] = {"ROLLBACK", "ABORT"};
    size_t i, k;
    while (*sql == ' ' || *sql == '\t' || *sql == '\n' || *sql == '\r') sql++;
    for (i = 0; i < 2; i++) {
        for (k = 0; words[i][k] && (sql[k] == words[i][k] || sql[k] == words[i][k] + ('a' - 'A')); k++) continue;
        if (!words[i][k] && !((sql[k] >= 'a' && sql[k] <= 'z') || (sql[k] >= 'A' && sql[k] <= 'Z') ||
                              (sql[k] >= '0' && sql[k] <= '9') || sql[k] == '_'))
            return 1;
    }
    return 0;
}

static db_status_t prepare_text(db_t *db, const char *sql, db_stmt_t **out);

db_status_t db_prepare(db_t *db, const char *sql, db_stmt_t **out)
{
    db_status_t status;
    int reserve;
    if (out != NULL) *out = NULL;
    if (db == NULL || sql == NULL || out == NULL) return DB_ERROR;

    reserve = db_ends_transaction(sql);
    db->memory_reserve += reserve;
    status = prepare_text(db, sql, out);
    db->memory_reserve -= reserve;
    if (status == DB_OK && *out && db->settings[DB_SETTING_TRACK_STATEMENTS] && !db->execute_depth) {
        /* pg_stat_statements counts it under its text. */
        size_t size;
        while (*sql == ' ' || *sql == '\t' || *sql == '\n' || *sql == '\r') sql++;
        size = strlen(sql);
        while (size && (sql[size - 1] == ' ' || sql[size - 1] == '\t' || sql[size - 1] == '\n' ||
                        sql[size - 1] == '\r' || sql[size - 1] == ';'))
            size--;
        /* A long text counts under its first 4 KB. */
        if (size > 4096) size = 4096;
        (*out)->stat_text = (char *)db_arena_alloc(*out, size + 1);
        if ((*out)->stat_text) {
            memcpy((*out)->stat_text, sql, size);
            (*out)->stat_text[size] = '\0';
            (*out)->stat_size = size;
        }
    }
    return status;
}

/* SET, RESET and SHOW read the same in every language. */
static int session_text(const char *sql)
{
    static const char *const words[] = {"set", "reset", "show"};
    size_t i, k, at;
    for (at = 0; sql[at] == ' ' || sql[at] == '\t' || sql[at] == '\n' || sql[at] == '\r'; at++) {}
    for (i = 0; i < 3; i++) {
        for (k = 0; words[i][k] && (sql[at + k] | 32) == words[i][k]; k++) {}
        if (!words[i][k] && !((sql[at + k] >= 'a' && sql[at + k] <= 'z') || (sql[at + k] >= 'A' && sql[at + k] <= 'Z') ||
                              (sql[at + k] >= '0' && sql[at + k] <= '9') || sql[at + k] == '_'))
            return 1;
    }
    return 0;
}

static db_status_t prepare_text(db_t *db, const char *sql, db_stmt_t **out)
{
    char *text;
    size_t size;
    db_status_t status;
    int from_gql;
    size = 0;
    while (size <= db->config.max_sql_bytes && sql[size] != '\0') size++;
    if (size > db->config.max_sql_bytes) {
        db_clear_error(db);
        return db_fail(db, DB_LIMIT, size, "SQL size limit exceeded");
    }
    if (db->settings[DB_SETTING_LANGUAGE] == DB_LANGUAGE_CQL) {
        /* CQL (cql.c): compiled into SQL, or a session statement as it is. */
        status = db_cql_rewrite(db, sql, size, &text);
        if (status != DB_OK) return status;
        status = db_prepare_sql(db, text ? text : sql, out);
        db_free(db, text);
        if (status == DB_OK && !session_text(sql)) (*out)->language = DB_LANGUAGE_CQL + 1;
        if (status == DB_OK && db->cql_catalog) {
            /* system_schema's rows and DESCRIBE's, made from the catalog
             * and the session's keyspace: a schema change or USE prepares
             * the statement again. */
            (*out)->catalog_text = 1;
            (*out)->ddl_serial = db->ddl_serial;
            (*out)->resolves = 1;
            (*out)->resolution_serial = db->resolution_serial;
        }
        db->cql_catalog = 0;
        if (status == DB_OK && text) {
            /* What CQL's protocol describes the statement by. */
            size_t k;
            for (k = 0; k < 4; k++) {
                (*out)->cql_info[k] = db->cql_info[k];
                db->cql_info[k] = NULL;
            }
        }
        return status;
    }
    if (!session_text(sql) && db_mdx_text(sql, size, db->settings[DB_SETTING_LANGUAGE] == DB_LANGUAGE_MDX)) {
        /* MDX (mdx.c): a query of a cube, in either language. */
        status = db_mdx_prepare(db, sql, size, out);
        if (status == DB_OK) (*out)->language = (int)db->settings[DB_SETTING_LANGUAGE] + 1;
        return status;
    }
    status = db_mysql_rewrite(db, sql, size, &text);
    if (status != DB_OK) return status;
    from_gql = 0;
    {
        char *gql;
        status = db_gql_rewrite(db, text ? text : sql, text ? strlen(text) : size, &gql);
        if (status != DB_OK) {
            db_free(db, text);
            return status;
        }
        if (gql) {
            db_free(db, text);
            text = gql;
            from_gql = 1;
        }
    }
    {
        char *doc;
        status = db_document_rewrite(db, text ? text : sql, text ? strlen(text) : size, &doc);
        if (status != DB_OK) {
            db_free(db, text);
            return status;
        }
        if (doc) {
            db_free(db, text);
            text = doc;
            from_gql = 1;
        }
    }
    status = db_prepare_sql(db, text ? text : sql, out);
    db_free(db, text);
    if (status == DB_OK && !session_text(sql)) (*out)->language = (int)db->settings[DB_SETTING_LANGUAGE] + 1;
    if (status == DB_OK && from_gql) {
        /* GQL read the graph's definition (and CREATE GRAPH whether it is
         * there, and its type), a document call its collection's (which
         * fields hold no arrays): a change to them prepares it again. */
        (*out)->catalog_text = 1;
        (*out)->ddl_serial = db->ddl_serial;
        (*out)->resolves = 1;
        (*out)->resolution_serial = db->resolution_serial;
    }
    return status;
}
