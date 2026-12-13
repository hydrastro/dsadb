/* Concurrent transactions for sessions (READ COMMITTED), as the server's
 * connections use them.
 *
 * When another session runs a statement, a transaction open in this one
 * is parked: its changes leave the tables (an UPDATE or DELETE undone, an
 * INSERT's rows taken out of their slots, which stay as holes keeping
 * their row ids), and its journal, savepoints and flags move into its
 * session (session.c). The other sessions read the committed rows. What
 * the parked transaction wrote is held: the slots it updated or deleted
 * (row locks), and the keys of the rows it inserted or gave new keys (key
 * holds). A statement of another session that changes a locked row, or
 * adds a key a parked row holds, is undone and fails with DB_BUSY
 * (55P03), naming the session it waits for (db_lock_holder): the caller
 * runs it again once that transaction ends. When the session runs again,
 * its transaction is unparked: its changes return, in order. Should one
 * no longer fit (a key taken meanwhile), the transaction is doomed: its
 * changes are dropped and it can only roll back (40001).
 *
 * Only plain row changes park: a transaction that changed the schema, a
 * table that foreign keys or WITHOUT OVERLAPS keys involve, a database
 * with assertions, more than DB_PARK_ROWS rows, an open cursor, or a
 * REPEATABLE READ or SERIALIZABLE transaction keeps the database until
 * it ends (it is pinned). While transactions are parked, statements that
 * change the schema wait for them, and a statement outside a transaction
 * that writes runs in one of its own, so it can be checked and undone. */
#include "internal.h"

#include <string.h>

#define DB_PARK_ROWS 1024

typedef struct row_lock {
    const db_table_t *table;
    size_t position;
} row_lock_t;

typedef struct key_hold {
    const db_table_t *table;
    const db_value_t *row;
    const void *owner;
} key_hold_t;

static unsigned long lock_hash(const void *key, void *user)
{
    const row_lock_t *k;
    unsigned long h;
    (void)user;
    k = (const row_lock_t *)key;
    h = (unsigned long)(size_t)k->table * 0x9E3779B1UL ^ (unsigned long)k->position;
    h ^= h >> 15;
    h = (h * 0x2C1B3C6DUL) & 0xFFFFFFFFUL;
    h ^= h >> 12;
    return h;
}

static bool lock_equal(const void *a, const void *b, void *user)
{
    const row_lock_t *x, *y;
    (void)user;
    x = (const row_lock_t *)a;
    y = (const row_lock_t *)b;
    return x->table == y->table && x->position == y->position;
}

/* The owners of parked transactions, db->parked of them. */
static db_status_t parked_add(db_t *db, const void *owner)
{
    if (ds_vec_push(&db->parked_owners, &owner) != DS_OK) return db_alloc_error(db);
    db->parked = ds_vec_size(&db->parked_owners);
    return DB_OK;
}

static void parked_remove(db_t *db, const void *owner)
{
    size_t i;
    for (i = 0; i < ds_vec_size(&db->parked_owners); i++)
        if (*(const void **)ds_vec_at(&db->parked_owners, i) == owner) {
            ds_vec_erase(&db->parked_owners, i, NULL);
            break;
        }
    db->parked = ds_vec_size(&db->parked_owners);
}

static db_status_t locks_ready(db_t *db)
{
    ds_swiss_map_config_t config;
    if (db->row_locks_ready) return DB_OK;
    ds_swiss_map_config_init(&config);
    config.context = &db->context;
    config.hash = lock_hash;
    config.equal = lock_equal;
    config.key_size = sizeof(row_lock_t);
    config.value_size = sizeof(const void *);
    if (ds_swiss_map_init(&db->row_locks, &config, 0) != DS_OK) return db_alloc_error(db);
    ds_vec_init(&db->key_holds, sizeof(key_hold_t), &db->context);
    ds_vec_init(&db->parked_owners, sizeof(const void *), &db->context);
    db->row_locks_ready = 1;
    return DB_OK;
}

void db_txn_close(db_t *db)
{
    if (!db->row_locks_ready) return;
    ds_swiss_map_destroy(&db->row_locks);
    ds_vec_destroy(&db->key_holds);
    ds_vec_destroy(&db->parked_owners);
    db->row_locks_ready = 0;
    db->parked = 0;
}

static size_t entry_rows(const db_change_t *entry)
{
    return entry->count ? entry->count : ds_vec_size((ds_vec_t *)&entry->items);
}

/* Can the open transaction leave the tables for a while? */
int db_txn_parkable(db_t *db)
{
    size_t i, rows;
    if (!db->transaction || db->doomed) return 1;
    if (db->pinned || db->readers || db->has_assertions) return 0;
    rows = 0;
    for (i = 0; i < ds_vec_size(&db->journal); i++) {
        const db_change_t *entry;
        const db_table_t *t;
        entry = (const db_change_t *)ds_vec_at(&db->journal, i);
        if (entry->kind != ST_INSERT && entry->kind != ST_UPDATE && entry->kind != ST_DELETE) return 0;
        t = entry->table;
        if (!t || t->disk || t->detached || entry->unjournaled || t->info || t->view_text) return 0;
        if (entry->kind == ST_INSERT && ds_vec_size((ds_vec_t *)&entry->items) != entry_rows(entry)) return 0;
        if (db_references_involved(db, t) || db_has_overlaps((db_table_t *)t)) return 0;
        rows += entry_rows(entry);
        if (rows > DB_PARK_ROWS) return 0;
    }
    return 1;
}

/* An INSERT's rows out of their slots (holes that keep their ids). */
static void hide_inserts(db_t *db, db_change_t *entry)
{
    db_table_t *t;
    size_t j, n;
    db_key_t key;
    t = entry->table;
    n = entry_rows(entry);
    for (j = 0; j < n; j++) {
        db_row_slot_t *slot;
        const db_value_t *row;
        slot = db_slot(t, entry->first + j);
        row = slot->row;
        if (!row) continue;
        if (t->primary != DB_NONE && db_primary_key(&row[t->primary], &key)) db_keymap_remove(&t->index, &key, NULL);
        db_unique_remove(t, row, entry->first + j);
        slot->row = NULL;
        t->holes++;
    }
    t->write_serial++;
    (void)db;
}

/* Back into their slots; on a key another row took meanwhile, none is. */
static db_status_t show_inserts(db_t *db, db_change_t *entry)
{
    db_table_t *t;
    size_t j, n;
    db_key_t key;
    db_status_t status;
    t = entry->table;
    n = entry_rows(entry);
    status = DB_OK;
    for (j = 0; j < n && status == DB_OK; j++) {
        db_row_slot_t *slot;
        db_value_t *row;
        size_t position;
        position = entry->first + j;
        slot = db_slot(t, position);
        row = *(db_value_t **)ds_vec_at(&entry->items, j);
        if (slot->row) {
            status = db_fail(db, DB_CORRUPT, 0, "a parked row's slot was taken");
            break;
        }
        if (t->primary != DB_NONE && db_primary_key(&row[t->primary], &key)) {
            ds_status_t rc;
            if (db_keymap_contains(&t->index, &key)) {
                status = db_fail(db, DB_CONSTRAINT, 0, "duplicate primary key");
                break;
            }
            rc = db_keymap_insert(&t->index, &key, position);
            if (rc != DS_OK) {
                status = db_alloc_error(db);
                break;
            }
        }
        if (ds_vec_size(&t->uniques) || ds_vec_size(&t->indexes)) {
            status = db_unique_insert(db, t, row, position);
            if (status != DB_OK) {
                if (t->primary != DB_NONE && db_primary_key(&row[t->primary], &key))
                    db_keymap_remove(&t->index, &key, NULL);
                break;
            }
        }
        slot->row = row;
        t->holes--;
        if (t->primary != DB_NONE && db_primary_key(&row[t->primary], &key)) db_note_key(db, t, &key);
    }
    if (status != DB_OK) {
        /* The rows shown so far go again. */
        while (j-- > 0) {
            db_row_slot_t *slot;
            const db_value_t *row;
            slot = db_slot(t, entry->first + j);
            row = slot->row;
            if (!row) continue;
            if (t->primary != DB_NONE && db_primary_key(&row[t->primary], &key))
                db_keymap_remove(&t->index, &key, NULL);
            db_unique_remove(t, row, entry->first + j);
            slot->row = NULL;
            t->holes++;
        }
    }
    t->write_serial++;
    return status;
}

static void hide_entry(db_t *db, db_change_t *entry)
{
    if (entry->kind == ST_INSERT) hide_inserts(db, entry);
    else (void)db_apply_edits(db, entry, 1);
}

static db_status_t show_entry(db_t *db, db_change_t *entry)
{
    if (entry->kind == ST_INSERT) return show_inserts(db, entry);
    return db_apply_edits(db, entry, 0);
}

/* The keys of a row the entry wrote, held while it is parked: inserted
 * rows, and new versions whose keys may differ from the old. */
static int holds_keys(const db_table_t *t)
{
    return t->primary != DB_NONE || ds_vec_size((ds_vec_t *)&t->uniques) != 0;
}

static void unregister(db_t *db, const void *owner, const ds_vec_t *journal, size_t entries)
{
    size_t i, j, keep;
    for (i = 0; i < entries; i++) {
        const db_change_t *entry;
        entry = (const db_change_t *)ds_vec_at((ds_vec_t *)journal, i);
        if (entry->kind != ST_UPDATE && entry->kind != ST_DELETE) continue;
        for (j = 0; j < ds_vec_size((ds_vec_t *)&entry->items); j++) {
            const db_edit_t *edit;
            row_lock_t key;
            const void **held;
            edit = (const db_edit_t *)ds_vec_at((ds_vec_t *)&entry->items, j);
            key.table = entry->table;
            key.position = edit->position;
            held = (const void **)ds_swiss_map_get(&db->row_locks, &key);
            if (held && *held == owner) ds_swiss_map_remove(&db->row_locks, &key, NULL);
        }
    }
    for (i = keep = 0; i < ds_vec_size(&db->key_holds); i++) {
        key_hold_t *h;
        h = (key_hold_t *)ds_vec_at(&db->key_holds, i);
        if (h->owner == owner) continue;
        if (keep != i) *(key_hold_t *)ds_vec_at(&db->key_holds, keep) = *h;
        keep++;
    }
    ds_vec_resize(&db->key_holds, keep, NULL);
}

/* Before the changes leave the tables: the slots of committed rows the
 * transaction updated or deleted are locked, and every row it wrote (each
 * inserted row, each new version) holds its keys, as PostgreSQL's unique
 * checks wait for any version an open transaction wrote: unparking puts
 * the versions back in order, so each key must still be free. */
static db_status_t register_writes(db_t *db, const void *owner)
{
    size_t i, j;
    db_status_t status;
    status = locks_ready(db);
    if (status != DB_OK) return status;
    for (i = 0; i < ds_vec_size(&db->journal); i++) {
        const db_change_t *entry;
        entry = (const db_change_t *)ds_vec_at(&db->journal, i);
        for (j = 0; j < ds_vec_size((ds_vec_t *)&entry->items); j++) {
            key_hold_t hold;
            hold.table = entry->table;
            hold.owner = owner;
            hold.row = NULL;
            if (entry->kind == ST_INSERT) hold.row = *(db_value_t **)ds_vec_at((ds_vec_t *)&entry->items, j);
            else {
                const db_edit_t *edit;
                row_lock_t key;
                edit = (const db_edit_t *)ds_vec_at((ds_vec_t *)&entry->items, j);
                key.table = entry->table;
                key.position = edit->position;
                if (ds_swiss_map_insert(&db->row_locks, &key, &owner) == DS_ERR_ALLOC) {
                    unregister(db, owner, &db->journal, i + 1);
                    return db_alloc_error(db);
                }
                hold.row = edit->after;
            }
            if (!hold.row || !holds_keys(entry->table)) continue;
            if (ds_vec_push(&db->key_holds, &hold) != DS_OK) {
                unregister(db, owner, &db->journal, i + 1);
                return db_alloc_error(db);
            }
        }
    }
    return DB_OK;
}

/* The open transaction's changes out of the tables, held for owner. */
db_status_t db_txn_park(db_t *db, const void *owner)
{
    size_t i;
    db_status_t status;
    status = locks_ready(db);
    if (status == DB_OK) status = parked_add(db, owner);
    if (status != DB_OK || db->doomed) return status;
    status = register_writes(db, owner);
    if (status != DB_OK) {
        parked_remove(db, owner);
        return status;
    }
    for (i = ds_vec_size(&db->journal); i-- > 0;) hide_entry(db, (db_change_t *)ds_vec_at(&db->journal, i));
    return DB_OK;
}

/* A parked transaction that ends without returning (its session freed):
 * its locks and holds go, its changes are dropped. */
void db_txn_forget(db_t *db, const void *owner, ds_vec_t *journal)
{
    if (db->row_locks_ready) {
        unregister(db, owner, journal, ds_vec_size(journal));
        parked_remove(db, owner);
    }
    db_txn_discard(db, journal);
}

/* A parked transaction's changes dropped: its rows freed, its holes kept. */
void db_txn_discard(db_t *db, ds_vec_t *journal)
{
    size_t i, j;
    for (i = ds_vec_size(journal); i-- > 0;) {
        db_change_t *entry;
        entry = (db_change_t *)ds_vec_at(journal, i);
        if (entry->kind == ST_INSERT)
            for (j = 0; j < ds_vec_size(&entry->items); j++)
                db_row_destroy(db, *(db_value_t **)ds_vec_at(&entry->items, j), ds_vec_size(&entry->table->columns));
        db_release_change(db, entry, 0);
    }
    ds_vec_clear(journal);
}

/* The open transaction, just loaded from owner's session, back in the
 * tables. A change that no longer fits dooms it: none of its changes
 * stays, and it can only roll back. */
db_status_t db_txn_unpark(db_t *db, const void *owner)
{
    size_t i, n;
    db_status_t status;
    if (db->row_locks_ready) parked_remove(db, owner);
    if (db->doomed) return DB_OK;
    n = ds_vec_size(&db->journal);
    if (db->row_locks_ready) unregister(db, owner, &db->journal, n);
    status = DB_OK;
    for (i = 0; i < n && status == DB_OK; i++) status = show_entry(db, (db_change_t *)ds_vec_at(&db->journal, i));
    if (status == DB_OK) return DB_OK;
    /* Entry i - 1 left itself hidden; those before it go again. */
    for (i -= 1; i-- > 0;) hide_entry(db, (db_change_t *)ds_vec_at(&db->journal, i));
    db_txn_discard(db, &db->journal);
    ds_vec_clear(&db->savepoints);
    db->doomed = 1;
    db_clear_error(db);
    return DB_OK;
}

/* A statement's changes against the parked transactions' locks and holds:
 * on a conflict they are undone, and DB_BUSY names the holder. */
db_status_t db_txn_conflicts(db_t *db, size_t mark)
{
    size_t i, j, k;
    const void *holder, *self;
    if (!db->parked || !db->row_locks_ready) return DB_OK;
    self = db->current_session ? (const void *)db->current_session : (const void *)db->home_session;
    holder = NULL;
    for (i = mark; i < ds_vec_size(&db->journal) && !holder; i++) {
        const db_change_t *entry;
        entry = (const db_change_t *)ds_vec_at(&db->journal, i);
        if (entry->kind != ST_INSERT && entry->kind != ST_UPDATE && entry->kind != ST_DELETE) continue;
        for (j = 0; j < ds_vec_size((ds_vec_t *)&entry->items) && !holder; j++) {
            const db_value_t *row;
            row = NULL;
            if (entry->kind == ST_INSERT) row = *(db_value_t **)ds_vec_at((ds_vec_t *)&entry->items, j);
            else {
                const db_edit_t *edit;
                row_lock_t key;
                const void **held;
                edit = (const db_edit_t *)ds_vec_at((ds_vec_t *)&entry->items, j);
                key.table = entry->table;
                key.position = edit->position;
                held = (const void **)ds_swiss_map_get(&db->row_locks, &key);
                if (held && *held != self) holder = *held;
                row = edit->after;
            }
            if (!row || holder || !holds_keys(entry->table)) continue;
            for (k = 0; k < ds_vec_size(&db->key_holds); k++) {
                const key_hold_t *h;
                h = (const key_hold_t *)ds_vec_at(&db->key_holds, k);
                if (h->table == entry->table && h->owner != self && db_unique_same_key(entry->table, row, h->row)) {
                    holder = h->owner;
                    break;
                }
            }
        }
    }
    if (!holder) return DB_OK;
    db_undo_to(db, mark);
    db->lock_holder = holder;
    return db_fail_state(db, "55P03", DB_BUSY, 0, "could not obtain lock on row: another transaction holds it");
}

db_session_t *db_lock_holder(db_t *db)
{
    return db ? (db_session_t *)db->lock_holder : NULL;
}

/* While transactions are parked: what may run beside them. Statements
 * that change the schema, or read or write it, wait. */
int db_txn_concurrent(const db_stmt_t *stmt)
{
    switch (stmt->kind) {
    case ST_SELECT: case ST_INSERT: case ST_UPDATE: case ST_DELETE: case ST_MERGE:
    case ST_BEGIN: case ST_COMMIT: case ST_ROLLBACK: case ST_SAVEPOINT: case ST_ROLLBACK_TO: case ST_RELEASE:
    case ST_SET_TRANSACTION: case ST_PREPARE: case ST_DEALLOCATE: case ST_SET_ZONE: case ST_DECLARE_CURSOR:
    case ST_OPEN_CURSOR: case ST_CLOSE_CURSOR: case ST_MOVE_CURSOR: case ST_SET_AUTHORIZATION: case ST_SET_SCHEMA:
    case ST_MAINTENANCE: case ST_COPY_OUT:
        return 1;
    default:
        return 0;
    }
}

/* A parked transaction's owner, for a statement that waits for them all. */
const void *db_txn_any_parked(db_t *db)
{
    return db->parked ? *(const void **)ds_vec_at(&db->parked_owners, 0) : NULL;
}
