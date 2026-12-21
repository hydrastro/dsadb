/* One authoritative SQL table. Direct reads reuse the existing INTEGER
 * probe. Bind a write plan on first use and execute it through ordinary
 * constraint checks, transaction undo and durable commit. */
#include "internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>

#ifdef DSADB_OMIT_KV
/* This build leaves the key-value API out (make OMIT=...): calls that need it fail
 * with SQLSTATE 0A000, and the engine keeps working without it. */

static db_status_t omitted(db_t *db)
{
    return db_fail_state(db, "0A000", DB_UNSUPPORTED, 0, "the key-value API is not in this build (OMIT=kv)");
}

db_status_t db_kv_apply(db_kv_t *map, const db_kv_op_t *ops, size_t count, db_kv_result_fn result, void *user,
                        size_t *failed)
{ (void)map; (void)ops; (void)count; (void)result; (void)user; (void)failed; return DB_UNSUPPORTED; }
db_status_t db_kv_apply_multi(db_t *db, const db_kv_multi_op_t *ops, size_t count, db_kv_result_fn result,
                              void *user, size_t *failed)
{ (void)ops; (void)count; (void)result; (void)user; (void)failed; return omitted(db); }
void db_kv_close(db_kv_t *map) { (void)map; }
db_status_t db_kv_compare_exchange(db_kv_t *map, long key, db_integer_hit_t expected, db_integer_hit_t desired,
                                   int *exchanged)
{ (void)map; (void)key; (void)expected; (void)desired; (void)exchanged; return DB_UNSUPPORTED; }
db_status_t db_kv_deadline(db_kv_t *map, long key, char out[32], int *found)
{ (void)map; (void)key; (void)out; (void)found; return DB_UNSUPPORTED; }
db_status_t db_kv_delete(db_kv_t *map, long key, int *deleted) { (void)map; (void)key; (void)deleted; return DB_UNSUPPORTED; }
db_status_t db_kv_delete_range(db_kv_t *map, long low, long high, int reverse, size_t limit, size_t *deleted)
{ (void)map; (void)low; (void)high; (void)reverse; (void)limit; (void)deleted; return DB_UNSUPPORTED; }
db_status_t db_kv_expire(db_kv_t *map, long key, long seconds, int *changed)
{ (void)map; (void)key; (void)seconds; (void)changed; return DB_UNSUPPORTED; }
db_status_t db_kv_get(db_kv_t *map, long key, db_integer_hit_t *out) { (void)map; (void)key; (void)out; return DB_UNSUPPORTED; }
db_status_t db_kv_get_many(db_kv_t *map, const long *keys, size_t count, db_integer_hit_t *out)
{ (void)map; (void)keys; (void)count; (void)out; return DB_UNSUPPORTED; }
db_status_t db_kv_open(db_t *db, const char *table, const char *key, const char *value, db_kv_t **out)
{ (void)table; (void)key; (void)value; *out = NULL; return omitted(db); }
db_status_t db_kv_open_expiring(db_t *db, const char *table, const char *key, const char *value, const char *expiry,
                                db_kv_t **out)
{ (void)table; (void)key; (void)value; (void)expiry; *out = NULL; return omitted(db); }
db_status_t db_kv_persist(db_kv_t *map, long key, int *changed) { (void)map; (void)key; (void)changed; return DB_UNSUPPORTED; }
db_status_t db_kv_put(db_kv_t *map, long key, const long *value) { (void)map; (void)key; (void)value; return DB_UNSUPPORTED; }
db_status_t db_kv_put_ttl(db_kv_t *map, long key, const long *value, long seconds)
{ (void)map; (void)key; (void)value; (void)seconds; return DB_UNSUPPORTED; }
db_status_t db_kv_scan(db_kv_t *map, long low, long high, int reverse, db_kv_pair_t *out, size_t capacity,
                       size_t *count)
{ (void)map; (void)low; (void)high; (void)reverse; (void)out; (void)capacity; (void)count; return DB_UNSUPPORTED; }
db_status_t db_kv_sweep(db_kv_t *map, size_t limit, size_t *deleted) { (void)map; (void)limit; (void)deleted; return DB_UNSUPPORTED; }
db_status_t db_kv_sweep_page(db_kv_t *map, long low, long high, const long *after, size_t limit,
                             db_kv_sweep_page_t *out)
{ (void)map; (void)low; (void)high; (void)after; (void)limit; (void)out; return DB_UNSUPPORTED; }
db_status_t db_kv_sweep_range(db_kv_t *map, long low, long high, size_t limit, size_t *deleted)
{ (void)map; (void)low; (void)high; (void)limit; (void)deleted; return DB_UNSUPPORTED; }
db_status_t db_kv_ttl(db_kv_t *map, long key, db_integer_hit_t *out) { (void)map; (void)key; (void)out; return DB_UNSUPPORTED; }
db_type_t db_kv_value_type(const db_kv_t *map) { (void)map; return DB_NULL; }
db_status_t db_kv_get_values(db_kv_t *map, const long *keys, size_t count, db_kv_value_t *out)
{ (void)map; (void)keys; (void)count; (void)out; return DB_UNSUPPORTED; }
db_status_t db_kv_put_value(db_kv_t *map, long key, const db_kv_value_t *value, long seconds)
{ (void)map; (void)key; (void)value; (void)seconds; return DB_UNSUPPORTED; }
db_status_t db_kv_compare_exchange_value(db_kv_t *map, long key, const db_kv_value_t *expected,
                                         const db_kv_value_t *desired, int *exchanged)
{ (void)map; (void)key; (void)expected; (void)desired; (void)exchanged; return DB_UNSUPPORTED; }
db_status_t db_kv_scan_values(db_kv_t *map, long low, long high, int reverse, db_kv_entry_t *out,
                              size_t capacity, size_t *count)
{ (void)map; (void)low; (void)high; (void)reverse; (void)out; (void)capacity; (void)count; return DB_UNSUPPORTED; }
db_status_t db_kv_apply_values(db_t *db, const db_kv_value_op_t *ops, size_t count, db_kv_value_fn result,
                               void *user, size_t *failed)
{ (void)ops; (void)count; (void)result; (void)user; (void)failed; return omitted(db); }
int db_kv_visible_row(const db_value_t *row, const db_kv_visibility_t *visibility) { (void)row; (void)visibility; return 1; }

#else

enum kv_plan {
    KV_READ, KV_PUT, KV_ADD, KV_UPDATE, KV_UPDATE_NULL, KV_DELETE,
    KV_REMOVE, KV_REMOVE_NULL, KV_BEGIN, KV_COMMIT, KV_ROLLBACK,
    KV_SAVEPOINT, KV_RELEASE, KV_REWIND, KV_FORWARD, KV_REVERSE, KV_ERASE,
    KV_SETEX, KV_EXPIRE, KV_PERSIST, KV_DUE, KV_DUE_RANGE, KV_DUE_PAGE, KV_PURGE, KV_MATCH, KV_COUNT
};

struct db_kv {
    db_t *db;
    db_stmt_t *plans[KV_COUNT];
    char table[64], key[64], value[64];
    unsigned long policies;
    char expiry[64], now[32];
    size_t expiry_column;
    db_temporal_t utc;
    int frozen;
    db_type_t type;     /* the value column's */
    char *bytes;        /* the text and octets the last call returned */
    size_t used, room;
};

static int identifier(const char *p)
{
    size_t i;
    if (!p || !*p) return 0;
    for (i = 0; p[i]; i++) {
        if (i >= 63) return 0;
        if ((p[i] >= 'a' && p[i] <= 'z') || (p[i] >= 'A' && p[i] <= 'Z') ||
            p[i] == '_' || (i && p[i] >= '0' && p[i] <= '9')) continue;
        return 0;
    }
    return 1;
}

static db_status_t kv_owner(db_t *db)
{
    if (db->current_session || !db_session_is_superuser(db))
        return db_fail(db, DB_STATE, 0, "key access requires the embedded owner session");
    return db_check_usable(db);
}

static db_status_t kv_prepare(db_kv_t *m, enum kv_plan op);

static db_status_t kv_clock(db_kv_t *m)
{
    if (!m->expiry[0] || m->frozen) return DB_OK;
    m->now[0] = 0;
    return db_read_clock(m->db, &m->utc);
}

/* Most point reads never need to format their UTC cutoff. */
static const char *kv_now(db_kv_t *m)
{
    db_value_t value;
    if (!m->now[0]) {
        value = db_temporal_part(DB_TIMESTAMP, m->utc);
        db_format_temporal(&value, m->now);
    }
    return m->now;
}

static db_status_t kv_due_time(db_kv_t *m, long seconds, char deadline[32])
{
    db_temporal_t time;
    db_value_t value;
    if (seconds < 1 || seconds > DB_INTEGER_MAX)
        return db_fail(m->db, DB_RANGE, 0, "TTL must be 1 to 2147483647 seconds");
    time = m->utc;
    time.day += seconds / 86400;
    time.second += seconds % 86400;
    if (time.second >= 86400) { time.second -= 86400; time.day++; }
    if (time.day > DB_LAST_DAY)
        return db_fail(m->db, DB_RANGE, 0, "key deadline exceeds year 9999");
    value = db_temporal_part(DB_TIMESTAMP, time);
    db_format_temporal(&value, deadline);
    return DB_OK;
}

static db_status_t kv_validate(db_kv_t *m)
{
    db_stmt_t *read;
    db_status_t status;
    if (!m) return DB_ERROR;
    db_clear_error(m->db);
    status = kv_owner(m->db);
    if (status != DB_OK) return status;
    read = m->plans[KV_READ];
    if (read->table->detached || read->table_version != read->table->version ||
        m->policies != m->db->rls_serial)
        return db_fail(m->db, DB_STATE, 0, "table or policy changed, reopen key view");
    return DB_OK;
}

static db_status_t kv_check(db_kv_t *m)
{
    db_status_t status;
    status = kv_validate(m);
    return status == DB_OK ? kv_clock(m) : status;
}

void db_kv_close(db_kv_t *m)
{
    int i;
    if (!m) return;
    for (i = 0; i < KV_COUNT; i++) if (m->plans[i]) db_finalize(m->plans[i]);
    db_free(m->db, m->bytes);
    db_free(m->db, m);
}

/* A map's values: an INTEGER column, or one of the types below. */
static int kv_value_column(db_type_t type)
{
    return type == DB_INTEGER || type == DB_BIGINT || type == DB_DOUBLE || type == DB_BOOLEAN ||
           type == DB_TEXT || type == DB_BINARY || type == DB_JSONB;
}

db_type_t db_kv_value_type(const db_kv_t *m)
{
    return m ? m->type : DB_NULL;
}

/* The calls that carry long values need INTEGER values. */
static db_status_t kv_integer_values(db_kv_t *m)
{
    if (!m) return DB_ERROR;
    if (m->type == DB_INTEGER) return DB_OK;
    db_clear_error(m->db);
    return db_fail(m->db, DB_TYPE, 0, "the map's values are not INTEGERs: use the value calls");
}

/* Room for n more bytes in what the call returns: their offset. The
 * buffer moves as it grows, so values keep offsets until kv_place. */
static db_status_t kv_reserve(db_kv_t *m, size_t n, size_t *at)
{
    char *grown;
    size_t room;
    if (n > m->room - m->used) {
        room = m->room ? m->room : 256;
        while (room - m->used < n) {
            if (room > ((size_t)-1) / 4) return db_alloc_error(m->db);
            room *= 2;
        }
        grown = (char *)db_calloc(m->db, 1, room);
        if (!grown) return db_alloc_error(m->db);
        if (m->used) memcpy(grown, m->bytes, m->used);
        db_free(m->db, m->bytes);
        m->bytes = grown;
        m->room = room;
    }
    *at = m->used;
    m->used += n;
    return DB_OK;
}

static int kv_bytes(db_type_t type)
{
    return type == DB_TEXT || type == DB_BINARY || type == DB_JSONB;
}

/* A copy of data in the buffer, NUL-terminated; its offset in integer. */
static db_status_t kv_copy(db_kv_t *m, const char *data, size_t size, db_kv_value_t *out)
{
    size_t at;
    db_status_t status;
    status = kv_reserve(m, size + 1, &at);
    if (status != DB_OK) return status;
    if (size) memcpy(m->bytes + at, data, size);
    m->bytes[at + size] = '\0';
    out->integer = (long)at;
    out->size = size;
    return DB_OK;
}

/* A JSONB document as its JSON text. */
static db_status_t kv_json(db_kv_t *m, const db_text_t *document, db_kv_value_t *out)
{
    size_t at, size;
    db_status_t status;
    size = db_jsonb_view_text(document, NULL, 0);
    status = kv_reserve(m, size + 1, &at);
    if (status != DB_OK) return status;
    (void)db_jsonb_view_text(document, m->bytes + at, size);
    m->bytes[at + size] = '\0';
    out->integer = (long)at;
    out->size = size;
    return DB_OK;
}

/* Turns the offsets of returned bytes into pointers. */
static void kv_place(db_kv_t *m, db_kv_value_t *v)
{
    if (!v->found || !v->valid || !kv_bytes(m->type)) return;
    v->data = m->bytes + v->integer;
    v->integer = 0;
}

/* A stored cell as a value; text is copied (a paged cell dies with the
 * next probe). */
static db_status_t kv_cell_value(db_kv_t *m, const db_value_t *cell, db_kv_value_t *out)
{
    char digits[64];
    memset(out, 0, sizeof(*out));
    out->found = 1;
    if (cell->type == DB_NULL) return DB_OK;
    out->valid = 1;
    switch (cell->type) {
    case DB_INTEGER: case DB_BOOLEAN:
        out->integer = cell->u.basic.integer;
        return DB_OK;
    case DB_BIGINT:
        digits[db_format_number(cell, digits)] = '\0';
        out->integer = strtol(digits, NULL, 10);
        return DB_OK;
    case DB_DOUBLE:
        out->real = cell->u.real;
        return DB_OK;
    case DB_JSONB:
        return kv_json(m, &cell->u.basic.text, out);
    default:
        return kv_copy(m, cell->u.basic.text.data, cell->u.basic.text.size, out);
    }
}

/* Binds a value to parameter i: SQL NULL when it is not valid. */
static db_status_t kv_bind_value(db_kv_t *m, db_stmt_t *s, size_t i, const db_kv_value_t *v)
{
    char digits[32];
    const char *data;
    if (!v || !v->valid) return db_bind_null(s, i);
    data = v->data ? v->data : "";
    if (!v->data && v->size) return db_fail(m->db, DB_RANGE, 0, "a value's data is missing");
    switch (m->type) {
    case DB_INTEGER: return db_bind_integer(s, i, v->integer);
    case DB_BIGINT:
        sprintf(digits, "%ld", v->integer);
        return db_bind_bigint(s, i, digits);
    case DB_BOOLEAN: return db_bind_boolean(s, i, v->integer != 0);
    case DB_DOUBLE: return db_bind_double(s, i, v->real);
    case DB_BINARY: return db_bind_blob(s, i, data, v->size);
    case DB_JSONB: return db_bind_untyped(s, i, data, v->size);
    default: return db_bind_text(s, i, data, v->size);
    }
}

static db_status_t kv_open(db_t *db, const char *table, const char *key,
                           const char *value, const char *expiry, db_kv_t **out)
{
    char sql[256];
    db_stmt_t *read;
    db_table_t *t;
    db_column_t *cols;
    db_kv_t *m;
    db_status_t status;
    size_t i, width;
    if (!out) return DB_ERROR;
    *out = NULL;
    if (!db) return DB_ERROR;
    db_clear_error(db);
    status = kv_owner(db);
    if (status != DB_OK) return status;
    if (!identifier(table) || !identifier(key) || !identifier(value) || !strcmp(key, value) ||
        (expiry && (!identifier(expiry) || !strcmp(expiry, key) || !strcmp(expiry, value))))
        return db_fail(db, DB_RANGE, 0, "expected simple table and distinct column names");
    if (db_rls_present(db))
        return db_fail(db, DB_STATE, 0, "use SQL for databases with row security");
    /* Validated identifiers only. No value data is interpolated. */
    sprintf(sql, "SELECT \"%s\" FROM \"%s\" WHERE \"%s\"=?", value, table, key);
    status = db_prepare(db, sql, &read);
    if (status != DB_OK) return status;
    t = read->table;
    width = expiry ? 3 : 2;
    if (!t || !read->integer_point_api || t->view_text || t->info ||
        t->identity || t->sequence || ds_vec_size(&t->generated) ||
        ds_vec_size(&t->uniques) || ds_vec_size(&t->columns) != width || t->primary == DB_NONE)
        goto wrong_table;
    cols = (db_column_t *)ds_vec_data(&t->columns);
    if (cols[t->primary].type != DB_INTEGER || strcmp(cols[t->primary].name, key)) goto wrong_table;
    for (i = 0; i < width; i++) {
        if (i == t->primary) continue;
        if (!strcmp(cols[i].name, value)) {
            if (!kv_value_column(cols[i].type)) goto wrong_table;
        } else if (!expiry || strcmp(cols[i].name, expiry) || cols[i].type != DB_TIMESTAMP ||
                   cols[i].not_null || cols[i].precision != 6) goto wrong_table;
    }
    m = (db_kv_t *)db_calloc(db, 1, sizeof(*m));
    if (!m) { db_finalize(read); return db_alloc_error(db); }
    m->db = db;
    m->policies = db->rls_serial;
    m->plans[KV_READ] = read;
    for (i = 0; i < width; i++) if (!strcmp(cols[i].name, value)) m->type = cols[i].type;
    strcpy(m->table, table);
    strcpy(m->key, key);
    strcpy(m->value, value);
    if (expiry) {
        strcpy(m->expiry, expiry);
        for (i = 0; i < width; i++) if (!strcmp(cols[i].name, expiry)) m->expiry_column = i;
    }
    *out = m;
    return DB_OK;
wrong_table:
    db_finalize(read);
    return db_fail(db, DB_TYPE, 0, expiry ?
        "expected an INTEGER key, a value and a nullable TIMESTAMP(6) expiry" :
        "expected a two-column table with an INTEGER primary key");
}

db_status_t db_kv_open(db_t *db, const char *table, const char *key,
                       const char *value, db_kv_t **out)
{
    return kv_open(db, table, key, value, NULL, out);
}

db_status_t db_kv_open_expiring(db_t *db, const char *table, const char *key,
                                const char *value, const char *expiry, db_kv_t **out)
{
    return kv_open(db, table, key, value, expiry ? expiry : "", out);
}

/* Both resident and paged probes inspect the deadline in the same
 * decoded row as the value, before releasing the slot or page. */
int db_kv_visible_row(const db_value_t *row, const db_kv_visibility_t *visibility)
{
    const db_value_t *expiry;
    expiry = row + visibility->column;
    if (expiry->type == DB_NULL) return 1;
    if (db_compare_values(expiry, &visibility->now) <= 0) return 0;
    if (visibility->deadline) *visibility->deadline = *expiry;
    return 1;
}

/* Presence alone, for a map of other values. */
static db_status_t kv_present(void *arg, size_t i, const db_value_t *cell, int repeat)
{
    db_integer_hit_t *out;
    out = (db_integer_hit_t *)arg;
    if (repeat) out[i] = out[i-1];
    else {
        out[i].found = cell != NULL;
        out[i].valid = 0;
        out[i].value = 0;
    }
    return DB_OK;
}

static void kv_filter(db_kv_t *m, db_kv_visibility_t *filter, db_value_t *deadline)
{
    filter->now = db_temporal_part(DB_TIMESTAMP, m->utc);
    filter->column = m->expiry_column;
    filter->deadline = deadline;
}

/* The keys' INTEGER values; on a map of other values, whether each key
 * is present. */
static db_status_t kv_lookup(db_kv_t *m, const long *keys, size_t count,
                              db_integer_hit_t *out, db_value_t *deadline)
{
    db_kv_visibility_t filter;
    db_status_t status;
    if (m->expiry[0]) kv_filter(m, &filter, deadline);
    if (m->type == DB_INTEGER)
        status = db_lookup_visible(m->plans[KV_READ], keys, count, out, m->expiry[0] ? &filter : NULL);
    else
        status = db_lookup_cells(m->plans[KV_READ], keys, count, m->expiry[0] ? &filter : NULL,
                                 kv_present, out);
    if (status != DB_OK) db_reset(m->plans[KV_READ]);
    return status;
}

typedef struct kv_fetch {
    db_kv_t *map;
    db_kv_value_t *out;
} kv_fetch_t;

static db_status_t kv_fetched(void *arg, size_t i, const db_value_t *cell, int repeat)
{
    kv_fetch_t *f;
    f = (kv_fetch_t *)arg;
    if (repeat) {
        f->out[i] = f->out[i-1];
        return DB_OK;
    }
    if (!cell) {
        memset(f->out + i, 0, sizeof(*f->out));
        return DB_OK;
    }
    return kv_cell_value(f->map, cell, f->out + i);
}

/* The values of the keys, after kv_check. */
static db_status_t kv_fetch(db_kv_t *m, const long *keys, size_t count, db_kv_value_t *out)
{
    db_kv_visibility_t filter;
    kv_fetch_t fetch;
    db_status_t status;
    size_t i;
    if (count && (!keys || !out)) return DB_ERROR;
    m->used = 0;
    if (m->expiry[0]) kv_filter(m, &filter, NULL);
    fetch.map = m;
    fetch.out = out;
    status = db_lookup_cells(m->plans[KV_READ], keys, count, m->expiry[0] ? &filter : NULL,
                             kv_fetched, &fetch);
    if (status != DB_OK) {
        db_reset(m->plans[KV_READ]);
        return status;
    }
    for (i = 0; i < count; i++) kv_place(m, out + i);
    return DB_OK;
}

db_status_t db_kv_get_values(db_kv_t *m, const long *keys, size_t count, db_kv_value_t *out)
{
    db_status_t status;
    status = kv_check(m);
    if (status != DB_OK) return status;
    return kv_fetch(m, keys, count, out);
}

db_status_t db_kv_deadline(db_kv_t *m, long key, char out[32], int *found)
{
    db_integer_hit_t hit;
    db_value_t deadline;
    db_status_t status;
    if (!out || !found) return DB_ERROR;
    *found = 0;
    out[0] = 0;
    status = kv_check(m);
    if (status != DB_OK) return status;
    if (!m->expiry[0]) return db_fail(m->db, DB_STATE, 0, "map has no expiry column");
    db_value_clear(&deadline);
    status = kv_lookup(m, &key, 1, &hit, &deadline);
    if (status == DB_OK) {
        *found = hit.found;
        if (deadline.type == DB_TIMESTAMP) db_format_temporal(&deadline, out);
    }
    return status;
}

db_status_t db_kv_ttl(db_kv_t *m, long key, db_integer_hit_t *out)
{
    db_status_t status;
    db_value_t deadline;
    db_integer_hit_t hit;
    db_temporal_t due;
    double seconds;
    if (!out) return DB_ERROR;
    memset(out, 0, sizeof(*out));
    status = kv_check(m);
    if (status != DB_OK) return status;
    if (!m->expiry[0]) return db_fail(m->db, DB_STATE, 0, "map has no expiry column");
    db_value_clear(&deadline);
    status = kv_lookup(m, &key, 1, &hit, &deadline);
    if (status != DB_OK || !hit.found) return status;
    if (deadline.type == DB_TIMESTAMP) {
        due = deadline.u.temporal;
        /* Whole seconds through year 9999 fit exactly in a double. */
        seconds = (due.day - m->utc.day) * 86400.0 + (due.second - m->utc.second);
        if (due.microsecond > m->utc.microsecond) seconds += 1.0;
        if (seconds > (double)LONG_MAX)
            return db_fail(m->db, DB_RANGE, 0, "remaining key lifetime exceeds LONG_MAX");
        out->value = (long)seconds;
        out->valid = 1;
    }
    out->found = 1;
    return DB_OK;
}

db_status_t db_kv_get_many(db_kv_t *m, const long *keys, size_t count, db_integer_hit_t *out)
{
    db_status_t status;
    status = kv_integer_values(m);
    if (status == DB_OK) status = kv_check(m);
    if (status != DB_OK) return status;
    return kv_lookup(m, keys, count, out, NULL);
}

db_status_t db_kv_get(db_kv_t *m, long key, db_integer_hit_t *out)
{
    return db_kv_get_many(m, &key, 1, out);
}

static db_status_t kv_prepare(db_kv_t *m, enum kv_plan op)
{
    const char *t, *k, *v, *e, *test;
    db_stmt_t *s;
    db_status_t status;
    char sql[1536], visible[192];
    t = m->table; k = m->key; v = m->value;
    e = m->expiry;
    test = op == KV_UPDATE_NULL || op == KV_REMOVE_NULL ? "IS NULL" : "=?";
    /* Each identifier has at most 63 bytes. The longest template
     * has ten identifiers and fewer than 200 bytes of SQL syntax. */
    if (op == KV_MATCH) {
        /* A batch's CHECK of a TEXT or JSONB value: SQL's = for the
         * column's type and collation. The key is known to be present. */
        sprintf(sql, "SELECT \"%s\"=? FROM \"%s\" WHERE \"%s\"=?", v,t,k);
    } else if (*e) {
        sprintf(visible, " AND (\"%s\" IS NULL OR \"%s\">?)", e,e);
        switch (op) {
        case KV_PUT: case KV_SETEX:
            sprintf(sql, "INSERT INTO \"%s\"(\"%s\",\"%s\",\"%s\") VALUES(?,?,?) ON CONFLICT(\"%s\") "
                    "DO UPDATE SET \"%s\"=excluded.\"%s\",\"%s\"=excluded.\"%s\"", t,k,v,e,k,v,v,e,e);
            break;
        case KV_ADD:
            sprintf(sql, "INSERT INTO \"%s\"(\"%s\",\"%s\",\"%s\") VALUES(?,?,NULL) ON CONFLICT(\"%s\") "
                    "DO UPDATE SET \"%s\"=excluded.\"%s\",\"%s\"=NULL WHERE \"%s\".\"%s\"<=?", t,k,v,e,k,v,v,e,t,e);
            break;
        case KV_UPDATE: case KV_UPDATE_NULL:
            sprintf(sql, "UPDATE \"%s\" SET \"%s\"=?,\"%s\"=NULL WHERE \"%s\"=? AND \"%s\" %s%s",
                    t,v,e,k,v,test,visible);
            break;
        case KV_FORWARD: case KV_REVERSE:
            sprintf(sql, "SELECT \"%s\",\"%s\" FROM \"%s\" WHERE \"%s\" BETWEEN ? AND ?%s "
                    "ORDER BY \"%s\" %s LIMIT ?", k,v,t,k,visible,k,op == KV_REVERSE ? "DESC" : "ASC");
            break;
        case KV_ERASE:
            sprintf(sql, "DELETE FROM \"%s\" WHERE \"%s\" BETWEEN ? AND ?%s", t,k,visible);
            break;
        case KV_DELETE:
            sprintf(sql, "DELETE FROM \"%s\" WHERE \"%s\"=?%s", t,k,visible);
            break;
        case KV_REMOVE: case KV_REMOVE_NULL:
            sprintf(sql, "DELETE FROM \"%s\" WHERE \"%s\"=? AND \"%s\" %s%s", t,k,v,test,visible);
            break;
        case KV_EXPIRE:
            sprintf(sql, "UPDATE \"%s\" SET \"%s\"=? WHERE \"%s\"=?%s", t,e,k,visible);
            break;
        case KV_PERSIST:
            sprintf(sql, "UPDATE \"%s\" SET \"%s\"=NULL WHERE \"%s\"=? AND \"%s\">?", t,e,k,e);
            break;
        case KV_DUE:
            sprintf(sql, "SELECT \"%s\" FROM \"%s\" WHERE \"%s\"<=? ORDER BY \"%s\",\"%s\" LIMIT ?", k,t,e,e,k);
            break;
        case KV_DUE_RANGE:
            sprintf(sql, "SELECT \"%s\" FROM \"%s\" WHERE \"%s\" BETWEEN ? AND ? AND \"%s\"<=? "
                         "ORDER BY \"%s\",\"%s\" LIMIT ?", k,t,k,e,e,k);
            break;
        case KV_DUE_PAGE:
            sprintf(sql, "SELECT \"%s\",\"%s\"<=? FROM \"%s\" WHERE \"%s\" BETWEEN ? AND ? "
                         "ORDER BY \"%s\" LIMIT ?", k,e,t,k,k);
            break;
        case KV_PURGE:
            sprintf(sql, "DELETE FROM \"%s\" WHERE \"%s\"=? AND \"%s\"<=?", t,k,e);
            break;
        default: return DB_ERROR;
        }
    } else switch (op) {
    case KV_PUT:
        sprintf(sql, "INSERT INTO \"%s\"(\"%s\",\"%s\") VALUES(?,?) ON CONFLICT(\"%s\") "
                     "DO UPDATE SET \"%s\"=excluded.\"%s\"", t,k,v,k,v,v);
        break;
    case KV_ADD:
        sprintf(sql, "INSERT INTO \"%s\"(\"%s\",\"%s\") VALUES(?,?) ON CONFLICT(\"%s\") DO NOTHING", t,k,v,k);
        break;
    case KV_UPDATE: case KV_UPDATE_NULL:
        sprintf(sql, "UPDATE \"%s\" SET \"%s\"=? WHERE \"%s\"=? AND \"%s\" %s", t,v,k,v,test);
        break;
    case KV_FORWARD: case KV_REVERSE:
        sprintf(sql, "SELECT \"%s\",\"%s\" FROM \"%s\" WHERE \"%s\" BETWEEN ? AND ? "
                     "ORDER BY \"%s\" %s LIMIT ?", k,v,t,k,k,op == KV_REVERSE ? "DESC" : "ASC");
        break;
    case KV_ERASE:
        sprintf(sql, "DELETE FROM \"%s\" WHERE \"%s\" BETWEEN ? AND ?", t,k);
        break;
    case KV_DELETE:
        sprintf(sql, "DELETE FROM \"%s\" WHERE \"%s\"=?", t,k);
        break;
    case KV_REMOVE: case KV_REMOVE_NULL:
        sprintf(sql, "DELETE FROM \"%s\" WHERE \"%s\"=? AND \"%s\" %s", t,k,v,test);
        break;
    default: return DB_ERROR;
    }
    status = db_prepare(m->db, sql, &s);
    if (status != DB_OK) return status;
    /* A search path change between open and first use of a write plan
     * must never redirect writes to a namesake table. */
    if (s->table != m->plans[KV_READ]->table || s->triggers) {
        db_finalize(s);
        return db_fail(m->db, DB_STATE, 0, "key view target changed or has triggers");
    }
    m->plans[op] = s;
    return DB_OK;
}

/* A bounded deletion only needs the last matching key. Capture the
 * cutoff with the same plan as scan, without storing a list of keys.
 * The embedded handle is serialized and a paged writer owns the only
 * writer slot, so no change can interleave the read and the DELETE. */
/* A scanned value; text is copied as kv_cell_value does. */
static db_status_t kv_vector_value(db_kv_t *m, const db_vector_t *v, size_t i, db_kv_value_t *out)
{
    memset(out, 0, sizeof(*out));
    out->found = 1;
    if (!v->valid[i]) return DB_OK;
    out->valid = 1;
    switch (m->type) {
    case DB_INTEGER: case DB_BOOLEAN:
        out->integer = v->integers[i];
        return DB_OK;
    case DB_BIGINT:
        out->integer = strtol(v->texts[i].data, NULL, 10);
        return DB_OK;
    case DB_DOUBLE:
        out->real = v->reals ? v->reals[i] : strtod(v->texts[i].data, NULL);
        return DB_OK;
    case DB_JSONB:
        return kv_json(m, &v->texts[i], out);
    default:
        return kv_copy(m, v->texts[i].data, v->texts[i].size, out);
    }
}

static db_status_t kv_window(db_kv_t *m, long low, long high, int reverse,
                             db_kv_pair_t *out, db_kv_entry_t *entries, size_t limit,
                             size_t *count, long *last)
{
    enum kv_plan op;
    db_stmt_t *s;
    const db_batch_t *batch;
    const db_vector_t *keys, *values;
    size_t i, n;
    db_status_t status;
    db_kv_pair_t *pair;
    *count = 0;
    status = kv_check(m);
    if (status != DB_OK) return status;
    if (low < DB_INTEGER_MIN || low > DB_INTEGER_MAX || high < DB_INTEGER_MIN ||
        high > DB_INTEGER_MAX || limit > (size_t)DB_INTEGER_MAX)
        return db_fail(m->db, DB_RANGE, 0, "integer key range or limit out of bounds");
    if (low > high || !limit) return DB_OK;
    op = reverse ? KV_REVERSE : KV_FORWARD;
    if (!m->plans[op]) {
        /* Retain one range plan per map. Alternating directions should
         * not double the statement and result vector budget. */
        enum kv_plan previous;
        previous = reverse ? KV_FORWARD : KV_REVERSE;
        if (m->plans[previous]) {
            db_finalize(m->plans[previous]);
            m->plans[previous] = NULL;
        }
        status = kv_prepare(m, op);
        if (status != DB_OK) return status;
        if (m->type == DB_DOUBLE) db_raw_doubles(m->plans[op], 1);
    }
    s = m->plans[op];
    m->used = 0;
    status = db_bind_integer(s, 1, low);
    if (status == DB_OK) status = db_bind_integer(s, 2, high);
    if (status == DB_OK && m->expiry[0]) status = db_bind_timestamp(s, 3, kv_now(m));
    if (status == DB_OK) status = db_bind_integer(s, m->expiry[0] ? 4 : 3, (long)limit);
    if (status == DB_OK) status = db_execute(s);
    n = 0;
    while (status == DB_OK) {
        status = db_next(s, &batch);
        if (status == DB_DONE) { status = DB_OK; break; }
        if (status != DB_ROW) break;
        if (batch->row_count > limit - n) {
            status = db_fail(m->db, DB_STATE, 0, "range scan exceeded its limit");
            break;
        }
        keys = &batch->columns[0];
        values = &batch->columns[1];
        status = DB_OK;
        for (i = 0; i < batch->row_count && status == DB_OK; i++) {
            *last = keys->integers[i];
            if (out) {
                pair = out + n;
                pair->key = *last;
                pair->valid = values->valid[i] != 0;
                pair->value = pair->valid ? values->integers[i] : 0;
            }
            if (entries) {
                entries[n].key = *last;
                status = kv_vector_value(m, values, i, &entries[n].value);
            }
            n++;
        }
    }
    db_reset(s);
    if (status != DB_OK) return status;
    for (i = 0; entries && i < n; i++) kv_place(m, &entries[i].value);
    *count = n;
    return DB_OK;
}

db_status_t db_kv_scan(db_kv_t *m, long low, long high, int reverse,
                       db_kv_pair_t *out, size_t capacity, size_t *count)
{
    long last;
    db_status_t status;
    if (!count) return DB_ERROR;
    *count = 0;
    if (capacity && !out) return DB_ERROR;
    status = kv_integer_values(m);
    if (status != DB_OK) return status;
    return kv_window(m, low, high, reverse, out, NULL, capacity, count, &last);
}

db_status_t db_kv_scan_values(db_kv_t *m, long low, long high, int reverse,
                              db_kv_entry_t *out, size_t capacity, size_t *count)
{
    long last;
    if (!count) return DB_ERROR;
    *count = 0;
    if (capacity && !out) return DB_ERROR;
    return kv_window(m, low, high, reverse, NULL, out, capacity, count, &last);
}

db_status_t db_kv_delete_range(db_kv_t *m, long low, long high, int reverse,
                               size_t limit, size_t *deleted)
{
    db_status_t status;
    db_stmt_t *s;
    long last;
    size_t n;
    if (!deleted) return DB_ERROR;
    *deleted = 0;
    status = kv_check(m);
    if (status != DB_OK) return status;
    if (m->db->read_store && !m->db->writer)
        return db_fail(m->db, DB_STATE, 0, "paged database is read-only");
    if (limit != DB_KV_ALL) {
        last = 0;
        /* Use the same cutoff for the ordered prefix and guarded DELETE. */
        m->frozen++;
        status = kv_window(m, low, high, reverse, NULL, NULL, limit, &n, &last);
        m->frozen--;
        if (status != DB_OK || !n) return status;
        if (reverse) low = last;
        else high = last;
    }
    if (!m->plans[KV_ERASE]) {
        status = kv_prepare(m, KV_ERASE);
        if (status != DB_OK) return status;
    }
    s = m->plans[KV_ERASE];
    status = db_bind_integer(s, 1, low);
    if (status == DB_OK) status = db_bind_integer(s, 2, high);
    if (status == DB_OK && m->expiry[0]) status = db_bind_timestamp(s, 3, kv_now(m));
    if (status == DB_OK && low <= high) {
        status = db_execute(s);
        if (status == DB_OK) *deleted = db_changes(s);
    }
    db_reset(s);
    return status;
}

static db_status_t kv_write(db_kv_t *m, enum kv_plan op, long key, const db_kv_value_t *value,
                             const db_kv_value_t *expected, long seconds, int *changed)
{
    db_stmt_t *s;
    db_status_t status;
    int update;
    char deadline[32];
    size_t clock_parameter;
    if (!changed) return DB_ERROR;
    *changed = 0;
    status = kv_check(m);
    if (status != DB_OK) return status;
    if (op >= KV_SETEX && !m->expiry[0])
        return db_fail(m->db, DB_STATE, 0, "map has no expiry column");
    if (op == KV_SETEX || op == KV_EXPIRE) {
        status = kv_due_time(m, seconds, deadline);
        if (status != DB_OK) return status;
    }
    if (!m->plans[op]) {
        status = kv_prepare(m, op);
        if (status != DB_OK) return status;
    }
    s = m->plans[op];
    update = op == KV_UPDATE || op == KV_UPDATE_NULL;
    status = db_bind_integer(s, update || op == KV_EXPIRE ? 2 : 1, key);
    if (status == DB_OK && (update || op == KV_PUT || op == KV_ADD || op == KV_SETEX))
        status = kv_bind_value(m, s, update ? 1 : 2, value);
    if (status == DB_OK && (op == KV_UPDATE || op == KV_REMOVE))
        status = kv_bind_value(m, s, update ? 3 : 2, expected);
    if (status == DB_OK && m->expiry[0]) {
        if (op == KV_SETEX) status = db_bind_timestamp(s, 3, deadline);
        else if (op == KV_PUT) status = db_bind_null(s, 3);
        else {
            if (op == KV_EXPIRE) status = db_bind_timestamp(s, 1, deadline);
            clock_parameter = op == KV_UPDATE ? 4 :
                (op == KV_UPDATE_NULL || op == KV_ADD || op == KV_REMOVE || op == KV_EXPIRE ? 3 : 2);
            if (status == DB_OK) status = db_bind_timestamp(s, clock_parameter, kv_now(m));
        }
    }
    if (status == DB_OK) status = db_execute(s);
    if (status == DB_OK) *changed = db_changes(s) != 0;
    db_reset(s);
    return status;
}

/* A long as a value: SQL NULL for a NULL pointer. */
static db_kv_value_t kv_long(const long *value)
{
    db_kv_value_t v;
    memset(&v, 0, sizeof(v));
    v.found = 1;
    v.valid = value != NULL;
    v.integer = value ? *value : 0;
    return v;
}

static db_kv_value_t kv_hit_value(db_integer_hit_t hit)
{
    db_kv_value_t v;
    memset(&v, 0, sizeof(v));
    v.found = hit.found;
    v.valid = hit.valid;
    v.integer = hit.value;
    return v;
}

db_status_t db_kv_put(db_kv_t *m, long key, const long *value)
{
    int changed;
    db_kv_value_t v;
    db_status_t status;
    status = kv_integer_values(m);
    if (status != DB_OK) return status;
    v = kv_long(value);
    return kv_write(m, KV_PUT, key, &v, NULL, 0, &changed);
}

db_status_t db_kv_put_ttl(db_kv_t *m, long key, const long *value, long seconds)
{
    int changed;
    db_kv_value_t v;
    db_status_t status;
    status = kv_integer_values(m);
    if (status != DB_OK) return status;
    v = kv_long(value);
    return kv_write(m, KV_SETEX, key, &v, NULL, seconds, &changed);
}

db_status_t db_kv_put_value(db_kv_t *m, long key, const db_kv_value_t *value, long seconds)
{
    int changed;
    if (!m || !value) return DB_ERROR;
    if (!value->found) {
        db_clear_error(m->db);
        return db_fail(m->db, DB_RANGE, 0, "put needs a present value");
    }
    return kv_write(m, seconds ? KV_SETEX : KV_PUT, key, value, NULL, seconds, &changed);
}

db_status_t db_kv_expire(db_kv_t *m, long key, long seconds, int *changed)
{
    return kv_write(m, KV_EXPIRE, key, NULL, NULL, seconds, changed);
}

db_status_t db_kv_persist(db_kv_t *m, long key, int *changed)
{
    return kv_write(m, KV_PERSIST, key, NULL, NULL, 0, changed);
}

db_status_t db_kv_delete(db_kv_t *m, long key, int *deleted)
{
    return kv_write(m, KV_DELETE, key, NULL, NULL, 0, deleted);
}

static db_status_t kv_exchange(db_kv_t *m, long key, const db_kv_value_t *expected,
                               const db_kv_value_t *desired, int *exchanged)
{
    enum kv_plan op;
    if ((!expected->found && !desired->found) || (!expected->found && expected->valid) ||
        (!desired->found && desired->valid))
        return db_fail(m->db, DB_RANGE, 0, "invalid compare-exchange states");
    if (!expected->found) op = KV_ADD;
    else if (!desired->found) op = expected->valid ? KV_REMOVE : KV_REMOVE_NULL;
    else op = expected->valid ? KV_UPDATE : KV_UPDATE_NULL;
    return kv_write(m, op, key, desired, expected, 0, exchanged);
}

db_status_t db_kv_compare_exchange(db_kv_t *m, long key, db_integer_hit_t expected,
                                   db_integer_hit_t desired, int *exchanged)
{
    db_kv_value_t want, put;
    db_status_t status;
    if (!m || !exchanged) return DB_ERROR;
    *exchanged = 0;
    status = kv_integer_values(m);
    if (status != DB_OK) return status;
    want = kv_hit_value(expected);
    put = kv_hit_value(desired);
    return kv_exchange(m, key, &want, &put, exchanged);
}

db_status_t db_kv_compare_exchange_value(db_kv_t *m, long key, const db_kv_value_t *expected,
                                         const db_kv_value_t *desired, int *exchanged)
{
    if (!m || !exchanged || !expected || !desired) return DB_ERROR;
    *exchanged = 0;
    db_clear_error(m->db);
    return kv_exchange(m, key, expected, desired, exchanged);
}

/* Prepare all three control statements before touching the transaction.
 * In particular, running out of memory after a write must not prevent
 * rollback. A nested batch shadows any user savepoint of the same name. */
static db_status_t kv_controls(db_kv_t *m, int nested, db_stmt_t ***plans)
{
    static const char *names[] = {
        "BEGIN", "COMMIT", "ROLLBACK",
        "SAVEPOINT dsadb_kv_batch", "RELEASE dsadb_kv_batch", "ROLLBACK TO dsadb_kv_batch"
    };
    int i, start;
    db_status_t status;
    start = nested ? KV_SAVEPOINT : KV_BEGIN;
    *plans = &m->plans[start];
    for (i = start; i < start + 3; i++) {
        if (m->plans[i]) continue;
        status = db_prepare(m->db, names[i-KV_BEGIN], &m->plans[i]);
        if (status != DB_OK) return status;
    }
    return DB_OK;
}

typedef struct kv_atomic {
    db_stmt_t **control;
    size_t depth;
    int nested;
} kv_atomic_t;

static db_status_t kv_atomic_begin(db_kv_t *m, kv_atomic_t *a)
{
    db_t *db;
    db_status_t status;
    db = m->db;
    if (db->read_store && !db->writer)
        return db_fail(db, DB_STATE, 0, "paged database is read-only");
    a->nested = db->transaction;
    a->depth = ds_vec_size(&db->savepoints);
    status = kv_controls(m, a->nested, &a->control);
    if (status != DB_OK) return status;
    status = db_execute(a->control[0]);
    db_reset(a->control[0]);
    return status;
}

static db_status_t kv_atomic_end(db_kv_t *m, const kv_atomic_t *a, db_status_t status)
{
    db_t *db;
    db_error_t error;
    db = m->db;
    if (status == DB_OK) {
        status = db_execute(a->control[1]);
        db_reset(a->control[1]);
    }
    if (status != DB_OK && db->transaction && !db->uncertain &&
        (!a->nested || ds_vec_size(&db->savepoints) > a->depth)) {
        /* Only the control handler is needed for undo. Bypass query
         * cancellation and fresh allocations during error recovery. */
        error = db->error;
        db->memory_reserve++;
        (void)db_control(a->control[2]);
        if (a->nested) (void)db_control(a->control[1]);
        db->memory_reserve--;
        db->error = error;
    }
    return status;
}

/* A batch's CHECK of a present, non-NULL value. */
static db_status_t kv_same(db_kv_t *m, long key, const db_kv_value_t *have,
                           const db_kv_value_t *want, int *same)
{
    db_stmt_t *s;
    const db_batch_t *batch;
    db_status_t status;
    switch (m->type) {
    case DB_INTEGER: case DB_BIGINT:
        *same = have->integer == want->integer;
        return DB_OK;
    case DB_BOOLEAN:
        *same = !have->integer == !want->integer;
        return DB_OK;
    case DB_DOUBLE:
        *same = have->real == want->real;
        return DB_OK;
    case DB_BINARY:
        *same = have->size == want->size && (!want->size || !memcmp(have->data, want->data, want->size));
        return DB_OK;
    default:
        break;
    }
    if (!m->plans[KV_MATCH]) {
        status = kv_prepare(m, KV_MATCH);
        if (status != DB_OK) return status;
    }
    s = m->plans[KV_MATCH];
    status = kv_bind_value(m, s, 1, want);
    if (status == DB_OK) status = db_bind_integer(s, 2, key);
    if (status == DB_OK) status = db_execute(s);
    *same = 0;
    if (status == DB_OK) {
        status = db_next(s, &batch);
        if (status == DB_ROW) {
            *same = batch->row_count && batch->columns[0].valid[0] && batch->columns[0].integers[0];
            status = DB_OK;
        } else if (status == DB_DONE) status = DB_OK;
    }
    db_reset(s);
    return status;
}

static db_status_t kv_operation(db_kv_t *m, const db_kv_value_op_t *op, db_kv_value_t *value, int *changed)
{
    db_status_t status;
    int same;
    *changed = 0;
    memset(value, 0, sizeof(*value));
    switch (op->action) {
    case DB_KV_GET:
        return kv_fetch(m, &op->key, 1, value);
    case DB_KV_CHECK:
        if ((!op->expected.found && op->expected.valid) ||
            (m->type == DB_INTEGER && op->expected.valid &&
             (op->expected.integer < DB_INTEGER_MIN || op->expected.integer > DB_INTEGER_MAX)))
            return db_fail(m->db, DB_RANGE, 0, "invalid key check state");
        status = kv_fetch(m, &op->key, 1, value);
        if (status != DB_OK) return status;
        same = value->found == !!op->expected.found && value->valid == !!op->expected.valid;
        if (same && value->valid) {
            status = kv_same(m, op->key, value, &op->expected, &same);
            if (status != DB_OK) return status;
        }
        if (!same) return db_fail(m->db, DB_CONSTRAINT, 0, "key check failed");
        return DB_OK;
    case DB_KV_PUT: case DB_KV_PUT_TTL:
        if (!op->desired.found)
            return db_fail(m->db, DB_RANGE, 0, "put needs a present value");
        status = kv_write(m, op->action == DB_KV_PUT ? KV_PUT : KV_SETEX, op->key, &op->desired, NULL,
                          op->seconds, &same);
        *changed = status == DB_OK;
        return status;
    case DB_KV_EXPIRE:
        return kv_write(m, KV_EXPIRE, op->key, NULL, NULL, op->seconds, changed);
    case DB_KV_PERSIST:
        return kv_write(m, KV_PERSIST, op->key, NULL, NULL, 0, changed);
    case DB_KV_DELETE_EXPIRED:
        return kv_write(m, KV_PURGE, op->key, NULL, NULL, 0, changed);
    case DB_KV_DELETE:
        return kv_write(m, KV_DELETE, op->key, NULL, NULL, 0, changed);
    case DB_KV_COMPARE_EXCHANGE:
        return kv_exchange(m, op->key, &op->expected, &op->desired, changed);
    default:
        return db_fail(m->db, DB_RANGE, 0, "unknown key operation");
    }
}

static int kv_is_write(db_kv_action_t action)
{
    return action != DB_KV_GET && action != DB_KV_CHECK;
}

/* A batch of either kind: INTEGER operations (one map's, or each
 * naming its map) reported as hits, or value operations. */
typedef struct kv_batch {
    db_kv_t *map;
    const db_kv_op_t *ops;
    const db_kv_multi_op_t *multi;
    const db_kv_value_op_t *values;
    db_kv_result_fn result;
    db_kv_value_fn value_result;
    void *user;
} kv_batch_t;

static void kv_batch_op(const kv_batch_t *b, size_t i, db_kv_value_op_t *op)
{
    const db_kv_op_t *o;
    if (b->values) {
        *op = b->values[i];
        return;
    }
    o = b->multi ? &b->multi[i].op : b->ops + i;
    memset(op, 0, sizeof(*op));
    op->map = b->multi ? b->multi[i].map : b->map;
    op->action = o->action;
    op->key = o->key;
    op->seconds = o->expected.value;
    op->expected = kv_hit_value(o->expected);
    op->desired = kv_hit_value(o->desired);
}

static db_status_t kv_report(const kv_batch_t *b, const db_kv_value_op_t *op, size_t i)
{
    db_kv_value_t value;
    db_integer_hit_t hit;
    int changed;
    db_status_t status;
    status = kv_operation(op->map, op, &value, &changed);
    if (status != DB_OK) return status;
    if (b->value_result) status = b->value_result(b->user, i, &value, changed);
    else if (b->result) {
        hit.found = value.found;
        hit.valid = value.valid;
        hit.value = value.integer;
        status = b->result(b->user, i, hit, changed);
    }
    if (status != DB_OK)
        status = db_fail(op->map->db, status < 0 ? status : DB_ERROR, 0, "key batch callback failed");
    return status;
}

/* Every operation of a batch in order, in one transaction or nested
 * savepoint when any writes, with one UTC cutoff. */
static db_status_t kv_run(db_t *db, const kv_batch_t *b, size_t count, size_t *failed)
{
    db_kv_t *m;
    db_kv_value_op_t op;
    db_status_t status;
    kv_atomic_t atomic;
    db_temporal_t utc;
    db_value_t clock_value;
    char now[32];
    size_t i;
    int write, timed;
    if (failed) *failed = count;
    db_clear_error(db);
    status = kv_owner(db);
    if (status != DB_OK || !count) return status;
    write = timed = 0;
    m = NULL;
    for (i = 0; i < count; i++) {
        kv_batch_op(b, i, &op);
        if (i && op.map == m) {
            if (kv_is_write(op.action)) write = 1;
            continue;
        }
        m = op.map;
        if (!m || m->db != db)
            status = db_fail(db, DB_STATE, 0, "all key views must belong to this database handle");
        else
            status = kv_validate(m);
        if (status == DB_OK && !b->values && m->type != DB_INTEGER)
            status = db_fail(db, DB_TYPE, 0, "the map's values are not INTEGERs: use the value calls");
        if (status != DB_OK) {
            if (failed) *failed = i;
            return status;
        }
        if (m->expiry[0]) timed = 1;
        if (kv_is_write(op.action)) write = 1;
    }
    if (timed) {
        status = db_read_clock(db, &utc);
        if (status != DB_OK) return status;
        memset(now, 0, sizeof(now));
        clock_value = db_temporal_part(DB_TIMESTAMP, utc);
        db_format_temporal(&clock_value, now);
    }
    /* A read-only batch runs against one serialized handle, which may
     * itself be a pinned paged reader that cannot run control SQL. */
    kv_batch_op(b, 0, &op);
    if (write) {
        status = kv_atomic_begin(op.map, &atomic);
        if (status != DB_OK) return status;
    }
    m = op.map;
    for (i = 0; i < count; i++) {
        kv_batch_op(b, i, &op);
        if (timed && op.map->expiry[0]) {
            op.map->utc = utc;
            memcpy(op.map->now, now, sizeof(now));
        }
        op.map->frozen++;
        status = kv_report(b, &op, i);
        op.map->frozen--;
        if (status != DB_OK) {
            if (failed) *failed = i;
            break;
        }
    }
    return write ? kv_atomic_end(m, &atomic, status) : status;
}

db_status_t db_kv_apply(db_kv_t *m, const db_kv_op_t *ops, size_t count,
                        db_kv_result_fn result, void *user, size_t *failed)
{
    kv_batch_t b;
    if (failed) *failed = count;
    if (!m || (count && !ops)) return DB_ERROR;
    memset(&b, 0, sizeof(b));
    b.map = m;
    b.ops = ops;
    b.result = result;
    b.user = user;
    return kv_run(m->db, &b, count, failed);
}

db_status_t db_kv_apply_multi(db_t *db, const db_kv_multi_op_t *ops, size_t count,
                              db_kv_result_fn result, void *user, size_t *failed)
{
    kv_batch_t b;
    if (failed) *failed = count;
    if (!db || (count && !ops)) return DB_ERROR;
    memset(&b, 0, sizeof(b));
    b.multi = ops;
    b.result = result;
    b.user = user;
    return kv_run(db, &b, count, failed);
}

db_status_t db_kv_apply_values(db_t *db, const db_kv_value_op_t *ops, size_t count,
                               db_kv_value_fn result, void *user, size_t *failed)
{
    kv_batch_t b;
    if (failed) *failed = count;
    if (!db || (count && !ops)) return DB_ERROR;
    memset(&b, 0, sizeof(b));
    b.values = ops;
    b.value_result = result;
    b.user = user;
    return kv_run(db, &b, count, failed);
}

static int kv_integer_key(long key)
{
    return key >= DB_INTEGER_MIN && key <= DB_INTEGER_MAX;
}

static db_status_t kv_sweep_check(db_kv_t *m, long low, long high, size_t limit)
{
    db_status_t status;
    status = kv_check(m);
    if (status != DB_OK) return status;
    if (!m->expiry[0]) return db_fail(m->db, DB_STATE, 0, "map has no expiry column");
    if (m->db->read_store && !m->db->writer)
        return db_fail(m->db, DB_STATE, 0, "paged database is read-only");
    if (!kv_integer_key(low) || !kv_integer_key(high) || limit > (size_t)DB_INTEGER_MAX)
        return db_fail(m->db, DB_RANGE, 0, "sweep key range or limit out of bounds");
    return DB_OK;
}

/* The deadline sweeps filter in SQL. The key page must retain live and
 * permanent keys too so a sparse deadline distribution cannot widen
 * the page. Return each row's expiry flag, not its payload or timestamp. */
static db_status_t kv_sweep_collect(db_kv_t *m, enum kv_plan plan, long low, long high,
                                  size_t limit, ds_vec_t *keys, size_t *visited, long *last)
{
    db_status_t status;
    db_stmt_t *s;
    const db_batch_t *batch;
    const db_vector_t *due;
    size_t i, key_parameter;
    enum kv_plan other;
    if (!m->plans[plan]) {
        /* Alternating strategies should not retain three large plans. */
        for (other = KV_DUE; other <= KV_DUE_PAGE; other++) {
            if (m->plans[other]) {
                db_finalize(m->plans[other]);
                m->plans[other] = NULL;
            }
        }
        status = kv_prepare(m, plan);
        if (status != DB_OK) return status;
    }
    s = m->plans[plan];
    status = DB_OK;
    if (plan != KV_DUE) {
        key_parameter = plan == KV_DUE_RANGE ? 1 : 2;
        status = db_bind_integer(s, key_parameter, low);
        if (status == DB_OK) status = db_bind_integer(s, key_parameter + 1, high);
    }
    if (status == DB_OK) status = db_bind_timestamp(s, plan == KV_DUE_RANGE ? 3 : 1, kv_now(m));
    if (status == DB_OK) status = db_bind_integer(s, plan == KV_DUE ? 2 : 4, (long)limit);
    if (status == DB_OK) status = db_execute(s);
    *visited = 0;
    while (status == DB_OK) {
        status = db_next(s, &batch);
        if (status == DB_DONE) { status = DB_OK; break; }
        if (status != DB_ROW) break;
        if (batch->row_count > limit - *visited) {
            status = db_fail(m->db, DB_STATE, 0, "sweep exceeded its row limit");
            break;
        }
        due = plan == KV_DUE_PAGE ? &batch->columns[1] : NULL;
        status = DB_OK;
        for (i = 0; i < batch->row_count; i++) {
            *last = batch->columns[0].integers[i];
            if ((!due || (due->valid[i] && due->integers[i])) &&
                ds_vec_push(keys, last) != DS_OK) {
                status = db_alloc_error(m->db);
                break;
            }
        }
        *visited += batch->row_count;
    }
    db_reset(s);
    return status;
}

/* Release the read cursor before taking the write savepoint. Both
 * passes use the clock captured by the public entry point. */
static db_status_t kv_sweep_write(db_kv_t *m, ds_vec_t *keys, size_t *deleted)
{
    kv_atomic_t atomic;
    const long *candidate;
    db_status_t status;
    size_t i, removed;
    int changed;
    if (!ds_vec_size(keys)) return DB_OK;
    status = kv_atomic_begin(m, &atomic);
    if (status != DB_OK) return status;
    candidate = (const long *)ds_vec_data(keys);
    m->frozen++;
    removed = 0;
    for (i = 0; i < ds_vec_size(keys); i++) {
        status = kv_write(m, KV_PURGE, candidate[i], NULL, NULL, 0, &changed);
        if (status != DB_OK) break;
        if (changed) removed++;
    }
    m->frozen--;
    status = kv_atomic_end(m, &atomic, status);
    if (status == DB_OK) *deleted = removed;
    return status;
}

static db_status_t kv_sweep(db_kv_t *m, enum kv_plan plan, long low, long high, size_t limit,
                           size_t *visited, size_t *deleted, long *last)
{
    ds_vec_t keys;
    db_status_t status;
    ds_vec_init(&keys, sizeof(long), &m->db->context);
    status = kv_sweep_collect(m, plan, low, high, limit, &keys, visited, last);
    if (status == DB_OK) status = kv_sweep_write(m, &keys, deleted);
    ds_vec_destroy(&keys);
    return status;
}

db_status_t db_kv_sweep_range(db_kv_t *m, long low, long high,
                              size_t limit, size_t *deleted)
{
    enum kv_plan plan;
    db_status_t status;
    size_t visited;
    long last;
    if (!deleted) return DB_ERROR;
    *deleted = 0;
    status = kv_sweep_check(m, low, high, limit);
    if (status != DB_OK || low > high || !limit) return status;
    plan = low == DB_INTEGER_MIN && high == DB_INTEGER_MAX ? KV_DUE : KV_DUE_RANGE;
    return kv_sweep(m, plan, low, high, limit, &visited, deleted, &last);
}

db_status_t db_kv_sweep(db_kv_t *m, size_t limit, size_t *deleted)
{
    return db_kv_sweep_range(m, DB_INTEGER_MIN, DB_INTEGER_MAX, limit, deleted);
}

db_status_t db_kv_sweep_page(db_kv_t *m, long low, long high, const long *after,
                             size_t limit, db_kv_sweep_page_t *out)
{
    db_status_t status;
    size_t visited, deleted;
    long cursor, last;
    if (!out) return DB_ERROR;
    cursor = after ? *after : 0; /* Permit &out->next_after as input. */
    memset(out, 0, sizeof(*out));
    status = kv_sweep_check(m, low, high, limit);
    if (status != DB_OK) return status;
    if (after && !kv_integer_key(cursor))
        return db_fail(m->db, DB_RANGE, 0, "sweep continuation key out of bounds");
    if (!limit || low > high || (after && cursor >= high)) return DB_OK;
    if (after && cursor >= low) low = cursor + 1;
    deleted = 0;
    last = 0;
    status = kv_sweep(m, KV_DUE_PAGE, low, high, limit, &visited, &deleted, &last);
    if (status != DB_OK) return status;
    out->visited = visited;
    out->deleted = deleted;
    if (visited == limit && last < high) {
        out->next_after = last;
        out->has_next = 1;
    }
    return DB_OK;
}
#endif /* DSADB_OMIT_KV */
