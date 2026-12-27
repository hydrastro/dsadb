/* Many threads of one program writing one database (db_pool_open): the
 * copies the server's engine threads use (reader.c), for an embedding
 * program's own threads. Each statement of a pool session runs on a copy
 * the thread takes for it, beside the other threads' statements: a read
 * there as on the database, seeing every commit made before it began; an
 * INSERT, UPDATE, DELETE or MERGE outside a transaction block there too,
 * its changed rows then applied to the database under the pool's lock
 * (writeset.c), or, when they moved on meanwhile, the statement run on
 * the database. Every other statement, and every statement of a session
 * in a transaction block, runs on the database under the lock, in the
 * session's own (db_session_use): blocks park between statements, as
 * the server's do, and a statement that needs a row a parked block holds
 * waits for that block's end (a cycle of waits fails one, 40P01).
 *
 * The copies follow the database through its change stream: each commit's
 * records queue in the pool, and a copy applies those it lacks when a
 * thread takes it. Sequences draw from the ranges the database shares
 * with the copies (sequence.c). */
#define _POSIX_C_SOURCE 200809L
#include "internal.h"

#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define POOL_STATEMENTS 32          /* A copy's prepared statements kept, by their text. */
#define POOL_COPIES_MAX 64

typedef struct pool_record {
    struct pool_record *next;
    db_stream_record_t r;           /* Its bytes the pool's. */
    int pending;                    /* Copies that have not applied it. */
} pool_record_t;

typedef struct pool_statement {
    char *sql;
    db_stmt_t *stmt;
} pool_statement_t;

typedef struct pool_copy {
    db_t *db;
    db_session_t *session;
    unsigned long applied;          /* The last record it applied. */
    int taken;
    pool_statement_t statements[POOL_STATEMENTS];
    size_t statement_next;
    unsigned char state[DB_SESSION_STATE_MAX];
    size_t state_size;              /* The session state it last took. */
} pool_copy_t;

struct db_pool_session {
    db_pool_t *pool;
    db_session_t *session;          /* Its session on the database. */
    db_pool_session_t *waits_for;   /* The session whose block it waits for. */
    int in_block;                   /* Its transaction is open. */
    unsigned char state[DB_SESSION_STATE_MAX];
    size_t state_size;
    int state_stale;                /* A statement on the database may have changed it. */
    db_pool_session_t *next;
};

struct db_pool {
    db_t *db;
    pthread_mutex_t lock;           /* The database, the records, the copies' list, the sessions. */
    pthread_cond_t changed;         /* A copy given back, a block ended, the database let go. */
    pthread_mutex_t ranges;         /* The sequences' ranges (sequence.c). */
    db_range_lock_t range_lock;
    pool_copy_t copies[POOL_COPIES_MAX];
    int count, alive;               /* The copies made, and those that follow the database. */
    int broken;                     /* A record could not queue: the copies stop answering. */
    pool_record_t *records, **records_tail;
    unsigned long queued;           /* Records some copy has not applied yet. */
    unsigned long serial;           /* The last record queued. */
    db_stream_fn chained_fn;        /* The change stream's consumer before the pool. */
    void *chained_user;
    db_pool_session_t *owner;       /* A session whose block cannot park: the database is its. */
    db_pool_session_t *sessions;
    unsigned long ends;             /* Blocks ended, counted: a waiting statement runs again. */
    int writes;                     /* Writes may run on the copies. */
    db_pool_stats_t stats;
};

static void range_lock(void *user)
{
    pthread_mutex_lock((pthread_mutex_t *)user);
}

static void range_unlock(void *user)
{
    pthread_mutex_unlock((pthread_mutex_t *)user);
}

/* A commit's records (the lock held: only a statement on the database
 * commits): queued for the copies, then the consumer before the pool. */
static void pool_feed(void *user, const db_stream_record_t *record)
{
    db_pool_t *pool;
    pool_record_t *r;
    pool = (db_pool_t *)user;
    r = (pool_record_t *)calloc(1, sizeof(*r));
    if (r) r->r.bytes = (const unsigned char *)malloc(record->size ? record->size : 1);
    if (!r || !r->r.bytes) {
        /* Out of memory: the copies cannot follow, and stop answering. */
        free(r);
        pool->broken = 1;
    } else {
        r->r.kind = record->kind;
        r->r.serial = record->serial;
        r->r.seconds = record->seconds;
        r->r.micros = record->micros;
        r->r.size = record->size;
        if (record->size) memcpy((void *)r->r.bytes, record->bytes, record->size);
        r->pending = pool->alive;
        *pool->records_tail = r;
        pool->records_tail = &r->next;
        pool->queued++;
        pool->serial = record->serial;
    }
    if (pool->chained_fn) pool->chained_fn(pool->chained_user, record);
}

/* The records every copy applied go (the lock held). */
static void prune(db_pool_t *pool)
{
    while (pool->records && pool->records->pending <= 0) {
        pool_record_t *r;
        r = pool->records;
        pool->records = r->next;
        free((void *)r->r.bytes);
        free(r);
        pool->queued--;
    }
    if (!pool->records) pool->records_tail = &pool->records;
}

static void forget_statements(pool_copy_t *copy)
{
    size_t i;
    for (i = 0; i < POOL_STATEMENTS; i++) {
        if (copy->statements[i].stmt) db_finalize(copy->statements[i].stmt);
        free(copy->statements[i].sql);
        copy->statements[i].stmt = NULL;
        copy->statements[i].sql = NULL;
    }
}

/* A copy applies the records it lacks (taken: the thread's own). 0 when
 * one did not apply: the copy is out of the pool from then on. */
static int catch_up(db_pool_t *pool, pool_copy_t *copy)
{
    pool_record_t *r, *first;
    unsigned long upto;
    int ok;
    pthread_mutex_lock(&pool->lock);
    for (first = pool->records; first && first->r.serial <= copy->applied; first = first->next) continue;
    upto = pool->serial;
    pthread_mutex_unlock(&pool->lock);
    ok = 1;
    /* The records are not freed while this copy has not applied them, and
     * only the last one queued (upto) gains a next meanwhile. */
    for (r = first; r && ok && r->r.serial <= upto;) {
        if (db_stream_apply(copy->db, &r->r) != DB_OK) ok = 0;
        else copy->applied = r->r.serial;
        if (r->r.serial >= upto) break;
        r = r->next;
    }
    pthread_mutex_lock(&pool->lock);
    for (r = first; r && r->r.serial <= copy->applied; r = r->next) r->pending--;
    prune(pool);
    pthread_mutex_unlock(&pool->lock);
    return ok;
}

/* A free copy for the thread: the one furthest along, or, once many
 * records wait for some copy, the one furthest behind, so that no copy
 * keeps them queued for long. NULL when none answers (a copy that could
 * not follow left). */
static pool_copy_t *take_copy(db_pool_t *pool)
{
    pool_copy_t *best;
    int k, any, behind;
    pthread_mutex_lock(&pool->lock);
    for (;;) {
        best = NULL;
        any = 0;
        behind = pool->queued > 64;
        for (k = 0; k < pool->count && !pool->broken; k++) {
            pool_copy_t *copy;
            copy = &pool->copies[k];
            if (!copy->db) continue;
            any = 1;
            if (!copy->taken && (!best || (behind ? copy->applied < best->applied : copy->applied > best->applied)))
                best = copy;
        }
        if (best || !any) break;
        pthread_cond_wait(&pool->changed, &pool->lock);
    }
    if (best) best->taken = 1;
    pthread_mutex_unlock(&pool->lock);
    return best;
}

static void give_copy(db_pool_t *pool, pool_copy_t *copy)
{
    pthread_mutex_lock(&pool->lock);
    copy->taken = 0;
    pthread_cond_broadcast(&pool->changed);
    pthread_mutex_unlock(&pool->lock);
}

/* A copy that could not follow leaves the pool (taken: the thread's). */
static void drop_copy(db_pool_t *pool, pool_copy_t *copy)
{
    pool_record_t *r;
    forget_statements(copy);
    pthread_mutex_lock(&pool->lock);
    for (r = pool->records; r; r = r->next)
        if (r->r.serial > copy->applied) r->pending--;
    prune(pool);
    pthread_mutex_unlock(&pool->lock);
    if (copy->session) {
        (void)db_session_use(copy->db, NULL);
        (void)db_session_free(copy->db, copy->session);
    }
    db_close(copy->db);
    pthread_mutex_lock(&pool->lock);
    copy->db = NULL;
    copy->session = NULL;
    copy->taken = 0;
    pool->alive--;
    pthread_cond_broadcast(&pool->changed);
    pthread_mutex_unlock(&pool->lock);
}

static void count(db_pool_t *pool, unsigned long *field)
{
    pthread_mutex_lock(&pool->lock);
    (*field)++;
    pthread_mutex_unlock(&pool->lock);
}

/* The copy's statement of this text, prepared once. */
static db_stmt_t *copy_statement(pool_copy_t *copy, const char *sql)
{
    size_t i;
    db_stmt_t *stmt;
    pool_statement_t *slot;
    for (i = 0; i < POOL_STATEMENTS; i++) {
        slot = &copy->statements[i];
        if (slot->sql && !strcmp(slot->sql, sql)) {
            if (!db_stale(slot->stmt)) return slot->stmt;
            db_finalize(slot->stmt);
            free(slot->sql);
            slot->stmt = NULL;
            slot->sql = NULL;
            break;
        }
    }
    if (db_prepare(copy->db, sql, &stmt) != DB_OK) return NULL;
    slot = &copy->statements[copy->statement_next];
    copy->statement_next = (copy->statement_next + 1) % POOL_STATEMENTS;
    if (slot->stmt) db_finalize(slot->stmt);
    free(slot->sql);
    slot->sql = (char *)malloc(strlen(sql) + 1);
    if (!slot->sql) {
        slot->stmt = NULL;
        db_finalize(stmt);
        return NULL;
    }
    strcpy(slot->sql, sql);
    slot->stmt = stmt;
    return stmt;
}

/* The statement's first word, lowered: what kind it is. */
static void first_word(const char *sql, char *out, size_t room)
{
    size_t n;
    for (;;) {
        while (isspace((unsigned char)*sql) || *sql == '(') sql++;
        if (sql[0] == '-' && sql[1] == '-') {
            while (*sql && *sql != '\n') sql++;
            continue;
        }
        if (sql[0] == '/' && sql[1] == '*') {
            const char *end;
            end = strstr(sql + 2, "*/");
            sql = end ? end + 2 : sql + strlen(sql);
            continue;
        }
        break;
    }
    for (n = 0; n + 1 < room && isalpha((unsigned char)sql[n]); n++) out[n] = (char)tolower((unsigned char)sql[n]);
    out[n] = '\0';
}

/* The session in use on the database, the lock held; 0 when it waits
 * for a block that holds the database (owner), the lock let go. */
static db_status_t use_session(db_pool_t *pool, db_pool_session_t *s)
{
    while (pool->owner && pool->owner != s) pthread_cond_wait(&pool->changed, &pool->lock);
    if (pool->owner == s) return DB_OK;
    return db_session_use(pool->db, s->session);
}

/* A block ended (the lock held): no one waits for it any more, before
 * the waiting wake (a wait on it would read as a cycle of waits). */
static void block_ended(db_pool_t *pool, db_pool_session_t *s)
{
    db_pool_session_t *other;
    for (other = pool->sessions; other; other = other->next)
        if (other->waits_for == s) other->waits_for = NULL;
    pool->ends++;
    pthread_cond_broadcast(&pool->changed);
}

/* After a statement on the database: the session parks, or, when its
 * block cannot, keeps the database (the lock held). */
static void let_go(db_pool_t *pool, db_pool_session_t *s)
{
    int open;
    open = db_in_transaction(pool->db);
    if (db_session_use(pool->db, NULL) != DB_OK) {
        db_clear_error(pool->db);
        pool->owner = s;
        s->in_block = 1;
        return;
    }
    pool->owner = NULL;
    /* A block ended: the statements waiting for it run again. */
    if (s->in_block && !open) block_ended(pool, s);
    s->in_block = open;
    if (!open) pthread_cond_broadcast(&pool->changed);
}

/* The session that holds what a statement waits for (the lock held). */
static db_pool_session_t *holder_of(db_pool_t *pool, db_session_t *holder)
{
    db_pool_session_t *s;
    for (s = pool->sessions; s; s = s->next)
        if (s->session == holder) return s;
    return NULL;
}

static void copy_error(db_t *from, db_error_t *to)
{
    const db_error_t *e;
    e = db_last_error(from);
    if (e) *to = *e;
}

/* The statement on the database, in the session's own: its rows to rows,
 * the lock held throughout. A statement that waits for a parked block
 * runs again once a block ends; a cycle of waits fails it (40P01). */
static db_status_t run_on_database(db_pool_session_t *s, const char *sql, db_pool_bind_fn bind, db_pool_rows_fn rows,
                                   void *user, db_error_t *error)
{
    db_pool_t *pool;
    db_stmt_t *stmt;
    db_status_t status;
    const db_batch_t *batch;
    pool = s->pool;
    pthread_mutex_lock(&pool->lock);
    for (;;) {
        unsigned long ends;
        db_pool_session_t *holder, *at;
        status = use_session(pool, s);
        if (status != DB_OK) {
            copy_error(pool->db, error);
            db_clear_error(pool->db);
            break;
        }
        stmt = NULL;
        status = db_prepare(pool->db, sql, &stmt);
        if (status == DB_OK && bind && bind(user, stmt) != 0) status = DB_CANCELLED;
        if (status == DB_OK) status = db_execute(stmt);
        if (status == DB_OK && db_column_count(stmt)) {
            do {
                while ((status = db_next(stmt, &batch)) == DB_ROW)
                    if (rows && rows(user, stmt, batch) != 0) {
                        status = DB_CANCELLED;
                        break;
                    }
                if (status == DB_DONE) status = DB_OK;
            } while (status == DB_OK && db_next_result(stmt) == DB_OK);
        }
        if (status == DB_CANCELLED) {
            error->code = DB_CANCELLED;
            strcpy(error->sqlstate, "57014");
            strcpy(error->message, "the caller stopped the statement");
        } else if (status != DB_OK) copy_error(pool->db, error);
        holder = status == DB_BUSY && !strcmp(error->sqlstate, "55P03") ? holder_of(pool, db_lock_holder(pool->db))
                                                                          : NULL;
        if (stmt) db_finalize(stmt);
        db_clear_error(pool->db);
        s->state_stale = 1;
        pool->stats.database++;
        let_go(pool, s);
        if (!holder || holder == s) break;
        /* It waits for the holder's block, unless that waits back. */
        for (at = holder; at && at != s; at = at->waits_for) continue;
        if (at == s) {
            error->code = DB_BUSY;
            strcpy(error->sqlstate, "40P01");
            strcpy(error->message, "deadlock detected: two blocks wait for each other's rows");
            status = DB_BUSY;
            break;
        }
        s->waits_for = holder;
        pool->stats.waits++;
        ends = pool->ends;
        while (pool->ends == ends) pthread_cond_wait(&pool->changed, &pool->lock);
        s->waits_for = NULL;
    }
    pthread_mutex_unlock(&pool->lock);
    return status;
}

/* The session's state for a copy (settings, schema, role), saved again
 * when a statement on the database may have changed it. */
static db_status_t session_state(db_pool_session_t *s)
{
    db_pool_t *pool;
    db_status_t status;
    if (!s->state_stale) return DB_OK;
    pool = s->pool;
    pthread_mutex_lock(&pool->lock);
    status = use_session(pool, s);
    if (status == DB_OK) status = db_session_state_save(pool->db, s->state, sizeof(s->state), &s->state_size);
    db_clear_error(pool->db);
    let_go(pool, s);
    pthread_mutex_unlock(&pool->lock);
    if (status == DB_OK) s->state_stale = 0;
    return status;
}

typedef struct wanted {
    char names[8][256];
    int has[8], count;
} wanted_t;

static void note_wanted(void *user, const char *name, int has)
{
    wanted_t *w;
    w = (wanted_t *)user;
    if (w->count >= 8 || strlen(name) >= sizeof(w->names[0])) return;
    strcpy(w->names[w->count], name);
    w->has[w->count++] = has;
}

/* The ranges the copy's write found missing or low: filled on the
 * database (the lock held), and taken by the copy when it had none. */
static void grant_ranges(db_pool_t *pool, pool_copy_t *copy, const wanted_t *w)
{
    int i;
    for (i = 0; i < w->count; i++) {
        db_sequence_range_t *range;
        range = NULL;
        pthread_mutex_lock(&pool->lock);
        if (db_sequence_range(pool->db, w->names[i], 64, 4096, &pool->range_lock, w->has[i] ? NULL : &range) !=
            DB_OK)
            db_clear_error(pool->db);
        pthread_mutex_unlock(&pool->lock);
        if (range) (void)db_reader_range(copy->db, w->names[i], range);
    }
}

/* On a copy: 1 when it answered (status, error and the rows its own), 0
 * when the database is to run the statement (no row reached rows). */
static int run_on_copy(db_pool_session_t *s, const char *sql, int write, db_pool_bind_fn bind, db_pool_rows_fn rows,
                       void *user, db_status_t *out, db_error_t *error)
{
    db_pool_t *pool;
    pool_copy_t *copy;
    db_stmt_t *stmt;
    db_status_t status;
    const db_batch_t *batch;
    unsigned char *set;
    size_t size;
    unsigned long schema, generation;
    int answered, delivered, applied;
    wanted_t wanted;
    pool = s->pool;
    if (session_state(s) != DB_OK) return 0;
    copy = take_copy(pool);
    if (!copy) return 0;
    if (!catch_up(pool, copy)) {
        drop_copy(pool, copy);
        return 0;
    }
    pthread_mutex_lock(&pool->lock);
    schema = db_schema_serial(pool->db);
    generation = db_store_generation(pool->db);
    pthread_mutex_unlock(&pool->lock);
    /* Another session's state: the statements prepared under the last
     * one may name other objects. */
    if (copy->state_size != s->state_size || memcmp(copy->state, s->state, s->state_size)) {
        forget_statements(copy);
        if (db_session_state_load(copy->db, s->state, s->state_size) != DB_OK) {
            db_clear_error(copy->db);
            give_copy(pool, copy);
            return 0;
        }
        memcpy(copy->state, s->state, s->state_size);
        copy->state_size = s->state_size;
    }
    answered = delivered = 0;
    set = NULL;
    size = 0;
    memset(&wanted, 0, sizeof(wanted));
    if (write && db_reader_write_begin(copy->db) != DB_OK) {
        db_clear_error(copy->db);
        give_copy(pool, copy);
        return 0;
    }
    stmt = copy_statement(copy, sql);
    status = stmt ? DB_OK : DB_ERROR;
    if (status == DB_OK && bind && bind(user, stmt) != 0) status = DB_CANCELLED;
    if (status == DB_OK) status = db_execute(stmt);
    if (!write && status == DB_OK) {
        /* A read: its rows as they come; a failure after one came is the
         * statement's own (the database would give the rows again). */
        if (db_column_count(stmt))
            while ((status = db_next(stmt, &batch)) == DB_ROW) {
                delivered = 1;
                if (rows && rows(user, stmt, batch) != 0) {
                    status = DB_CANCELLED;
                    break;
                }
            }
        if (status == DB_DONE) status = DB_OK;
        answered = status == DB_OK || delivered;
    } else if (write && status == DB_OK) {
        if (db_reader_write_capture(copy->db, &set, &size) != DB_OK) status = DB_STATE;
    }
    applied = 0;
    if (write && status == DB_OK) {
        applied = 1;
        if (set) {
            /* The rows applied to the database in the session's own, as its
             * commit: unless they moved on, or the schema did. */
            pthread_mutex_lock(&pool->lock);
            applied = 0;
            if (use_session(pool, s) == DB_OK && schema == db_schema_serial(pool->db) &&
                generation == db_store_generation(pool->db) &&
                db_writeset_apply(pool->db, set, size, &applied) != DB_OK)
                applied = 0;
            db_clear_error(pool->db);
            let_go(pool, s);
            pthread_mutex_unlock(&pool->lock);
        }
    }
    if (write) {
        /* Values drawn for a statement the database runs instead go back. */
        if (!applied) db_reader_write_undraw(copy->db);
        (void)db_reader_ranges_wanted(copy->db, note_wanted, &wanted);
    }
    if (write && status == DB_OK) {
        if (applied) {
            answered = 1;
            if (db_column_count(stmt))
                while ((status = db_next(stmt, &batch)) == DB_ROW)
                    if (rows && rows(user, stmt, batch) != 0) {
                        status = DB_CANCELLED;
                        break;
                    }
            if (status == DB_DONE) status = DB_OK;
            if (set) count(pool, &pool->stats.applied);
        } else count(pool, &pool->stats.rerun);
    }
    if (answered && status != DB_OK) {
        if (status == DB_CANCELLED) {
            error->code = DB_CANCELLED;
            strcpy(error->sqlstate, "57014");
            strcpy(error->message, "the caller stopped the statement");
        } else copy_error(copy->db, error);
    }
    if (stmt) db_reset(stmt);
    db_clear_error(copy->db);
    if (write) db_reader_write_end(copy->db);
    free(set);
    if (wanted.count) grant_ranges(pool, copy, &wanted);
    if (answered && !write) count(pool, &pool->stats.reads);
    give_copy(pool, copy);
    *out = status;
    return answered;
}

db_status_t db_pool_run(db_pool_session_t *s, const char *sql, db_pool_bind_fn bind, db_pool_rows_fn rows, void *user,
                        db_error_t *error)
{
    db_pool_t *pool;
    db_error_t ignored;
    db_status_t status;
    char word[16];
    int kind;
    if (!s || !sql) return DB_ERROR;
    if (!error) error = &ignored;
    memset(error, 0, sizeof(*error));
    strcpy(error->sqlstate, "00000");
    pool = s->pool;
    first_word(sql, word, sizeof(word));
    /* 1: a read; 2: a write; 0: the database's. */
    kind = !strcmp(word, "select") || !strcmp(word, "with") || !strcmp(word, "values") || !strcmp(word, "table") ? 1 :
           pool->writes && (!strcmp(word, "insert") || !strcmp(word, "update") || !strcmp(word, "delete") ||
                            !strcmp(word, "merge")) ? 2 : 0;
    if (kind && !s->in_block && run_on_copy(s, sql, kind == 2, bind, rows, user, &status, error)) return status;
    memset(error, 0, sizeof(*error));
    strcpy(error->sqlstate, "00000");
    return run_on_database(s, sql, bind, rows, user, error);
}

db_status_t db_pool_open(db_t *db, int copies, db_pool_t **out)
{
    db_pool_t *pool;
    char path[1100];
    const char *directory;
    unsigned long serial;
    unsigned char home[DB_SESSION_STATE_MAX];
    size_t home_size;
    db_status_t status;
    int k;
    if (!db || !out) return DB_ERROR;
    *out = NULL;
    db_clear_error(db);
    directory = db_live_path(db);
    if (!directory || db->reader_copy || db->read_store || db->standby || db->transaction)
        return db_fail(db, DB_STATE, 0, "a pool needs a live database, outside a transaction");
    if (copies < 1 || copies > POOL_COPIES_MAX) return db_fail(db, DB_RANGE, 0, "a pool takes 1 to 64 copies");
    if (strlen(directory) > 1000) return db_fail(db, DB_RANGE, 0, "the database's path is too long");
    pool = (db_pool_t *)calloc(1, sizeof(*pool));
    if (!pool) return db_alloc_error(db);
    pool->db = db;
    pool->records_tail = &pool->records;
    pthread_mutex_init(&pool->lock, NULL);
    pthread_cond_init(&pool->changed, NULL);
    pthread_mutex_init(&pool->ranges, NULL);
    pool->range_lock.lock = range_lock;
    pool->range_lock.unlock = range_unlock;
    pool->range_lock.user = &pool->ranges;
    pool->writes = db_writes_offloadable(db);
    /* The copies open a snapshot, its rows numbered as the store's are:
     * deleted rows' slots go first (VACUUM). */
    sprintf(path, "%s/dsadb.pool", directory);
    status = db_session_use(db, NULL);
    if (status == DB_OK && !db_slots_packed(db)) status = db_vacuum(db);
    if (status == DB_OK) status = db_session_state_save(db, home, sizeof(home), &home_size);
    if (status == DB_OK) status = db_save_snapshot(db, path);
    serial = db_stream_serial(db);
    for (k = 0; status == DB_OK && k < copies; k++) {
        pool_copy_t *copy;
        copy = &pool->copies[k];
        status = db_open_snapshot(NULL, path, &copy->db);
        if (status == DB_OK) status = db_reader_copy_begin(copy->db, serial);
        if (status == DB_OK) status = db_session_state_load(copy->db, home, home_size);
        if (status == DB_OK) status = db_session_new(copy->db, &copy->session);
        if (status == DB_OK) status = db_session_use(copy->db, copy->session);
        if (status != DB_OK && copy->db) {
            copy_error(copy->db, &db->error);
            db_close(copy->db);
            copy->db = NULL;
            status = db->error.code ? db->error.code : status;
        }
        if (status == DB_OK) {
            copy->applied = serial;
            pool->count++;
            pool->alive++;
        }
    }
    (void)unlink(path);
    if (status != DB_OK) {
        for (k = 0; k < pool->count; k++) db_close(pool->copies[k].db);
        pthread_mutex_destroy(&pool->lock);
        pthread_cond_destroy(&pool->changed);
        pthread_mutex_destroy(&pool->ranges);
        free(pool);
        return status;
    }
    pool->serial = serial;
    pool->chained_fn = db->stream_fn;
    pool->chained_user = db->stream_user;
    (void)db_set_change_stream(db, pool_feed, pool);
    *out = pool;
    return DB_OK;
}

/* A session's end (the lock held): its block rolls back. One that holds
 * the database rolls back here; a parked one with its session's free. */
static void end_session(db_pool_t *pool, db_pool_session_t *s)
{
    if (pool->owner == s) {
        db_stmt_t *stmt;
        if (db_in_transaction(pool->db) && db_prepare(pool->db, "ROLLBACK", &stmt) == DB_OK) {
            (void)db_execute(stmt);
            db_finalize(stmt);
        }
        (void)db_session_use(pool->db, NULL);
        pool->owner = NULL;
    }
    (void)db_session_free(pool->db, s->session);
    db_clear_error(pool->db);
    block_ended(pool, s);
}

void db_pool_close(db_pool_t *pool)
{
    int k;
    if (!pool) return;
    pthread_mutex_lock(&pool->lock);
    while (pool->sessions) {
        db_pool_session_t *s;
        s = pool->sessions;
        pool->sessions = s->next;
        end_session(pool, s);
        free(s);
    }
    (void)db_set_change_stream(pool->db, pool->chained_fn, pool->chained_user);
    pthread_mutex_unlock(&pool->lock);
    for (k = 0; k < POOL_COPIES_MAX; k++)
        if (pool->copies[k].db) {
            forget_statements(&pool->copies[k]);
            if (pool->copies[k].session) {
                (void)db_session_use(pool->copies[k].db, NULL);
                (void)db_session_free(pool->copies[k].db, pool->copies[k].session);
            }
            db_close(pool->copies[k].db);
        }
    /* The copies are gone: the values their ranges did not hand out go back. */
    db_sequence_ranges_return(pool->db);
    while (pool->records) {
        pool_record_t *r;
        r = pool->records;
        pool->records = r->next;
        free((void *)r->r.bytes);
        free(r);
    }
    pool->queued = 0;
    pthread_mutex_destroy(&pool->lock);
    pthread_cond_destroy(&pool->changed);
    pthread_mutex_destroy(&pool->ranges);
    free(pool);
}

db_status_t db_pool_session_open(db_pool_t *pool, db_pool_session_t **out)
{
    db_pool_session_t *s;
    db_status_t status;
    if (!pool || !out) return DB_ERROR;
    *out = NULL;
    s = (db_pool_session_t *)calloc(1, sizeof(*s));
    if (!s) return DB_ERROR;
    s->pool = pool;
    s->state_stale = 1;
    pthread_mutex_lock(&pool->lock);
    status = db_session_new(pool->db, &s->session);
    if (status == DB_OK) {
        s->next = pool->sessions;
        pool->sessions = s;
    } else db_clear_error(pool->db);
    pthread_mutex_unlock(&pool->lock);
    if (status != DB_OK) {
        free(s);
        return status;
    }
    *out = s;
    return DB_OK;
}

void db_pool_session_close(db_pool_session_t *s)
{
    db_pool_t *pool;
    db_pool_session_t **at;
    if (!s) return;
    pool = s->pool;
    pthread_mutex_lock(&pool->lock);
    for (at = &pool->sessions; *at && *at != s; at = &(*at)->next) continue;
    if (*at) *at = s->next;
    end_session(pool, s);
    pthread_mutex_unlock(&pool->lock);
    free(s);
}

void db_pool_stats(db_pool_t *pool, db_pool_stats_t *out)
{
    if (!pool || !out) return;
    pthread_mutex_lock(&pool->lock);
    *out = pool->stats;
    out->copies = pool->broken ? 0 : (unsigned long)pool->alive;
    out->queued = pool->queued;
    pthread_mutex_unlock(&pool->lock);
}
