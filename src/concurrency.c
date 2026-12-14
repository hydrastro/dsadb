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
 * that writes runs in one of its own, so it can be checked and undone.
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
            db_slot(entry->table, edit->position)->row != edit->before ||
            (db->row_locks_ready && db_map_get(&db->row_locks, &key))) {
            heat_bump(db, entry->table, edit->position);
            return 0;
        }
    }
    return 1;
}

db_status_t db_txn_unpark(db_t *db, const void *owner)
{
    size_t i, n;
    db_status_t status;
    if (db->row_locks_ready) parked_remove(db, owner);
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
