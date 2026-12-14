/* Serializable snapshot isolation: SERIALIZABLE beside other sessions.
 *
 * A SERIALIZABLE transaction reads the snapshot a REPEATABLE READ one
 * reads (concurrency.c: first updater wins, COMMIT onto the latest rows),
 * and what it reads and writes is watched, as PostgreSQL watches it
 * (Cahill, Roehm and Fekete's serializable snapshot isolation, with Ports
 * and Grittner's refinements):
 *
 * - What it reads it holds: a key (a primary key, unique key or whole
 *   index key a statement probed; a row a primary-key join probed) or a
 *   whole table (any other read). Past max_pred_locks_per_relation keys
 *   of one table, the table.
 * - What it writes it holds too: each row's keys before and after, under
 *   the table's INTEGER primary key, its unique keys and its indexes;
 *   past max_pred_locks_per_relation rows of one table, the table.
 * - Reading what a concurrent serializable transaction wrote, or writing
 *   what one read, is a read-write antidependency: an edge from the reader
 *   to the writer, which any equivalent serial order puts after the
 *   reader. Concurrent: both running, or one committed after the other
 *   began (the clock counts starts and commits).
 * - Every cycle of dependencies snapshot isolation allows has a pivot, a
 *   transaction with an edge in and an edge out to a transaction that
 *   committed first (Fekete et al.). COMMIT fails a transaction that is
 *   one (40001); a read that would make a committed transaction one, an
 *   edge to a transaction with an edge out to one that committed before
 *   it, dooms the reader. Write skew fails one of its two transactions.
 * - A committed transaction's holds and edges stay until every transaction
 *   concurrent with it has ended; a rolled back one's go at once.
 *
 * Only serializable transactions take part: what READ COMMITTED and
 * REPEATABLE READ transactions read and write is not watched (PostgreSQL's
 * way). An autocommit statement is serializable when
 * default_transaction_isolation says so and serializable transactions run.
 * serializable_isolation = exclusive keeps the old way instead: a
 * SERIALIZABLE transaction keeps the database until it ends. */
#include "internal.h"

#include <string.h>

#define SSI_TABLE 0UL                    /* A hold's list: the whole table. */
#define SSI_KEYS (1 + DB_MAX_UNIQUES + DB_MAX_INDEXES)

typedef struct ssi_key {
    const void *table;
    unsigned long list, hash;
} ssi_key_t;

typedef struct ssi_hold {
    unsigned char read, write;           /* Held for reading, for writing. */
    unsigned long reads, writes;         /* The table's entry: its keys held. */
} ssi_hold_t;

struct db_ssi_xact {
    unsigned long begin, commit;         /* The clock at its start, at its commit (0: running). */
    unsigned long earlier_out;           /* Committed: the first commit, before its own, of one it has an edge to. */
    db_session_t *owner;
    int pending;                         /* An autocommit read: it ends with its session's statement. */
    ds_vec_t ins, outs;                  /* db_ssi_xact_t *: its readers, the writers it read. */
    db_map_t holds;                      /* ssi_key_t -> ssi_hold_t */
};

static unsigned long key_hash(const void *key, void *user)
{
    const ssi_key_t *k;
    unsigned long h;
    (void)user;
    k = (const ssi_key_t *)key;
    h = ((unsigned long)(size_t)k->table * 0x9E3779B1UL) ^ (k->list * 0x85EBCA6BUL) ^ k->hash;
    h &= 0xFFFFFFFFUL;
    h ^= h >> 15;
    h = (h * 0x2C1B3C6DUL) & 0xFFFFFFFFUL;
    h ^= h >> 12;
    h = (h * 0x297A2D39UL) & 0xFFFFFFFFUL;
    h ^= h >> 15;
    return h;
}

static bool key_equal(const void *a, const void *b, void *user)
{
    const ssi_key_t *x, *y;
    (void)user;
    x = (const ssi_key_t *)a;
    y = (const ssi_key_t *)b;
    return x->table == y->table && x->list == y->list && x->hash == y->hash;
}

static db_ssi_xact_t *xact_at(const db_t *db, size_t i)
{
    return *(db_ssi_xact_t **)ds_vec_at((ds_vec_t *)&db->ssi_xacts, i);
}

static db_ssi_xact_t *edge_at(const ds_vec_t *v, size_t i)
{
    return *(db_ssi_xact_t **)ds_vec_at((ds_vec_t *)v, i);
}

const char *db_isolation_name(int level)
{
    return level <= 0 ? "read uncommitted" : level == 1 ? "read committed" :
           level == 2 ? "repeatable read" : "serializable";
}

/* SERIALIZABLE runs beside other sessions (not serializable_isolation =
 * exclusive). */
int db_ssi_wanted(const db_t *db)
{
    return db->settings[DB_SETTING_SERIALIZABLE_ISOLATION] == 0;
}

/* Serializable transactions other than the running one's. */
int db_ssi_others(const db_t *db)
{
    return db->ssi_ready && ds_vec_size((ds_vec_t *)&db->ssi_xacts) > (db->ssi ? 1u : 0u);
}

/* Tables whose rows other sessions share: not temporary, not a catalog
 * view, a view or a sequence. */
int db_ssi_table(const db_table_t *t)
{
    return t && !t->info && !t->temporary && !t->view_text && !t->sequence && !t->detached && !t->rows_in_blocks;
}

/* A key list's number from its columns; never SSI_TABLE or the primary
 * key's. */
unsigned long db_ssi_list(const size_t *columns, size_t count)
{
    unsigned long h;
    size_t i;
    h = 0x811C9DC5UL;
    for (i = 0; i < count; i++) h = ((h ^ (unsigned long)columns[i]) * 0x01000193UL) & 0xFFFFFFFFUL;
    h = ((h ^ (unsigned long)count) * 0x01000193UL) & 0xFFFFFFFFUL;
    return h < 2 ? h + 2 : h;
}

static unsigned long primary_hash(const db_key_t *key)
{
    unsigned long h;
    size_t i;
    h = 0x811C9DC5UL;
    for (i = 0; i < sizeof(key->bytes); i++) h = ((h ^ key->bytes[i]) * 0x01000193UL) & 0xFFFFFFFFUL;
    return h;
}

static db_status_t registry(db_t *db)
{
    if (!db->ssi_ready) {
        ds_vec_init(&db->ssi_xacts, sizeof(db_ssi_xact_t *), &db->context);
        ds_vec_init(&db->ssi_spare, sizeof(db_ssi_xact_t *), &db->context);
        db->ssi_ready = 1;
    }
    return DB_OK;
}

static void unlink_edge(ds_vec_t *v, const db_ssi_xact_t *x)
{
    size_t i, keep;
    for (i = keep = 0; i < ds_vec_size(v); i++) {
        db_ssi_xact_t *e;
        e = edge_at(v, i);
        if (e == x) continue;
        *(db_ssi_xact_t **)ds_vec_at(v, keep++) = e;
    }
    ds_vec_resize(v, keep, NULL);
}

#define SSI_SPARE 16                   /* Transactions' structures kept for the next ones. */

static void destroy(db_t *db, db_ssi_xact_t *x)
{
    ds_vec_destroy(&x->ins);
    ds_vec_destroy(&x->outs);
    db_map_destroy(&x->holds);
    db_free(db, x);
}

/* A transaction goes: rolled back, or no running one depends on it. Its
 * structures, emptied, wait for the next one (up to SSI_SPARE). */
static void drop(db_t *db, db_ssi_xact_t *x)
{
    size_t i, n;
    for (i = 0; i < ds_vec_size(&x->ins); i++) unlink_edge(&edge_at(&x->ins, i)->outs, x);
    for (i = 0; i < ds_vec_size(&x->outs); i++) unlink_edge(&edge_at(&x->outs, i)->ins, x);
    n = ds_vec_size(&db->ssi_xacts);
    for (i = 0; i < n; i++)
        if (xact_at(db, i) == x) {
            *(db_ssi_xact_t **)ds_vec_at(&db->ssi_xacts, i) = xact_at(db, n - 1);
            ds_vec_resize(&db->ssi_xacts, n - 1, NULL);
            break;
        }
    if (db->ssi == x) db->ssi = NULL;
    if (ds_vec_size(&db->ssi_spare) < SSI_SPARE && db_map_size(&x->holds) < 4096 &&
        ds_vec_push(&db->ssi_spare, &x) == DS_OK) {
        ds_vec_clear(&x->ins);
        ds_vec_clear(&x->outs);
        db_map_clear(&x->holds);
        return;
    }
    db_clear_error(db);
    destroy(db, x);
}

/* Committed transactions no running one began before: none can depend
 * on them now. */
static void prune(db_t *db)
{
    unsigned long oldest;
    size_t i;
    int running;
    if (!db->ssi_ready) return;
    oldest = 0;
    running = 0;
    for (i = 0; i < ds_vec_size(&db->ssi_xacts); i++) {
        db_ssi_xact_t *x;
        x = xact_at(db, i);
        if (x->commit) continue;
        if (!running || x->begin < oldest) oldest = x->begin;
        running = 1;
    }
    for (i = 0; i < ds_vec_size(&db->ssi_xacts);) {
        db_ssi_xact_t *x;
        x = xact_at(db, i);
        if (x->commit && (!running || x->commit < oldest)) drop(db, x);
        else i++;
    }
}

db_status_t db_ssi_begin(db_t *db, int pending)
{
    db_ssi_xact_t *x;
    if (db->ssi) return DB_OK;
    (void)registry(db);
    x = NULL;
    while (!x && ds_vec_size(&db->ssi_spare)) {
        ds_vec_pop(&db->ssi_spare, &x);
        /* Another predicate_lock_map since: its own map. */
        if (x->holds.spec != db->settings[DB_SETTING_PRED_LOCK_MAP]) {
            destroy(db, x);
            x = NULL;
        }
    }
    if (!x) {
        x = (db_ssi_xact_t *)db_alloc(db, sizeof(*x));
        if (!x) return db_alloc_error(db);
        memset(x, 0, sizeof(*x));
        if (db_map_init_spec(&x->holds, db->settings[DB_SETTING_PRED_LOCK_MAP], sizeof(ssi_key_t),
                             sizeof(ssi_hold_t), key_hash, key_equal, NULL, &db->context) != DS_OK) {
            db_free(db, x);
            return db_alloc_error(db);
        }
        ds_vec_init(&x->ins, sizeof(db_ssi_xact_t *), &db->context);
        ds_vec_init(&x->outs, sizeof(db_ssi_xact_t *), &db->context);
    }
    if (ds_vec_push(&db->ssi_xacts, &x) != DS_OK) {
        destroy(db, x);
        return db_alloc_error(db);
    }
    x->begin = ++db->ssi_clock;
    x->commit = x->earlier_out = 0;
    x->owner = db->current_session;
    x->pending = pending;
    db->ssi = x;
    return DB_OK;
}

/* The running transaction ends (db_settings_end): committed, it stays as
 * long as a running one may depend on it; rolled back, it goes. */
void db_ssi_end(db_t *db, int committed)
{
    db_ssi_xact_t *x;
    size_t i;
    db->ssi_doom = 0;
    x = db->ssi;
    if (!x) return;
    db->ssi = NULL;
    if (committed) {
        x->commit = ++db->ssi_clock;
        x->pending = 0;
        x->owner = NULL;
        for (i = 0; i < ds_vec_size(&x->outs); i++) {
            const db_ssi_xact_t *u;
            u = edge_at(&x->outs, i);
            if (u->commit && (!x->earlier_out || u->commit < x->earlier_out)) x->earlier_out = u->commit;
        }
    } else drop(db, x);
    prune(db);
}

/* An autocommit read's transaction ends with its statement: when the
 * session runs its next one or another session runs. */
void db_ssi_settle(db_t *db)
{
    if (db->ssi && db->ssi->pending && !db->transaction) db_ssi_end(db, 1);
}

/* A parked transaction's, when its session goes or it is doomed. */
void db_ssi_abort(db_t *db, db_ssi_xact_t *x)
{
    if (!x || !db->ssi_ready) return;
    drop(db, x);
    prune(db);
}

void db_ssi_close(db_t *db)
{
    db_ssi_xact_t *x;
    if (!db->ssi_ready) return;
    while (ds_vec_size(&db->ssi_xacts)) drop(db, xact_at(db, ds_vec_size(&db->ssi_xacts) - 1));
    while (ds_vec_size(&db->ssi_spare)) {
        ds_vec_pop(&db->ssi_spare, &x);
        destroy(db, x);
    }
    ds_vec_destroy(&db->ssi_spare);
    ds_vec_destroy(&db->ssi_xacts);
    db->ssi_ready = 0;
    db->ssi = NULL;
}

static int concurrent(const db_ssi_xact_t *me, const db_ssi_xact_t *other)
{
    return other != me && (!other->commit || other->commit > me->begin);
}

static const ssi_hold_t *held(const db_ssi_xact_t *x, const void *table, unsigned long list, unsigned long hash)
{
    ssi_key_t k;
    k.table = table;
    k.list = list;
    k.hash = hash;
    return (const ssi_hold_t *)db_map_get(&x->holds, &k);
}

/* The hold of x on the key, made if new (NULL: no memory, and the
 * running transaction cannot be watched: it is doomed). Pointers into the
 * map last until the next hold is made. */
static ssi_hold_t *take(db_t *db, db_ssi_xact_t *x, const void *table, unsigned long list, unsigned long hash)
{
    ssi_key_t k;
    ssi_hold_t *h;
    bool inserted;
    k.table = table;
    k.list = list;
    k.hash = hash;
    h = (ssi_hold_t *)db_map_emplace(&x->holds, &k, &inserted);
    if (!h) {
        db_clear_error(db);
        db->ssi_doom = 1;
        return NULL;
    }
    if (inserted) memset(h, 0, sizeof(*h));
    return h;
}

/* reader -rw-> writer; an edge that cannot be kept dooms the running
 * transaction, which cannot be watched without it. */
static void edge(db_t *db, db_ssi_xact_t *reader, db_ssi_xact_t *writer)
{
    size_t i;
    for (i = 0; i < ds_vec_size(&reader->outs); i++)
        if (edge_at(&reader->outs, i) == writer) return;
    if (ds_vec_push(&reader->outs, &writer) != DS_OK) {
        db_clear_error(db);
        db->ssi_doom = 1;
        return;
    }
    if (ds_vec_push(&writer->ins, &reader) != DS_OK) {
        ds_vec_pop(&reader->outs, NULL);
        db_clear_error(db);
        db->ssi_doom = 1;
    }
}

/* The running transaction read what u wrote. A committed u with an edge
 * out to one that committed before it would be a committed pivot: the
 * reader is doomed instead. */
static void read_edge(db_t *db, db_ssi_xact_t *me, db_ssi_xact_t *u)
{
    edge(db, me, u);
    if (u->commit && u->earlier_out) db->ssi_doom = 1;
}

static void read_whole(db_t *db, db_ssi_xact_t *me, const db_table_t *t)
{
    ssi_hold_t *h;
    size_t i;
    h = take(db, me, t, SSI_TABLE, 0);
    if (!h || h->read) return;
    h->read = 1;
    for (i = 0; i < ds_vec_size(&db->ssi_xacts); i++) {
        db_ssi_xact_t *u;
        const ssi_hold_t *w;
        u = xact_at(db, i);
        if (!concurrent(me, u)) continue;
        w = held(u, t, SSI_TABLE, 0);
        if (w && (w->write || w->writes)) read_edge(db, me, u);
    }
}

void db_ssi_read_table(db_t *db, const db_table_t *t)
{
    if (db->ssi && db_ssi_table(t)) read_whole(db, db->ssi, t);
}

void db_ssi_read_key(db_t *db, const db_table_t *t, unsigned long list, unsigned long hash)
{
    db_ssi_xact_t *me;
    ssi_hold_t *h;
    const ssi_hold_t *table;
    size_t i;
    me = db->ssi;
    if (!me || !db_ssi_table(t)) return;
    table = held(me, t, SSI_TABLE, 0);
    if (table && table->read) return;    /* The table is held. */
    h = take(db, me, t, list, hash);
    if (!h || h->read) return;
    h->read = 1;
    h = take(db, me, t, SSI_TABLE, 0);
    if (!h) return;
    if (++h->reads > (unsigned long)db->settings[DB_SETTING_PRED_LOCKS]) {
        read_whole(db, me, t);
        return;
    }
    for (i = 0; i < ds_vec_size(&db->ssi_xacts); i++) {
        db_ssi_xact_t *u;
        const ssi_hold_t *w;
        u = xact_at(db, i);
        if (!concurrent(me, u)) continue;
        w = held(u, t, list, hash);
        if (!(w && w->write)) {
            w = held(u, t, SSI_TABLE, 0);
            if (!(w && w->write)) continue;
        }
        read_edge(db, me, u);
    }
}

/* A primary-key probe of value: its key; a value no key equals reads no
 * row, and a NULL none. */
void db_ssi_read_primary(db_t *db, const db_table_t *t, const db_value_t *value)
{
    db_key_t key;
    if (!db->ssi || !db_ssi_table(t) || value->type == DB_NULL) return;
    if (t->primary == DB_NONE || t->disk || !db_primary_key(value, &key)) {
        db_ssi_read_table(db, t);
        return;
    }
    db_ssi_read_key(db, t, DB_SSI_PRIMARY, primary_hash(&key));
}

static int cells_hash(const db_value_t *row, const size_t *columns, size_t count, unsigned long *out)
{
    db_value_t cells[DB_MAX_COLUMNS];
    size_t k;
    for (k = 0; k < count; k++) {
        cells[k] = row[columns[k]];
        if (cells[k].type == DB_NULL) return 0;
    }
    *out = db_tuple_hash(cells, count);
    return 1;
}

/* A row's keys under the table's primary key, unique keys and indexes. */
static size_t row_keys(const db_table_t *t, const db_value_t *row, unsigned long *lists, unsigned long *hashes)
{
    size_t i, n;
    db_key_t key;
    n = 0;
    if (!row) return 0;
    if (t->primary != DB_NONE && db_primary_key(&row[t->primary], &key)) {
        lists[n] = DB_SSI_PRIMARY;
        hashes[n++] = primary_hash(&key);
    }
    for (i = 0; i < ds_vec_size((ds_vec_t *)&t->uniques) && n < SSI_KEYS; i++) {
        const db_unique_t *u;
        u = *(db_unique_t **)ds_vec_at((ds_vec_t *)&t->uniques, i);
        if (u->overlaps || u->collated) continue;
        if (cells_hash(row, u->columns, u->count, &hashes[n])) lists[n++] = db_ssi_list(u->columns, u->count);
    }
    for (i = 0; i < ds_vec_size((ds_vec_t *)&t->indexes) && n < SSI_KEYS; i++) {
        const db_index_t *ix;
        ix = *(db_index_t **)ds_vec_at((ds_vec_t *)&t->indexes, i);
        if (cells_hash(row, ix->columns, ix->count, &hashes[n])) lists[n++] = db_ssi_list(ix->columns, ix->count);
    }
    return n;
}

/* The running transaction wrote a row of t with these keys (or, n
 * DB_NONE, rows it cannot name: the table): concurrent readers of the
 * table or of a key come before it; then it holds them. */
static void write_keys(db_t *db, db_ssi_xact_t *me, const db_table_t *t, const unsigned long *lists,
                       const unsigned long *hashes, size_t n, int others)
{
    ssi_hold_t *h;
    size_t i, k, added;
    for (i = 0; others && i < ds_vec_size(&db->ssi_xacts); i++) {
        db_ssi_xact_t *r;
        const ssi_hold_t *rh;
        r = xact_at(db, i);
        if (!concurrent(me, r)) continue;
        rh = held(r, t, SSI_TABLE, 0);
        if (!rh || !(rh->read || rh->reads)) continue;
        if (rh->read || n == DB_NONE) {
            edge(db, r, me);
            continue;
        }
        for (k = 0; k < n; k++) {
            const ssi_hold_t *kh;
            kh = held(r, t, lists[k], hashes[k]);
            if (kh && kh->read) {
                edge(db, r, me);
                break;
            }
        }
    }
    h = take(db, me, t, SSI_TABLE, 0);
    if (!h || h->write) return;
    if (n == DB_NONE) {
        h->write = 1;
        return;
    }
    for (k = added = 0; k < n; k++) {
        h = take(db, me, t, lists[k], hashes[k]);
        if (!h) return;
        if (!h->write) {
            h->write = 1;
            added++;
        }
    }
    h = take(db, me, t, SSI_TABLE, 0);
    if (!h) return;
    h->writes += added;
    if (h->writes > (unsigned long)db->settings[DB_SETTING_PRED_LOCKS]) h->write = 1;
}

static size_t entry_rows(const db_change_t *entry)
{
    return entry->count ? entry->count : ds_vec_size((ds_vec_t *)&entry->items);
}

/* A concurrent transaction holds a read of t. */
static int read_by_others(const db_t *db, const db_ssi_xact_t *me, const db_table_t *t)
{
    size_t i;
    for (i = 0; i < ds_vec_size((ds_vec_t *)&db->ssi_xacts); i++) {
        const db_ssi_xact_t *r;
        const ssi_hold_t *h;
        r = xact_at(db, i);
        if (!concurrent(me, r)) continue;
        h = held(r, t, SSI_TABLE, 0);
        if (h && (h->read || h->reads)) return 1;
    }
    return 0;
}

static int table_written(const db_ssi_xact_t *me, const db_table_t *t)
{
    const ssi_hold_t *h;
    h = held(me, t, SSI_TABLE, 0);
    return h && h->write;
}

/* The rows the running statement wrote, from the journal past mark. Once
 * the table is held for writing and no concurrent transaction reads it,
 * its other rows need nothing. */
void db_ssi_writes(db_t *db, size_t mark)
{
    db_ssi_xact_t *me;
    unsigned long lists[2 * SSI_KEYS], hashes[2 * SSI_KEYS];
    size_t i, j, n;
    int readers;
    me = db->ssi;
    if (!me) return;
    for (i = mark; i < ds_vec_size(&db->journal); i++) {
        const db_change_t *entry;
        const db_table_t *t;
        entry = (const db_change_t *)ds_vec_at(&db->journal, i);
        if (entry->kind != ST_INSERT && entry->kind != ST_UPDATE && entry->kind != ST_DELETE) continue;
        t = entry->table;
        if (!db_ssi_table(t)) continue;
        readers = read_by_others(db, me, t);
        if (!readers && table_written(me, t)) continue;
        if (t->disk || entry->unjournaled ||
            (entry->kind == ST_INSERT && ds_vec_size((ds_vec_t *)&entry->items) != entry_rows(entry))) {
            write_keys(db, me, t, NULL, NULL, DB_NONE, readers);
            continue;
        }
        for (j = 0; j < ds_vec_size((ds_vec_t *)&entry->items); j++) {
            if (!readers && table_written(me, t)) break;
            if (entry->kind == ST_INSERT)
                n = row_keys(t, *(db_value_t **)ds_vec_at((ds_vec_t *)&entry->items, j), lists, hashes);
            else {
                const db_edit_t *edit;
                edit = (const db_edit_t *)ds_vec_at((ds_vec_t *)&entry->items, j);
                n = row_keys(t, edit->before, lists, hashes);
                if (entry->kind == ST_UPDATE) n += row_keys(t, edit->after, lists + n, hashes + n);
            }
            write_keys(db, me, t, lists, hashes, n, readers);
        }
    }
}

/* The running transaction ends with the statement's error: its changes
 * undone, rolled back. */
static db_status_t fail(db_t *db, const char *message)
{
    db_undo_to(db, 0);
    ds_vec_clear(&db->savepoints);
    db->transaction = 0;
    db->read_only = 0;
    db_settings_end(db, 0);
    return db_fail_state(db, "40001", DB_CONSTRAINT, 0, message);
}

/* COMMIT: a pivot, an edge in and an edge out to a transaction that
 * committed first, fails and rolls back. */
db_status_t db_ssi_precommit(db_t *db)
{
    db_ssi_xact_t *me;
    size_t i;
    me = db->ssi;
    if (!me) return DB_OK;
    if (db->ssi_doom)
        return fail(db, "could not serialize access due to read/write dependencies among transactions: it read "
                        "what a transaction that committed after it began wrote, and that one had read what "
                        "another that committed before it wrote (SERIALIZABLE); it rolled back");
    if (!ds_vec_size(&me->ins)) return DB_OK;
    for (i = 0; i < ds_vec_size(&me->outs); i++)
        if (edge_at(&me->outs, i)->commit)
            return fail(db, "could not serialize access due to read/write dependencies among transactions: a "
                            "concurrent transaction read what it wrote, and it read what one that committed "
                            "first wrote (SERIALIZABLE); it rolled back");
    return DB_OK;
}

/* A statement boundary: a read that doomed the running transaction
 * takes it out now (its changes undone; ROLLBACK ends it). DB_OK, or the
 * statement's error. */
db_status_t db_ssi_doomed(db_t *db)
{
    if (!db->ssi_doom) return DB_OK;
    db->ssi_doom = 0;
    if (!db->transaction) {
        if (db->ssi) {
            drop(db, db->ssi);
            prune(db);
        }
        return DB_OK;
    }
    db_undo_to(db, 0);
    ds_vec_clear(&db->savepoints);
    ds_vec_clear(&db->marks);
    if (db->ssi) {
        drop(db, db->ssi);
        prune(db);
    }
    db->doomed = DB_DOOM_SERIAL;
    return db_fail_state(db, "40001", DB_CONSTRAINT, 0,
                         "could not serialize access due to read/write dependencies among transactions: it read "
                         "what a transaction that committed after it began wrote, and that one had read what "
                         "another that committed before it wrote (SERIALIZABLE); the transaction must roll back");
}
