/* Ledger tables: tamper-evident tables that take inserts only, or that
 * keep every version their rows had.
 *
 *   CREATE TABLE payments (...) WITH (ledger = on);
 *   CREATE TABLE accounts (...) WITH (ledger = updatable);  -- and accounts_ledger
 *   ALTER TABLE t SET (ledger = on);       -- its rows so far start its ledger
 *   SELECT dsadb_ledger_digest();          -- JSON to keep somewhere else
 *   SELECT dsadb_ledger_verify(digest);    -- the rows it covers, or XX001
 *   SELECT * FROM dsadb_ledger;            -- each ledger table's rows and hash
 *
 * A ledger table is a row of the hidden table ".ledger", keyed by the
 * table's catalog key as a storage policy is (storage_policy.c):
 * journaled, logged and kept in snapshots, and following RENAME; dumps
 * write it back in the table's WITH (...). Each table caches the answer
 * with the hidden table's write serial. The row also gives the table a
 * number of its own, which digests record, so a digest still finds a
 * table renamed since; DROP leaves the number behind, so verifying
 * against an older digest says the table was dropped.
 *
 * Its rows are only ever added. UPDATE, DELETE, TRUNCATE, an upsert's
 * DO UPDATE, a column's type change, DROP COLUMN and ADD COLUMN with a
 * value for the rows there are refused as statements (42809); a change
 * that would still reach a row (MERGE, a cascade, a trigger, a view's)
 * fails its statement as it ends. A transaction that inserts into one
 * keeps the database until it ends (concurrency.c), so ROW_ID order is
 * the order in which the rows were committed.
 *
 * A table's hash is SHA-256 over "dsadb ledger 1\n" and then each row in
 * ROW_ID order: the size of its encoding (4 bytes, big-endian) and the
 * encoding, its visible columns' cells as snapshots store them
 * (snapshot.c) up to the last one that is not NULL, so that a column
 * added later, NULL in the rows before it, leaves their hash as it was.
 * A row changed, removed, put between others or moved changes the hash
 * of every prefix that holds it. A digest records each table's rows and
 * hash, and its own hash binds them; verifying computes the hash of as
 * many rows as the digest counted, so rows added since do not matter.
 * Neither ROW_IDs nor hidden columns are hashed: a dump restored keeps
 * the hashes, since its rows come back in the same order.
 *
 * An updatable ledger table takes updates and deletes too, and keeps
 * each version its rows had in its history, t_ledger: an append-only
 * ledger table of (ledger_operation, ledger_transaction, t's columns).
 * As each statement ends, what it did to t's rows goes there (record):
 * for each row it changed, in ROW_ID order, a DELETE of the version
 * before the statement and an INSERT of the one after it, the
 * transaction's number beside them. The history is hashed as an
 * append-only table is, and stands for t in digests (its rows and hash);
 * verifying also replays the whole history, its INSERTs adding versions
 * and its DELETEs taking them away, which must leave t's rows exactly
 * (replay). Only t writes its history, which goes when t is dropped
 * (then a ledger table of its own); a dump makes t an ordinary table
 * and links the two after their rows (ALTER TABLE t SET (ledger =
 * updatable, ledger_history = h)), which replays them first. */
#include "internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define HIDDEN_KEY ".ledger"
#define HIDDEN "\".ledger\""
#define DIGEST_TABLES 4096

static db_table_t *hidden(db_t *db)
{
    const char *key;
    db_table_t **found;
    key = HIDDEN_KEY;
    found = (db_table_t **)ds_rh_map_get(&db->catalog, &key);
    return found ? *found : NULL;
}

int db_ledger_present(db_t *db)
{
    return hidden(db) != NULL;
}

static int text_is(const db_value_t *v, const char *s)
{
    size_t n;
    if (db_base_type(v->type) != DB_TEXT) return 0;
    n = strlen(s);
    return v->u.basic.text.size == n && !memcmp(v->u.basic.text.data, s, n);
}

/* A hidden row's kind: DB_LEDGER_APPEND, DB_LEDGER_UPDATABLE, or
 * DB_LEDGER_HISTORY ("history:" and its table's number); 0 a dropped
 * table's. */
static int row_kind(const db_value_t *v)
{
    if (text_is(v, "append-only")) return DB_LEDGER_APPEND;
    if (text_is(v, "updatable")) return DB_LEDGER_UPDATABLE;
    if (db_base_type(v->type) == DB_TEXT && v->u.basic.text.size > 8 && !memcmp(v->u.basic.text.data, "history:", 8))
        return DB_LEDGER_HISTORY;
    return 0;
}

int db_is_ledger(db_t *db, db_table_t *t)
{
    db_table_t *h;
    const db_row_slot_t *slots;
    size_t i, n;
    h = hidden(db);
    if (!h || !t || !t->name || t->name[0] == '.') return 0;
    if (t->ledger_source == h && t->ledger_serial == h->write_serial) return t->ledger;
    t->ledger = 0;
    n = ds_vec_size(&h->rows);
    slots = (const db_row_slot_t *)ds_vec_data(&h->rows);
    /* A hidden table is never evicted (evict.c): its rows are resident. */
    for (i = 0; i < n; i++) {
        const db_value_t *row;
        row = slots[i].stored;
        if (!row || db_row_is_handle(row) || !text_is(&row[0], t->name)) continue;
        t->ledger = row_kind(&row[1]);
        break;
    }
    t->ledger_source = h;
    t->ledger_serial = h->write_serial;
    return t->ledger;
}

static db_status_t ensure(db_t *db)
{
    if (hidden(db)) return DB_OK;
    return db_sql_run(db, "CREATE TABLE " HIDDEN " (object VARCHAR(127) PRIMARY KEY, kind VARCHAR(16) NOT NULL, "
                      "id BIGINT NOT NULL UNIQUE)", 1, NULL, NULL);
}

static int numbered(db_t *db, unsigned long id, char *key);

/* The row for `key`: gone, then one of the kind given (NULL: none), with
 * the number given or the next one. */
static db_status_t store(db_t *db, const char *key, const char *kind, unsigned long id)
{
    db_sql_text_t b;
    db_status_t status;
    int on;
    on = kind != NULL;
    if (!hidden(db) && !on) return DB_OK;
    status = ensure(db);
    if (status != DB_OK) return status;
    memset(&b, 0, sizeof(b));
    b.db = db;
    db_sql_put(&b, "DELETE FROM " HIDDEN " WHERE object = ");
    db_sql_quoted(&b, key, '\'');
    status = db_sql_run_text(db, &b, 1, NULL, NULL);
    if (status == DB_OK && on && id) {
        char number[128];
        if (numbered(db, id, number)) {
            db_free(db, b.data);
            return db_fail_state(db, "23505", DB_CONSTRAINT, 0, "the ledger_id is another ledger table's");
        }
        db_sql_put(&b, "INSERT INTO " HIDDEN " VALUES (");
        db_sql_quoted(&b, key, '\'');
        db_sql_put(&b, ", ");
        db_sql_quoted(&b, kind, '\'');
        sprintf(number, ", %lu)", id);
        db_sql_put(&b, number);
        status = db_sql_run_text(db, &b, 1, NULL, NULL);
    } else if (status == DB_OK && on) {
        /* The next number: those of dropped tables stay taken. */
        db_sql_put(&b, "INSERT INTO " HIDDEN " SELECT ");
        db_sql_quoted(&b, key, '\'');
        db_sql_put(&b, ", ");
        db_sql_quoted(&b, kind, '\'');
        db_sql_put(&b, ", COALESCE(MAX(id), 0) + 1 FROM " HIDDEN);
        status = db_sql_run_text(db, &b, 1, NULL, NULL);
    }
    db_free(db, b.data);
    return status;
}

/* Tables a ledger can be: permanent ones of the resident engine. */
static db_status_t ledger_able(db_t *db, const db_table_t *t)
{
    if (t->temporary) return db_fail_state(db, "0A000", DB_SYNTAX, 0, "a temporary table cannot be a ledger table");
    if (t->disk || db->read_store || db->writer)
        return db_fail_state(db, "0A000", DB_UNSUPPORTED, 0, "ledger tables are kept by the resident engine");
    return DB_OK;
}

/* ---- hashing ----------------------------------------------------------- */

/* SHA-256 (FIPS 180-4) over a stream, with digest.c's compression. */
typedef struct sha_stream {
    unsigned long h[8];
    unsigned char block[64];
    size_t fill;
    unsigned long low, high;       /* Bytes so far, as two 32-bit words. */
} sha_stream_t;

static void sha_begin(sha_stream_t *c)
{
    static const unsigned long start[8] = {
        0x6a09e667UL, 0xbb67ae85UL, 0x3c6ef372UL, 0xa54ff53aUL,
        0x510e527fUL, 0x9b05688cUL, 0x1f83d9abUL, 0x5be0cd19UL
    };
    memcpy(c->h, start, sizeof(start));
    c->fill = 0;
    c->low = c->high = 0;
}

static void sha_count(sha_stream_t *c, size_t n)
{
    unsigned long before;
    while (n) {
        unsigned long part;
        part = n > 0x7FFFFFFFUL ? 0x7FFFFFFFUL : (unsigned long)n;
        before = c->low;
        c->low = (c->low + part) & 0xFFFFFFFFUL;
        if (c->low < before) c->high = (c->high + 1) & 0xFFFFFFFFUL;
        n -= (size_t)part;
    }
}

static void sha_add(sha_stream_t *c, const unsigned char *p, size_t n)
{
    sha_count(c, n);
    if (c->fill) {
        size_t take;
        take = 64 - c->fill;
        if (take > n) take = n;
        memcpy(c->block + c->fill, p, take);
        c->fill += take;
        p += take;
        n -= take;
        if (c->fill < 64) return;
        db_sha256_compress(c->h, c->block);
        c->fill = 0;
    }
    for (; n >= 64; p += 64, n -= 64) db_sha256_compress(c->h, p);
    memcpy(c->block, p, n);
    c->fill = n;
}

static void sha_end(sha_stream_t *c, unsigned char out[32])
{
    unsigned char length[8];
    unsigned long high, low;
    int i;
    high = ((c->high << 3) | (c->low >> 29)) & 0xFFFFFFFFUL;
    low = (c->low << 3) & 0xFFFFFFFFUL;
    for (i = 0; i < 4; i++) {
        length[i] = (unsigned char)(high >> (24 - 8 * i));
        length[4 + i] = (unsigned char)(low >> (24 - 8 * i));
    }
    c->block[c->fill++] = 0x80;
    if (c->fill > 56) {
        memset(c->block + c->fill, 0, 64 - c->fill);
        db_sha256_compress(c->h, c->block);
        c->fill = 0;
    }
    memset(c->block + c->fill, 0, 56 - c->fill);
    memcpy(c->block + 56, length, 8);
    db_sha256_compress(c->h, c->block);
    for (i = 0; i < 32; i++) out[i] = (unsigned char)(c->h[i / 4] >> (24 - 8 * (i % 4)));
}

static void put32(unsigned char *out, unsigned long v)
{
    out[0] = (unsigned char)((v >> 24) & 255);
    out[1] = (unsigned char)((v >> 16) & 255);
    out[2] = (unsigned char)((v >> 8) & 255);
    out[3] = (unsigned char)(v & 255);
}

/* ---- updatable ledger tables ------------------------------------------ */

static unsigned long row_number(const db_value_t *v);

/* The hidden row of a table's key, or NULL. */
static const db_value_t *row_of(db_t *db, const char *key)
{
    db_table_t *h;
    size_t i, n;
    h = hidden(db);
    if (!h || !key) return NULL;
    n = ds_vec_size(&h->rows);
    for (i = 0; i < n; i++) {
        const db_value_t *row;
        row = db_slot(h, i)->stored;
        if (row && !db_row_is_handle(row) && text_is(&row[0], key)) return row;
    }
    return NULL;
}

static unsigned long number_of(db_t *db, const char *key)
{
    const db_value_t *row;
    row = row_of(db, key);
    return row ? row_number(&row[2]) : 0;
}

static db_table_t *table_at(db_t *db, const db_value_t *object)
{
    char key[160];
    const char *k;
    db_table_t **found;
    size_t size;
    if (db_base_type(object->type) != DB_TEXT || object->u.basic.text.size >= sizeof(key)) return NULL;
    size = object->u.basic.text.size;
    memcpy(key, object->u.basic.text.data, size);
    key[size] = '\0';
    k = key;
    found = (db_table_t **)ds_rh_map_get(&db->catalog, &k);
    return found && !(*found)->view_text ? *found : NULL;
}

/* The history of the updatable ledger table numbered id: the table whose
 * row's kind is "history:id". */
static db_table_t *history_numbered(db_t *db, unsigned long id)
{
    db_table_t *h;
    size_t i, n;
    char kind[40];
    h = hidden(db);
    if (!h || !id) return NULL;
    sprintf(kind, "history:%lu", id);
    n = ds_vec_size(&h->rows);
    for (i = 0; i < n; i++) {
        const db_value_t *row;
        row = db_slot(h, i)->stored;
        if (row && !db_row_is_handle(row) && text_is(&row[1], kind)) return table_at(db, &row[0]);
    }
    return NULL;
}

static db_table_t *history_of(db_t *db, const db_table_t *t)
{
    return history_numbered(db, number_of(db, t->name));
}

/* A history's table: the one its row's kind names. */
static db_table_t *owner_of(db_t *db, const db_table_t *history)
{
    const db_value_t *row;
    char key[130];
    const char *k;
    db_table_t **found;
    row = row_of(db, history->name);
    if (!row || row_kind(&row[1]) != DB_LEDGER_HISTORY) return NULL;
    if (!numbered(db, strtoul(row[1].u.basic.text.data + 8, NULL, 10), key)) return NULL;
    k = key;
    found = (db_table_t **)ds_rh_map_get(&db->catalog, &k);
    return found ? *found : NULL;
}

/* A table's visible columns' positions; their count. */
static size_t visible_columns(const db_table_t *t, size_t *out)
{
    size_t i, n, width;
    width = ds_vec_size(&t->columns);
    for (i = n = 0; i < width; i++)
        if (!db_hidden_column((const db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, i))) out[n++] = i;
    return n;
}

static db_status_t refuse_history(db_t *db, const char *what, const char *table)
{
    char message[200];
    sprintf(message, "a ledger history takes its rows from its table: %.40s refused on %.63s", what,
            db_bare_name(table));
    return db_fail_state(db, "42809", DB_TYPE, 0, message);
}

/* A row's encoding, as its table's hash takes it: the cells of the
 * columns given, up to the last one that is not NULL. */
static db_status_t encode_row(db_t *db, const db_table_t *t, const db_value_t *row, const size_t *columns,
                              size_t count, ds_vec_t *buffer)
{
    while (count && row[columns[count - 1]].type == DB_NULL) count--;
    ds_vec_clear(buffer);
    return db_cells_encode(db, t, row, columns, count, buffer);
}

/* The statement that adds a history's rows: INSERT ... VALUES (?, ...). */
static db_status_t history_insert(db_t *db, const db_table_t *history, size_t width, db_stmt_t **out)
{
    db_sql_text_t b;
    db_status_t status;
    size_t i;
    int saved;
    memset(&b, 0, sizeof(b));
    b.db = db;
    db_sql_put(&b, "INSERT INTO ");
    db_sql_qualified(&b, history->name);
    db_sql_put(&b, " VALUES (?");
    for (i = 1; i < width; i++) db_sql_put(&b, ", ?");
    db_sql_put(&b, ")");
    if (b.failed) {
        db_free(db, b.data);
        return db_alloc_error(db);
    }
    saved = db->internal_auth;
    db->internal_auth = 1;
    status = db_prepare(db, b.data, out);
    db->internal_auth = saved;
    db_free(db, b.data);
    return status;
}

/* One row of a history: its operation, the transaction, and the version. */
static db_status_t history_row(db_t *db, db_stmt_t *insert, const char *operation, unsigned long transaction,
                               const db_value_t *row, const size_t *columns, size_t count)
{
    db_value_t v;
    db_status_t status;
    size_t i;
    char digits[24];
    int saved;
    db_value_clear(&v);
    v.type = DB_TEXT;
    v.u.basic.text.data = operation;
    v.u.basic.text.size = strlen(operation);
    status = db_bind_typed(insert, 1, &v);
    sprintf(digits, "%lu", transaction);
    if (status == DB_OK) status = db_parse_number(db, digits, strlen(digits), 0, DB_BIGINT, 0, &v);
    if (status == DB_OK) status = db_bind_typed(insert, 2, &v);
    for (i = 0; status == DB_OK && i < count; i++) status = db_bind_typed(insert, i + 3, &row[columns[i]]);
    if (status != DB_OK) return status;
    saved = db->internal_auth;
    db->internal_auth = 1;
    status = db_execute(insert);
    db->internal_auth = saved;
    db_reset(insert);
    return status;
}

typedef struct touched {
    size_t position, order;
    const db_value_t *before;      /* The version before the statement; NULL for a row it inserted. */
} touched_t;

static int compare_touched(const void *a, const void *b)
{
    const touched_t *x, *y;
    x = (const touched_t *)a;
    y = (const touched_t *)b;
    if (x->position != y->position) return x->position < y->position ? -1 : 1;
    return x->order < y->order ? -1 : x->order > y->order;
}

/* What a statement did to an updatable ledger table's rows, in its
 * history: for each row it changed, by position, a DELETE of the version
 * before the statement and an INSERT of the one after it (an update is
 * both; a version it put and took away again, or left as it was, none). */
static db_status_t record(db_t *db, db_table_t *t, size_t mark, size_t end)
{
    db_table_t *history;
    db_stmt_t *insert;
    ds_vec_t touched, before, after;
    db_row_holder_t holder;
    size_t columns[DB_MAX_COLUMNS], count, i, j, order;
    unsigned long transaction;
    db_status_t status;
    history = history_of(db, t);
    if (!history) return db_fail_state(db, "XX001", DB_STATE, 0, "an updatable ledger table lost its history");
    count = visible_columns(t, columns);
    if (count + 2 != ds_vec_size(&history->columns))
        return db_fail_state(db, "XX001", DB_STATE, 0, "a ledger history's columns differ from its table's");
    ds_vec_init(&touched, sizeof(touched_t), &db->context);
    status = DB_OK;
    order = 0;
    for (i = mark; i < end && status == DB_OK; i++) {
        const db_change_t *c;
        touched_t x;
        c = (const db_change_t *)ds_vec_at(&db->journal, i);
        if (c->table != t) continue;
        if (c->kind == ST_INSERT) {
            size_t rows;
            rows = c->count ? c->count : ds_vec_size((ds_vec_t *)&c->items);
            for (j = 0; j < rows && status == DB_OK; j++) {
                x.position = c->first + j;
                x.order = order++;
                x.before = NULL;
                if (ds_vec_push(&touched, &x) != DS_OK) status = db_alloc_error(db);
            }
        } else if (c->kind == ST_UPDATE || c->kind == ST_DELETE) {
            for (j = 0; j < ds_vec_size((ds_vec_t *)&c->items) && status == DB_OK; j++) {
                const db_edit_t *e;
                e = (const db_edit_t *)ds_vec_at((ds_vec_t *)&c->items, j);
                x.position = e->position;
                x.order = order++;
                x.before = e->before;
                if (!x.before) continue;
                if (ds_vec_push(&touched, &x) != DS_OK) status = db_alloc_error(db);
            }
        }
    }
    if (status != DB_OK || !ds_vec_size(&touched)) {
        ds_vec_destroy(&touched);
        return status;
    }
    qsort(ds_vec_data(&touched), ds_vec_size(&touched), sizeof(touched_t), compare_touched);
    insert = NULL;
    status = history_insert(db, history, count + 2, &insert);
    transaction = db_stat_xid(db, 1);
    ds_vec_init(&before, 1, &db->context);
    ds_vec_init(&after, 1, &db->context);
    holder.row = NULL;
    holder.width = 0;
    for (i = 0; status == DB_OK && i < ds_vec_size(&touched); i++) {
        const touched_t *x;
        const db_value_t *now;
        x = (const touched_t *)ds_vec_at(&touched, i);
        /* The statement's first word on a row: its version before. */
        if (i && x->position == ((const touched_t *)ds_vec_at(&touched, i - 1))->position) continue;
        now = x->position < ds_vec_size(&t->rows) && db_slot(t, x->position)->stored ?
              db_row_peek(db, t, db_slot(t, x->position), &holder) : NULL;
        if (x->before && now) {
            status = encode_row(db, t, x->before, columns, count, &before);
            if (status == DB_OK) status = encode_row(db, t, now, columns, count, &after);
            if (status != DB_OK) break;
            if (ds_vec_size(&before) == ds_vec_size(&after) &&
                !memcmp(ds_vec_data(&before), ds_vec_data(&after), ds_vec_size(&before)))
                continue;
        }
        if (x->before) status = history_row(db, insert, "DELETE", transaction, x->before, columns, count);
        if (status == DB_OK && now) status = history_row(db, insert, "INSERT", transaction, now, columns, count);
    }
    db_row_holder_release(db, &holder);
    ds_vec_destroy(&before);
    ds_vec_destroy(&after);
    ds_vec_destroy(&touched);
    db_finalize(insert);
    return status;
}

/* ---- replaying a history ------------------------------------------------ */

typedef struct version_count {
    unsigned char key[16];
    unsigned long count;           /* 0: free. */
} version_count_t;

typedef struct versions {
    version_count_t *slots;
    size_t capacity, used;
} versions_t;

static size_t version_home(const unsigned char key[16], size_t capacity)
{
    unsigned long h;
    int k;
    for (h = 0, k = 0; k < 8; k++) h = (h << 8) | key[k];
    return (size_t)(h & (unsigned long)(capacity - 1));
}

static version_count_t *version_find(versions_t *v, const unsigned char key[16])
{
    size_t i;
    for (i = version_home(key, v->capacity);; i = (i + 1) & (v->capacity - 1)) {
        if (!v->slots[i].count || !memcmp(v->slots[i].key, key, 16)) return &v->slots[i];
    }
}

static db_status_t version_add(db_t *db, versions_t *v, const unsigned char key[16])
{
    version_count_t *slot;
    if (2 * (v->used + 1) > v->capacity) {
        versions_t grown;
        size_t i;
        grown.capacity = v->capacity ? 2 * v->capacity : 1024;
        grown.used = v->used;
        grown.slots = (version_count_t *)db_calloc(db, grown.capacity, sizeof(*grown.slots));
        if (!grown.slots) return db_alloc_error(db);
        for (i = 0; i < v->capacity; i++)
            if (v->slots[i].count) *version_find(&grown, v->slots[i].key) = v->slots[i];
        db_free(db, v->slots);
        *v = grown;
    }
    slot = version_find(v, key);
    if (!slot->count) {
        memcpy(slot->key, key, 16);
        v->used++;
    }
    slot->count++;
    return DB_OK;
}

/* One fewer of key: 0 when there is none. Linear probing fills the hole
 * from the entries after it. */
static int version_take(versions_t *v, const unsigned char key[16])
{
    version_count_t *slot;
    size_t i, j, home, mask;
    if (!v->capacity) return 0;
    slot = version_find(v, key);
    if (!slot->count) return 0;
    if (--slot->count) return 1;
    v->used--;
    mask = v->capacity - 1;
    i = (size_t)(slot - v->slots);
    for (j = (i + 1) & mask; v->slots[j].count; j = (j + 1) & mask) {
        home = version_home(v->slots[j].key, v->capacity);
        if ((j > i && (home <= i || home > j)) || (j < i && home <= i && home > j)) {
            v->slots[i] = v->slots[j];
            v->slots[j].count = 0;
            i = j;
        }
    }
    return 1;
}

static void version_key(const ds_vec_t *encoding, unsigned char key[16])
{
    sha_stream_t c;
    unsigned char full[32];
    sha_begin(&c);
    sha_add(&c, (const unsigned char *)ds_vec_data((ds_vec_t *)encoding), ds_vec_size((ds_vec_t *)encoding));
    sha_end(&c, full);
    memcpy(key, full, 16);
}

/* Whether t's rows are what its history leaves: each INSERT a version,
 * each DELETE one of the versions there, in the history's order. */
static db_status_t replay(db_t *db, db_table_t *t, db_table_t *history, char *why)
{
    versions_t live;
    ds_vec_t buffer;
    db_row_holder_t holder;
    size_t columns[DB_MAX_COLUMNS], kept[DB_MAX_COLUMNS], count, i, n, k;
    unsigned char key[16];
    db_status_t status;
    count = visible_columns(t, columns);
    if (visible_columns(history, kept) != count + 2) {
        strcpy(why, "its history's columns are not its own");
        return DB_STATE;
    }
    for (k = 0; k < count; k++) {
        const db_column_t *a, *b;
        a = (const db_column_t *)ds_vec_at(&t->columns, columns[k]);
        b = (const db_column_t *)ds_vec_at(&history->columns, kept[k + 2]);
        if (a->type != b->type || a->precision != b->precision || a->scale != b->scale) {
            strcpy(why, "its history's columns are not its own");
            return DB_STATE;
        }
    }
    memset(&live, 0, sizeof(live));
    ds_vec_init(&buffer, 1, &db->context);
    holder.row = NULL;
    holder.width = 0;
    status = DB_OK;
    why[0] = '\0';
    n = ds_vec_size(&history->rows);
    for (i = 0; i < n && status == DB_OK && !why[0]; i++) {
        const db_value_t *row;
        if (DB_INTERRUPTED(db)) { status = DB_CANCELLED; break; }
        if (!db_slot(history, i)->stored) continue;
        row = db_row_peek(db, history, db_slot(history, i), &holder);
        if (!row) continue;
        status = encode_row(db, history, row, kept + 2, count, &buffer);
        if (status != DB_OK) break;
        version_key(&buffer, key);
        if (text_is(&row[kept[0]], "INSERT")) status = version_add(db, &live, key);
        else if (!text_is(&row[kept[0]], "DELETE")) strcpy(why, "its history holds an operation of no kind");
        else if (!version_take(&live, key)) strcpy(why, "its history deletes a version it never held");
    }
    n = ds_vec_size(&t->rows);
    for (i = 0; i < n && status == DB_OK && !why[0]; i++) {
        const db_value_t *row;
        if (!db_slot(t, i)->stored) continue;
        row = db_row_peek(db, t, db_slot(t, i), &holder);
        if (!row) continue;
        status = encode_row(db, t, row, columns, count, &buffer);
        if (status != DB_OK) break;
        version_key(&buffer, key);
        if (!version_take(&live, key)) strcpy(why, "a row is not one its history holds");
    }
    if (status == DB_OK && !why[0] && live.used) strcpy(why, "rows its history holds are gone");
    db_row_holder_release(db, &holder);
    ds_vec_destroy(&buffer);
    db_free(db, live.slots);
    if (status == DB_OK) status = db_row_fault_check(db);
    return status != DB_OK ? status : why[0] ? DB_STATE : DB_OK;
}

/* t's history, made: t_ledger in t's schema, an append-only ledger
 * table of each version t's rows had, numbered as t's history; then t's
 * rows there as INSERTs. */
static db_status_t make_history(db_t *db, db_table_t *t, unsigned long id)
{
    db_sql_text_t b;
    db_table_t **found, *history;
    db_stmt_t *insert;
    db_row_holder_t holder;
    size_t columns[DB_MAX_COLUMNS], count, i, n, at;
    char key[200], kind[40];
    const char *k;
    unsigned long transaction;
    db_status_t status;
    count = visible_columns(t, columns);
    n = strlen(t->name);
    if (n + 8 > sizeof(key)) return db_fail(db, DB_LIMIT, 0, "a table name too long for its ledger history");
    sprintf(key, "%s_ledger", t->name);
    memset(&b, 0, sizeof(b));
    b.db = db;
    db_sql_put(&b, "CREATE TABLE ");
    db_sql_qualified(&b, key);
    db_sql_put(&b, " (ledger_operation VARCHAR(6) NOT NULL, ledger_transaction BIGINT NOT NULL");
    for (i = 0; i < count; i++) {
        const db_column_t *c;
        c = (const db_column_t *)ds_vec_at(&t->columns, columns[i]);
        if (!strcmp(c->name, "ledger_operation") || !strcmp(c->name, "ledger_transaction")) {
            db_free(db, b.data);
            return db_fail_state(db, "42701", DB_CONSTRAINT, 0,
                                 "an updatable ledger table's history has columns of that name");
        }
        db_sql_put(&b, ", ");
        db_sql_quoted(&b, c->name, '"');
        db_sql_put(&b, " ");
        db_sql_column_type(&b, c);
    }
    db_sql_put(&b, ")");
    status = db_sql_run_text(db, &b, 1, NULL, NULL);
    db_free(db, b.data);
    if (status != DB_OK) return status;
    k = key;
    found = (db_table_t **)ds_rh_map_get(&db->catalog, &k);
    if (!found) return db_fail(db, DB_STATE, 0, "the ledger history was not made");
    history = *found;
    sprintf(kind, "history:%lu", id);
    status = store(db, key, kind, 0);
    if (status != DB_OK) return status;
    /* The rows there, as the history's first versions. */
    insert = NULL;
    status = history_insert(db, history, count + 2, &insert);
    transaction = db_stat_xid(db, 1);
    holder.row = NULL;
    holder.width = 0;
    n = ds_vec_size(&t->rows);
    for (at = 0; status == DB_OK && at < n; at++) {
        const db_value_t *row;
        if (!db_slot(t, at)->stored) continue;
        row = db_row_peek(db, t, db_slot(t, at), &holder);
        if (row) status = history_row(db, insert, "INSERT", transaction, row, columns, count);
    }
    db_row_holder_release(db, &holder);
    db_finalize(insert);
    return status;
}

/* Becoming updatable: a history made, or the one named linked when its
 * versions replay to the rows there. */
static db_status_t make_updatable(db_t *db, db_table_t *t, const char *linked, unsigned long id)
{
    db_status_t status;
    char kind[40], why[96], message[256];
    if (id && number_of(db, t->name) != id) {
        char other[128];
        if (numbered(db, id, other)) return db_fail_state(db, "23505", DB_CONSTRAINT, 0,
                                                          "the ledger_id is another ledger table's");
    }
    status = store(db, t->name, "updatable", id);
    if (status != DB_OK) return status;
    id = number_of(db, t->name);
    if (!linked) return make_history(db, t, id);
    {
        const char *k;
        db_table_t **found, *history;
        k = linked;
        found = (db_table_t **)ds_rh_map_get(&db->catalog, &k);
        if (!found || (*found)->view_text) return db_fail_state(db, "42P01", DB_NOT_FOUND, 0, "unknown table");
        history = *found;
        if (history == t || db_is_ledger(db, history) != DB_LEDGER_APPEND)
            return db_fail_state(db, "42809", DB_TYPE, 0, "a ledger history is an append-only ledger table");
        /* DSADB_TEST_LEDGER_LINK links unchecked: tests that tamper with
         * a copy make it so. */
        status = getenv("DSADB_TEST_LEDGER_LINK") ? DB_OK : replay(db, t, history, why);
        if (status == DB_STATE) {
            sprintf(message, "%.63s is not the history of %.63s: %s", db_bare_name(history->name),
                    db_bare_name(t->name), why);
            return db_fail_state(db, "42809", DB_TYPE, 0, message);
        }
        if (status != DB_OK) return status;
        sprintf(kind, "history:%lu", id);
        return store(db, history->name, kind, number_of(db, history->name));
    }
}

/* ALTER TABLE t SET (ledger = on | updatable | off [, ledger_history = h]
 * [, ledger_id = n]): on makes the rows there the ledger's first;
 * updatable makes a history of them, or links the one named; a ledger
 * table stays one, of its kind. */
db_status_t db_ledger_set(db_stmt_t *s, db_table_t *t)
{
    db_t *db;
    db_status_t status;
    int kind;
    db = s->db;
    kind = db_is_ledger(db, t);
    if (s->ledger == 2) {
        if (kind) return db_fail_state(db, "42809", DB_TYPE, 0, "a ledger table stays a ledger table");
        return DB_OK;
    }
    if (s->ledger == 1 && s->new_name)
        return db_fail_state(db, "42601", DB_SYNTAX, 0, "ledger_history goes with ledger = updatable");
    if (kind == (s->ledger == 3 ? DB_LEDGER_UPDATABLE : DB_LEDGER_APPEND) && !s->new_name) return DB_OK;
    if (kind) return db_fail_state(db, "42809", DB_TYPE, 0, "a ledger table stays a ledger table of its kind");
    status = ledger_able(db, t);
    if (status != DB_OK) return status;
    if (s->ledger == 3) return make_updatable(db, t, s->new_name, s->ledger_id);
    return store(db, t->name, "append-only", s->ledger_id);
}

int db_ledger_need(db_stmt_t *s)
{
    if (s->db->internal_auth) return 0;
    switch (s->kind) {
    case ST_CREATE:
        if (!s->table_name || (s->if_not_exists && ds_rh_map_contains(&s->db->catalog, &s->table_name))) return 0;
        return s->ledger == 1 || s->ledger == 3 || hidden(s->db) != NULL;
    case ST_DROP: case ST_RENAME_TABLE: case ST_ADD_COLUMN: case ST_RENAME_COLUMN:
        return s->table_name && hidden(s->db);
    default:
        return 0;
    }
}

/* After ADD COLUMN or RENAME COLUMN of an updatable ledger table: its
 * history gains the column, or names it alike. */
static db_status_t follow_columns(db_stmt_t *s, db_table_t *t)
{
    db_t *db;
    db_table_t *history;
    db_sql_text_t b;
    size_t columns[DB_MAX_COLUMNS], kept[DB_MAX_COLUMNS], count, have, i;
    db_status_t status;
    db = s->db;
    history = history_of(db, t);
    if (!history) return DB_OK;
    count = visible_columns(t, columns);
    have = visible_columns(history, kept);
    memset(&b, 0, sizeof(b));
    b.db = db;
    status = DB_OK;
    for (i = 0; status == DB_OK && i < count; i++) {
        const db_column_t *c, *h;
        c = (const db_column_t *)ds_vec_at(&t->columns, columns[i]);
        if (i + 2 < have) {
            h = (const db_column_t *)ds_vec_at(&history->columns, kept[i + 2]);
            if (!strcmp(h->name, c->name)) continue;
            db_sql_put(&b, "ALTER TABLE ");
            db_sql_qualified(&b, history->name);
            db_sql_put(&b, " RENAME COLUMN ");
            db_sql_quoted(&b, h->name, '"');
            db_sql_put(&b, " TO ");
            db_sql_quoted(&b, c->name, '"');
        } else {
            db_sql_put(&b, "ALTER TABLE ");
            db_sql_qualified(&b, history->name);
            db_sql_put(&b, " ADD COLUMN ");
            db_sql_quoted(&b, c->name, '"');
            db_sql_put(&b, " ");
            db_sql_column_type(&b, c);
        }
        status = db_sql_run_text(db, &b, 1, NULL, NULL);
    }
    db_free(db, b.data);
    return status;
}

/* After CREATE, DROP or RENAME of a table: its ledger row follows. */
db_status_t db_ledger_follow(db_stmt_t *s)
{
    db_t *db;
    db_sql_text_t b;
    db_status_t status;
    db = s->db;
    if (s->kind == ST_CREATE) {
        const char *key;
        db_table_t **found;
        key = s->table_name;
        found = (db_table_t **)ds_rh_map_get(&db->catalog, &key);
        if (!found || (*found)->view_text) return DB_OK;
        if (s->ledger_id && s->ledger != 1 && s->ledger != 3)
            return db_fail_state(db, "42601", DB_SYNTAX, 0, "ledger_id goes with ledger = on");
        if (s->ledger == 1 || s->ledger == 3) {
            status = ledger_able(db, *found);
            if (status != DB_OK) return status;
        }
        if (s->ledger == 3) return make_updatable(db, *found, NULL, s->ledger_id);
        return store(db, key, s->ledger == 1 ? "append-only" : NULL, s->ledger_id);
    }
    if (!hidden(db)) return DB_OK;
    if (s->kind == ST_ADD_COLUMN || s->kind == ST_RENAME_COLUMN) {
        const char *key;
        db_table_t **found;
        key = s->table_name;
        found = (db_table_t **)ds_rh_map_get(&db->catalog, &key);
        if (!found || db_is_ledger(db, *found) != DB_LEDGER_UPDATABLE) return DB_OK;
        return follow_columns(s, *found);
    }
    memset(&b, 0, sizeof(b));
    b.db = db;
    if (s->kind == ST_DROP) {
        unsigned long id;
        char number[48];
        /* Its history, if it had one, is a ledger table of its own now. */
        id = number_of(db, s->table_name);
        if (id) {
            sprintf(number, "'history:%lu'", id);
            db_sql_put(&b, "UPDATE " HIDDEN " SET kind = 'append-only' WHERE kind = ");
            db_sql_put(&b, number);
            status = db_sql_run_text(db, &b, 1, NULL, NULL);
            if (status != DB_OK) {
                db_free(db, b.data);
                return status;
            }
        }
        /* Under a hidden name, which no table matches, keeping its number. */
        db_sql_put(&b, "UPDATE " HIDDEN " SET kind = 'dropped', object = '.dropped ' || CAST(id AS VARCHAR(20)) "
                       "WHERE object = ");
        db_sql_quoted(&b, s->table_name, '\'');
    } else if (s->kind == ST_RENAME_TABLE && s->new_name) {
        db_sql_put(&b, "DELETE FROM " HIDDEN " WHERE object = ");
        db_sql_quoted(&b, s->new_name, '\'');
        status = db_sql_run_text(db, &b, 1, NULL, NULL);
        if (status != DB_OK) {
            db_free(db, b.data);
            return status;
        }
        db_sql_put(&b, "UPDATE " HIDDEN " SET object = ");
        db_sql_quoted(&b, s->new_name, '\'');
        db_sql_put(&b, " WHERE object = ");
        db_sql_quoted(&b, s->table_name, '\'');
    } else return DB_OK;
    status = db_sql_run_text(db, &b, 1, NULL, NULL);
    db_free(db, b.data);
    return status;
}

static db_status_t refuse(db_t *db, const char *what, const char *table)
{
    char message[160];
    sprintf(message, "a ledger table takes inserts only: %.40s refused on %.63s", what, db_bare_name(table));
    return db_fail_state(db, "42809", DB_TYPE, 0, message);
}

static db_status_t refuse_updatable(db_t *db, const char *what, const char *table)
{
    char message[200];
    sprintf(message, "an updatable ledger table keeps every version: %.40s refused on %.63s", what,
            db_bare_name(table));
    return db_fail_state(db, "42809", DB_TYPE, 0, message);
}

/* As a statement is prepared: those that would change or remove rows
 * of an append-only ledger table, change what a ledger table's rows
 * hold, or write a history. */
db_status_t db_ledger_guard(db_stmt_t *s)
{
    db_t *db;
    db_table_t **found;
    const char *what, *key;
    int kind, changes;
    db = s->db;
    if (db->internal_auth || !s->table_name || !hidden(db)) return DB_OK;
    changes = 0;                   /* 1: rows changed or gone; 2: their shape; 3: rows added */
    switch (s->kind) {
    case ST_UPDATE: what = "UPDATE"; changes = 1; break;
    case ST_DELETE: what = "DELETE"; changes = 1; break;
    case ST_TRUNCATE: what = "TRUNCATE"; changes = 2; break;
    case ST_MERGE: what = "MERGE"; changes = 3; break;
    case ST_INSERT:
        what = s->upsert ? "ON CONFLICT DO UPDATE" : "INSERT";
        changes = s->upsert ? 1 : 3;
        break;
    case ST_DROP: what = "DROP"; changes = 4; break;
    case ST_DROP_COLUMN: what = "DROP COLUMN"; changes = 2; break;
    case ST_ALTER_COLUMN:
        if (s->alter_action != 5) return DB_OK;
        what = "SET DATA TYPE";
        changes = 2;
        break;
    case ST_ADD_COLUMN: {
        /* A column the rows there would hold a value of: NOT NULL, a
         * default or a generated one. NULL in them changes no hash. */
        const db_column_t *c;
        what = "ADD COLUMN";
        changes = 5;
        if (ds_vec_size(&s->columns) != 1) break;
        c = (const db_column_t *)ds_vec_at(&s->columns, 0);
        if (!c->has_default && !c->not_null && !ds_vec_size(&s->generated_defs)) break;
        what = "ADD COLUMN that fills the rows";
        changes = 2;
        break;
    }
    default:
        return DB_OK;
    }
    key = s->table_name;
    found = (db_table_t **)ds_rh_map_get(&db->catalog, &key);
    if (!found) return DB_OK;
    kind = db_is_ledger(db, *found);
    if (kind == DB_LEDGER_HISTORY) {
        if (changes == 4) {
            char message[200];
            sprintf(message, "a ledger history goes with its table: drop %.63s first",
                    owner_of(db, *found) ? db_bare_name(owner_of(db, *found)->name) : "it");
            return db_fail_state(db, "2BP01", DB_CONSTRAINT, 0, message);
        }
        return refuse_history(db, what, (*found)->name);
    }
    if (kind == DB_LEDGER_UPDATABLE && changes == 2) return refuse_updatable(db, what, (*found)->name);
    if (kind == DB_LEDGER_APPEND && (changes == 1 || changes == 2)) return refuse(db, what, (*found)->name);
    return DB_OK;
}

/* As a statement ends: no row of an append-only ledger table changed or
 * went, and no history was written but by its table, however the
 * statement reached them; what it did to each updatable ledger table's
 * rows goes into its history. */
db_status_t db_ledger_check(db_t *db, size_t mark)
{
    size_t i, j, n;
    db_status_t status;
    if (!hidden(db)) return DB_OK;
    n = ds_vec_size(&db->journal);
    for (i = mark; i < n; i++) {
        const db_change_t *c;
        int kind;
        c = (const db_change_t *)ds_vec_at(&db->journal, i);
        if (!c->table || (c->kind != ST_INSERT && c->kind != ST_UPDATE && c->kind != ST_DELETE &&
                          c->kind != ST_TRUNCATE))
            continue;
        if (c->kind != ST_TRUNCATE && !c->count && !ds_vec_size((ds_vec_t *)&c->items)) continue;
        kind = db_is_ledger(db, c->table);
        if (!kind) continue;
        if (kind == DB_LEDGER_HISTORY && !db->internal_auth)
            return refuse_history(db, c->kind == ST_INSERT ? "INSERT" : c->kind == ST_UPDATE ? "UPDATE" :
                                  c->kind == ST_DELETE ? "DELETE" : "TRUNCATE", c->table->name);
        if (c->kind == ST_INSERT) continue;
        if (kind == DB_LEDGER_APPEND)
            return refuse(db, c->kind == ST_UPDATE ? "UPDATE" : c->kind == ST_DELETE ? "DELETE" : "TRUNCATE",
                          c->table->name);
        if (kind == DB_LEDGER_UPDATABLE && c->kind == ST_TRUNCATE)
            return refuse_updatable(db, "TRUNCATE", c->table->name);
    }
    /* Each updatable table the statement changed, once. */
    for (i = mark; i < n; i++) {
        const db_change_t *c;
        int seen;
        c = (const db_change_t *)ds_vec_at(&db->journal, i);
        if (!c->table || (c->kind != ST_INSERT && c->kind != ST_UPDATE && c->kind != ST_DELETE)) continue;
        if (db_is_ledger(db, c->table) != DB_LEDGER_UPDATABLE) continue;
        for (seen = 0, j = mark; j < i && !seen; j++)
            seen = ((const db_change_t *)ds_vec_at(&db->journal, j))->table == c->table;
        if (seen) continue;
        status = record(db, c->table, mark, n);
        if (status != DB_OK) return status;
    }
    return DB_OK;
}

/* ", ledger = on, ledger_id = n" in an append-only ledger table's (or a
 * history's) WITH (...), so that a dump restored gives it its number
 * back. An updatable table is made an ordinary one, linked to its
 * history after the rows (db_ledger_link_ddl). */
db_status_t db_ledger_ddl(db_t *db, db_table_t *t, db_sql_text_t *b)
{
    const db_value_t *row;
    char text[48];
    int kind;
    kind = db_is_ledger(db, t);
    if (kind != DB_LEDGER_APPEND && kind != DB_LEDGER_HISTORY) return DB_OK;
    row = row_of(db, t->name);
    if (!row) return DB_OK;
    sprintf(text, ", ledger = on, ledger_id = %lu", row_number(&row[2]));
    db_sql_put(b, text);
    return b->failed ? db_alloc_error(db) : DB_OK;
}

/* A dump's ALTER TABLE t SET (ledger = updatable, ledger_history = h,
 * ledger_id = n), after the rows of both: restored, they must replay. */
db_status_t db_ledger_link_ddl(db_t *db, const char *key, db_table_t *t, db_sql_text_t *b)
{
    db_table_t *history;
    char text[48];
    if (db_is_ledger(db, t) != DB_LEDGER_UPDATABLE) return DB_OK;
    history = history_of(db, t);
    if (!history) return DB_OK;
    db_sql_put(b, "ALTER TABLE ");
    db_sql_qualified(b, key);
    db_sql_put(b, " SET (ledger = updatable, ledger_history = ");
    db_sql_qualified(b, history->name);
    sprintf(text, ", ledger_id = %lu);\n", number_of(db, t->name));
    db_sql_put(b, text);
    return b->failed ? db_alloc_error(db) : DB_OK;
}

/* The hash of the first `limit` rows of t, in ROW_ID order, and how many
 * it has (fewer when the table has fewer). */
static db_status_t table_hash(db_t *db, db_table_t *t, size_t limit, size_t *rows, unsigned char out[32])
{
    sha_stream_t c;
    ds_vec_t buffer;
    db_row_holder_t holder;
    size_t visible[DB_MAX_COLUMNS], count, width, i, n;
    db_status_t status;
    *rows = 0;
    status = ledger_able(db, t);
    if (status != DB_OK) return status;
    width = ds_vec_size(&t->columns);
    for (i = count = 0; i < width; i++)
        if (!db_hidden_column((const db_column_t *)ds_vec_at(&t->columns, i))) visible[count++] = i;
    sha_begin(&c);
    sha_add(&c, (const unsigned char *)"dsadb ledger 1\n", 15);
    ds_vec_init(&buffer, 1, &db->context);
    holder.row = NULL;
    holder.width = 0;
    n = ds_vec_size(&t->rows);
    for (i = 0; i < n && *rows < limit && status == DB_OK; i++) {
        const db_value_t *row;
        unsigned char size[4];
        size_t last;
        if (DB_INTERRUPTED(db)) { status = DB_CANCELLED; break; }
        if (!db_slot(t, i)->stored) continue;
        row = db_row_peek(db, t, db_slot(t, i), &holder);
        if (!row) continue;
        last = count;
        while (last && row[visible[last - 1]].type == DB_NULL) last--;
        ds_vec_clear(&buffer);
        status = db_cells_encode(db, t, row, visible, last, &buffer);
        if (status != DB_OK) break;
        put32(size, (unsigned long)ds_vec_size(&buffer));
        sha_add(&c, size, 4);
        sha_add(&c, (const unsigned char *)ds_vec_data(&buffer), ds_vec_size(&buffer));
        (*rows)++;
    }
    db_row_holder_release(db, &holder);
    ds_vec_destroy(&buffer);
    if (status == DB_OK) status = db_row_fault_check(db);
    if (status == DB_OK) sha_end(&c, out);
    return status;
}

static void hex(const unsigned char *bytes, size_t n, char *out)
{
    static const char digits[] = "0123456789abcdef";
    size_t i;
    for (i = 0; i < n; i++) {
        out[2 * i] = digits[bytes[i] >> 4];
        out[2 * i + 1] = digits[bytes[i] & 15];
    }
    out[2 * n] = '\0';
}

/* ---- digests ----------------------------------------------------------- */

typedef struct entry {
    char schema[64], table[64];
    unsigned long id, rows;        /* id: the table's number; 0 when a digest has none. */
    unsigned char hash[32];
} entry_t;

static int compare_entries(const void *a, const void *b)
{
    const entry_t *x, *y;
    int c;
    x = (const entry_t *)a;
    y = (const entry_t *)b;
    c = strcmp(x->schema, y->schema);
    return c ? c : strcmp(x->table, y->table);
}

/* The digest's own hash: of "dsadb ledger digest 1\n" and each entry, in
 * order: its number (8 bytes), its schema's and table's names, each
 * behind its size (4 bytes), its rows (8 bytes) and its hash, all
 * big-endian. */
static void digest_hash(const entry_t *entries, size_t n, unsigned char out[32])
{
    sha_stream_t c;
    unsigned char word[8];
    size_t i;
    sha_begin(&c);
    sha_add(&c, (const unsigned char *)"dsadb ledger digest 1\n", 22);
    for (i = 0; i < n; i++) {
        put32(word, 0);
        put32(word + 4, entries[i].id);
        sha_add(&c, word, 8);
        put32(word, (unsigned long)strlen(entries[i].schema));
        sha_add(&c, word, 4);
        sha_add(&c, (const unsigned char *)entries[i].schema, strlen(entries[i].schema));
        put32(word, (unsigned long)strlen(entries[i].table));
        sha_add(&c, word, 4);
        sha_add(&c, (const unsigned char *)entries[i].table, strlen(entries[i].table));
        put32(word, 0);
        put32(word + 4, entries[i].rows);
        sha_add(&c, word, 8);
        sha_add(&c, entries[i].hash, 32);
    }
    sha_end(&c, out);
}

static void entry_names(const char *key, entry_t *e)
{
    size_t n;
    n = db_schema_length(key);
    if (!n || n > 63) strcpy(e->schema, "public");
    else {
        memcpy(e->schema, key, n);
        e->schema[n] = '\0';
    }
    strncpy(e->table, db_bare_name(key), 63);
    e->table[63] = '\0';
}

/* A hidden row's number. */
static unsigned long row_number(const db_value_t *v)
{
    char digits[48];
    size_t n;
    if (v->type == DB_INTEGER) return v->u.basic.integer > 0 ? (unsigned long)v->u.basic.integer : 0;
    if (v->type != DB_BIGINT) return 0;
    n = db_format_number(v, digits);
    digits[n] = '\0';
    return strtoul(digits, NULL, 10);
}

/* The object of the hidden row numbered id, into key[128]; 0 if none. */
static int numbered(db_t *db, unsigned long id, char *key)
{
    db_table_t *h;
    size_t i, n;
    h = hidden(db);
    if (!h || !id) return 0;
    n = ds_vec_size(&h->rows);
    for (i = 0; i < n; i++) {
        const db_value_t *row;
        size_t size;
        row = db_slot(h, i)->stored;
        if (!row || db_row_is_handle(row) || db_base_type(row[0].type) != DB_TEXT || row_number(&row[2]) != id)
            continue;
        size = row[0].u.basic.text.size;
        if (size >= 128) return 0;
        memcpy(key, row[0].u.basic.text.data, size);
        key[size] = '\0';
        return 1;
    }
    return 0;
}

/* The current transaction added rows to a ledger table: a digest now
 * would count rows that may yet roll back. */
static int ledger_written(db_t *db)
{
    size_t i, n;
    if (!db->transaction) return 0;
    n = ds_vec_size(&db->journal);
    for (i = 0; i < n; i++) {
        const db_change_t *c;
        c = (const db_change_t *)ds_vec_at(&db->journal, i);
        if (c->table && c->kind == ST_INSERT && db_is_ledger(db, c->table)) return 1;
    }
    return 0;
}

/* Each ledger table the session may read: its names, rows and hash. */
static db_status_t current_entries(db_t *db, ds_vec_t *out)
{
    db_table_t *h;
    size_t i, n;
    db_status_t status;
    h = hidden(db);
    if (!h) return DB_OK;
    if (ledger_written(db))
        return db_fail_state(db, "25001", DB_STATE, 0,
                             "a ledger digest waits for the transaction that added ledger rows to end");
    n = ds_vec_size(&h->rows);
    status = DB_OK;
    for (i = 0; i < n && status == DB_OK; i++) {
        const db_value_t *row;
        db_table_t **found;
        entry_t e;
        char key[128];
        const char *k;
        size_t rows, size;
        row = db_slot(h, i)->stored;
        if (!row || db_row_is_handle(row) || db_base_type(row[0].type) != DB_TEXT) continue;
        size = row[0].u.basic.text.size;
        if (size >= sizeof(key)) continue;
        memcpy(key, row[0].u.basic.text.data, size);
        key[size] = '\0';
        k = key;
        found = (db_table_t **)ds_rh_map_get(&db->catalog, &k);
        if (!found || (*found)->view_text || !db_auth_visible(db, *found)) continue;
        /* A history counts in its table's entry, whose rows and hash are
         * the history's. */
        if (row_kind(&row[1]) == DB_LEDGER_HISTORY) continue;
        memset(&e, 0, sizeof(e));
        entry_names(key, &e);
        e.id = row_number(&row[2]);
        if (row_kind(&row[1]) == DB_LEDGER_UPDATABLE) {
            db_table_t *history;
            history = history_numbered(db, e.id);
            if (!history) {
                status = db_fail_state(db, "XX001", DB_STATE, 0, "an updatable ledger table lost its history");
                break;
            }
            status = table_hash(db, history, (size_t)-1, &rows, e.hash);
        } else status = table_hash(db, *found, (size_t)-1, &rows, e.hash);
        if (status != DB_OK) break;
        e.rows = (unsigned long)rows;
        if (ds_vec_push(out, &e) != DS_OK) status = db_alloc_error(db);
    }
    if (status == DB_OK && ds_vec_size(out) > 1)
        qsort(ds_vec_data(out), ds_vec_size(out), sizeof(entry_t), compare_entries);
    return status;
}

static void json_string(db_sql_text_t *b, const char *text)
{
    const unsigned char *p;
    char escape[8];
    db_sql_put(b, "\"");
    for (p = (const unsigned char *)text; *p; p++) {
        if (*p == '"' || *p == '\\') {
            escape[0] = '\\';
            escape[1] = (char)*p;
            db_sql_add(b, escape, 2);
        } else if (*p < 0x20) {
            sprintf(escape, "\\u%04x", (unsigned)*p);
            db_sql_put(b, escape);
        } else db_sql_add(b, (const char *)p, 1);
    }
    db_sql_put(b, "\"");
}

static db_status_t text_out(db_stmt_t *s, db_sql_text_t *b, db_value_t *out)
{
    char *copy;
    if (b->failed || !b->data) {
        db_free(s->db, b->data);
        return db_alloc_error(s->db);
    }
    copy = (char *)db_text_alloc(s, b->size + 1);
    if (!copy) {
        db_free(s->db, b->data);
        return db_alloc_error(s->db);
    }
    memcpy(copy, b->data, b->size + 1);
    db_value_clear(out);
    out->type = DB_TEXT;
    out->u.basic.text.data = copy;
    out->u.basic.text.size = b->size;
    db_free(s->db, b->data);
    return DB_OK;
}

/* dsadb_ledger_digest(): {"time": ..., "tables": [{"id", "schema",
 * "table", "rows", "hash"}, ...], "hash": ...}, the tables in name
 * order. */
db_status_t db_ledger_digest(db_stmt_t *s, db_value_t *out)
{
    db_t *db;
    ds_vec_t entries;
    db_sql_text_t b;
    db_status_t status;
    size_t i;
    char text[80];
    unsigned char whole[32];
    time_t now;
    struct tm *utc;
    db = s->db;
    ds_vec_init(&entries, sizeof(entry_t), &db->context);
    status = current_entries(db, &entries);
    if (status != DB_OK) {
        ds_vec_destroy(&entries);
        return status;
    }
    memset(&b, 0, sizeof(b));
    b.db = db;
    now = time(NULL);
    utc = gmtime(&now);
    if (utc) sprintf(text, "{\"time\": \"%04d-%02d-%02dT%02d:%02d:%02dZ\", \"tables\": [", utc->tm_year + 1900,
                     utc->tm_mon + 1, utc->tm_mday, utc->tm_hour, utc->tm_min, utc->tm_sec);
    else strcpy(text, "{\"tables\": [");
    db_sql_put(&b, text);
    for (i = 0; i < ds_vec_size(&entries); i++) {
        const entry_t *e;
        e = (const entry_t *)ds_vec_at(&entries, i);
        sprintf(text, "%s{\"id\": %lu, \"schema\": ", i ? ", " : "", e->id);
        db_sql_put(&b, text);
        json_string(&b, e->schema);
        db_sql_put(&b, ", \"table\": ");
        json_string(&b, e->table);
        sprintf(text, ", \"rows\": %lu, \"hash\": \"", e->rows);
        db_sql_put(&b, text);
        hex(e->hash, 32, text);
        db_sql_put(&b, text);
        db_sql_put(&b, "\"}");
    }
    digest_hash((const entry_t *)ds_vec_data(&entries), ds_vec_size(&entries), whole);
    hex(whole, 32, text);
    db_sql_put(&b, "], \"hash\": \"");
    db_sql_put(&b, text);
    db_sql_put(&b, "\"}");
    ds_vec_destroy(&entries);
    return text_out(s, &b, out);
}

/* ---- reading a digest -------------------------------------------------- */

typedef struct reader {
    const char *s;
    size_t n, at;
} reader_t;

static void blank(reader_t *r)
{
    while (r->at < r->n && (r->s[r->at] == ' ' || r->s[r->at] == '\t' || r->s[r->at] == '\n' || r->s[r->at] == '\r'))
        r->at++;
}

static int take(reader_t *r, char c)
{
    blank(r);
    if (r->at < r->n && r->s[r->at] == c) {
        r->at++;
        return 1;
    }
    return 0;
}

static int hex_digit(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int unit(reader_t *r, unsigned long *out)
{
    int i, d;
    *out = 0;
    if (r->n - r->at < 4) return 0;
    for (i = 0; i < 4; i++) {
        d = hex_digit((unsigned char)r->s[r->at++]);
        if (d < 0) return 0;
        *out = *out * 16 + (unsigned long)d;
    }
    return 1;
}

/* A string into out[size], NUL-terminated; out NULL skips it. */
static int string_value(reader_t *r, char *out, size_t size)
{
    size_t k;
    blank(r);
    if (r->at >= r->n || r->s[r->at] != '"') return 0;
    r->at++;
    k = 0;
    while (r->at < r->n) {
        unsigned char c, bytes[4];
        size_t m, j;
        unsigned long code;
        c = (unsigned char)r->s[r->at++];
        if (c == '"') {
            if (out) out[k] = '\0';
            return 1;
        }
        if (c < 0x20) return 0;
        bytes[0] = c;
        m = 1;
        if (c == '\\') {
            if (r->at >= r->n) return 0;
            c = (unsigned char)r->s[r->at++];
            switch (c) {
            case '"': case '\\': case '/': bytes[0] = c; break;
            case 'b': bytes[0] = '\b'; break;
            case 'f': bytes[0] = '\f'; break;
            case 'n': bytes[0] = '\n'; break;
            case 'r': bytes[0] = '\r'; break;
            case 't': bytes[0] = '\t'; break;
            case 'u':
                if (!unit(r, &code)) return 0;
                if (code >= 0xD800 && code < 0xDC00) {
                    unsigned long low;
                    if (r->n - r->at < 6 || r->s[r->at] != '\\' || r->s[r->at + 1] != 'u') return 0;
                    r->at += 2;
                    if (!unit(r, &low) || low < 0xDC00 || low > 0xDFFF) return 0;
                    code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
                } else if (code >= 0xDC00 && code < 0xE000) return 0;
                if (!code) return 0;
                if (code < 0x80) bytes[0] = (unsigned char)code;
                else if (code < 0x800) {
                    bytes[0] = (unsigned char)(0xC0 | (code >> 6));
                    bytes[1] = (unsigned char)(0x80 | (code & 63));
                    m = 2;
                } else if (code < 0x10000) {
                    bytes[0] = (unsigned char)(0xE0 | (code >> 12));
                    bytes[1] = (unsigned char)(0x80 | ((code >> 6) & 63));
                    bytes[2] = (unsigned char)(0x80 | (code & 63));
                    m = 3;
                } else {
                    bytes[0] = (unsigned char)(0xF0 | (code >> 18));
                    bytes[1] = (unsigned char)(0x80 | ((code >> 12) & 63));
                    bytes[2] = (unsigned char)(0x80 | ((code >> 6) & 63));
                    bytes[3] = (unsigned char)(0x80 | (code & 63));
                    m = 4;
                }
                break;
            default:
                return 0;
            }
        }
        for (j = 0; j < m; j++) {
            if (out && k + 1 >= size) return 0;
            if (out) out[k] = (char)bytes[j];
            k++;
        }
    }
    return 0;
}

static int count_value(reader_t *r, unsigned long *out)
{
    size_t digits;
    blank(r);
    *out = 0;
    for (digits = 0; r->at < r->n && r->s[r->at] >= '0' && r->s[r->at] <= '9'; digits++) {
        unsigned long d;
        d = (unsigned long)(r->s[r->at++] - '0');
        if (*out > (DB_ROW_ID_MAX - d) / 10) return 0;
        *out = *out * 10 + d;
    }
    return digits > 0 && (digits == 1 || r->s[r->at - digits] != '0');
}

static int hash_value(reader_t *r, unsigned char out[32])
{
    char text[72];
    size_t i;
    if (!string_value(r, text, sizeof(text)) || strlen(text) != 64) return 0;
    for (i = 0; i < 32; i++) {
        int high, low;
        high = hex_digit((unsigned char)text[2 * i]);
        low = hex_digit((unsigned char)text[2 * i + 1]);
        if (high < 0 || low < 0) return 0;
        out[i] = (unsigned char)(high * 16 + low);
    }
    return 1;
}

static int skip_value(reader_t *r, int depth)
{
    blank(r);
    if (r->at >= r->n || depth > 32) return 0;
    if (r->s[r->at] == '"') return string_value(r, NULL, 0);
    if (r->s[r->at] == '{' || r->s[r->at] == '[') {
        char close;
        int object;
        object = r->s[r->at] == '{';
        close = object ? '}' : ']';
        r->at++;
        if (take(r, close)) return 1;
        do {
            if (object && (!string_value(r, NULL, 0) || !take(r, ':'))) return 0;
            if (!skip_value(r, depth + 1)) return 0;
        } while (take(r, ','));
        return take(r, close);
    }
    if (r->s[r->at] == '-' || (r->s[r->at] >= '0' && r->s[r->at] <= '9')) {
        r->at++;
        while (r->at < r->n && ((r->s[r->at] >= '0' && r->s[r->at] <= '9') || r->s[r->at] == '.' ||
                                r->s[r->at] == 'e' || r->s[r->at] == 'E' || r->s[r->at] == '+' ||
                                r->s[r->at] == '-'))
            r->at++;
        return 1;
    }
    if (r->n - r->at >= 4 && (!memcmp(r->s + r->at, "true", 4) || !memcmp(r->s + r->at, "null", 4))) {
        r->at += 4;
        return 1;
    }
    if (r->n - r->at >= 5 && !memcmp(r->s + r->at, "false", 5)) {
        r->at += 5;
        return 1;
    }
    return 0;
}

/* {"id": n, "schema": ..., "table": ..., "rows": n, "hash": ...}, any
 * order, other members skipped; id may be missing. */
static int table_value(reader_t *r, entry_t *e)
{
    char name[16];
    int seen;
    memset(e, 0, sizeof(*e));
    strcpy(e->schema, "public");
    seen = 0;
    if (!take(r, '{')) return 0;
    if (take(r, '}')) return 0;
    do {
        if (!string_value(r, name, sizeof(name)) && !skip_value(r, 0)) return 0;
        if (!take(r, ':')) return 0;
        if (!strcmp(name, "schema")) {
            if (!string_value(r, e->schema, sizeof(e->schema))) return 0;
        } else if (!strcmp(name, "table")) {
            if (!string_value(r, e->table, sizeof(e->table))) return 0;
            seen |= 1;
        } else if (!strcmp(name, "id")) {
            if (!count_value(r, &e->id) || !e->id) return 0;
        } else if (!strcmp(name, "rows")) {
            if (!count_value(r, &e->rows)) return 0;
            seen |= 2;
        } else if (!strcmp(name, "hash")) {
            if (!hash_value(r, e->hash)) return 0;
            seen |= 4;
        } else if (!skip_value(r, 1)) return 0;
        name[0] = '\0';
    } while (take(r, ','));
    return take(r, '}') && seen == 7 && e->table[0] && e->schema[0];
}

/* The digest's tables, and its own hash when it has one. */
static int digest_value(reader_t *r, ds_vec_t *entries, unsigned char whole[32], int *has_whole)
{
    char name[16];
    int tables;
    *has_whole = 0;
    tables = 0;
    if (!take(r, '{')) return 0;
    if (take(r, '}')) return 0;
    do {
        name[0] = '\0';
        if (!string_value(r, name, sizeof(name)) && !skip_value(r, 0)) return 0;
        if (!take(r, ':')) return 0;
        if (!strcmp(name, "tables")) {
            if (tables || !take(r, '[')) return 0;
            tables = 1;
            if (take(r, ']')) continue;
            do {
                entry_t e;
                if (ds_vec_size(entries) == DIGEST_TABLES || !table_value(r, &e)) return 0;
                if (ds_vec_push(entries, &e) != DS_OK) return -1;
            } while (take(r, ','));
            if (!take(r, ']')) return 0;
        } else if (!strcmp(name, "hash")) {
            if (*has_whole || !hash_value(r, whole)) return 0;
            *has_whole = 1;
        } else if (!skip_value(r, 1)) return 0;
    } while (take(r, ','));
    if (!take(r, '}')) return 0;
    blank(r);
    return tables && r->at == r->n;
}

/* A count as a BIGINT, whatever the width of long. */
static db_status_t bigint_value(db_t *db, double n, db_value_t *out)
{
    char digits[40];
    sprintf(digits, "%.0f", n);
    return db_parse_number(db, digits, strlen(digits), 0, DB_BIGINT, 0, out);
}

static db_status_t failed(db_t *db, const char *message)
{
    return db_fail_state(db, "XX001", DB_STATE, 0, message);
}

/* dsadb_ledger_verify(digest): the rows the digest covers, when each of
 * its tables still begins with the rows it hashed; XX001 otherwise. */
db_status_t db_ledger_verify(db_stmt_t *s, const db_value_t *digest, db_value_t *out)
{
    db_t *db;
    ds_vec_t entries;
    reader_t r;
    unsigned char whole[32], hash[32];
    char message[256];
    double total;
    size_t i;
    int has_whole, read;
    db_status_t status;
    db = s->db;
    if (db_base_type(digest->type) != DB_TEXT)
        return db_fail_state(db, "42804", DB_TYPE, 0, "dsadb_ledger_verify takes the digest's text");
    ds_vec_init(&entries, sizeof(entry_t), &db->context);
    r.s = digest->u.basic.text.data;
    r.n = digest->u.basic.text.size;
    r.at = 0;
    read = digest_value(&r, &entries, whole, &has_whole);
    status = DB_OK;
    if (read < 0) status = db_alloc_error(db);
    else if (!read) status = db_fail_state(db, "22P02", DB_TYPE, 0, "not a ledger digest");
    if (status == DB_OK && ledger_written(db))
        status = db_fail_state(db, "25001", DB_STATE, 0,
                               "ledger verification waits for the transaction that added ledger rows to end");
    if (status == DB_OK && ds_vec_size(&entries) > 1)
        qsort(ds_vec_data(&entries), ds_vec_size(&entries), sizeof(entry_t), compare_entries);
    for (i = 1; status == DB_OK && i < ds_vec_size(&entries); i++)
        if (!compare_entries(ds_vec_at(&entries, i - 1), ds_vec_at(&entries, i)))
            status = db_fail_state(db, "22P02", DB_TYPE, 0, "a ledger digest names a table twice");
    if (status == DB_OK && has_whole) {
        digest_hash((const entry_t *)ds_vec_data(&entries), ds_vec_size(&entries), hash);
        if (memcmp(hash, whole, 32)) status = failed(db, "ledger verification failed: the digest's hash does not "
                                                         "match its tables");
    }
    total = 0;
    for (i = 0; status == DB_OK && i < ds_vec_size(&entries); i++) {
        const entry_t *e;
        db_table_t **found;
        char key[130];
        const char *k;
        size_t rows;
        e = (const entry_t *)ds_vec_at(&entries, i);
        if (e->id) {
            /* By its number, whatever it is called now. */
            if (!numbered(db, e->id, key)) key[0] = '\0';
            else if (!strncmp(key, ".dropped ", 9)) {
                sprintf(message, "ledger verification failed: %.40s.%.40s was dropped", e->schema, e->table);
                status = failed(db, message);
                break;
            }
        } else if (strcmp(e->schema, "public")) sprintf(key, "%s.%s", e->schema, e->table);
        else strcpy(key, e->table);
        k = key;
        found = key[0] ? (db_table_t **)ds_rh_map_get(&db->catalog, &k) : NULL;
        if (!found || (*found)->view_text) {
            sprintf(message, "ledger verification failed: %.40s.%.40s is gone", e->schema, e->table);
            status = failed(db, message);
            break;
        }
        if (!db_auth_visible(db, *found)) {
            status = db_fail_state(db, "42501", DB_DENIED, 0, "permission denied for a ledger table of the digest");
            break;
        }
        if (!db_is_ledger(db, *found)) {
            sprintf(message, "ledger verification failed: %.40s.%.40s is no longer a ledger table", e->schema,
                    e->table);
            status = failed(db, message);
            break;
        }
        if (db_is_ledger(db, *found) == DB_LEDGER_UPDATABLE) {
            /* Its history begins as the digest counted, and its rows are
             * what the whole history leaves. */
            db_table_t *history;
            char why[96];
            history = history_of(db, *found);
            if (!history) {
                sprintf(message, "ledger verification failed: %.40s.%.40s lost its history", e->schema, e->table);
                status = failed(db, message);
                break;
            }
            status = replay(db, *found, history, why);
            if (status == DB_STATE) {
                sprintf(message, "ledger verification failed: %.40s.%.40s: %s", e->schema, e->table, why);
                status = failed(db, message);
            }
            if (status != DB_OK) break;
            status = table_hash(db, history, (size_t)e->rows, &rows, hash);
        } else status = table_hash(db, *found, (size_t)e->rows, &rows, hash);
        if (status != DB_OK) break;
        if (rows < (size_t)e->rows) {
            sprintf(message, "ledger verification failed: %.40s.%.40s has %lu rows, the digest %lu", e->schema,
                    e->table, (unsigned long)rows, e->rows);
            status = failed(db, message);
        } else if (memcmp(hash, e->hash, 32)) {
            sprintf(message, "ledger verification failed: the first %lu rows of %.40s.%.40s differ from the digest",
                    e->rows, e->schema, e->table);
            status = failed(db, message);
        }
        total += (double)e->rows;
    }
    ds_vec_destroy(&entries);
    if (status != DB_OK) return status;
    return bigint_value(db, total, out);
}

/* dsadb_ledger: each ledger table the session may read, its rows and the
 * hash a digest would record. */
db_status_t db_ledger_rows(db_t *db, db_table_t *view)
{
    ds_vec_t entries;
    db_status_t status;
    size_t i;
    ds_vec_init(&entries, sizeof(entry_t), &db->context);
    status = current_entries(db, &entries);
    for (i = 0; status == DB_OK && i < ds_vec_size(&entries); i++) {
        const entry_t *e;
        db_value_t v[5];
        char text[72];
        e = (const entry_t *)ds_vec_at(&entries, i);
        status = bigint_value(db, (double)e->id, &v[0]);
        if (status == DB_OK) status = bigint_value(db, (double)e->rows, &v[3]);
        if (status != DB_OK) break;
        db_value_clear(&v[1]);
        v[1].type = DB_TEXT;
        v[1].u.basic.text.data = (char *)e->schema;
        v[1].u.basic.text.size = strlen(e->schema);
        v[2] = v[1];
        v[2].u.basic.text.data = (char *)e->table;
        v[2].u.basic.text.size = strlen(e->table);
        hex(e->hash, 32, text);
        v[4] = v[1];
        v[4].u.basic.text.data = text;
        v[4].u.basic.text.size = 64;
        status = db_info_append(db, view, v);
    }
    ds_vec_destroy(&entries);
    return status;
}
