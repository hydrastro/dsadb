/* Write sets: a write that ran on an engine thread's copy, carried to the
 * primary as the rows it changed (the server's --engine-threads,
 * engines.inc in server.c).
 *
 * A copy runs an INSERT, UPDATE, DELETE or MERGE in a transaction it never
 * commits (db_reader_write_begin). What the statement changed is then its
 * journal: the rows it inserted, and for each row it updated or deleted
 * the slot, the version it replaced and the new one. The capture writes
 * those as bytes, every row as a snapshot writes it (db_row_encode), and
 * the copy undoes the transaction (db_reader_write_end).
 *
 * The primary applies the bytes in the client's session, as an autocommit
 * statement's transaction (db_writeset_apply). Each row the copy updated
 * or deleted must still be in its slot as the version the copy replaced
 * (the same bytes); each row it inserted must find its keys free; and no
 * other transaction may hold one of those rows or keys. Then the changes
 * are made as the statement made them on the copy, journaled as it would
 * have journaled them, and committed as an autocommit statement commits:
 * the change records, the replicas, pgoutput and the copies themselves
 * see a commit like any other. A set that no longer fits (another commit
 * changed one of its rows, a parked transaction locks one, a key was
 * taken) changes nothing: the server then runs the statement on the
 * primary, as if it had never left, and its waits are the primary's.
 *
 * A set that fits gives what the primary would have given: the rows the
 * statement changed are those it would have changed, changed alike, and
 * its other reads (a subquery, a join) saw every commit acknowledged
 * before the statement came, as the snapshot a READ COMMITTED statement
 * takes at its start does.
 *
 * Only plain tables travel: not temporary, paged, hidden, information or
 * view tables, and none that a foreign key, an incremental view, a ledger,
 * system versioning or a WITHOUT OVERLAPS key involves; nor any table of
 * a database with triggers or assertions. A copy draws a sequence's (or an
 * identity column's) values from a range it shares with the primary
 * (sequence.c), refusing when it has none; other generated keys stay the
 * primary's: a statement that draws one runs on the primary.
 *
 * The bytes: "DSWS", the count of entries (u32), then each entry: its
 * kind (u8: 2 INSERT, 3 UPDATE, 4 DELETE), its table's name (u16 length
 * and bytes), the table's width and the count of rows (u32 each); an
 * UPDATE then its SET columns (a bit per column, (width + 7) / 8 bytes).
 * An INSERT's rows follow, each as its length (u32) and bytes; an
 * UPDATE's or DELETE's edits, each as where the row is (u8 0 and the slot
 * as u32, or u8 1 and an earlier INSERT entry of the set and the row's
 * place in it, two u32s), the version replaced, and for an UPDATE the new
 * one, each as its length and bytes. Then the sequences the write drew
 * from (u32 count), each as its name and the last value it drew (u16
 * lengths and bytes, the value as text), for the primary's CURRVAL.
 * Integers are little-endian. */
#include "internal.h"
#include "snapshot.h"

#include <stdlib.h>
#include <string.h>

#define WS_MAGIC "DSWS"
#define WS_INSERT 2
#define WS_UPDATE 3
#define WS_DELETE 4
#define WS_SLOT_MAX 0xFFFFFFFFUL
/* A set larger than this, or than a quarter of the memory limit, stays:
 * the primary runs the statement rather than hold its rows twice. */
#define WS_BYTES_MAX (256UL * 1024UL * 1024UL)

/* ---- the copy's side ---------------------------------------------------- */

/* A table whose row changes can travel in a write set. */
static int travels(db_t *db, db_table_t *t)
{
    return t && !t->temporary && !t->detached && !t->info && !t->view_text && !t->disk && !t->sequence &&
           t->name && t->name[0] != '.' && !db_is_ledger(db, t) && !db_versioned(t, NULL, NULL) &&
           !db_has_overlaps(t) && !db_temporal_child(t) && !db_references_involved(db, t) && !db_ivm_reads(db, t);
}

static int put(ds_vec_t *v, const void *bytes, size_t n)
{
    return ds_vec_append(v, bytes, n) == DS_OK;
}

static int put32(ds_vec_t *v, unsigned long n)
{
    unsigned char b[4];
    b[0] = (unsigned char)(n & 0xFF);
    b[1] = (unsigned char)((n >> 8) & 0xFF);
    b[2] = (unsigned char)((n >> 16) & 0xFF);
    b[3] = (unsigned char)((n >> 24) & 0xFF);
    return put(v, b, 4);
}

static int put_row(db_t *db, db_table_t *t, const db_value_t *row, ds_vec_t *v, ds_vec_t *scratch)
{
    ds_vec_clear(scratch);
    if (db_row_encode(db, t, row, scratch) != DB_OK) return 0;
    return put32(v, (unsigned long)ds_vec_size(scratch)) && put(v, ds_vec_data(scratch), ds_vec_size(scratch));
}

static int put16(ds_vec_t *v, size_t n)
{
    unsigned char b[2];
    b[0] = (unsigned char)(n & 0xFF);
    b[1] = (unsigned char)((n >> 8) & 0xFF);
    return n <= 0xFFFF && put(v, b, 2);
}

/* The sequences the captured write drew values from (their tables'
 * ranges, sequence.c), and the last value of each. */
static int put_draws(db_t *db, ds_vec_t *v)
{
    ds_vec_t names;
    size_t cursor, count;
    const void *key;
    void *value;
    int ok;
    ds_vec_init(&names, 1, &db->context);
    count = 0;
    ok = 1;
    cursor = 0;
    while (ok && db->sequences_drawn && ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        db_table_t *t;
        db_sequence_t *seq;
        char text[64];
        size_t n;
        t = *(db_table_t **)value;
        seq = t->sequence ? t->sequence : t->identity;
        if (!seq || !seq->range_drawn || !seq->has_last) continue;
        n = db_format_number(&seq->last, text);
        ok = put16(&names, strlen(t->name)) && put(&names, t->name, strlen(t->name)) && put16(&names, n) &&
             put(&names, text, n);
        count++;
    }
    ok = ok && put32(v, (unsigned long)count) && put(v, ds_vec_data(&names), ds_vec_size(&names));
    ds_vec_destroy(&names);
    return ok;
}

/* The draws' marks go with the write that made them. */
void db_writeset_draws_end(db_t *db)
{
    size_t cursor;
    const void *key;
    void *value;
    if (!db->sequences_drawn) return;
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        db_table_t *t;
        t = *(db_table_t **)value;
        if (t->sequence) t->sequence->range_drawn = 0;
        if (t->identity) t->identity->range_drawn = 0;
    }
    db->sequences_drawn = 0;
}

static size_t inserted_rows(const db_change_t *e)
{
    return e->count ? e->count : ds_vec_size((ds_vec_t *)&e->items);
}

/* Where an edit's row is: a slot the copy had before the statement, or a
 * row an earlier INSERT entry of the same journal put in. */
static int put_where(ds_vec_t *journal, size_t upto, const db_table_t *t, size_t position, ds_vec_t *v)
{
    size_t k;
    unsigned char ref;
    for (k = 0; k < upto; k++) {
        const db_change_t *e;
        e = (const db_change_t *)ds_vec_at(journal, k);
        if (e->kind != ST_INSERT || e->table != t) continue;
        if (position >= e->first && position < e->first + inserted_rows(e)) {
            ref = 1;
            return put(v, &ref, 1) && put32(v, (unsigned long)k) && put32(v, (unsigned long)(position - e->first));
        }
    }
    if (position > WS_SLOT_MAX) return 0;
    ref = 0;
    return put(v, &ref, 1) && put32(v, (unsigned long)position);
}

db_status_t db_writeset_capture(db_t *db, unsigned char **out, size_t *size)
{
    ds_vec_t v, scratch;
    size_t i, j, n, width, rows, most;
    int ok;
    *out = NULL;
    *size = 0;
    n = ds_vec_size(&db->journal);
    if (!n) return DB_OK;
    most = WS_BYTES_MAX;
    if (db->config.memory_limit && db->config.memory_limit / 4 < most) most = db->config.memory_limit / 4;
    if (db->has_triggers || db->has_assertions) return db_reader_refuses(db, "a write beside triggers or assertions");
    ds_vec_init(&v, 1, &db->context);
    ds_vec_init(&scratch, 1, &db->context);
    ok = put(&v, WS_MAGIC, 4) && put32(&v, (unsigned long)n);
    for (i = 0; i < n && ok; i++) {
        db_change_t *e;
        db_table_t *t;
        unsigned char kind;
        size_t name;
        e = (db_change_t *)ds_vec_at(&db->journal, i);
        t = e->table;
        if ((e->kind != ST_INSERT && e->kind != ST_UPDATE && e->kind != ST_DELETE) || e->unjournaled ||
            !travels(db, t)) {
            ok = -1;
            break;
        }
        kind = (unsigned char)(e->kind == ST_INSERT ? WS_INSERT : e->kind == ST_UPDATE ? WS_UPDATE : WS_DELETE);
        width = ds_vec_size(&t->columns);
        name = strlen(t->name);
        rows = e->kind == ST_INSERT ? inserted_rows(e) : ds_vec_size(&e->items);
        if (name > 0xFFFF || rows > WS_SLOT_MAX ||
            (e->kind == ST_INSERT && ds_vec_size(&e->items) != rows)) {
            ok = -1;
            break;
        }
        {
            unsigned char len[2];
            len[0] = (unsigned char)(name & 0xFF);
            len[1] = (unsigned char)(name >> 8);
            ok = put(&v, &kind, 1) && put(&v, len, 2) && put(&v, t->name, name) && put32(&v, (unsigned long)width) &&
                 put32(&v, (unsigned long)rows);
        }
        if (ok && e->kind == ST_UPDATE) ok = put(&v, e->assigned, (width + 7) / 8);
        for (j = 0; j < rows && ok; j++) {
            if (e->kind == ST_INSERT) {
                ok = put_row(db, t, *(db_value_t **)ds_vec_at(&e->items, j), &v, &scratch);
                continue;
            }
            {
                db_edit_t *edit;
                edit = (db_edit_t *)ds_vec_at(&e->items, j);
                if (!edit->before || db_row_is_handle(edit->before)) {
                    ok = -1;
                    break;
                }
                ok = put_where(&db->journal, i, t, edit->position, &v) && put_row(db, t, edit->before, &v, &scratch);
                if (ok && e->kind == ST_UPDATE) ok = edit->after && put_row(db, t, edit->after, &v, &scratch);
            }
            if (ok && ds_vec_size(&v) > most) ok = -1;
        }
    }
    ds_vec_destroy(&scratch);
    if (ok == 1 && !put_draws(db, &v)) ok = 0;
    if (ok == 1) {
        *out = (unsigned char *)malloc(ds_vec_size(&v));
        if (*out) {
            memcpy(*out, ds_vec_data(&v), ds_vec_size(&v));
            *size = ds_vec_size(&v);
        } else ok = 0;
    }
    ds_vec_destroy(&v);
    if (ok == 1) return DB_OK;
    if (ok < 0) return db_reader_refuses(db, "a write to a table whose changes the copy cannot carry");
    if (db->error.code != DB_OK) return db->error.code;
    return db_alloc_error(db);
}

/* ---- the primary's side ------------------------------------------------- */

typedef struct ws_reader {
    const unsigned char *p;
    size_t n, at;
    int bad;
} ws_reader_t;

static unsigned long get8(ws_reader_t *r)
{
    if (r->bad || r->at + 1 > r->n) {
        r->bad = 1;
        return 0;
    }
    return r->p[r->at++];
}

static unsigned long get16(ws_reader_t *r)
{
    unsigned long n;
    if (r->bad || r->at + 2 > r->n) {
        r->bad = 1;
        return 0;
    }
    n = (unsigned long)r->p[r->at] | ((unsigned long)r->p[r->at + 1] << 8);
    r->at += 2;
    return n;
}

static unsigned long get32(ws_reader_t *r)
{
    unsigned long n;
    if (r->bad || r->at + 4 > r->n) {
        r->bad = 1;
        return 0;
    }
    n = (unsigned long)r->p[r->at] | ((unsigned long)r->p[r->at + 1] << 8) |
        ((unsigned long)r->p[r->at + 2] << 16) | ((unsigned long)r->p[r->at + 3] << 24);
    r->at += 4;
    return n;
}

/* The next n bytes, in place. */
static const unsigned char *take(ws_reader_t *r, size_t n)
{
    const unsigned char *p;
    if (r->bad || n > r->n - r->at) {
        r->bad = 1;
        return NULL;
    }
    p = r->p + r->at;
    r->at += n;
    return p;
}

/* A length and that many bytes. */
static const unsigned char *take_span(ws_reader_t *r, size_t *n)
{
    *n = (size_t)get32(r);
    return take(r, *n);
}

/* What the entries of the set put where: an INSERT entry's first slot on
 * the primary (its rows follow it), and each entry's table. */
typedef struct ws_entry {
    db_table_t *table;
    int kind;
    size_t first, rows;
} ws_entry_t;

/* DB_DONE: the set no longer fits. */
static db_status_t not_fit(void)
{
    return DB_DONE;
}

static db_status_t apply_insert(db_t *db, ws_reader_t *r, ws_entry_t *entry)
{
    db_table_t *t;
    ds_vec_t pending;
    db_change_t change;
    db_key_t key;
    db_value_t *row;
    size_t j, n, width, position, published, size;
    const unsigned char *bytes;
    db_status_t status;
    t = entry->table;
    n = entry->rows;
    width = ds_vec_size(&t->columns);
    ds_vec_init(&pending, sizeof(db_value_t *), &db->context);
    status = DB_OK;
    published = 0;
    if (ds_vec_reserve(&pending, n) != DS_OK) status = db_alloc_error(db);
    for (j = 0; j < n && status == DB_OK; j++) {
        bytes = take_span(r, &size);
        if (!bytes) {
            status = db_fail(db, DB_FORMAT, 0, "a damaged write set");
            break;
        }
        status = db_row_decode(db, t, bytes, size, &row);
        if (status != DB_OK) break;
        (void)ds_vec_push(&pending, &row);
        /* A key another row took meanwhile: the copy's insert does not fit. */
        if (t->primary != DB_NONE && db_primary_key(&row[t->primary], &key) && db_keymap_contains(&t->index, &key))
            status = not_fit();
    }
    if (status == DB_OK && ds_vec_size(&t->uniques)) {
        status = db_unique_check(db, t, &pending, 0);
        if (status == DB_CONSTRAINT) status = not_fit();
    }
    if (status == DB_OK && (n > DB_ROW_ID_MAX - t->last_id || n > DB_NONE - ds_vec_size(&t->rows))) status = not_fit();
    position = ds_vec_size(&t->rows);
    if (status == DB_OK &&
        (!db_reserve_rows(db, t, position + n) ||
         (t->primary != DB_NONE && !db_reserve_keys(db, t, db_keymap_size(&t->index) + n)) ||
         ds_vec_reserve(&db->journal, ds_vec_size(&db->journal) + 1) != DS_OK))
        status = db_alloc_error(db);
    if (status == DB_OK) status = db_unique_reserve(db, t, n);
    /* Nothing allocates past here but a run of keys, undone below. */
    for (j = 0; j < n && status == DB_OK && t->primary != DB_NONE; j++) {
        ds_status_t rc;
        row = *(db_value_t **)ds_vec_at(&pending, j);
        db_primary_key(&row[t->primary], &key);
        rc = db_keymap_insert(&t->index, &key, position + j);
        if (rc != DS_OK) {
            status = rc == DS_EXISTS ? not_fit() : db_alloc_error(db);
            break;
        }
        db_note_key(db, t, &key);
        published++;
    }
    if (status == DB_OK && ds_vec_resize(&t->rows, position + n, NULL) != DS_OK) status = db_alloc_error(db);
    if (status != DB_OK) {
        for (j = 0; j < published; j++) {
            row = *(db_value_t **)ds_vec_at(&pending, j);
            db_primary_key(&row[t->primary], &key);
            db_keymap_remove(&t->index, &key, NULL);
        }
        for (j = 0; j < ds_vec_size(&pending); j++) db_row_destroy(db, *(db_value_t **)ds_vec_at(&pending, j), width);
        ds_vec_destroy(&pending);
        return status;
    }
    t->write_serial++;
    t->append_serial++;
    for (j = 0; j < n; j++) {
        db_row_slot_t *slot;
        slot = db_slot(t, position + j);
        slot->stored = *(db_value_t **)ds_vec_at(&pending, j);
        slot->id = ++t->last_id;
        db_unique_publish(db, t, slot->stored, position + j);
    }
    t->write_serial++;
    t->append_serial++;
    memset(&change, 0, sizeof(change));
    change.kind = ST_INSERT;
    change.table = t;
    change.name = t->name;
    change.first = position;
    change.count = n;
    change.items = pending;
    (void)ds_vec_push(&db->journal, &change);
    entry->first = position;
    return DB_OK;
}

/* A decoded new version's strings that equal the current version's are
 * the current version's, as an UPDATE's unchanged cells are (updated_row):
 * the version that stays keeps them. */
static void share_cells(db_t *db, size_t width, const db_value_t *current, db_value_t *after)
{
    size_t i;
    for (i = 0; i < width; i++) {
        const db_value_t *a, *b;
        a = &current[i];
        b = &after[i];
        if (!db_is_string(a->type) || a->type != b->type || a->zone != b->zone ||
            a->u.basic.text.size != b->u.basic.text.size || a->u.basic.text.data == b->u.basic.text.data)
            continue;
        if (a->u.basic.text.size && memcmp(a->u.basic.text.data, b->u.basic.text.data, a->u.basic.text.size))
            continue;
        db_value_release(db, &after[i]);
        after[i] = *a;
    }
}

static db_status_t apply_edits(db_t *db, ws_reader_t *r, ws_entry_t *entries, size_t at, const unsigned char *set)
{
    ws_entry_t *entry;
    db_table_t *t;
    db_change_t change, *kept;
    ds_vec_t scratch;
    db_edit_t edit;
    size_t j, width, size;
    const unsigned char *bytes;
    db_status_t status;
    entry = &entries[at];
    t = entry->table;
    width = ds_vec_size(&t->columns);
    memset(&change, 0, sizeof(change));
    change.kind = entry->kind == WS_UPDATE ? ST_UPDATE : ST_DELETE;
    change.table = t;
    change.name = t->name;
    if (set) memcpy(change.assigned, set, (width + 7) / 8);
    ds_vec_init(&change.items, sizeof(db_edit_t), &db->context);
    ds_vec_init(&scratch, 1, &db->context);
    status = ds_vec_reserve(&change.items, entry->rows) == DS_OK ? DB_OK : db_alloc_error(db);
    for (j = 0; j < entry->rows && status == DB_OK; j++) {
        unsigned long where;
        db_row_slot_t *slot;
        db_value_t *current, *after;
        where = get8(r);
        if (where == 1) {
            unsigned long k, place;
            k = get32(r);
            place = get32(r);
            if (r->bad || k >= at || entries[k].kind != WS_INSERT || entries[k].table != t ||
                place >= entries[k].rows) {
                status = db_fail(db, DB_FORMAT, 0, "a damaged write set");
                break;
            }
            edit.position = entries[k].first + (size_t)place;
        } else {
            unsigned long slot_number, own;
            slot_number = get32(r);
            own = slot_number;
            /* After a background compaction the copy numbers the rows as
             * the store does (background.c). */
            if (t->store_slots && !db_slot_map_select(t->store_slots, slot_number, &own)) {
                status = not_fit();
                break;
            }
            edit.position = (size_t)own;
        }
        bytes = take_span(r, &size);
        if (r->bad || !bytes) {
            status = db_fail(db, DB_FORMAT, 0, "a damaged write set");
            break;
        }
        if (edit.position >= ds_vec_size(&t->rows) || !db_slot(t, edit.position)->stored) {
            status = not_fit();
            break;
        }
        slot = db_slot(t, edit.position);
        status = db_row_load(db, t, slot, &current);
        if (status != DB_OK) break;
        /* The version the copy replaced, or another's since: no fit. */
        ds_vec_clear(&scratch);
        status = db_row_encode(db, t, current, &scratch);
        if (status != DB_OK) break;
        if (ds_vec_size(&scratch) != size || memcmp(ds_vec_data(&scratch), bytes, size)) {
            status = not_fit();
            break;
        }
        edit.before = current;
        edit.after = NULL;
        if (entry->kind == WS_UPDATE) {
            bytes = take_span(r, &size);
            if (!bytes) {
                status = db_fail(db, DB_FORMAT, 0, "a damaged write set");
                break;
            }
            status = db_row_decode(db, t, bytes, size, &after);
            if (status != DB_OK) break;
            share_cells(db, width, current, after);
            edit.after = after;
        }
        (void)ds_vec_push(&change.items, &edit);
    }
    ds_vec_destroy(&scratch);
    if (status == DB_OK && ds_vec_push(&db->journal, &change) != DS_OK) status = db_alloc_error(db);
    if (status != DB_OK) {
        db_release_change(db, &change, 0);
        return status;
    }
    kept = (db_change_t *)ds_vec_back(&db->journal);
    kept->count = ds_vec_size(&kept->items);
    t->write_serial++;
    status = db_apply_edits(db, kept, 0);
    if (status != DB_OK) {
        db_release_change(db, kept, 0);
        ds_vec_pop(&db->journal, NULL);
        /* A key the new versions would repeat: another row has it now. */
        return status == DB_CONSTRAINT ? not_fit() : status;
    }
    t->write_serial++;
    return DB_OK;
}

/* An entry applied before (a block's earlier statement): its rows read
 * past, its INSERT's first slot the primary's from then. */
static db_status_t skip_entry(db_t *db, ws_reader_t *r, const ws_entry_t *entry)
{
    size_t j, size;
    for (j = 0; j < entry->rows && !r->bad; j++) {
        if (entry->kind != WS_INSERT) {
            if (get8(r) == 1) {
                (void)get32(r);
                (void)get32(r);
            } else (void)get32(r);
        }
        (void)take_span(r, &size);
        if (entry->kind == WS_UPDATE) (void)take_span(r, &size);
    }
    return r->bad ? db_fail(db, DB_FORMAT, 0, "a damaged write set") : DB_OK;
}

/* The set's entries from first on applied in the open transaction; those
 * before it applied already, their INSERTs' first slots in firsts. */
static db_status_t apply_all(db_t *db, ws_reader_t *r, size_t first, const size_t *firsts, ws_entry_t **out,
                             size_t *count)
{
    ws_entry_t *entries;
    size_t i, n, name, width;
    char key[256];
    const unsigned char *bytes, *set;
    db_status_t status;
    *out = NULL;
    *count = 0;
    bytes = take(r, 4);
    if (!bytes || memcmp(bytes, WS_MAGIC, 4)) return db_fail(db, DB_FORMAT, 0, "not a write set");
    n = (size_t)get32(r);
    if (r->bad || !n || n > r->n) return db_fail(db, DB_FORMAT, 0, "a damaged write set");
    entries = (ws_entry_t *)db_calloc(db, n, sizeof(*entries));
    if (!entries) return db_alloc_error(db);
    *out = entries;
    *count = n;
    status = DB_OK;
    for (i = 0; i < n && status == DB_OK; i++) {
        db_table_t **found;
        const char *lookup;
        entries[i].kind = (int)get8(r);
        name = (size_t)get16(r);
        bytes = take(r, name);
        width = (size_t)get32(r);
        entries[i].rows = (size_t)get32(r);
        if (r->bad || name >= sizeof(key) ||
            (entries[i].kind != WS_INSERT && entries[i].kind != WS_UPDATE && entries[i].kind != WS_DELETE))
            return db_fail(db, DB_FORMAT, 0, "a damaged write set");
        memcpy(key, bytes, name);
        key[name] = '\0';
        lookup = key;
        found = (db_table_t **)ds_rh_map_get(&db->catalog, &lookup);
        /* Gone, or not a table whose changes travel, or another layout. */
        if (!found || !travels(db, *found) || ds_vec_size(&(*found)->columns) != width) return not_fit();
        entries[i].table = *found;
        set = NULL;
        if (entries[i].kind == WS_UPDATE) {
            set = take(r, (width + 7) / 8);
            if (!set) return db_fail(db, DB_FORMAT, 0, "a damaged write set");
        }
        if (i < first) {
            entries[i].first = firsts ? firsts[i] : 0;
            status = skip_entry(db, r, &entries[i]);
        } else status = entries[i].kind == WS_INSERT ? apply_insert(db, r, &entries[i]) :
                        apply_edits(db, r, entries, i, set);
    }
    /* The last values the write drew: CURRVAL gives them from now. */
    if (status == DB_OK) {
        unsigned long draws, d;
        draws = get32(r);
        for (d = 0; d < draws && !r->bad; d++) {
            size_t length, size;
            const unsigned char *drawn;
            db_table_t *owner;
            db_sequence_t *seq;
            db_value_t last;
            char text[64];
            length = (size_t)get16(r);
            bytes = take(r, length);
            size = (size_t)get16(r);
            drawn = take(r, size);
            if (r->bad || length >= sizeof(key) || size >= sizeof(text)) break;
            memcpy(key, bytes, length);
            key[length] = '\0';
            memcpy(text, drawn, size);
            text[size] = '\0';
            {
                const char *lookup;
                db_table_t **found;
                lookup = key;
                found = (db_table_t **)ds_rh_map_get(&db->catalog, &lookup);
                owner = found ? *found : NULL;
            }
            seq = owner ? (owner->sequence ? owner->sequence : owner->identity) : NULL;
            if (!seq || db_parse_number(db, text[0] == '-' ? text + 1 : text, strlen(text[0] == '-' ? text + 1 : text),
                                        text[0] == '-', DB_BIGINT, 0, &last) != DB_OK) {
                db_clear_error(db);
                continue;
            }
            seq->last = last;
            seq->has_last = 1;
        }
        if (r->bad) status = db_fail(db, DB_FORMAT, 0, "a damaged write set");
    }
    if (status == DB_OK && r->at != r->n) status = db_fail(db, DB_FORMAT, 0, "a damaged write set");
    if (status == DB_OK && first > n) status = db_fail(db, DB_FORMAT, 0, "a write set shorter than its block");
    return status;
}

int db_writes_offloadable(const db_t *db)
{
    return db && !db->writer && !db->read_store && !db->standby && !db->reader_copy;
}

db_status_t db_writeset_apply(db_t *db, const unsigned char *bytes, size_t size, int *applied)
{
    ws_reader_t r;
    ws_entry_t *entries;
    size_t count;
    db_status_t status;
    *applied = 0;
    if (!db) return DB_ERROR;
    db_clear_error(db);
    if (!db_writes_offloadable(db) || db->transaction || db->has_triggers || db->has_assertions ||
        db->row_fault != DB_OK)
        return DB_OK;
    if (db->buffer_pool_size) db_cache_maintain(db);
    /* The statement's transaction, as an autocommit write beside parked
     * transactions takes one (begin_implicit). */
    db->transaction = 1;
    db->txn_stamp = ++db->transaction_serial;
    db_constraint_modes_end(db);
    db->pinned = db->doomed = 0;
    db->statement_serial++;
    r.p = bytes;
    r.n = size;
    r.at = 0;
    r.bad = 0;
    status = apply_all(db, &r, 0, NULL, &entries, &count);
    db_free(db, entries);
    /* Rows and keys parked transactions hold, and tables a prepared one
     * holds: the primary's statement waits for them, the set does not. */
    if (status == DB_OK && db->parked) status = db_txn_conflicts(db, 0);
    if (status == DB_OK && db_prepared_count(db)) status = db_prepared_conflicts(db, 0);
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
        db->lock_holder = NULL;
        db->xid_current = 0;
        /* Not fitting is no error: the statement runs on the primary. */
        if (status == DB_DONE || status == DB_BUSY || status == DB_CONSTRAINT) {
            db_clear_error(db);
            return DB_OK;
        }
        return status;
    }
    db->stat_commits++;
    db->xid_current = 0;
    db->next_access_mode = db->next_isolation = 0;
    *applied = 1;
    if (db->live && db->logged_changes >= db->compact_check) db_maybe_compact(db);
    return DB_OK;
}

/* ---- transaction blocks --------------------------------------------------

 * A block's statements run on the copies one after another, and its
 * transaction stays the primary's. Before each statement the copy replays
 * what the block changed so far (db_writeset_replay: the block's set, in
 * its capture transaction), so the statement reads the block's own
 * writes; it then hands back the whole set again, the statement's changes
 * at its end. The primary applies the entries past those it has
 * (db_writeset_apply_open) in the client's open transaction, which then
 * parks as any does: its rows locked under the pessimistic scheduler, or
 * checked when it comes back under the optimistic one. The rest is the
 * primary's as before: COMMIT, ROLLBACK, savepoints, and any statement a
 * copy cannot run, after which the block stays on the primary. */

db_status_t db_writeset_replay(db_t *db, const unsigned char *bytes, size_t size)
{
    ws_reader_t r;
    ws_entry_t *entries;
    size_t count;
    db_status_t status;
    if (!db) return DB_ERROR;
    if (!(db->reader_copy & DB_COPY_WRITES) || !db->transaction)
        return db_fail(db, DB_STATE, 0, "a block's changes replay in a captured write");
    r.p = bytes;
    r.n = size;
    r.at = 0;
    r.bad = 0;
    status = apply_all(db, &r, 0, NULL, &entries, &count);
    db_free(db, entries);
    /* Rows the block changed that moved on since: the primary decides. */
    if (status == DB_DONE) return db_reader_refuses(db, "a block whose rows moved on");
    return status;
}

db_status_t db_writeset_apply_open(db_t *db, const unsigned char *bytes, size_t size, size_t first,
                                   const size_t *firsts, size_t **firsts_out, size_t *count_out, int *applied)
{
    ws_reader_t r;
    ws_entry_t *entries;
    size_t count, mark, i, *out;
    db_status_t status;
    *applied = 0;
    *firsts_out = NULL;
    *count_out = 0;
    if (!db) return DB_ERROR;
    db_clear_error(db);
    if (!db_writes_offloadable(db) || !db->transaction || db->doomed || db->has_triggers || db->has_assertions ||
        db->row_fault != DB_OK || ds_vec_size(&db->journal) != first)
        return DB_OK;
    if (db->buffer_pool_size) db_cache_maintain(db);
    db->statement_serial++;
    mark = ds_vec_size(&db->journal);
    r.p = bytes;
    r.n = size;
    r.at = 0;
    r.bad = 0;
    status = apply_all(db, &r, first, firsts, &entries, &count);
    if (status == DB_OK && db->parked) status = db_txn_conflicts(db, mark);
    if (status == DB_OK && db_prepared_count(db)) status = db_prepared_conflicts(db, mark);
    out = NULL;
    if (status == DB_OK) {
        out = (size_t *)malloc((count ? count : 1) * sizeof(*out));
        if (!out) status = db_alloc_error(db);
        for (i = 0; out && i < count; i++) out[i] = entries[i].kind == WS_INSERT ? entries[i].first : (size_t)-1;
    }
    db_free(db, entries);
    if (status != DB_OK) {
        db_undo_to(db, mark);
        db->lock_holder = NULL;
        free(out);
        if (status == DB_DONE || status == DB_BUSY || status == DB_CONSTRAINT) {
            db_clear_error(db);
            return DB_OK;
        }
        return status;
    }
    *firsts_out = out;
    *count_out = count;
    *applied = 1;
    return DB_OK;
}

int db_block_offloadable(const db_t *db)
{
    if (!db || !db->transaction || db->isolation > 1 || db->doomed || db->pinned || db->hidden || db->ssi ||
        db->snapshot_on ||
        db->snapshot_pending || db->readers || db->writer || ds_vec_size((ds_vec_t *)&db->savepoints))
        return 0;
    return db->read_only ? 1 : 3;
}

size_t db_transaction_changes(const db_t *db)
{
    return db ? ds_vec_size((ds_vec_t *)&db->journal) : 0;
}

size_t db_transaction_rows(const db_t *db)
{
    size_t i, n, rows;
    if (!db) return 0;
    n = ds_vec_size((ds_vec_t *)&db->journal);
    for (i = rows = 0; i < n; i++) {
        const db_change_t *e;
        e = (const db_change_t *)ds_vec_at((ds_vec_t *)&db->journal, i);
        rows += e->kind == ST_INSERT ? inserted_rows(e) :
                e->kind == ST_UPDATE || e->kind == ST_DELETE ? ds_vec_size((ds_vec_t *)&e->items) : 1;
    }
    return rows;
}
