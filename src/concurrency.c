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
 * table that WITHOUT OVERLAPS keys or temporal foreign keys involve, a
 * database with assertions, more than DB_PARK_ROWS rows, an open cursor,
 * or a SERIALIZABLE transaction under serializable_isolation = exclusive
 * keeps the database until it ends (it is pinned). REPEATABLE READ and
 * SERIALIZABLE otherwise park on a snapshot (below, and ssi.c). While
 * transactions are parked, statements that change the schema wait for
 * them, and a statement outside a transaction that writes runs in one of
 * its own, so it can be checked and undone.
 *
 * Foreign keys hold as PostgreSQL's do between transactions: a check that
 * a row's parent exists locks the parent FOR KEY SHARE (db_key_share),
 * so it waits for a parked transaction that deleted the parent or changed
 * its key, and the pessimistic scheduler keeps the lock: deleting the
 * parent, or changing its key, then waits for the checking transaction.
 * A parent's removal that finds a referencing row another transaction is
 * deleting waits for it too, before it fails. A transaction coming back
 * after others committed checks its immediate foreign keys again, and one
 * that no longer holds dooms it (40001): the net under the optimistic
 * scheduler, whose writers keep no locks.
 *
 * The scheduler (concurrency_control) decides which rows a parking
 * transaction locks: pessimistic locks them all and holds the keys of its
 * rows (others wait: strict two-phase locking of writes); optimistic
 * locks none, so another session may write the same rows meanwhile, and
 * whoever commits first wins: its commit dooms the parked transactions
 * that wrote one of its rows (40001; Kung and Robinson's validation, done
 * forward), and a transaction unparking checks that every row it wrote
 * is still the version it replaced and locked by no one else; adaptive
 * locks the rows whose heat, the conflicts they met lately (a count-min
 * sketch, halved every window of commits), reached `hot`, and is
 * optimistic on the others (Wang and Kimura's mostly optimistic
 * concurrency control). Locks are honoured whatever the scheduler: a
 * session's statement never writes a row another transaction locked. */
#include "internal.h"

#include <stdio.h>
#include <string.h>

#define DB_PARK_ROWS 1024

static int row_hidden(db_t *db, const db_table_t *t, size_t position);
static db_status_t register_marks(db_t *db, const void *owner);
static void unregister_marks(db_t *db, const void *owner, const ds_vec_t *marks, size_t count);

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
    if (db->row_locks_ready) return DB_OK;
    if (db_map_init_spec(&db->row_locks, DB_MAP_SPEC(DB_MAP_SWISS, 0, 0, 0), sizeof(row_lock_t),
                         sizeof(const void *), lock_hash, lock_equal, NULL, &db->context) != DS_OK)
        return db_alloc_error(db);
    ds_vec_init(&db->key_holds, sizeof(key_hold_t), &db->context);
    ds_vec_init(&db->parked_owners, sizeof(const void *), &db->context);
    ds_vec_init(&db->loose_owners, sizeof(const void *), &db->context);
    db->row_locks_ready = 1;
    return DB_OK;
}

void db_txn_close(db_t *db)
{
    if (db->heat_ready) ds_cms_destroy(&db->heat);
    db->heat_ready = 0;
    if (db->row_marks_ready) {
        db_map_destroy(&db->row_marks);
        ds_vec_destroy(&db->mark_pool);
        db->row_marks_ready = 0;
    }
    if (!db->row_locks_ready) return;
    db_map_destroy(&db->row_locks);
    ds_vec_destroy(&db->key_holds);
    ds_vec_destroy(&db->parked_owners);
    ds_vec_destroy(&db->loose_owners);
    db->row_locks_ready = 0;
    db->parked = 0;
}

static int scheduler(const db_t *db)
{
    return DB_MAP_KIND(db->settings[DB_SETTING_CONCURRENCY_CONTROL]);
}

static unsigned long slot_hash(const db_table_t *t, size_t position)
{
    row_lock_t key;
    key.table = t;
    key.position = position;
    return lock_hash(&key, NULL);
}

/* A conflict on a row: its heat rises. Short of memory, no row is hot. */
static void heat_bump(db_t *db, const db_table_t *t, size_t position)
{
    if (!db->heat_ready) {
        if (ds_cms_init(&db->heat, 1024, 4, true, &db->context) != DS_OK) return;
        db->heat_ready = 1;
    }
    ds_cms_add(&db->heat, slot_hash(t, position), 1);
}

static int hot(const db_t *db, const db_table_t *t, size_t position)
{
    int threshold;
    if (!db->heat_ready) return 0;
    threshold = DB_MAP_PARAM(db->settings[DB_SETTING_CONCURRENCY_CONTROL], 0);
    if (!threshold) threshold = 2;
    return ds_cms_estimate(&db->heat, slot_hash(t, position)) >= (unsigned long)threshold;
}

/* Every window of commits the heat halves: a row cools once its
 * conflicts stop. */
static void heat_cool(db_t *db)
{
    unsigned long window;
    size_t i, n;
    if (!db->heat_ready) return;
    window = (unsigned long)DB_MAP_PARAM(db->settings[DB_SETTING_CONCURRENCY_CONTROL], 1);
    window = (window ? window : 16) * 256UL;
    if (++db->heat_commits < window) return;
    db->heat_commits = 0;
    n = db->heat.width * db->heat.depth;
    for (i = 0; i < n; i++) db->heat.counters[i] >>= 1;
    db->heat.total >>= 1;
}

static void loose_remove(db_t *db, const void *owner)
{
    size_t i;
    for (i = 0; i < ds_vec_size(&db->loose_owners); i++)
        if (*(const void **)ds_vec_at(&db->loose_owners, i) == owner) {
            ds_vec_erase(&db->loose_owners, i, NULL);
            return;
        }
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
        if (db_has_overlaps((db_table_t *)t) || db_temporal_child(t)) return 0;
        /* A ledger table's rows join it in commit order (ledger.c). */
        if (db_is_ledger(db, (db_table_t *)t)) return 0;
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
        row = slot->stored;
        if (!row) continue;
        if (t->primary != DB_NONE && db_primary_key(&row[t->primary], &key)) db_keymap_remove(&t->index, &key, NULL);
        db_unique_remove(t, row, entry->first + j);
        slot->stored = NULL;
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
        if (slot->stored) {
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
        if (db_rows_keyed(t)) {
            status = db_unique_insert(db, t, row, position);
            if (status != DB_OK) {
                if (t->primary != DB_NONE && db_primary_key(&row[t->primary], &key))
                    db_keymap_remove(&t->index, &key, NULL);
                break;
            }
        }
        slot->stored = row;
        t->holes--;
        if (t->primary != DB_NONE && db_primary_key(&row[t->primary], &key)) db_note_key(db, t, &key);
    }
    if (status != DB_OK) {
        /* The rows shown so far go again. */
        while (j-- > 0) {
            db_row_slot_t *slot;
            const db_value_t *row;
            slot = db_slot(t, entry->first + j);
            row = slot->stored;
            if (!row) continue;
            if (t->primary != DB_NONE && db_primary_key(&row[t->primary], &key))
                db_keymap_remove(&t->index, &key, NULL);
            db_unique_remove(t, row, entry->first + j);
            slot->stored = NULL;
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
            held = (const void **)db_map_get(&db->row_locks, &key);
            if (held && *held == owner) db_map_remove(&db->row_locks, &key, NULL);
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
    loose_remove(db, owner);
}

/* Before the changes leave the tables: the slots of committed rows the
 * transaction updated or deleted are locked, and every row it wrote (each
 * inserted row, each new version) holds its keys, as PostgreSQL's unique
 * checks wait for any version an open transaction wrote: unparking puts
 * the versions back in order, so each key must still be free. */
static db_status_t register_writes(db_t *db, const void *owner)
{
    size_t i, j;
    int mode, loose;
    db_status_t status;
    status = locks_ready(db);
    if (status != DB_OK) return status;
    mode = scheduler(db);
    loose = 0;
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
                if (mode == DB_CC_OPTIMISTIC || (mode == DB_CC_ADAPTIVE && !hot(db, entry->table, edit->position)))
                    loose = 1;
                else if (db_map_insert(&db->row_locks, &key, &owner) == DS_ERR_ALLOC) {
                    unregister(db, owner, &db->journal, i + 1);
                    return db_alloc_error(db);
                }
                hold.row = edit->after;
            }
            /* Keys are held by the pessimistic only: the others' rows
             * meet a key taken meanwhile when they return. */
            if (!hold.row || !holds_keys(entry->table) || mode != DB_CC_PESSIMISTIC) continue;
            if (ds_vec_push(&db->key_holds, &hold) != DS_OK) {
                unregister(db, owner, &db->journal, i + 1);
                return db_alloc_error(db);
            }
        }
    }
    if (loose && ds_vec_push(&db->loose_owners, &owner) != DS_OK) {
        unregister(db, owner, &db->journal, ds_vec_size(&db->journal));
        return db_alloc_error(db);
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
    if (status == DB_OK) {
        status = register_marks(db, owner);
        if (status != DB_OK) unregister(db, owner, &db->journal, ds_vec_size(&db->journal));
    }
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
/* Whether an UPDATE's or DELETE's rows are still the versions it
 * replaced, locked by no one else: a row written unlocked may have been
 * written by another meanwhile (it then locks it, or has committed it,
 * and this transaction has been doomed already). */
static int still_current(db_t *db, const db_change_t *entry)
{
    size_t j;
    for (j = 0; j < ds_vec_size((ds_vec_t *)&entry->items); j++) {
        const db_edit_t *edit;
        row_lock_t key;
        edit = (const db_edit_t *)ds_vec_at((ds_vec_t *)&entry->items, j);
        key.table = entry->table;
        key.position = edit->position;
        if (edit->position >= ds_vec_size((ds_vec_t *)&entry->table->rows) ||
            db_slot(entry->table, edit->position)->stored != edit->before ||
            (db->row_locks_ready && db_map_get(&db->row_locks, &key))) {
            heat_bump(db, entry->table, edit->position);
            return 0;
        }
    }
    return 1;
}

db_status_t db_txn_unpark(db_t *db, const void *owner, int recheck)
{
    size_t i, n;
    db_status_t status;
    if (db->row_locks_ready) parked_remove(db, owner);
    unregister_marks(db, owner, &db->marks, ds_vec_size(&db->marks));
    if (db->doomed) return DB_OK;
    n = ds_vec_size(&db->journal);
    if (db->row_locks_ready) unregister(db, owner, &db->journal, n);
    status = DB_OK;
    for (i = 0; i < n && status == DB_OK; i++) {
        db_change_t *entry;
        entry = (db_change_t *)ds_vec_at(&db->journal, i);
        if ((entry->kind == ST_UPDATE || entry->kind == ST_DELETE) && !still_current(db, entry)) {
            status = DB_CONSTRAINT;
            i++;
            break;
        }
        status = show_entry(db, entry);
    }
    /* Others committed meanwhile: the foreign keys must still hold. */
    if (status == DB_OK && recheck && db->foreign_keys) {
        status = db_references_hold(db);
        if (status == DB_OK) return DB_OK;
        i = n + 1;
    }
    if (status == DB_OK) return DB_OK;
    /* Entry i - 1 left itself hidden; those before it go again. */
    for (i -= 1; i-- > 0;) hide_entry(db, (db_change_t *)ds_vec_at(&db->journal, i));
    db_txn_discard(db, &db->journal);
    ds_vec_clear(&db->savepoints);
    db->doomed = DB_DOOM_UNPARK;
    db_clear_error(db);
    return DB_OK;
}

/* A parked transaction doomed while it waits (another's commit, or an
 * older transaction's wound): its locks and holds go, its changes are
 * dropped, and it can only roll back. */
void db_txn_doom_parked(db_t *db, const void *owner, ds_vec_t *journal, ds_vec_t *savepoints)
{
    if (db->row_locks_ready) {
        unregister(db, owner, journal, ds_vec_size(journal));
        parked_remove(db, owner);
    }
    db_txn_discard(db, journal);
    ds_vec_clear(savepoints);
}

/* The open transaction commits: the parked ones that wrote one of its
 * rows unlocked lose (first committer wins), each such row warmer. */
void db_txn_committed(db_t *db)
{
    db_map_t written;
    size_t i, j, k, count;
    int mapped;
    heat_cool(db);
    if (!db->row_locks_ready || !ds_vec_size(&db->loose_owners)) return;
    for (i = count = 0; i < ds_vec_size(&db->journal); i++) {
        const db_change_t *entry;
        entry = (const db_change_t *)ds_vec_at(&db->journal, i);
        if (entry->kind == ST_UPDATE || entry->kind == ST_DELETE) count += ds_vec_size((ds_vec_t *)&entry->items);
    }
    if (!count) return;
    /* The rows it wrote, in a set when they are many. */
    mapped = count > 16 &&
             db_map_init_spec(&written, DB_MAP_SPEC(DB_MAP_SWISS, 0, 0, 0), sizeof(row_lock_t), 0, lock_hash,
                              lock_equal, NULL, &db->context) == DS_OK;
    for (i = 0; mapped && i < ds_vec_size(&db->journal); i++) {
        const db_change_t *entry;
        entry = (const db_change_t *)ds_vec_at(&db->journal, i);
        if (entry->kind != ST_UPDATE && entry->kind != ST_DELETE) continue;
        for (j = 0; j < ds_vec_size((ds_vec_t *)&entry->items); j++) {
            row_lock_t key;
            key.table = entry->table;
            key.position = ((const db_edit_t *)ds_vec_at((ds_vec_t *)&entry->items, j))->position;
            if (db_map_insert(&written, &key, NULL) == DS_ERR_ALLOC) {
                db_map_destroy(&written);
                mapped = 0;
            }
        }
    }
    for (k = ds_vec_size(&db->loose_owners); k-- > 0;) {
        const void *owner;
        ds_vec_t *journal;
        const db_table_t *table;
        size_t position;
        int lost;
        owner = *(const void **)ds_vec_at(&db->loose_owners, k);
        journal = db_session_journal((db_session_t *)owner);
        lost = 0;
        table = NULL;
        position = 0;
        for (i = 0; !lost && journal && i < ds_vec_size(journal); i++) {
            const db_change_t *entry;
            entry = (const db_change_t *)ds_vec_at(journal, i);
            if (entry->kind != ST_UPDATE && entry->kind != ST_DELETE) continue;
            for (j = 0; !lost && j < ds_vec_size((ds_vec_t *)&entry->items); j++) {
                row_lock_t key;
                key.table = entry->table;
                key.position = ((const db_edit_t *)ds_vec_at((ds_vec_t *)&entry->items, j))->position;
                if (mapped) lost = db_map_get(&written, &key) != NULL;
                else {
                    size_t a, b;
                    for (a = 0; !lost && a < ds_vec_size(&db->journal); a++) {
                        const db_change_t *mine;
                        mine = (const db_change_t *)ds_vec_at(&db->journal, a);
                        if ((mine->kind != ST_UPDATE && mine->kind != ST_DELETE) || mine->table != entry->table)
                            continue;
                        for (b = 0; b < ds_vec_size((ds_vec_t *)&mine->items); b++)
                            if (((const db_edit_t *)ds_vec_at((ds_vec_t *)&mine->items, b))->position == key.position) {
                                lost = 1;
                                break;
                            }
                    }
                }
                if (lost) {
                    table = entry->table;
                    position = key.position;
                }
            }
        }
        if (!lost) continue;
        heat_bump(db, table, position);
        db_session_doom(db, (db_session_t *)owner, DB_DOOM_COMMITTED);
        if (k > ds_vec_size(&db->loose_owners)) k = ds_vec_size(&db->loose_owners);
    }
    if (mapped) db_map_destroy(&written);
}

/* Key holds sorted by their keys' hashes, for a statement that writes
 * many rows beside many holds: each row then looks its keys up in
 * O(log holds) instead of comparing itself with every hold. */
typedef struct hold_key {
    unsigned long hash;
    size_t hold;
} hold_key_t;

static int compare_hold_keys(const void *a, const void *b)
{
    unsigned long x, y;
    x = ((const hold_key_t *)a)->hash;
    y = ((const hold_key_t *)b)->hash;
    return (x > y) - (x < y);
}

static unsigned long with_table(unsigned long hash, const db_table_t *t)
{
    return (hash ^ ((unsigned long)(size_t)t * 0x9E3779B1UL)) & 0xFFFFFFFFUL;
}

/* The holds' keys, sorted; NULL (count 0) when memory is short. */
static hold_key_t *hold_keys(db_t *db, size_t *count)
{
    hold_key_t *keys;
    unsigned long hashes[DB_MAX_COLUMNS + 1];
    size_t i, j, n, room;
    room = ds_vec_size(&db->key_holds) * 2 + 8;
    keys = (hold_key_t *)db_alloc(db, room * sizeof(*keys));
    *count = 0;
    if (!keys) {
        db_clear_error(db);
        return NULL;
    }
    for (i = 0; i < ds_vec_size(&db->key_holds); i++) {
        const key_hold_t *h;
        h = (const key_hold_t *)ds_vec_at(&db->key_holds, i);
        n = db_unique_key_hashes(h->table, h->row, hashes, sizeof(hashes) / sizeof(*hashes));
        for (j = 0; j < n; j++) {
            if (*count == room) {
                hold_key_t *bigger;
                room *= 2;
                bigger = (hold_key_t *)db_alloc(db, room * sizeof(*keys));
                if (!bigger) {
                    db_free(db, keys);
                    db_clear_error(db);
                    *count = 0;
                    return NULL;
                }
                memcpy(bigger, keys, *count * sizeof(*keys));
                db_free(db, keys);
                keys = bigger;
            }
            keys[*count].hash = with_table(hashes[j], h->table);
            keys[(*count)++].hold = i;
        }
    }
    qsort(keys, *count, sizeof(*keys), compare_hold_keys);
    return keys;
}

/* The owner of a hold with one of row's keys, other than self's; NULL. */
static const void *key_holder(db_t *db, const db_table_t *t, const db_value_t *row, const void *self,
                              const hold_key_t *keys, size_t count)
{
    unsigned long hashes[DB_MAX_COLUMNS + 1], h;
    size_t i, n, lo, hi, mid;
    n = db_unique_key_hashes(t, row, hashes, sizeof(hashes) / sizeof(*hashes));
    for (i = 0; i < n; i++) {
        h = with_table(hashes[i], t);
        lo = 0;
        hi = count;
        while (lo < hi) {
            mid = lo + (hi - lo) / 2;
            if (keys[mid].hash < h) lo = mid + 1;
            else hi = mid;
        }
        for (; lo < count && keys[lo].hash == h; lo++) {
            const key_hold_t *hold;
            hold = (const key_hold_t *)ds_vec_at(&db->key_holds, keys[lo].hold);
            if (hold->table == t && hold->owner != self && db_unique_same_key(t, row, hold->row)) return hold->owner;
        }
    }
    return NULL;
}

/* ---- row locks: SELECT ... FOR UPDATE, NO KEY UPDATE, SHARE, KEY SHARE --
 *
 * A locking clause locks the rows a SELECT returns until its transaction
 * ends, as PostgreSQL's does. The running transaction keeps them in
 * db->marks; when it parks they go into row_marks, each row with its
 * holders in a chain (shared modes have several), and they leave when it
 * returns. Two modes conflict when their sum passes 4: FOR UPDATE (4)
 * with any, FOR NO KEY UPDATE (3) with FOR SHARE (2) and itself, FOR KEY
 * SHARE (1) with FOR UPDATE alone. A row a parked transaction wrote is
 * held FOR UPDATE, locked or not (the optimistic scheduler's rows are
 * found in its journal). A locking clause that meets another's lock waits
 * (DB_BUSY, as a write does: the server runs the statement again once
 * the holder ends), fails at once with NOWAIT (55P03), or with SKIP
 * LOCKED leaves the row out. An UPDATE or DELETE meets them as FOR NO KEY
 * UPDATE (an UPDATE that keeps the row's primary and UNIQUE keys) or FOR
 * UPDATE. Under a snapshot, locking a row a later commit changed fails
 * with 40001. */

typedef struct mark_holder {
    const void *owner;
    int mode;
    size_t next;                   /* DB_NONE ends the chain. */
} mark_holder_t;

static mark_holder_t *holder_at(db_t *db, size_t i)
{
    return (mark_holder_t *)ds_vec_at(&db->mark_pool, i);
}

static db_status_t marks_ready(db_t *db)
{
    if (db->row_marks_ready) return DB_OK;
    if (db_map_init_spec(&db->row_marks, DB_MAP_SPEC(DB_MAP_SWISS, 0, 0, 0), sizeof(row_lock_t), sizeof(size_t),
                         lock_hash, lock_equal, NULL, &db->context) != DS_OK)
        return db_alloc_error(db);
    ds_vec_init(&db->mark_pool, sizeof(mark_holder_t), &db->context);
    db->mark_free = DB_NONE;
    db->row_marks_ready = 1;
    return DB_OK;
}

/* owner holds the row in mode (the stronger mode kept). */
static db_status_t mark_add(db_t *db, const row_lock_t *key, const void *owner, int mode)
{
    size_t *head, i;
    bool inserted;
    mark_holder_t h;
    head = (size_t *)db_map_emplace(&db->row_marks, key, &inserted);
    if (!head) return db_alloc_error(db);
    if (inserted) *head = DB_NONE;
    for (i = *head; i != DB_NONE; i = holder_at(db, i)->next)
        if (holder_at(db, i)->owner == owner) {
            if (mode > holder_at(db, i)->mode) holder_at(db, i)->mode = mode;
            return DB_OK;
        }
    h.owner = owner;
    h.mode = mode;
    h.next = *head;
    if (db->mark_free != DB_NONE) {
        i = db->mark_free;
        db->mark_free = holder_at(db, i)->next;
        *holder_at(db, i) = h;
    } else {
        if (ds_vec_push(&db->mark_pool, &h) != DS_OK) {
            if (*head == DB_NONE) db_map_remove(&db->row_marks, key, NULL);
            return db_alloc_error(db);
        }
        i = ds_vec_size(&db->mark_pool) - 1;
    }
    *head = i;
    return DB_OK;
}

static void mark_remove(db_t *db, const row_lock_t *key, const void *owner)
{
    size_t *head, i, prev;
    head = (size_t *)db_map_get(&db->row_marks, key);
    if (!head) return;
    for (prev = DB_NONE, i = *head; i != DB_NONE; prev = i, i = holder_at(db, i)->next) {
        if (holder_at(db, i)->owner != owner) continue;
        if (prev == DB_NONE) *head = holder_at(db, i)->next;
        else holder_at(db, prev)->next = holder_at(db, i)->next;
        holder_at(db, i)->owner = NULL;
        holder_at(db, i)->next = db->mark_free;
        db->mark_free = i;
        break;
    }
    if (*head == DB_NONE) db_map_remove(&db->row_marks, key, NULL);
}

/* The owner of a parked transaction's row lock that mode conflicts with. */
static const void *mark_conflict(db_t *db, const row_lock_t *key, const void *self, int mode)
{
    const size_t *head;
    size_t i;
    if (!db->row_marks_ready) return NULL;
    head = (const size_t *)db_map_get(&db->row_marks, key);
    for (i = head ? *head : DB_NONE; i != DB_NONE; i = holder_at(db, i)->next)
        if (holder_at(db, i)->owner != self && holder_at(db, i)->mode + mode > 4) return holder_at(db, i)->owner;
    return NULL;
}

/* The parking transaction's row locks into row_marks. */
static db_status_t register_marks(db_t *db, const void *owner)
{
    size_t i;
    db_status_t status;
    if (!ds_vec_size(&db->marks)) return DB_OK;
    status = marks_ready(db);
    for (i = 0; status == DB_OK && i < ds_vec_size(&db->marks); i++) {
        const row_mark_t *m;
        row_lock_t key;
        m = (const row_mark_t *)ds_vec_at(&db->marks, i);
        key.table = m->table;
        key.position = m->position;
        status = mark_add(db, &key, owner, m->mode);
    }
    if (status != DB_OK) unregister_marks(db, owner, &db->marks, i);
    return status;
}

static void unregister_marks(db_t *db, const void *owner, const ds_vec_t *marks, size_t count)
{
    size_t i;
    if (!db->row_marks_ready) return;
    for (i = 0; i < count; i++) {
        const row_mark_t *m;
        row_lock_t key;
        m = (const row_mark_t *)ds_vec_at((ds_vec_t *)marks, i);
        key.table = m->table;
        key.position = m->position;
        mark_remove(db, &key, owner);
    }
}

/* A parked transaction that ends without returning: its row locks go. */
void db_marks_forget(db_t *db, const void *owner, ds_vec_t *marks)
{
    unregister_marks(db, owner, marks, ds_vec_size(marks));
    ds_vec_clear(marks);
}

/* ROLLBACK TO a savepoint, or a statement that failed: the running
 * transaction's later row locks go. */
void db_marks_truncate(db_t *db, size_t count)
{
    if (ds_vec_size(&db->marks) > count) ds_vec_resize(&db->marks, count, NULL);
}

/* The other transaction whose lock on the row conflicts with mode: a row
 * it wrote (locked, or written unlocked by an optimistic scheduler), or a
 * row its locking clause holds; NULL when none. */
const void *db_row_holder(db_t *db, const db_table_t *t, size_t position, int mode)
{
    row_lock_t key;
    const void *self, *holder;
    size_t i, j, k;
    if (!db->parked || !db->row_locks_ready) return NULL;
    self = db->current_session ? (const void *)db->current_session : (const void *)db->home_session;
    key.table = t;
    key.position = position;
    {
        const void **written;
        written = (const void **)db_map_get(&db->row_locks, &key);
        if (written && *written != self) return *written;
    }
    holder = mark_conflict(db, &key, self, mode);
    if (holder) return holder;
    for (i = 0; i < ds_vec_size(&db->loose_owners); i++) {
        const void *owner;
        ds_vec_t *journal;
        owner = *(const void **)ds_vec_at(&db->loose_owners, i);
        if (owner == self) continue;
        journal = db_session_journal((db_session_t *)owner);
        for (j = 0; journal && j < ds_vec_size(journal); j++) {
            const db_change_t *entry;
            entry = (const db_change_t *)ds_vec_at(journal, j);
            if (entry->table != t || (entry->kind != ST_UPDATE && entry->kind != ST_DELETE)) continue;
            for (k = 0; k < ds_vec_size((ds_vec_t *)&entry->items); k++)
                if (((const db_edit_t *)ds_vec_at((ds_vec_t *)&entry->items, k))->position == position)
                    return owner;
        }
    }
    return NULL;
}

/* The running transaction locks the row in mode. Another's conflicting
 * lock: DB_BUSY to wait (db->lock_holder its owner), with NOWAIT (wait 1)
 * 55P03, with SKIP LOCKED (wait 2) *skipped and DB_OK. Under a snapshot,
 * a row a later commit changed: 40001. Outside a transaction the lock
 * ends with the statement: nothing is kept. */
db_status_t db_row_lock(db_t *db, const db_table_t *t, size_t position, int mode, int wait, int *skipped)
{
    const void *holder;
    row_mark_t m;
    char message[160];
    *skipped = 0;
    holder = db_row_holder(db, t, position, mode);
    if (holder) {
        if (wait == 2) {
            *skipped = 1;
            return DB_OK;
        }
        if (wait == 1) {
            sprintf(message, "could not obtain lock on row in relation \"%.63s\"", db_bare_name(t->name));
            return db_fail_state(db, "55P03", DB_STATE, 0, message);
        }
        db->lock_holder = holder;
        return db_fail_state(db, "55P03", DB_BUSY, 0, "could not obtain lock on row: another transaction holds it");
    }
    if (db->hidden && row_hidden(db, t, position))
        return db_fail_state(db, "40001", DB_CONSTRAINT, 0,
                             "could not serialize access due to concurrent update: a transaction that committed "
                             "after this one's snapshot changed the row it would lock");
    if (!db->transaction) return DB_OK;
    m.table = t;
    m.position = position;
    m.mode = mode;
    if (ds_vec_push(&db->marks, &m) != DS_OK) return db_alloc_error(db);
    return DB_OK;
}

/* Whether owner's parked changes to the row keep its keys: a row it
 * updated without moving a key is held FOR NO KEY UPDATE, which FOR KEY
 * SHARE does not wait for. */
static int keeps_key(const void *owner, const db_table_t *t, size_t position)
{
    ds_vec_t *journal;
    size_t i, j;
    int found;
    journal = db_session_journal((db_session_t *)owner);
    found = 0;
    for (i = 0; journal && i < ds_vec_size(journal); i++) {
        const db_change_t *entry;
        entry = (const db_change_t *)ds_vec_at(journal, i);
        if (entry->table != t || (entry->kind != ST_UPDATE && entry->kind != ST_DELETE)) continue;
        for (j = 0; j < ds_vec_size((ds_vec_t *)&entry->items); j++) {
            const db_edit_t *edit;
            edit = (const db_edit_t *)ds_vec_at((ds_vec_t *)&entry->items, j);
            if (edit->position != position) continue;
            if (entry->kind == ST_DELETE || !db_unique_keys_kept(t, edit->before, edit->after)) return 0;
            found = 1;
        }
    }
    return found;
}

/* The other transaction a FOR KEY SHARE lock on the row waits for: one
 * whose locking clause holds it FOR UPDATE, or one that wrote it (locked,
 * or unlocked by an optimistic scheduler) and did not keep its keys. */
static const void *key_share_holder(db_t *db, const db_table_t *t, size_t position)
{
    row_lock_t key;
    const void *self, *holder;
    const void **written;
    size_t i, j, k;
    if (!db->parked || !db->row_locks_ready) return NULL;
    self = db->current_session ? (const void *)db->current_session : (const void *)db->home_session;
    key.table = t;
    key.position = position;
    holder = mark_conflict(db, &key, self, DB_ROW_KEY_SHARE);
    if (holder) return holder;
    written = (const void **)db_map_get(&db->row_locks, &key);
    if (written && *written != self) return keeps_key(*written, t, position) ? NULL : *written;
    for (i = 0; i < ds_vec_size(&db->loose_owners); i++) {
        const void *owner;
        ds_vec_t *journal;
        int wrote;
        owner = *(const void **)ds_vec_at(&db->loose_owners, i);
        if (owner == self) continue;
        journal = db_session_journal((db_session_t *)owner);
        wrote = 0;
        for (j = 0; !wrote && journal && j < ds_vec_size(journal); j++) {
            const db_change_t *entry;
            entry = (const db_change_t *)ds_vec_at(journal, j);
            if (entry->table != t || (entry->kind != ST_UPDATE && entry->kind != ST_DELETE)) continue;
            for (k = 0; !wrote && k < ds_vec_size((ds_vec_t *)&entry->items); k++)
                wrote = ((const db_edit_t *)ds_vec_at((ds_vec_t *)&entry->items, k))->position == position;
        }
        if (wrote && !keeps_key(owner, t, position)) return owner;
    }
    return NULL;
}

/* A foreign key check's FOR KEY SHARE lock on a row of t (reference.c):
 * the parent a referencing row needs, or a referencing row that stops a
 * parent's removal. Another's conflicting lock: DB_BUSY to wait,
 * db->lock_holder its owner. With keep, under the pessimistic scheduler,
 * the open transaction holds the lock until it ends: a parent's deletion,
 * or a change of its key, then waits for it. */
db_status_t db_key_share(db_t *db, const db_table_t *t, size_t position, int keep)
{
    const void *holder;
    row_mark_t m;
    size_t n;
    holder = key_share_holder(db, t, position);
    if (holder) {
        db->lock_holder = holder;
        return db_fail_state(db, "55P03", DB_BUSY, 0, "could not obtain lock on row: another transaction holds it");
    }
    if (!keep || !db->transaction || scheduler(db) != DB_CC_PESSIMISTIC) return DB_OK;
    n = ds_vec_size(&db->marks);
    if (n) {
        const row_mark_t *last;
        last = (const row_mark_t *)ds_vec_at(&db->marks, n - 1);
        if (last->table == t && last->position == position) return DB_OK;
    }
    m.table = t;
    m.position = position;
    m.mode = DB_ROW_KEY_SHARE;
    return ds_vec_push(&db->marks, &m) == DS_OK ? DB_OK : db_alloc_error(db);
}

/* A statement's changes against the parked transactions' locks and holds:
 * on a conflict they are undone, and DB_BUSY names the holder. */
db_status_t db_txn_conflicts(db_t *db, size_t mark)
{
    size_t i, j, k, rows, count;
    const void *holder, *self;
    hold_key_t *keys;
    if (!db->parked || !db->row_locks_ready) return DB_OK;
    self = db->current_session ? (const void *)db->current_session : (const void *)db->home_session;
    holder = NULL;
    /* Many rows beside many holds: the holds sorted by key first. */
    keys = NULL;
    count = 0;
    if (ds_vec_size(&db->key_holds) > 16) {
        for (i = mark, rows = 0; i < ds_vec_size(&db->journal); i++)
            rows += ds_vec_size((ds_vec_t *)&((const db_change_t *)ds_vec_at(&db->journal, i))->items);
        if (rows * ds_vec_size(&db->key_holds) > 1024) keys = hold_keys(db, &count);
    }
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
                held = (const void **)db_map_get(&db->row_locks, &key);
                if (held && *held != self) {
                    holder = *held;
                    heat_bump(db, entry->table, edit->position);
                }
                /* A row another's locking clause holds: an UPDATE that
                 * keeps the row's keys is a FOR NO KEY UPDATE. */
                if (!holder)
                    holder = mark_conflict(db, &key, self, entry->kind == ST_UPDATE &&
                                           db_unique_keys_kept(entry->table, edit->before, edit->after) ?
                                           DB_ROW_NO_KEY_UPDATE : DB_ROW_UPDATE);
                row = edit->after;
            }
            if (!row || holder || !holds_keys(entry->table)) continue;
            if (keys) {
                holder = key_holder(db, entry->table, row, self, keys, count);
                continue;
            }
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
    db_free(db, keys);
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
    case ST_SET_TRANSACTION: case ST_PREPARE: case ST_DEALLOCATE: case ST_DISCARD: case ST_SET_ZONE:
    case ST_DECLARE_CURSOR:
    case ST_OPEN_CURSOR: case ST_CLOSE_CURSOR: case ST_MOVE_CURSOR: case ST_SET_AUTHORIZATION: case ST_SET_SCHEMA:
    case ST_MAINTENANCE: case ST_COPY_OUT:
        return 1;
    case ST_VACUUM:
        /* Run again once its compaction finished (db_vacuum_resume), it
         * changes nothing. */
        return (stmt->vacuum_indexed & (DB_VACUUM_FINISHED | DB_VACUUM_CANCELLED)) != 0;
    default:
        return 0;
    }
}

/* A parked transaction's owner, for a statement that waits for them all. */
const void *db_txn_any_parked(db_t *db)
{
    return db->parked ? *(const void **)ds_vec_at(&db->parked_owners, 0) : NULL;
}

/* ---- snapshot isolation: REPEATABLE READ beside other sessions ----------
 *
 * A REPEATABLE READ transaction takes a snapshot at BEGIN (or SET
 * TRANSACTION): the number of commits so far. While snapshots are open,
 * each commit's journal stays, with its undo, in history (its serial the
 * commit's number) instead of being released. When a transaction with a
 * snapshot runs, the commits after its snapshot leave the tables (newest
 * first, as parking takes a transaction's changes out) before its own
 * changes return, so it reads the database as of its snapshot; when it
 * yields, they come back (in commit order) after its own changes left.
 * PostgreSQL's REPEATABLE READ, snapshot isolation:
 *
 * - First updater wins: a statement that updates or deletes a row one of
 *   those commits wrote fails with 40001. Foreign keys additionally check
 *   the parent version and conflicting child keys in history (reference.c).
 *   A transaction that has changed either side cannot park.
 * - COMMIT puts the transaction's changes on the latest rows: its changes
 *   leave, the later commits return, its changes come back checked (each
 *   row still the version it replaced, each key free), or it fails with
 *   40001 and rolls back.
 * - A commit history cannot take out (a schema change, TRUNCATE, rows
 *   on disk) dooms the open snapshots (40001 at their next statement), as
 *   does history past DB_HISTORY_ROWS rows (the snapshot too old).
 * - History no snapshot needs any more is released in commit order, as
 *   the commits would have released it. */

#define DB_HISTORY_ROWS 1048576

typedef struct history {
    unsigned long serial;
    ds_vec_t journal;
} history_t;

typedef struct snapshot {
    db_session_t *owner;
    unsigned long serial;
    unsigned long exported;         /* An exported snapshot's number, else 0. */
} snapshot_t;

/* The owner of exported snapshots (db_snapshot_export): no session. */
static char exports_owner;
#define EXPORTS ((db_session_t *)(void *)&exports_owner)
static unsigned long export_count;

static history_t *history_at(db_t *db, size_t i)
{
    return (history_t *)ds_vec_at(&db->history, i);
}

static db_status_t history_ready(db_t *db)
{
    if (db->history_ready) return DB_OK;
    ds_vec_init(&db->snapshots, sizeof(snapshot_t), &db->context);
    ds_vec_init(&db->history, sizeof(history_t), &db->context);
    db->history_ready = 1;
    return DB_OK;
}

static void hide_history(db_t *db);

db_status_t db_snapshot_take(db_t *db)
{
    snapshot_t s;
    if (db->snapshot_on) return DB_OK;
    (void)history_ready(db);
    s.owner = db->current_session;
    s.serial = db->commit_serial;
    s.exported = 0;
    /* SET TRANSACTION SNAPSHOT: an exported snapshot's serial instead. */
    if (db->paged && db->paged->snapshot_import) {
        s.serial = db->paged->snapshot_import - 1;
        db->paged->snapshot_import = 0;
    }
    if (ds_vec_push(&db->snapshots, &s) != DS_OK) return db_alloc_error(db);
    db->snapshot_on = 1;
    db->snapshot = s.serial;
    db->hidden = 0;
    /* An imported snapshot is older than now: the commits since leave the
     * tables before the first query reads them. */
    if (s.serial < db->commit_serial && db->transaction && !db->doomed) hide_history(db);
    return DB_OK;
}

static void release_history(db_t *db, history_t *h)
{
    size_t j;
    for (j = 0; j < ds_vec_size(&h->journal); j++) {
        db_change_t *entry;
        entry = (db_change_t *)ds_vec_at(&h->journal, j);
        if (entry->kind == ST_INSERT || entry->kind == ST_UPDATE || entry->kind == ST_DELETE)
            db->history_rows -= entry_rows(entry) <= db->history_rows ? entry_rows(entry) : db->history_rows;
        db_release_change(db, entry, 1);
    }
    ds_vec_destroy(&h->journal);
}

/* History the oldest open snapshot does not need, released in order. */
static void prune(db_t *db)
{
    unsigned long oldest;
    size_t i, keep, n;
    if (!db->history_ready) return;
    oldest = db->commit_serial;
    for (i = 0; i < ds_vec_size(&db->snapshots); i++)
        if (((snapshot_t *)ds_vec_at(&db->snapshots, i))->serial < oldest)
            oldest = ((snapshot_t *)ds_vec_at(&db->snapshots, i))->serial;
    n = ds_vec_size(&db->history);
    for (keep = 0; keep < n - db->hidden && history_at(db, keep)->serial <= oldest; keep++)
        release_history(db, history_at(db, keep));
    if (!keep) return;
    for (i = keep; i < n; i++) *history_at(db, i - keep) = *history_at(db, i);
    ds_vec_resize(&db->history, n - keep, NULL);
}

static void snapshot_remove(db_t *db, db_session_t *owner)
{
    size_t i, keep;
    if (!db->history_ready) return;
    for (i = keep = 0; i < ds_vec_size(&db->snapshots); i++) {
        snapshot_t *s;
        s = (snapshot_t *)ds_vec_at(&db->snapshots, i);
        if (s->owner == owner) continue;
        if (keep != i) *(snapshot_t *)ds_vec_at(&db->snapshots, keep) = *s;
        keep++;
    }
    ds_vec_resize(&db->snapshots, keep, NULL);
}

/* The snapshots of the other sessions' transactions end: each is doomed
 * (40001 at its next statement). */
static void doom_snapshots(db_t *db)
{
    size_t i;
    if (!db->history_ready) return;
    for (i = 0; i < ds_vec_size(&db->snapshots); i++) {
        snapshot_t *s;
        db_session_t *session;
        s = (snapshot_t *)ds_vec_at(&db->snapshots, i);
        if (s->owner == db->current_session || s->owner == EXPORTS) continue;
        session = s->owner ? s->owner : db->home_session;
        if (session) db_session_doom(db, session, DB_DOOM_SNAPSHOT);
    }
    for (i = 0; i < ds_vec_size(&db->snapshots);) {
        snapshot_t *s;
        s = (snapshot_t *)ds_vec_at(&db->snapshots, i);
        if (s->owner != db->current_session) snapshot_remove(db, s->owner);
        else i++;
    }
    prune(db);
}

static void hidden_rows_drop(db_t *db)
{
    if (db->hidden_rows_ready) db_map_destroy(&db->hidden_rows);
    db->hidden_rows_ready = 0;
}

static void note_hidden(db_t *db, const db_table_t *t, size_t position)
{
    row_lock_t key;
    char one;
    if (!db->hidden_rows_ready) return;
    key.table = t;
    key.position = position;
    one = 1;
    if (db_map_insert(&db->hidden_rows, &key, &one) == DS_ERR_ALLOC) {
        hidden_rows_drop(db);
        db_clear_error(db);
    }
}

/* The commits after the running transaction's snapshot leave the tables,
 * newest first; their rows noted for the first updater's check. */
static void hide_history(db_t *db)
{
    size_t i, k, j, n;
    if (!db->history_ready || !db->snapshot_on || db->hidden) return;
    n = ds_vec_size(&db->history);
    for (i = n; i > 0 && history_at(db, i - 1)->serial > db->snapshot; i--) continue;
    if (i == n) return;
    db->hidden_rows_ready = db_map_init_spec(&db->hidden_rows, DB_MAP_SPEC(DB_MAP_SWISS, 0, 0, 0),
                                             sizeof(row_lock_t), 1, lock_hash, lock_equal, NULL,
                                             &db->context) == DS_OK;
    if (!db->hidden_rows_ready) db_clear_error(db);
    for (k = n; k-- > i;) {
        history_t *h;
        h = history_at(db, k);
        for (j = ds_vec_size(&h->journal); j-- > 0;) {
            db_change_t *entry;
            size_t r;
            entry = (db_change_t *)ds_vec_at(&h->journal, j);
            hide_entry(db, entry);
            if (entry->kind == ST_INSERT)
                for (r = 0; r < entry_rows(entry); r++) note_hidden(db, entry->table, entry->first + r);
            else
                for (r = 0; r < ds_vec_size(&entry->items); r++)
                    note_hidden(db, entry->table, ((db_edit_t *)ds_vec_at(&entry->items, r))->position);
        }
    }
    db->hidden = n - i;
}

/* Back in commit order: the latest rows again. */
static void show_history(db_t *db)
{
    size_t k, j, n;
    if (!db->hidden) return;
    n = ds_vec_size(&db->history);
    for (k = n - db->hidden; k < n; k++) {
        history_t *h;
        h = history_at(db, k);
        for (j = 0; j < ds_vec_size(&h->journal); j++)
            if (show_entry(db, (db_change_t *)ds_vec_at(&h->journal, j)) != DB_OK) db_clear_error(db);
    }
    db->hidden = 0;
    hidden_rows_drop(db);
}

/* The journals history keeps, for evict.c to spare the rows they name. */
int db_history_spans(db_t *db, ds_vec_t *spans, int (*add)(ds_vec_t *, const ds_vec_t *))
{
    size_t i;
    if (!db->history_ready) return 1;
    for (i = 0; i < ds_vec_size(&db->history); i++)
        if (!add(spans, &history_at(db, i)->journal)) return 0;
    return 1;
}

/* Switching sessions: the leaving transaction (parked already) gives its
 * view back; the arriving one, before its changes return, takes its own. */
void db_snapshot_leave(db_t *db)
{
    show_history(db);
}

void db_snapshot_enter(db_t *db)
{
    if (db->transaction && db->snapshot_on && !db->doomed) hide_history(db);
}

/* The running transaction ends (committed or rolled back): its view and
 * snapshot go, and history no snapshot needs. */
void db_snapshot_end(db_t *db)
{
    show_history(db);
    if (db->snapshot_on) snapshot_remove(db, db->current_session);
    db->snapshot_on = 0;
    db->snapshot = 0;
    prune(db);
}

/* ---- exported snapshots (PostgreSQL's pg_export_snapshot, a slot's) ----
 *
 * A snapshot of now that no session holds: its history stays until it is
 * released, and a REPEATABLE READ or SERIALIZABLE transaction that has
 * read nothing takes it (SET TRANSACTION SNAPSHOT), reading as of then.
 * Its name, as PostgreSQL's look: the serial's halves and its number. */
db_status_t db_snapshot_export(db_t *db, char name[48])
{
    snapshot_t s;
    if (history_ready(db) != DB_OK) return db_alloc_error(db);
    s.owner = EXPORTS;
    s.serial = db->commit_serial;
    s.exported = ++export_count;
    if (ds_vec_push(&db->snapshots, &s) != DS_OK) return db_alloc_error(db);
    sprintf(name, "%08lX-%08lX-%lu", (s.serial >> 16) >> 16, s.serial & 0xFFFFFFFFUL, s.exported);
    return DB_OK;
}

/* Whether a snapshot is exported: a write then commits as a transaction,
 * its history kept, as beside a parked one (db.c). */
int db_snapshot_held(db_t *db)
{
    size_t i;
    if (!db->history_ready) return 0;
    for (i = 0; i < ds_vec_size(&db->snapshots); i++)
        if (((const snapshot_t *)ds_vec_at(&db->snapshots, i))->owner == EXPORTS) return 1;
    return 0;
}

/* Its serial and number from a name; 0 when it is not one. */
static int export_named(const char *name, unsigned long *serial, unsigned long *number)
{
    unsigned long high, low;
    char *end;
    size_t n;
    n = name ? strlen(name) : 0;
    if (n < 19 || name[8] != '-' || name[17] != '-' || strspn(name + 18, "0123456789") != n - 18 ||
        strspn(name, "0123456789ABCDEFabcdef") != 8 || strspn(name + 9, "0123456789ABCDEFabcdef") != 8)
        return 0;
    high = strtoul(name, &end, 16);
    if (end != name + 8) return 0;
    low = strtoul(name + 9, &end, 16);
    if (end != name + 17) return 0;
    *number = strtoul(name + 18, &end, 10);
    if (*end || !*number) return 0;
    *serial = ((high << 16) << 16) | low;
    return 1;
}

int db_snapshot_exported(db_t *db, const char *name, unsigned long *serial)
{
    unsigned long number, at;
    size_t i;
    if (!export_named(name, &at, &number)) return -1;
    if (!db->history_ready) return 0;
    for (i = 0; i < ds_vec_size(&db->snapshots); i++) {
        const snapshot_t *s;
        s = (const snapshot_t *)ds_vec_at(&db->snapshots, i);
        if (s->owner == EXPORTS && s->exported == number && s->serial == at) {
            *serial = at;
            return 1;
        }
    }
    return 0;
}

void db_snapshot_unexport(db_t *db, const char *name)
{
    unsigned long number, at;
    size_t i, keep;
    if (!db->history_ready || !export_named(name, &at, &number)) return;
    for (i = keep = 0; i < ds_vec_size(&db->snapshots); i++) {
        snapshot_t *s;
        s = (snapshot_t *)ds_vec_at(&db->snapshots, i);
        if (s->owner == EXPORTS && s->exported == number) continue;
        if (keep != i) *(snapshot_t *)ds_vec_at(&db->snapshots, keep) = *s;
        keep++;
    }
    ds_vec_resize(&db->snapshots, keep, NULL);
    prune(db);
}

/* A session freed with its transaction parked. */
void db_snapshot_forget(db_t *db, db_session_t *owner)
{
    snapshot_remove(db, owner);
    prune(db);
}

void db_snapshot_close(db_t *db)
{
    size_t i;
    if (!db->history_ready) return;
    show_history(db);
    for (i = 0; i < ds_vec_size(&db->history); i++) release_history(db, history_at(db, i));
    ds_vec_destroy(&db->history);
    ds_vec_destroy(&db->snapshots);
    db->history_ready = db->snapshot_on = 0;
    db->history_rows = 0;
}

static int history_entry(const db_change_t *entry)
{
    const db_table_t *t;
    t = entry->table;
    if (entry->kind != ST_INSERT && entry->kind != ST_UPDATE && entry->kind != ST_DELETE) return 0;
    if (!t || t->disk || t->detached || entry->unjournaled || t->info || t->view_text) return 0;
    return entry->kind != ST_INSERT || ds_vec_size((ds_vec_t *)&entry->items) == entry_rows(entry);
}

/* The committing transaction's journal: into history when another
 * session's snapshot may need it (its temporary tables' changes released
 * now); 1 when it took the journal, 0 to release it as before. */
int db_snapshot_keep(db_t *db, unsigned long serial)
{
    history_t h;
    size_t i, n, rows;
    int others;
    if (!db->history_ready) return 0;
    for (i = others = 0; i < ds_vec_size(&db->snapshots); i++)
        if (((snapshot_t *)ds_vec_at(&db->snapshots, i))->owner != db->current_session) others = 1;
    n = ds_vec_size(&db->journal);
    if (!others || !n) return 0;
    for (i = rows = 0; i < n; i++) {
        const db_change_t *entry;
        entry = (const db_change_t *)ds_vec_at(&db->journal, i);
        if (entry->table && entry->table->temporary) continue;
        if (!history_entry(entry)) {
            doom_snapshots(db);
            return 0;
        }
        rows += entry_rows(entry);
    }
    if (db->history_rows + rows > DB_HISTORY_ROWS) {
        doom_snapshots(db);
        return 0;
    }
    h.serial = serial;
    ds_vec_init(&h.journal, sizeof(db_change_t), &db->context);
    if (ds_vec_reserve(&h.journal, n) != DS_OK || ds_vec_reserve(&db->history, ds_vec_size(&db->history) + 1) != DS_OK) {
        ds_vec_destroy(&h.journal);
        db_clear_error(db);
        doom_snapshots(db);
        return 0;
    }
    for (i = 0; i < n; i++) {
        db_change_t *entry;
        entry = (db_change_t *)ds_vec_at(&db->journal, i);
        if (entry->table && entry->table->temporary) db_release_change(db, entry, 1);
        else (void)ds_vec_push(&h.journal, entry);
    }
    if (ds_vec_size(&h.journal)) {
        (void)ds_vec_push(&db->history, &h);
        db->history_rows += rows;
    } else ds_vec_destroy(&h.journal);
    ds_vec_clear(&db->journal);
    return 1;
}

/* Borrowed until this session gives up its view. Only the hidden suffix
 * belongs to commits newer than this snapshot. */
const ds_vec_t *db_snapshot_journal(db_t *db, size_t newest_first)
{
    if (newest_first >= db->hidden) return NULL;
    return &history_at(db, ds_vec_size(&db->history) - 1 - newest_first)->journal;
}

/* A slot visible to the snapshot cannot be an INSERT in the hidden
 * suffix. Use the existing hidden-row map for the common unchanged case.
 * The most recent edit has the current committed image (NULL on delete). */
const db_edit_t *db_snapshot_last_edit(db_t *db, const db_table_t *t, size_t position)
{
    const ds_vec_t *journal;
    size_t i, j, k;
    if (!db->hidden || !row_hidden(db, t, position)) return NULL;
    for (i = 0; (journal = db_snapshot_journal(db, i)) != NULL; i++)
        for (j = ds_vec_size((ds_vec_t *)journal); j-- > 0;) {
            const db_change_t *entry;
            entry = (const db_change_t *)ds_vec_at((ds_vec_t *)journal, j);
            if (entry->table != t || entry->kind == ST_INSERT) continue;
            for (k = ds_vec_size((ds_vec_t *)&entry->items); k-- > 0;) {
                const db_edit_t *edit;
                edit = (const db_edit_t *)ds_vec_at((ds_vec_t *)&entry->items, k);
                if (edit->position == position) return edit;
            }
        }
    return NULL;
}

static int row_hidden(db_t *db, const db_table_t *t, size_t position)
{
    size_t k, j, r, n;
    row_lock_t key;
    if (db->hidden_rows_ready) {
        key.table = t;
        key.position = position;
        return db_map_get(&db->hidden_rows, &key) != NULL;
    }
    n = ds_vec_size(&db->history);
    for (k = n - db->hidden; k < n; k++) {
        history_t *h;
        h = history_at(db, k);
        for (j = 0; j < ds_vec_size(&h->journal); j++) {
            const db_change_t *entry;
            entry = (const db_change_t *)ds_vec_at(&h->journal, j);
            if (entry->table != t) continue;
            if (entry->kind == ST_INSERT) {
                if (position >= entry->first && position < entry->first + entry_rows(entry)) return 1;
            } else
                for (r = 0; r < ds_vec_size((ds_vec_t *)&entry->items); r++)
                    if (((const db_edit_t *)ds_vec_at((ds_vec_t *)&entry->items, r))->position == position) return 1;
        }
    }
    return 0;
}

/* First updater wins: the statement's writes since mark against the rows
 * later commits wrote; 40001 (the statement undone) on one. */
db_status_t db_snapshot_conflicts(db_t *db, size_t mark)
{
    size_t i, j;
    int conflict;
    if (!db->hidden) return DB_OK;
    conflict = 0;
    for (i = mark; i < ds_vec_size(&db->journal) && !conflict; i++) {
        const db_change_t *entry;
        entry = (const db_change_t *)ds_vec_at(&db->journal, i);
        if (entry->kind != ST_INSERT && entry->kind != ST_UPDATE && entry->kind != ST_DELETE) continue;
        if (entry->kind == ST_INSERT) continue;
        for (j = 0; j < ds_vec_size((ds_vec_t *)&entry->items) && !conflict; j++)
            if (row_hidden(db, entry->table, ((const db_edit_t *)ds_vec_at((ds_vec_t *)&entry->items, j))->position))
                conflict = 1;
    }
    if (!conflict) return DB_OK;
    db_undo_to(db, mark);
    return db_fail_state(db, "40001", DB_CONSTRAINT, 0,
                         "could not serialize access due to concurrent update: a transaction that committed after "
                         "this one's snapshot wrote the row (REPEATABLE READ)");
}

/* COMMIT of a transaction whose view hides later commits: its changes
 * leave, the commits return, its changes come back on the latest rows,
 * each still fitting; else it rolls back and fails with 40001. */
db_status_t db_snapshot_rebase(db_t *db)
{
    size_t i, n;
    db_status_t status;
    if (!db->hidden) return DB_OK;
    n = ds_vec_size(&db->journal);
    for (i = 0; i < n; i++)
        if (!history_entry((const db_change_t *)ds_vec_at(&db->journal, i)) &&
            !(((const db_change_t *)ds_vec_at(&db->journal, i))->table &&
              ((const db_change_t *)ds_vec_at(&db->journal, i))->table->temporary))
            break;
    if (i < n) {
        /* Changes that cannot leave the tables: no rebase. */
        db_undo_to(db, 0);
        show_history(db);
        status = DB_CONSTRAINT;
    } else {
        for (i = n; i-- > 0;) hide_entry(db, (db_change_t *)ds_vec_at(&db->journal, i));
        show_history(db);
        status = DB_OK;
        for (i = 0; i < n && status == DB_OK; i++) {
            db_change_t *entry;
            entry = (db_change_t *)ds_vec_at(&db->journal, i);
            if ((entry->kind == ST_UPDATE || entry->kind == ST_DELETE) && !still_current(db, entry)) {
                status = DB_CONSTRAINT;
                i++;
                break;
            }
            status = show_entry(db, entry);
        }
        if (status == DB_OK) return DB_OK;
        for (i -= 1; i-- > 0;) hide_entry(db, (db_change_t *)ds_vec_at(&db->journal, i));
        db_txn_discard(db, &db->journal);
    }
    ds_vec_clear(&db->savepoints);
    db->transaction = 0;
    db->read_only = 0;
    db_settings_end(db, 0);
    return db_fail_state(db, "40001", DB_CONSTRAINT, 0,
                         "could not serialize access due to concurrent update: a transaction that committed after "
                         "this one's snapshot wrote what it wrote (REPEATABLE READ); it rolled back");
}
