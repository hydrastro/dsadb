#include "internal.h"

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
    default: return "ERROR";
    }
}

db_status_t db_open(const db_config_t *config, db_t **out)
{
    db_config_t defaults;
    db_config_t chosen;
    db_t *db;
    ds_swiss_map_config_t map;
    db_status_t status;
    if (out == NULL) return DB_ERROR;
    *out = NULL;
    db_config_init(&defaults);
    chosen = config != NULL ? *config : defaults;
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
    db->config = chosen;
    db->sort_memory = chosen.memory_limit / 8;
    if (db->sort_memory > 1048576UL) db->sort_memory = 1048576UL;
    db->used = db->peak = sizeof(*db);
    db_memory_init(db);
    ds_vec_init(&db->journal, sizeof(db_change_t), &db->context);
    ds_vec_init(&db->savepoints, sizeof(db_savepoint_t), &db->context);
    db_clear_error(db);
    ds_swiss_map_config_init(&map);
    map.key_size = sizeof(char *); map.value_size = sizeof(db_table_t *);
    map.hash = ds_rh_map_hash_cstr; map.equal = ds_rh_map_equal_cstr;
    map.context = &db->context;
    if (ds_swiss_map_init(&db->catalog, &map, 16) != DS_OK) {
        status = db->allocation_error;
        chosen.release(db, chosen.allocator_user);
        return status;
    }
    *out = db;
    return DB_OK;
}

void db_row_destroy(db_t *db, db_value_t *row, size_t width)
{
    size_t i;
    if (row == NULL) return;
    for (i = 0; i < width; i++) db_value_release(db, &row[i]);
    db_free(db, row);
}

void db_table_destroy(db_t *db, db_table_t *table)
{
    size_t i;
    db_column_t *column;
    db_value_t *row;
    if (table == NULL) return;
    for (i = 0; i < ds_vec_size(&table->rows); i++) {
        row = *(db_value_t **)ds_vec_at(&table->rows, i);
        db_row_destroy(db, row, ds_vec_size(&table->columns));
    }
    for (i = 0; i < ds_vec_size(&table->columns); i++) {
        column = (db_column_t *)ds_vec_at(&table->columns, i);
        db_free(db, column->name);
    }
    ds_rh_map_destroy(&table->index);
    ds_vec_destroy(&table->rows);
    ds_vec_destroy(&table->columns);
    db_free(db, table->name);
    db_free(db, table);
}

db_status_t db_close(db_t *db)
{
    size_t cursor;
    const void *key;
    void *value;
    db_config_t config;
    if (db == NULL) return DB_ERROR;
    if (db->statements != 0) return db_fail(db, DB_BUSY, 0, "finalize statements before closing");
    db_undo_to(db, 0);
    cursor = 0;
    while (ds_swiss_map_next(&db->catalog, &cursor, &key, &value))
        db_table_destroy(db, *(db_table_t **)value);
    ds_swiss_map_destroy(&db->catalog);
    ds_vec_destroy(&db->journal);
    ds_vec_destroy(&db->savepoints);
    db_live_close(db);
    db_free(db, db->temp_directory);
    config = db->config;
    config.release(db, config.allocator_user);
    return DB_OK;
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

db_status_t db_statement_new(db_t *db, db_stmt_t **out)
{
    db_stmt_t *stmt;
    stmt = (db_stmt_t *)db_calloc(db, 1, sizeof(*stmt));
    if (stmt == NULL) return db_alloc_error(db);
    stmt->db = db; stmt->limit = DB_NONE; stmt->point_row = DB_NONE;
    stmt->sort_memory = db->sort_memory;
    db->statements++;
    ds_vec_init(&stmt->columns, sizeof(db_column_t), &db->context);
    ds_vec_init(&stmt->projections, sizeof(db_projection_t), &db->context);
    ds_vec_init(&stmt->targets, sizeof(db_target_t), &db->context);
    ds_vec_init(&stmt->write_exprs, sizeof(db_expr_t *), &db->context);
    ds_vec_init(&stmt->programs, sizeof(db_program_t *), &db->context);
    ds_vec_init(&stmt->joins, sizeof(db_join_t), &db->context);
    ds_vec_init(&stmt->groups, sizeof(db_group_key_t), &db->context);
    ds_vec_init(&stmt->order, sizeof(db_order_t), &db->context);
    ds_vec_init(&stmt->aggregates, sizeof(db_aggregate_t), &db->context);
    ds_vec_init(&stmt->parameters, sizeof(db_parameter_t), &db->context);
    if (db->temp_directory) {
        stmt->temp_directory = db_arena_copy(stmt, db->temp_directory, strlen(db->temp_directory));
        if (!stmt->temp_directory) { db_finalize(stmt); return db_alloc_error(db); }
    }
    *out = stmt;
    return DB_OK;
}

db_status_t db_prepare(db_t *db, const char *sql, db_stmt_t **out)
{
    db_stmt_t *stmt;
    size_t size;
    db_status_t status;
    if (out != NULL) *out = NULL;
    if (db == NULL || sql == NULL || out == NULL) return DB_ERROR;
    db_clear_error(db);
    if (db_check_usable(db) != DB_OK) return db->error.code;
    size = 0;
    while (size <= db->config.max_sql_bytes && sql[size] != '\0') size++;
    if (size > db->config.max_sql_bytes) return db_fail(db, DB_LIMIT, size, "SQL size limit exceeded");
    status = db_statement_new(db, &stmt);
    if (status != DB_OK) return status;
    status = db_parse(stmt, sql, size);
    if (status == DB_OK) status = db_compile(stmt);
    if (status != DB_OK) { db_finalize(stmt); return status; }
    *out = stmt;
    return DB_OK;
}

size_t db_parameter_count(const db_stmt_t *stmt)
{
    if (!stmt) return 0;
    return ds_vec_size(&stmt->parameters) + db_parameter_count(stmt->insert_source);
}
size_t db_column_count(const db_stmt_t *stmt)
{
    if (stmt == NULL || stmt->kind != ST_SELECT) return 0;
    return stmt->explain_only ? 1 : ds_vec_size(&stmt->projections);
}
const char *db_column_name(const db_stmt_t *stmt, size_t column)
{
    db_projection_t *projection;
    if (stmt == NULL || column >= db_column_count(stmt)) return NULL;
    if (stmt->explain_only) return "plan";
    projection = (db_projection_t *)ds_vec_at((ds_vec_t *)&stmt->projections, column);
    return projection->name;
}
const char *db_explain(const db_stmt_t *stmt) { return stmt != NULL ? stmt->plan : NULL; }
size_t db_changes(const db_stmt_t *stmt) { return stmt != NULL ? stmt->changes : 0; }

static db_status_t bind_value(db_stmt_t *stmt, size_t index, const db_value_t *value)
{
    db_parameter_t *parameter;
    db_value_t copy;
    if (stmt == NULL) return DB_ERROR;
    db_clear_error(stmt->db);
    if (stmt->state == ST_RUNNING) return db_fail(stmt->db, DB_BUSY, 0, "reset the cursor before binding");
    if (stmt->insert_source) {
        size_t source_count;
        source_count = db_parameter_count(stmt->insert_source);
        if (index <= source_count) return bind_value(stmt->insert_source, index, value);
        index -= source_count;
    }
    if (index == 0 || index > ds_vec_size(&stmt->parameters))
        return db_fail(stmt->db, DB_RANGE, 0, "parameter index out of range");
    copy = *value;
    if (copy.type == DB_TEXT) {
        copy.text.data = db_copy(stmt->db, value->text.data, value->text.size);
        if (copy.text.data == NULL) return db_alloc_error(stmt->db);
    }
    parameter = (db_parameter_t *)ds_vec_at(&stmt->parameters, index - 1);
    db_value_release(stmt->db, &parameter->value);
    parameter->value = copy; parameter->bound = 1;
    return DB_OK;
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
    db_value_clear(&value); value.type = DB_INTEGER; value.integer = integer;
    return bind_value(stmt, index, &value);
}
db_status_t db_bind_boolean(db_stmt_t *stmt, size_t index, int boolean)
{
    db_value_t value;
    db_value_clear(&value); value.type = DB_BOOLEAN; value.integer = boolean != 0;
    return bind_value(stmt, index, &value);
}
db_status_t db_bind_text(db_stmt_t *stmt, size_t index, const char *text, size_t bytes)
{
    db_value_t value;
    if (stmt == NULL) return DB_ERROR;
    if (text == NULL && bytes != 0) return db_fail(stmt->db, DB_ERROR, 0, "NULL text with nonzero length");
    db_value_clear(&value); value.type = DB_TEXT;
    value.text.data = text; value.text.size = bytes;
    return bind_value(stmt, index, &value);
}

db_status_t db_clear_bindings(db_stmt_t *stmt)
{
    size_t i;
    db_parameter_t *parameter;
    if (stmt == NULL) return DB_ERROR;
    if (stmt->state == ST_RUNNING) return db_fail(stmt->db, DB_BUSY, 0, "reset the cursor before binding");
    if (stmt->insert_source) {
        db_status_t status;
        status = db_clear_bindings(stmt->insert_source);
        if (status != DB_OK) return status;
    }
    for (i = 0; i < ds_vec_size(&stmt->parameters); i++) {
        parameter = (db_parameter_t *)ds_vec_at(&stmt->parameters, i);
        db_value_release(stmt->db, &parameter->value); parameter->bound = 0;
    }
    return DB_OK;
}

static void release_guard(db_stmt_t *stmt)
{
    size_t i;
    if (stmt->read_guard) {
        if (stmt->tie_row) {
            for (i = 0; i < stmt->result_width; i++) db_value_release(stmt->db, &stmt->tie_row[i]);
            db_free(stmt->db, stmt->tie_row); stmt->tie_row = NULL;
        }
        db_sort_close(stmt);
        db_drop_join_hashes(stmt);
        ds_vec_destroy(&stmt->results);
        if (stmt->candidate) {
            if (stmt->keep) ds_min_max_heap_destroy(&stmt->best);
            if (stmt->distinct && !stmt->sorted_distinct) ds_swiss_map_destroy(&stmt->output_set);
            db_free(stmt->db, stmt->candidate);
            stmt->candidate = NULL;
        }
        stmt->db->readers--;
        stmt->read_guard = 0;
    }
}

/* Internal restart keeps result capacity for a repeated prepared query.
 * Public reset still releases it, giving callers an explicit budget boundary. */
static void restart_cursor(db_stmt_t *stmt)
{
    size_t i;
    release_guard(stmt);
    stmt->batch.row_count = 0;
    stmt->state = ST_READY;
    stmt->position = stmt->matched = stmt->emitted = stmt->changes = 0;
    stmt->point_row = DB_NONE; stmt->cancelled = 0;
    stmt->join_floor = stmt->drain_join = 0;
    stmt->join_depth = stmt->result_position = 0;
    stmt->materialized = stmt->ties_done = 0;
    memset(&stmt->sort_stats, 0, sizeof(stmt->sort_stats));
    memset(&stmt->group_sort_stats, 0, sizeof(stmt->group_sort_stats));
    for (i = 0; i < ds_vec_size(&stmt->joins); i++) {
        db_join_t *join;
        join = (db_join_t *)ds_vec_at(&stmt->joins, i);
        join->position = join->unmatched_position = 0;
        join->matched = join->extended = join->scan_only = 0;
    }
}

void db_reset(db_stmt_t *stmt)
{
    size_t i;
    if (stmt == NULL) return;
    restart_cursor(stmt);
    if (stmt->insert_source) db_reset(stmt->insert_source);
    if (stmt->vectors != NULL) {
        for (i = 0; i < stmt->batch.column_count; i++) {
            db_free(stmt->db, (void *)stmt->vectors[i].valid);
            db_free(stmt->db, (void *)stmt->vectors[i].integers);
            db_free(stmt->db, (void *)stmt->vectors[i].texts);
        }
        db_free(stmt->db, stmt->vectors);
    }
    stmt->vectors = NULL;
    memset(&stmt->batch, 0, sizeof(stmt->batch));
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
    db = stmt->db;
    db_reset(stmt);
    db_clear_bindings(stmt);
    db_finalize(stmt->insert_source);
    for (i = 0; i < ds_vec_size(&stmt->programs); i++) {
        program = *(db_program_t **)ds_vec_at(&stmt->programs, i);
        ds_vec_destroy(&program->code);
    }
    ds_vec_destroy(&stmt->columns); ds_vec_destroy(&stmt->projections);
    ds_vec_destroy(&stmt->targets);
    ds_vec_destroy(&stmt->write_exprs); ds_vec_destroy(&stmt->programs);
    ds_vec_destroy(&stmt->parameters);
    ds_vec_destroy(&stmt->groups);
    ds_vec_destroy(&stmt->aggregates);
    ds_vec_destroy(&stmt->order);
    db_free(db, stmt->stack);
    chunk = stmt->chunks;
    while (chunk != NULL) {
        next = chunk->next;
        ds_arena_destroy(&chunk->arena, &db->context);
        db_free(db, chunk); chunk = next;
    }
    if (stmt->table != NULL) {
        stmt->table->plan_refs--;
        if (stmt->table->detached && !stmt->table->plan_refs) db_table_destroy(db, stmt->table);
    }
    for (i = 0; i < ds_vec_size(&stmt->joins); i++) {
        db_join_t *join;
        join = (db_join_t *)ds_vec_at(&stmt->joins, i);
        if (join->table) {
            join->table->plan_refs--;
            if (join->table->detached && !join->table->plan_refs) db_table_destroy(db, join->table);
        }
    }
    ds_vec_destroy(&stmt->joins);
    db->statements--;
    db_free(db, stmt);
}

db_status_t db_create_table(db_t *db, const char *name, const db_column_t *columns,
                            size_t width, db_table_t **out)
{
    db_table_t *table;
    db_column_t column;
    ds_rh_map_config_t config;
    size_t i;
    if (ds_swiss_map_contains(&db->catalog, &name))
        return db_fail(db, DB_CONSTRAINT, 0, "table already exists");
    table = (db_table_t *)db_calloc(db, 1, sizeof(*table));
    if (table == NULL) return db_alloc_error(db);
    table->primary = DB_NONE;
    ds_vec_init(&table->columns, sizeof(db_column_t), &db->context);
    ds_vec_init(&table->rows, sizeof(db_value_t *), &db->context);
    ds_rh_map_config_init(&config);
    config.key_size = sizeof(unsigned long); config.value_size = sizeof(size_t);
    config.hash = ds_rh_map_hash_ulong; config.equal = ds_rh_map_equal_ulong;
    config.context = &db->context;
    if (ds_rh_map_init(&table->index, &config, 0) != DS_OK) goto failed;
    table->name = db_copy(db, name, strlen(name));
    if (table->name == NULL) goto failed;
    for (i = 0; i < width; i++) {
        column = columns[i];
        column.name = db_copy(db, columns[i].name, strlen(columns[i].name));
        if (column.name == NULL) goto failed;
        if (ds_vec_push(&table->columns, &column) != DS_OK) {
            db_free(db, column.name); goto failed;
        }
        if (column.primary) table->primary = i;
    }
    if (ds_swiss_map_insert(&db->catalog, &table->name, &table) != DS_OK) goto failed;
    if (out != NULL) *out = table;
    return DB_OK;
failed:
    db_table_destroy(db, table);
    return db_alloc_error(db);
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

static db_status_t insert_rows(db_stmt_t *stmt, db_change_t *record)
{
    db_t *db;
    db_table_t *table;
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
    size_t source_row;
    unsigned long key;
    db = stmt->db; table = stmt->table;
    width = ds_vec_size(&table->columns);
    count = stmt->default_values ? 1 : ds_vec_size(&stmt->write_exprs) / stmt->insert_width;
    batch = NULL;
    source_row = 0;
    targets = (const db_target_t *)ds_vec_data(&stmt->targets);
    ds_vec_init(&pending, sizeof(db_value_t *), &db->context);
    ds_rh_map_config_init(&config);
    config.key_size = sizeof(unsigned long); config.value_size = sizeof(size_t);
    config.hash = ds_rh_map_hash_ulong; config.equal = ds_rh_map_equal_ulong;
    config.context = &db->context;
    memset(&keys, 0, sizeof(keys));
    status = DB_OK; published = 0;
    if (ds_rh_map_init(&keys, &config, 0) != DS_OK) { status = db_alloc_error(db); goto done; }
    if (stmt->insert_source) {
        status = db_execute(stmt->insert_source);
        if (status != DB_OK) goto done;
        for (j = 0; j < stmt->insert_width; j++) {
            slot = targets ? targets[j].column : j;
            column = (db_column_t *)ds_vec_at(&table->columns, slot);
            vector = &stmt->insert_source->vectors[j];
            if (vector->type != DB_NULL && vector->type != column->type) {
                status = db_fail(db, DB_TYPE, 0, "SELECT type differs from INSERT target");
                goto done;
            }
        }
    }
    for (i = 0; ; i++) {
        if (stmt->insert_source) {
            if (!batch || source_row == batch->row_count) {
                status = db_next(stmt->insert_source, &batch);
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
        for (j = 0; j < stmt->insert_width; j++) {
            slot = targets == NULL ? j : targets[j].column;
            if (batch) {
                vector = &batch->columns[j];
                db_value_clear(&value);
                if (vector->valid[source_row]) {
                    value.type = vector->type;
                    if (value.type == DB_TEXT) value.text = vector->texts[source_row];
                    else value.integer = vector->integers[source_row];
                }
            } else {
                program = *(db_program_t **)ds_vec_at(&stmt->programs, i * stmt->insert_width + j);
                status = db_eval(stmt, program, NULL, &value);
                if (status != DB_OK) goto done;
            }
            column = (db_column_t *)ds_vec_at(&table->columns, slot);
            status = db_copy_cell(db, column, &value, &row[slot]);
            if (status != DB_OK) goto done;
        }
        if (batch) source_row++;
        if (stmt->upsert) continue;
        if (table->primary != DB_NONE) {
            key = (unsigned long)row[table->primary].integer;
            if (ds_rh_map_contains(&table->index, &key) || ds_rh_map_contains(&keys, &key)) {
                if (stmt->skip_conflict) {
                    ds_vec_pop(&pending, NULL);
                    db_row_destroy(db, row, width);
                    continue;
                }
                status = db_fail(db, DB_CONSTRAINT, 0, "duplicate primary key"); goto done;
            }
            if (ds_rh_map_insert(&keys, &key, &i) != DS_OK) { status = db_alloc_error(db); goto done; }
        }
    }
    if (stmt->upsert) { status = db_upsert(stmt, &pending); goto done; }
    count = ds_vec_size(&pending);
    if (!count) goto done;
    if (count > DB_NONE - ds_vec_size(&table->rows)) {
        status = db_fail(db, DB_LIMIT, 0, "row count overflow"); goto done;
    }
    position = ds_vec_size(&table->rows);
    if (ds_vec_reserve(&table->rows, position + count) != DS_OK ||
        (table->primary != DB_NONE && ds_rh_map_reserve(&table->index, ds_rh_map_size(&table->index) + count) != DS_OK)) {
        status = db_alloc_error(db); goto done;
    }
    /* No allocations after reservation. Roll back unexpected index errors. */
    if (table->primary != DB_NONE) {
        for (i = 0; i < count; i++) {
            row = *(db_value_t **)ds_vec_at(&pending, i);
            key = (unsigned long)row[table->primary].integer;
            j = position + i;
            ds_status = ds_rh_map_insert(&table->index, &key, &j);
            if (ds_status != DS_OK) {
                status = db_fail(db, DB_ERROR, 0, "reserved index insertion failed"); goto done;
            }
            published++;
        }
    }
    if (ds_vec_append(&table->rows, ds_vec_data(&pending), count) != DS_OK) {
        status = db_fail(db, DB_ERROR, 0, "reserved row insertion failed"); goto done;
    }
    stmt->changes = count;
    if (db->transaction || db->live != NULL) {
        /* Later updates in this transaction may replace these row slots.
         * The journal keeps a view of the values as originally inserted. */
        record->items = pending;
        ds_vec_init(&pending, sizeof(db_value_t *), &db->context);
    } else ds_vec_clear(&pending);
done:
    if (stmt->insert_source) db_reset(stmt->insert_source);
    if (status != DB_OK && published != 0) {
        for (i = 0; i < published; i++) {
            row = *(db_value_t **)ds_vec_at(&pending, i);
            key = (unsigned long)row[table->primary].integer;
            ds_rh_map_remove(&table->index, &key, NULL);
        }
    }
    rows_destroy(db, &pending, width);
    ds_rh_map_destroy(&keys);
    return status;
}

static db_status_t execute_write(db_stmt_t *stmt)
{
    db_t *db;
    db_change_t entry, *record;
    db_status_t status;
    db = stmt->db;
    if (stmt->upsert) return insert_rows(stmt, NULL);
    if (stmt->if_not_exists && ds_swiss_map_contains(&db->catalog, &stmt->table_name))
        return DB_OK;
    memset(&entry, 0, sizeof(entry));
    entry.kind = stmt->kind;
    entry.table = stmt->table;
    if (entry.table != NULL) entry.first = ds_vec_size(&entry.table->rows);
    record = &entry;
    if (db->transaction || db->live != NULL) {
        if (ds_vec_push(&db->journal, &entry) != DS_OK) return db_alloc_error(db);
        record = (db_change_t *)ds_vec_back(&db->journal);
    }
    if (stmt->kind == ST_CREATE)
        status = db_create_table(db, stmt->table_name, (const db_column_t *)ds_vec_data(&stmt->columns),
                                 ds_vec_size(&stmt->columns), &record->table);
    else if (stmt->kind == ST_INSERT) status = insert_rows(stmt, record);
    else status = db_mutate(stmt, record);
    if (status != DB_OK) {
        if (record != &entry) ds_vec_pop(&db->journal, NULL);
        return status;
    }
    record->count = stmt->changes;
    if (stmt->kind != ST_CREATE && !stmt->changes) {
        db_release_change(db, record, 1);
        if (record != &entry) ds_vec_pop(&db->journal, NULL);
        return DB_OK;
    }
    if (record == &entry) db_release_change(db, record, 1);
    if (db->live != NULL && !db->transaction) {
        status = db_finish_transaction(db);
        if (status != DB_OK) db_undo_to(db, 0);
    }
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
    count = db_column_count(stmt); capacity = stmt->db->config.batch_rows;
    stmt->batch.column_count = count;
    if (stmt->vectors == NULL)
        stmt->vectors = (db_vector_t *)db_calloc(stmt->db, count, sizeof(*stmt->vectors));
    if (stmt->vectors == NULL) return db_alloc_error(stmt->db);
    stmt->batch.columns = stmt->vectors;
    for (i = 0; i < count; i++) {
        vector = &stmt->vectors[i];
        projection = (db_projection_t *)ds_vec_at(&stmt->projections, i);
        type = stmt->explain_only ? DB_TEXT : (db_type_t)projection->program->type;
        if (vector->type != type) {
            db_free(stmt->db, (void *)vector->integers);
            db_free(stmt->db, (void *)vector->texts);
            vector->integers = NULL; vector->texts = NULL;
        }
        vector->type = type;
        if (vector->valid == NULL)
            vector->valid = (unsigned char *)db_calloc(stmt->db, capacity, 1);
        if (vector->valid == NULL) return db_alloc_error(stmt->db);
        if (vector->type == DB_TEXT) {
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

static db_status_t bound_count(db_stmt_t *stmt, size_t index, size_t *out)
{
    db_parameter_t *p;
    if (!index) return DB_OK;
    p = (db_parameter_t *)ds_vec_at(&stmt->parameters, index-1);
    if (!p->bound) return db_fail(stmt->db, DB_STATE, 0, "row count parameter is not bound");
    if (p->value.type != DB_INTEGER)
        return db_fail(stmt->db, DB_TYPE, 0, "row count requires INTEGER");
    if (p->value.integer < 0 || (unsigned long)p->value.integer > DB_NONE)
        return db_fail(stmt->db, DB_RANGE, 0, "row count outside supported range");
    *out = (size_t)p->value.integer;
    return DB_OK;
}

db_status_t db_execute(db_stmt_t *stmt)
{
    size_t i;
    size_t *position;
    unsigned long key;
    db_program_t *program;
    db_parameter_t *parameter;
    db_value_t value;
    db_status_t status;
    if (stmt == NULL) return DB_ERROR;
    restart_cursor(stmt); db_clear_error(stmt->db);
    if (db_check_usable(stmt->db) != DB_OK) return stmt->db->error.code;
    if (stmt->table && stmt->table->detached)
        return db_fail(stmt->db, DB_STATE, 0, "table creation was rolled back; prepare again");
    for (i = 0; i < ds_vec_size(&stmt->joins); i++) {
        db_join_t *join;
        join = (db_join_t *)ds_vec_at(&stmt->joins, i);
        if (join->table->detached)
            return db_fail(stmt->db, DB_STATE, 0, "table creation was rolled back; prepare again");
    }
    if (stmt->kind != ST_SELECT && stmt->db->readers != 0)
        return db_fail(stmt->db, DB_BUSY, 0, "active read cursors block writes; reset or finalize them");
    for (i = 0; i < ds_vec_size(&stmt->programs); i++) {
        program = *(db_program_t **)ds_vec_at(&stmt->programs, i);
        status = db_check_program(stmt, program, !stmt->explain_only);
        if (status != DB_OK) goto failed;
    }
    if (stmt->kind == ST_UPDATE || stmt->upsert) {
        status = db_check_assignments(stmt);
        if (status != DB_OK) goto failed;
    }
    if (!stmt->explain_only) {
        status = bound_count(stmt, stmt->limit_parameter, &stmt->limit);
        if (status == DB_OK) status = bound_count(stmt, stmt->offset_parameter, &stmt->offset);
        if (status != DB_OK) goto failed;
    }
    if (stmt->lookup != NULL && !stmt->explain_only) {
        value = stmt->lookup->value;
        if (stmt->lookup->op == OP_PARAM) {
            parameter = (db_parameter_t *)ds_vec_at(&stmt->parameters, stmt->lookup->index);
            value = parameter->value;
        }
        if (value.type != DB_NULL) {
            key = (unsigned long)value.integer;
            position = (size_t *)ds_rh_map_get(&stmt->table->index, &key);
            if (position != NULL) stmt->point_row = *position;
        }
    }
    if (stmt->kind >= ST_BEGIN) status = db_control(stmt);
    else if (stmt->kind != ST_SELECT) status = execute_write(stmt);
    else {
        status = batch_create(stmt);
        if (status != DB_OK) goto failed;
        stmt->db->readers++; stmt->read_guard = 1;
        stmt->state = ST_RUNNING;
        return DB_OK;
    }
    if (status != DB_OK) goto failed;
    stmt->state = ST_DONE;
    return DB_OK;
failed:
    db_reset(stmt);
    stmt->state = ST_FAILED;
    return status;
}

db_status_t db_next(db_stmt_t *stmt, const db_batch_t **out)
{
    db_status_t status;
    if (out != NULL) *out = NULL;
    if (stmt == NULL || out == NULL) return DB_ERROR;
    db_clear_error(stmt->db);
    if (stmt->state == ST_DONE) return DB_DONE;
    if (stmt->state != ST_RUNNING) return db_fail(stmt->db, DB_STATE, 0, "execute a valid statement before fetching");
    if (stmt->cancelled) {
        status = db_fail(stmt->db, DB_CANCELLED, 0, "query cancelled"); goto failed;
    }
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
    status = db_fetch_select(stmt);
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
