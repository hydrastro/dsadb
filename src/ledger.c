/* Ledger tables: tamper-evident tables that take inserts only.
 *
 *   CREATE TABLE payments (...) WITH (ledger = on);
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
 * the hashes, since its rows come back in the same order. */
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
        t->ledger = 1;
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

/* The row for `key`: gone, then an append-only ledger's when on, with
 * the number given or the next one. */
static db_status_t store(db_t *db, const char *key, int on, unsigned long id)
{
    db_sql_text_t b;
    db_status_t status;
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
        sprintf(number, ", 'append-only', %lu)", id);
        db_sql_put(&b, number);
        status = db_sql_run_text(db, &b, 1, NULL, NULL);
    } else if (status == DB_OK && on) {
        /* The next number: those of dropped tables stay taken. */
        db_sql_put(&b, "INSERT INTO " HIDDEN " SELECT ");
        db_sql_quoted(&b, key, '\'');
        db_sql_put(&b, ", 'append-only', COALESCE(MAX(id), 0) + 1 FROM " HIDDEN);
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

/* ALTER TABLE t SET (ledger = on | off): on makes the rows there the
 * ledger's first; a ledger table stays one. */
db_status_t db_ledger_set(db_t *db, db_table_t *t, int on)
{
    db_status_t status;
    if (!on) {
        if (db_is_ledger(db, t))
            return db_fail_state(db, "42809", DB_TYPE, 0, "a ledger table stays a ledger table");
        return DB_OK;
    }
    if (db_is_ledger(db, t)) return DB_OK;
    status = ledger_able(db, t);
    if (status != DB_OK) return status;
    return store(db, t->name, 1, 0);
}

int db_ledger_need(db_stmt_t *s)
{
    if (s->db->internal_auth) return 0;
    switch (s->kind) {
    case ST_CREATE:
        if (!s->table_name || (s->if_not_exists && ds_rh_map_contains(&s->db->catalog, &s->table_name))) return 0;
        return s->ledger == 1 || hidden(s->db) != NULL;
    case ST_DROP: case ST_RENAME_TABLE:
        return s->table_name && hidden(s->db);
    default:
        return 0;
    }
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
        if (s->ledger_id && s->ledger != 1)
            return db_fail_state(db, "42601", DB_SYNTAX, 0, "ledger_id goes with ledger = on");
        if (s->ledger == 1) {
            status = ledger_able(db, *found);
            if (status != DB_OK) return status;
        }
        return store(db, key, s->ledger == 1, s->ledger_id);
    }
    if (!hidden(db)) return DB_OK;
    memset(&b, 0, sizeof(b));
    b.db = db;
    if (s->kind == ST_DROP) {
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

/* As a statement is prepared: those that would change or remove rows
 * of a ledger table, or change what its rows hold. */
db_status_t db_ledger_guard(db_stmt_t *s)
{
    db_t *db;
    db_table_t **found;
    const char *what, *key;
    db = s->db;
    if (db->internal_auth || !s->table_name || !hidden(db)) return DB_OK;
    switch (s->kind) {
    case ST_UPDATE: what = "UPDATE"; break;
    case ST_DELETE: what = "DELETE"; break;
    case ST_TRUNCATE: what = "TRUNCATE"; break;
    case ST_INSERT:
        if (!s->upsert) return DB_OK;
        what = "ON CONFLICT DO UPDATE";
        break;
    case ST_DROP_COLUMN: what = "DROP COLUMN"; break;
    case ST_ALTER_COLUMN:
        if (s->alter_action != 5) return DB_OK;
        what = "SET DATA TYPE";
        break;
    case ST_ADD_COLUMN: {
        /* A column the rows there would hold a value of: NOT NULL, a
         * default or a generated one. NULL in them changes no hash. */
        const db_column_t *c;
        if (ds_vec_size(&s->columns) != 1) return DB_OK;
        c = (const db_column_t *)ds_vec_at(&s->columns, 0);
        if (!c->has_default && !c->not_null && !ds_vec_size(&s->generated_defs)) return DB_OK;
        what = "ADD COLUMN that fills the rows";
        break;
    }
    default:
        return DB_OK;
    }
    key = s->table_name;
    found = (db_table_t **)ds_rh_map_get(&db->catalog, &key);
    if (!found || !db_is_ledger(db, *found)) return DB_OK;
    return refuse(db, what, (*found)->name);
}

/* As a statement ends: no row of a ledger table changed or went, however
 * the statement reached it. */
db_status_t db_ledger_check(db_t *db, size_t mark)
{
    size_t i, n;
    if (!hidden(db)) return DB_OK;
    n = ds_vec_size(&db->journal);
    for (i = mark; i < n; i++) {
        const db_change_t *c;
        c = (const db_change_t *)ds_vec_at(&db->journal, i);
        if (!c->table || (c->kind != ST_UPDATE && c->kind != ST_DELETE && c->kind != ST_TRUNCATE)) continue;
        if (c->kind != ST_TRUNCATE && !c->count && !ds_vec_size((ds_vec_t *)&c->items)) continue;
        if (db_is_ledger(db, c->table))
            return refuse(db, c->kind == ST_UPDATE ? "UPDATE" : c->kind == ST_DELETE ? "DELETE" : "TRUNCATE",
                          c->table->name);
    }
    return DB_OK;
}

static unsigned long row_number(const db_value_t *v);

/* ", ledger = on, ledger_id = n" in a ledger table's WITH (...), so that
 * a dump restored gives it its number back. */
db_status_t db_ledger_ddl(db_t *db, db_table_t *t, db_sql_text_t *b)
{
    db_table_t *h;
    size_t i, n;
    char text[48];
    if (!db_is_ledger(db, t)) return DB_OK;
    h = hidden(db);
    n = ds_vec_size(&h->rows);
    for (i = 0; i < n; i++) {
        const db_value_t *row;
        row = db_slot(h, i)->stored;
        if (!row || db_row_is_handle(row) || !text_is(&row[0], t->name)) continue;
        sprintf(text, ", ledger = on, ledger_id = %lu", row_number(&row[2]));
        db_sql_put(b, text);
        break;
    }
    return b->failed ? db_alloc_error(db) : DB_OK;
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
        memset(&e, 0, sizeof(e));
        entry_names(key, &e);
        e.id = row_number(&row[2]);
        status = table_hash(db, *found, (size_t)-1, &rows, e.hash);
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
        status = table_hash(db, *found, (size_t)e->rows, &rows, hash);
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
