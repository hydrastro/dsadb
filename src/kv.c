/* One authoritative SQL table. Direct reads reuse the existing INTEGER
 * probe. Bind a write plan on first use and execute it through ordinary
 * constraint checks, transaction undo and durable commit. */
#include "internal.h"
#include <stdio.h>
#include <string.h>
#include <limits.h>

enum kv_plan {
    KV_READ, KV_PUT, KV_ADD, KV_UPDATE, KV_UPDATE_NULL, KV_DELETE,
    KV_REMOVE, KV_REMOVE_NULL, KV_BEGIN, KV_COMMIT, KV_ROLLBACK,
    KV_SAVEPOINT, KV_RELEASE, KV_REWIND, KV_FORWARD, KV_REVERSE, KV_ERASE,
    KV_SETEX, KV_EXPIRE, KV_PERSIST, KV_DUE, KV_PURGE, KV_COUNT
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

static db_status_t kv_check(db_kv_t *m)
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
    return kv_clock(m);
}

void db_kv_close(db_kv_t *m)
{
    int i;
    if (!m) return;
    for (i = 0; i < KV_COUNT; i++) if (m->plans[i]) db_finalize(m->plans[i]);
    db_free(m->db, m);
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
            if (cols[i].type != DB_INTEGER) goto wrong_table;
        } else if (!expiry || strcmp(cols[i].name, expiry) || cols[i].type != DB_TIMESTAMP ||
                   cols[i].not_null || cols[i].precision != 6) goto wrong_table;
    }
    m = (db_kv_t *)db_calloc(db, 1, sizeof(*m));
    if (!m) { db_finalize(read); return db_alloc_error(db); }
    m->db = db;
    m->policies = db->rls_serial;
    m->plans[KV_READ] = read;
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
        "expected INTEGER key and value plus nullable TIMESTAMP(6) expiry" :
        "expected a two-column INTEGER table with an indexed primary key");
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

static db_status_t kv_lookup(db_kv_t *m, const long *keys, size_t count,
                              db_integer_hit_t *out, db_value_t *deadline)
{
    db_kv_visibility_t filter;
    db_status_t status;
    if (m->expiry[0]) {
        filter.now = db_temporal_part(DB_TIMESTAMP, m->utc);
        filter.column = m->expiry_column;
        filter.deadline = deadline;
    }
    status = db_lookup_visible(m->plans[KV_READ], keys, count, out, m->expiry[0] ? &filter : NULL);
    if (status != DB_OK) db_reset(m->plans[KV_READ]);
    return status;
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
    status = kv_check(m);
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
    if (*e) {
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
static db_status_t kv_window(db_kv_t *m, long low, long high, int reverse,
                             db_kv_pair_t *out, size_t limit, size_t *count, long *last)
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
    }
    s = m->plans[op];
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
        for (i = 0; i < batch->row_count; i++) {
            *last = keys->integers[i];
            if (out) {
                pair = out + n;
                pair->key = *last;
                pair->valid = values->valid[i] != 0;
                pair->value = pair->valid ? values->integers[i] : 0;
            }
            n++;
        }
        status = DB_OK;
    }
    db_reset(s);
    if (status == DB_OK) *count = n;
    return status;
}

db_status_t db_kv_scan(db_kv_t *m, long low, long high, int reverse,
                       db_kv_pair_t *out, size_t capacity, size_t *count)
{
    long last;
    if (!count) return DB_ERROR;
    *count = 0;
    if (capacity && !out) return DB_ERROR;
    return kv_window(m, low, high, reverse, out, capacity, count, &last);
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
        status = kv_window(m, low, high, reverse, NULL, limit, &n, &last);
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

static db_status_t kv_write(db_kv_t *m, enum kv_plan op, long key,
                             const long *value, long expected, int *changed)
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
        status = kv_due_time(m, expected, deadline);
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
        status = value ? db_bind_integer(s, update ? 1 : 2, *value) : db_bind_null(s, update ? 1 : 2);
    if (status == DB_OK && (op == KV_UPDATE || op == KV_REMOVE))
        status = db_bind_integer(s, update ? 3 : 2, expected);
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

db_status_t db_kv_put(db_kv_t *m, long key, const long *value)
{
    int changed;
    return kv_write(m, KV_PUT, key, value, 0, &changed);
}

db_status_t db_kv_put_ttl(db_kv_t *m, long key, const long *value, long seconds)
{
    int changed;
    return kv_write(m, KV_SETEX, key, value, seconds, &changed);
}

db_status_t db_kv_expire(db_kv_t *m, long key, long seconds, int *changed)
{
    return kv_write(m, KV_EXPIRE, key, NULL, seconds, changed);
}

db_status_t db_kv_persist(db_kv_t *m, long key, int *changed)
{
    return kv_write(m, KV_PERSIST, key, NULL, 0, changed);
}

db_status_t db_kv_delete(db_kv_t *m, long key, int *deleted)
{
    return kv_write(m, KV_DELETE, key, NULL, 0, deleted);
}

db_status_t db_kv_compare_exchange(db_kv_t *m, long key, db_integer_hit_t expected,
                                   db_integer_hit_t desired, int *exchanged)
{
    enum kv_plan op;
    if (!m || !exchanged) return DB_ERROR;
    *exchanged = 0;
    if ((!expected.found && !desired.found) || (!expected.found && expected.valid) ||
        (!desired.found && desired.valid))
        return db_fail(m->db, DB_RANGE, 0, "invalid compare-exchange states");
    if (!expected.found) op = KV_ADD;
    else if (!desired.found) op = expected.valid ? KV_REMOVE : KV_REMOVE_NULL;
    else op = expected.valid ? KV_UPDATE : KV_UPDATE_NULL;
    return kv_write(m, op, key, desired.valid ? &desired.value : NULL,
                    expected.valid ? expected.value : 0, exchanged);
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

static db_status_t kv_operation(db_kv_t *m, const db_kv_op_t *op, db_integer_hit_t *hit, int *changed)
{
    db_status_t status;
    *changed = 0;
    memset(hit, 0, sizeof(*hit));
    switch (op->action) {
    case DB_KV_GET:
        return db_kv_get(m, op->key, hit);
    case DB_KV_CHECK:
        if ((!op->expected.found && op->expected.valid) ||
            (op->expected.valid && (op->expected.value < DB_INTEGER_MIN || op->expected.value > DB_INTEGER_MAX)))
            return db_fail(m->db, DB_RANGE, 0, "invalid key check state");
        status = db_kv_get(m, op->key, hit);
        if (status != DB_OK) return status;
        if (hit->found != !!op->expected.found || hit->valid != !!op->expected.valid ||
            (hit->valid && hit->value != op->expected.value))
            return db_fail(m->db, DB_CONSTRAINT, 0, "key check failed");
        return DB_OK;
    case DB_KV_PUT:
        if (!op->desired.found)
            return db_fail(m->db, DB_RANGE, 0, "put needs a present value");
        status = db_kv_put(m, op->key, op->desired.valid ? &op->desired.value : NULL);
        *changed = status == DB_OK;
        return status;
    case DB_KV_PUT_TTL:
        if (!op->desired.found)
            return db_fail(m->db, DB_RANGE, 0, "put needs a present value");
        status = db_kv_put_ttl(m, op->key, op->desired.valid ? &op->desired.value : NULL, op->expected.value);
        *changed = status == DB_OK;
        return status;
    case DB_KV_EXPIRE:
        return db_kv_expire(m, op->key, op->expected.value, changed);
    case DB_KV_PERSIST:
        return db_kv_persist(m, op->key, changed);
    case DB_KV_DELETE_EXPIRED:
        return kv_write(m, KV_PURGE, op->key, NULL, 0, changed);
    case DB_KV_DELETE:
        return db_kv_delete(m, op->key, changed);
    case DB_KV_COMPARE_EXCHANGE:
        return db_kv_compare_exchange(m, op->key, op->expected, op->desired, changed);
    default:
        return db_fail(m->db, DB_RANGE, 0, "unknown key operation");
    }
}

db_status_t db_kv_apply(db_kv_t *m, const db_kv_op_t *ops, size_t count,
                        db_kv_result_fn result, void *user, size_t *failed)
{
    db_status_t status;
    db_integer_hit_t hit;
    db_stmt_t **control;
    db_error_t error;
    db_t *db;
    size_t i, depth;
    int nested, write, changed;
    if (failed) *failed = count;
    if (!m || (count && !ops)) return DB_ERROR;
    status = kv_check(m);
    if (status != DB_OK || !count) return status;
    db = m->db;
    control = NULL;
    nested = db->transaction;
    depth = ds_vec_size(&db->savepoints);
    write = 0;
    for (i = 0; i < count; i++) {
        if (ops[i].action != DB_KV_GET && ops[i].action != DB_KV_CHECK) {
            write = 1;
            break;
        }
    }
    /* A read-only batch runs against one serialized handle, which may
     * itself be a pinned paged reader that cannot run control SQL. */
    if (write) {
        if (db->read_store && !db->writer)
            return db_fail(db, DB_STATE, 0, "paged database is read-only");
        status = kv_controls(m, nested, &control);
        if (status != DB_OK) return status;
        status = db_execute(control[0]);
        db_reset(control[0]);
        if (status != DB_OK) return status;
    }
    m->frozen++;
    for (i = 0; i < count; i++) {
        status = kv_operation(m, ops+i, &hit, &changed);
        if (status == DB_OK && result) {
            status = result(user, i, hit, changed);
            if (status != DB_OK) status = db_fail(db, status < 0 ? status : DB_ERROR, 0, "key batch callback failed");
        }
        if (status != DB_OK) {
            if (failed) *failed = i;
            break;
        }
    }
    m->frozen--;
    if (!write) return status;
    if (status == DB_OK) {
        status = db_execute(control[1]);
        db_reset(control[1]);
    }
    if (status != DB_OK && db->transaction && !db->uncertain &&
        (!nested || ds_vec_size(&db->savepoints) > depth)) {
        /* Only the control handler is needed for undo. Bypass query
         * cancellation and fresh allocations during error recovery. */
        error = db->error;
        db->memory_reserve++;
        (void)db_control(control[2]);
        if (nested) (void)db_control(control[1]);
        db->memory_reserve--;
        db->error = error;
    }
    return status;
}

static db_status_t kv_count_purged(void *user, size_t index, db_integer_hit_t hit, int changed)
{
    (void)index;
    (void)hit;
    if (changed) (*(size_t *)user)++;
    return DB_OK;
}

/* Select a deterministic prefix, release the read cursor, then issue
 * guarded key deletes inside the existing batch transaction. This also
 * works on paged writers that cannot delete through a self-subquery. */
db_status_t db_kv_sweep(db_kv_t *m, size_t limit, size_t *deleted)
{
    db_status_t status;
    db_stmt_t *s;
    const db_batch_t *batch;
    ds_vec_t ops;
    db_kv_op_t op;
    size_t i, removed;
    if (!deleted) return DB_ERROR;
    *deleted = 0;
    status = kv_check(m);
    if (status != DB_OK) return status;
    if (!m->expiry[0]) return db_fail(m->db, DB_STATE, 0, "map has no expiry column");
    if (m->db->read_store && !m->db->writer)
        return db_fail(m->db, DB_STATE, 0, "paged database is read-only");
    if (limit > (size_t)DB_INTEGER_MAX)
        return db_fail(m->db, DB_RANGE, 0, "sweep limit out of bounds");
    if (!limit) return DB_OK;
    if (!m->plans[KV_DUE]) {
        status = kv_prepare(m, KV_DUE);
        if (status != DB_OK) return status;
    }
    ds_vec_init(&ops, sizeof(op), &m->db->context);
    memset(&op, 0, sizeof(op));
    op.action = DB_KV_DELETE_EXPIRED;
    s = m->plans[KV_DUE];
    status = db_bind_timestamp(s, 1, kv_now(m));
    if (status == DB_OK) status = db_bind_integer(s, 2, (long)limit);
    if (status == DB_OK) status = db_execute(s);
    while (status == DB_OK) {
        status = db_next(s, &batch);
        if (status == DB_DONE) { status = DB_OK; break; }
        if (status != DB_ROW) break;
        status = DB_OK;
        for (i = 0; i < batch->row_count; i++) {
            op.key = batch->columns[0].integers[i];
            if (ds_vec_push(&ops, &op) != DS_OK) { status = db_alloc_error(m->db); break; }
        }
    }
    db_reset(s);
    if (status == DB_OK && ds_vec_size(&ops)) {
        m->frozen++;
        removed = 0;
        status = db_kv_apply(m, (const db_kv_op_t *)ds_vec_data(&ops), ds_vec_size(&ops),
                             kv_count_purged, &removed, NULL);
        m->frozen--;
        if (status == DB_OK) *deleted = removed;
    }
    ds_vec_destroy(&ops);
    return status;
}
