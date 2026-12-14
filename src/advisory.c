/* Advisory locks: PostgreSQL's pg_advisory_lock and the others.
 *
 * Locks on keys an application chooses (one bigint, or two integers: two
 * spaces, as PostgreSQL keeps them), exclusive or shared, held by a
 * session until it unlocks them or ends (session level) or until its
 * transaction ends (transaction level). A session's locks on one key stack
 * (it unlocks as many times as it locked) and never conflict with its own.
 * A lock another session holds makes pg_advisory_lock wait (DB_BUSY with
 * the holder: the server runs the statement again once the holder lets go,
 * and a cycle of waits is a deadlock, 40P01) and pg_try_advisory_lock
 * answer false. pg_locks lists them.
 *
 * Every change of a session's holds is logged, numbered, until its
 * transaction (or statement, outside one) ends: a statement that waits
 * takes back what it changed before the wait, as it runs again from the
 * start (SELECT pg_advisory_lock(id) FROM jobs locks each id once), and
 * ROLLBACK TO SAVEPOINT lets go of the transaction-level locks taken after
 * the savepoint, as PostgreSQL does; session-level locks outlive both, as
 * PostgreSQL's outlive a rollback. */
#include "internal.h"

#include <string.h>

enum {
    ADV_LOCK = 1, ADV_LOCK_SHARED, ADV_TRY, ADV_TRY_SHARED, ADV_UNLOCK, ADV_UNLOCK_SHARED, ADV_UNLOCK_ALL,
    ADV_XACT, ADV_XACT_SHARED, ADV_TRY_XACT, ADV_TRY_XACT_SHARED
};

static const struct { const char *name; int code; size_t lo, hi; } functions[] = {
    { "pg_advisory_lock", ADV_LOCK, 1, 2 }, { "pg_advisory_lock_shared", ADV_LOCK_SHARED, 1, 2 },
    { "pg_try_advisory_lock", ADV_TRY, 1, 2 }, { "pg_try_advisory_lock_shared", ADV_TRY_SHARED, 1, 2 },
    { "pg_advisory_unlock", ADV_UNLOCK, 1, 2 }, { "pg_advisory_unlock_shared", ADV_UNLOCK_SHARED, 1, 2 },
    { "pg_advisory_unlock_all", ADV_UNLOCK_ALL, 0, 0 },
    { "pg_advisory_xact_lock", ADV_XACT, 1, 2 }, { "pg_advisory_xact_lock_shared", ADV_XACT_SHARED, 1, 2 },
    { "pg_try_advisory_xact_lock", ADV_TRY_XACT, 1, 2 },
    { "pg_try_advisory_xact_lock_shared", ADV_TRY_XACT_SHARED, 1, 2 }
};

typedef struct advisory_hold {
    int space;                     /* 1: a bigint key; 2: two integers. */
    db_key_t key;                  /* space 1 */
    long first, second;            /* space 2 */
    const void *owner;             /* The session. */
    int shared;
    unsigned long session_count, xact_count;
} advisory_hold_t;

typedef struct advisory_key {
    int space;
    db_key_t key;
    long first, second;
} advisory_key_t;

typedef struct advisory_change {
    const void *owner;
    unsigned long serial;
    advisory_key_t key;
    int shared;
    long session_delta, xact_delta;  /* What the change added (negative: let go). */
} advisory_change_t;

int db_advisory_function(const char *name, size_t args)
{
    size_t i;
    for (i = 0; i < sizeof(functions) / sizeof(functions[0]); i++)
        if (!strcmp(functions[i].name, name) && args >= functions[i].lo && args <= functions[i].hi)
            return functions[i].code;
    return -1;
}

/* try and unlock answer true or false; the others return nothing (void). */
int db_advisory_type(int code)
{
    return code == ADV_TRY || code == ADV_TRY_SHARED || code == ADV_UNLOCK || code == ADV_UNLOCK_SHARED ||
           code == ADV_TRY_XACT || code == ADV_TRY_XACT_SHARED ? DB_BOOLEAN : DB_TEXT;
}

/* The running session; the handle's own is the handle. */
static const void *owner_of(const db_t *db)
{
    return db->current_session ? (const void *)db->current_session : (const void *)db;
}

static advisory_hold_t *hold_at(db_t *db, size_t i)
{
    return (advisory_hold_t *)ds_vec_at(&db->advisory, i);
}

static int same_key(const advisory_hold_t *h, const advisory_key_t *k)
{
    if (h->space != k->space) return 0;
    if (k->space == 1) return !memcmp(h->key.bytes, k->key.bytes, sizeof(k->key.bytes));
    return h->first == k->first && h->second == k->second;
}

static db_status_t key_of(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, advisory_key_t *k)
{
    memset(k, 0, sizeof(*k));
    if (ins->index == 1) {
        k->space = 1;
        if (!db_primary_key(&args[0], &k->key))
            return db_fail_state(s->db, "22003", DB_RANGE, 0, "an advisory lock's key is a bigint");
        return DB_OK;
    }
    if ((args[0].type != DB_INTEGER && !db_is_wide(args[0].type)) ||
        (args[1].type != DB_INTEGER && !db_is_wide(args[1].type)))
        return db_fail_state(s->db, "22003", DB_RANGE, 0, "an advisory lock's keys are two integers");
    k->space = 2;
    k->first = args[0].type == DB_INTEGER ? args[0].u.basic.integer : (long)db_to_double(&args[0]);
    k->second = args[1].type == DB_INTEGER ? args[1].u.basic.integer : (long)db_to_double(&args[1]);
    return DB_OK;
}

static void release_hold(db_t *db, size_t i)
{
    size_t n;
    n = ds_vec_size(&db->advisory);
    if (i + 1 < n) *hold_at(db, i) = *hold_at(db, n - 1);
    ds_vec_resize(&db->advisory, n - 1, NULL);
    db->advisory_releases++;
}

static advisory_key_t key_of_hold(const advisory_hold_t *h)
{
    advisory_key_t k;
    memset(&k, 0, sizeof(k));
    k.space = h->space;
    k.key = h->key;
    k.first = h->first;
    k.second = h->second;
    return k;
}

/* A change of the running session's holds, for taking back. */
static db_status_t note(db_t *db, const advisory_key_t *k, int shared, long session_delta, long xact_delta)
{
    advisory_change_t c;
    if (!db->advisory_log_ready) {
        ds_vec_init(&db->advisory_log, sizeof(advisory_change_t), &db->context);
        db->advisory_log_ready = 1;
    }
    memset(&c, 0, sizeof(c));
    c.owner = owner_of(db);
    c.serial = db->advisory_serial + 1;
    c.key = *k;
    c.shared = shared;
    c.session_delta = session_delta;
    c.xact_delta = xact_delta;
    if (ds_vec_push(&db->advisory_log, &c) != DS_OK) return db_alloc_error(db);
    db->advisory_serial++;
    return DB_OK;
}

static long moved_count(unsigned long count, long delta)
{
    long n;
    n = (long)count + delta;
    return n < 0 ? 0 : n;
}

/* owner's counts on a key in a mode moved by the deltas: a hold comes
 * when it had none, goes when both reach 0. */
static db_status_t adjust(db_t *db, const void *owner, const advisory_key_t *k, int shared, long session_delta,
                          long xact_delta)
{
    advisory_hold_t *h;
    size_t i, n;
    n = db->advisory_ready ? ds_vec_size(&db->advisory) : 0;
    for (i = 0; i < n; i++) {
        h = hold_at(db, i);
        if (h->owner == owner && h->shared == shared && same_key(h, k)) break;
    }
    if (i == n) {
        advisory_hold_t fresh;
        if (session_delta <= 0 && xact_delta <= 0) return DB_OK;
        memset(&fresh, 0, sizeof(fresh));
        fresh.space = k->space;
        fresh.key = k->key;
        fresh.first = k->first;
        fresh.second = k->second;
        fresh.owner = owner;
        fresh.shared = shared;
        if (!db->advisory_ready) {
            ds_vec_init(&db->advisory, sizeof(advisory_hold_t), &db->context);
            db->advisory_ready = 1;
        }
        if (ds_vec_push(&db->advisory, &fresh) != DS_OK) return db_alloc_error(db);
    }
    h = hold_at(db, i);
    h->session_count = (unsigned long)moved_count(h->session_count, session_delta);
    h->xact_count = (unsigned long)moved_count(h->xact_count, xact_delta);
    if (!h->session_count && !h->xact_count) release_hold(db, i);
    else if (session_delta < 0 || xact_delta < 0) db->advisory_releases++;
    return DB_OK;
}

/* The log without owner's changes (NULL: none) and without the empty. */
static void drop_changes(db_t *db, const void *owner)
{
    size_t i, kept, n;
    if (!db->advisory_log_ready) return;
    n = ds_vec_size(&db->advisory_log);
    for (i = kept = 0; i < n; i++) {
        advisory_change_t *c;
        c = (advisory_change_t *)ds_vec_at(&db->advisory_log, i);
        if ((owner && c->owner == owner) || (!c->session_delta && !c->xact_delta)) continue;
        if (kept != i) *(advisory_change_t *)ds_vec_at(&db->advisory_log, kept) = *c;
        kept++;
    }
    ds_vec_resize(&db->advisory_log, kept, NULL);
}

unsigned long db_advisory_serial(const db_t *db)
{
    return db->advisory_serial;
}

/* The running session's changes after serial taken back, newest first;
 * xact_only: its transaction-level ones (ROLLBACK TO). */
void db_advisory_undo(db_t *db, unsigned long serial, int xact_only)
{
    const void *self;
    size_t i;
    int any;
    if (!db->advisory_log_ready) return;
    self = owner_of(db);
    any = 0;
    for (i = ds_vec_size(&db->advisory_log); i-- > 0;) {
        advisory_change_t *c;
        c = (advisory_change_t *)ds_vec_at(&db->advisory_log, i);
        if (c->serial <= serial) break;
        if (c->owner != self) continue;
        (void)adjust(db, self, &c->key, c->shared, xact_only ? 0 : -c->session_delta, -c->xact_delta);
        if (!xact_only) c->session_delta = 0;
        c->xact_delta = 0;
        any = 1;
    }
    if (any) drop_changes(db, NULL);
}

/* A statement outside a transaction ended: nothing of it is taken back. */
void db_advisory_statement_end(db_t *db)
{
    if (!db->transaction && db->advisory_log_ready && ds_vec_size(&db->advisory_log))
        drop_changes(db, owner_of(db));
}

/* Another session holding the key in a mode that conflicts: its owner. */
static const void *conflict(db_t *db, const advisory_key_t *k, int shared, const void *self)
{
    size_t i;
    for (i = 0; i < ds_vec_size(&db->advisory); i++) {
        const advisory_hold_t *h;
        h = hold_at(db, i);
        if (h->owner != self && same_key(h, k) && (!shared || !h->shared)) return h->owner;
    }
    return NULL;
}

static db_status_t take(db_t *db, const advisory_key_t *k, int shared, int xact)
{
    db_status_t status;
    status = note(db, k, shared, xact ? 0 : 1, xact ? 1 : 0);
    if (status != DB_OK) return status;
    status = adjust(db, owner_of(db), k, shared, xact ? 0 : 1, xact ? 1 : 0);
    if (status != DB_OK) {
        ds_vec_resize(&db->advisory_log, ds_vec_size(&db->advisory_log) - 1, NULL);
        db->advisory_serial--;
    }
    return status;
}

static db_value_t boolean(int b)
{
    db_value_t v;
    db_value_clear(&v);
    v.type = DB_BOOLEAN;
    v.u.basic.integer = b != 0;
    return v;
}

db_status_t db_advisory_call(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    db_t *db;
    advisory_key_t k;
    const void *self, *holder;
    size_t i;
    int code, shared, xact, wait;
    db_status_t status;
    db = s->db;
    code = (int)ins->value.u.basic.integer;
    self = owner_of(db);
    db_value_clear(out);
    if (code == ADV_UNLOCK_ALL) {
        /* The session's session-level locks; its transaction's stay. */
        for (i = 0; db->advisory_ready && i < ds_vec_size(&db->advisory);) {
            advisory_hold_t *h;
            advisory_key_t held;
            h = hold_at(db, i);
            if (h->owner != self || !h->session_count) {
                i++;
                continue;
            }
            held = key_of_hold(h);
            status = note(db, &held, h->shared, -(long)h->session_count, 0);
            if (status != DB_OK) return status;
            h = hold_at(db, i);
            h->session_count = 0;
            if (!h->xact_count) release_hold(db, i);
            else {
                db->advisory_releases++;
                i++;
            }
        }
        return DB_OK;
    }
    status = key_of(s, ins, args, &k);
    if (status != DB_OK) return status;
    if (code == ADV_UNLOCK || code == ADV_UNLOCK_SHARED) {
        shared = code == ADV_UNLOCK_SHARED;
        for (i = 0; db->advisory_ready && i < ds_vec_size(&db->advisory); i++) {
            advisory_hold_t *h;
            h = hold_at(db, i);
            if (h->owner != self || h->shared != shared || !h->session_count || !same_key(h, &k)) continue;
            status = note(db, &k, shared, -1, 0);
            if (status != DB_OK) return status;
            h = hold_at(db, i);
            if (!--h->session_count && !h->xact_count) release_hold(db, i);
            else db->advisory_releases++;
            *out = boolean(1);
            return DB_OK;
        }
        *out = boolean(0);
        return DB_OK;
    }
    shared = code == ADV_LOCK_SHARED || code == ADV_TRY_SHARED || code == ADV_XACT_SHARED ||
             code == ADV_TRY_XACT_SHARED;
    xact = code >= ADV_XACT;
    wait = code == ADV_LOCK || code == ADV_LOCK_SHARED || code == ADV_XACT || code == ADV_XACT_SHARED;
    if (xact && !db->transaction) {
        /* Outside a transaction it would end at once: as PostgreSQL's,
         * taken and let go with the statement (no other runs meanwhile). */
        holder = db->advisory_ready ? conflict(db, &k, shared, self) : NULL;
        if (holder && wait) {
            db->lock_holder = holder;
            return db_fail_state(db, "55P03", DB_BUSY, 0, "could not obtain advisory lock: another session holds it");
        }
        if (!wait) *out = boolean(holder == NULL);
        return DB_OK;
    }
    holder = db->advisory_ready ? conflict(db, &k, shared, self) : NULL;
    if (holder) {
        if (!wait) {
            *out = boolean(0);
            return DB_OK;
        }
        db->lock_holder = holder;
        return db_fail_state(db, "55P03", DB_BUSY, 0, "could not obtain advisory lock: another session holds it");
    }
    status = take(db, &k, shared, xact);
    if (status != DB_OK) return status;
    if (!wait) *out = boolean(1);
    return DB_OK;
}

/* The running transaction ended: its transaction-level locks go. */
void db_advisory_end_transaction(db_t *db)
{
    const void *self;
    size_t i;
    if (!db->advisory_ready) return;
    self = owner_of(db);
    for (i = 0; i < ds_vec_size(&db->advisory);) {
        advisory_hold_t *h;
        h = hold_at(db, i);
        if (h->owner != self || !h->xact_count) {
            i++;
            continue;
        }
        h->xact_count = 0;
        if (!h->session_count) release_hold(db, i);
        else i++;
    }
    drop_changes(db, self);
}

/* A session that ends: all its locks go. */
void db_advisory_forget(db_t *db, const void *owner)
{
    size_t i;
    drop_changes(db, owner);
    if (!db->advisory_ready) return;
    for (i = 0; i < ds_vec_size(&db->advisory);)
        if (hold_at(db, i)->owner == owner) release_hold(db, i);
        else i++;
}

void db_advisory_close(db_t *db)
{
    if (db->advisory_ready) ds_vec_destroy(&db->advisory);
    db->advisory_ready = 0;
    if (db->advisory_log_ready) ds_vec_destroy(&db->advisory_log);
    db->advisory_log_ready = 0;
}

unsigned long db_advisory_releases(db_t *db)
{
    return db ? db->advisory_releases : 0;
}

/* pg_locks: an advisory lock's row, PostgreSQL's columns; 0 past the last. */
int db_advisory_lock_row(db_t *db, size_t i, long *pid, long *classid, long *objid, int *objsubid, int *shared)
{
    const advisory_hold_t *h;
    unsigned long hi, lo;
    size_t j;
    if (!db->advisory_ready || i >= ds_vec_size(&db->advisory)) return 0;
    h = hold_at(db, i);
    *pid = db_session_pid(db, (const db_session_t *)h->owner);
    *shared = h->shared;
    *objsubid = h->space;
    if (h->space == 2) {
        *classid = h->first;
        *objid = h->second;
        return 1;
    }
    for (j = 8, hi = lo = 0; j-- > 4;) hi = (hi << 8) | h->key.bytes[j];
    for (j = 4; j-- > 0;) lo = (lo << 8) | h->key.bytes[j];
    *classid = (long)hi;
    *objid = (long)lo;
    return 1;
}
