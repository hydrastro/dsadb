/* Two-phase commit: PREPARE TRANSACTION, COMMIT PREPARED, ROLLBACK
 * PREPARED, as PostgreSQL's transaction managers use them.
 *
 * PREPARE TRANSACTION 'gid' checks the transaction as COMMIT would
 * (deferred constraints, assertions, serializable validation, the
 * snapshot's rebase onto the latest rows, and the parked transactions its
 * commit would doom), then keeps the commit it would write: the segment
 * of its journal (db_delta_capture), in a file of the live directory's
 * dsadb.prepared/, written and synced before PREPARE returns. The
 * transaction then leaves the tables (undone, as a rollback), and the
 * session is free. The segment is the file's alone: memory keeps a
 * prepared transaction's name, owner and held tables, and COMMIT PREPARED
 * reads the segment back (a store without a directory keeps it). What it wrote stays held: the tables it changed and
 * their foreign-key neighbours, either way, take no other change until it
 * ends (55P03), and VACUUM waits, so the kept segment still applies.
 *
 * COMMIT PREPARED applies the segment as a replica applies one
 * (db_delta_replay_bytes), then appends it to the store with a marker
 * record (tag 17) naming the prepared file, synced; only then the file
 * goes. A store opened after a crash between the two sees the marker and
 * drops the file. ROLLBACK PREPARED removes the file first: nothing else
 * of the transaction is anywhere. A restart reads the files back, so a
 * prepared transaction survives it unchanged, and pg_prepared_xacts lists
 * them. Only the owner who prepared one, or the superuser, ends it.
 *
 * What cannot be prepared (0A000): a transaction that changed the
 * schema, roles or privileges, or temporary tables. Prepared transactions
 * are the primary's: they reach replicas when committed. */
#include "internal.h"
#include "snapshot.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define PREPARED_DIR "dsadb.prepared"
#define GID_LIMIT 200
#define FILE_MAGIC "DSPX"

typedef struct db_prepared_xact {
    char gid[GID_LIMIT];
    char owner[64];
    char marker[17];                /* 16 hex digits: the file's name and the commit's marker. */
    unsigned long high, low;        /* The marker as two 32-bit halves. */
    double prepared_at;
    unsigned long xid;
    unsigned char *bytes;           /* The commit's segment, NULL when the file has it (or none). */
    size_t size;                    /* Its bytes, in memory or in the file. */
    ds_vec_t held;                  /* char *: names of the tables held. */
} db_prepared_xact_t;

static db_status_t ready(db_t *db)
{
    if (db->prepared_ready) return DB_OK;
    ds_vec_init(&db->prepared_xacts, sizeof(db_prepared_xact_t *), &db->context);
    ds_vec_init(&db->prepared_markers, 2 * sizeof(unsigned long), &db->context);
    db->prepared_ready = 1;
    return DB_OK;
}

static void free_prepared(db_t *db, db_prepared_xact_t *p)
{
    size_t i;
    if (!p) return;
    for (i = 0; i < ds_vec_size(&p->held); i++) db_free(db, *(char **)ds_vec_at(&p->held, i));
    ds_vec_destroy(&p->held);
    db_free(db, p->bytes);
    db_free(db, p);
}

void db_prepared_release(db_t *db)
{
    size_t i;
    if (!db || !db->prepared_ready) return;
    for (i = 0; i < ds_vec_size(&db->prepared_xacts); i++)
        free_prepared(db, *(db_prepared_xact_t **)ds_vec_at(&db->prepared_xacts, i));
    ds_vec_destroy(&db->prepared_xacts);
    ds_vec_destroy(&db->prepared_markers);
    db->prepared_ready = 0;
}

void db_set_max_prepared_transactions(db_t *db, long count)
{
    if (db) db->max_prepared = count < 0 ? 0 : count;
}

void db_set_notifies_pending(db_t *db, int pending)
{
    if (db) db->notifies_pending = pending != 0;
}

size_t db_prepared_count(const db_t *db)
{
    return db && db->prepared_ready ? ds_vec_size((ds_vec_t *)&db->prepared_xacts) : 0;
}

static db_prepared_xact_t *prepared_at(const db_t *db, size_t i)
{
    return *(db_prepared_xact_t **)ds_vec_at((ds_vec_t *)&db->prepared_xacts, i);
}

int db_prepared_row(db_t *db, size_t i, const char **gid, const char **owner, double *at, unsigned long *xid)
{
    db_prepared_xact_t *p;
    if (i >= db_prepared_count(db)) return 0;
    p = prepared_at(db, i);
    *gid = p->gid;
    *owner = p->owner;
    *at = p->prepared_at;
    *xid = p->xid;
    return 1;
}

static size_t find(const db_t *db, const char *gid)
{
    size_t i;
    for (i = 0; i < db_prepared_count(db); i++)
        if (!strcmp(prepared_at(db, i)->gid, gid)) return i;
    return DB_NONE;
}

const char *db_prepared_holder(db_t *db, const char *table)
{
    size_t i, j;
    db_prepared_xact_t *p;
    if (!table) return NULL;
    for (i = 0; i < db_prepared_count(db); i++) {
        p = prepared_at(db, i);
        for (j = 0; j < ds_vec_size(&p->held); j++)
            if (!strcmp(*(char **)ds_vec_at(&p->held, j), table)) return p->gid;
    }
    return NULL;
}

static db_status_t held_failure(db_t *db, const char *table, const char *gid)
{
    char message[400];
    sprintf(message, "table \"%.120s\" is held by prepared transaction \"%.200s\"", table, gid);
    return db_fail_state(db, "55P03", DB_BUSY, 0, message);
}

/* Before a statement runs: one that changes a held table (its target, or
 * the table a DDL statement names) waits for the prepared transaction. */
db_status_t db_prepared_gate(db_stmt_t *stmt)
{
    db_t *db;
    const char *name, *gid;
    db = stmt->db;
    if (!db_prepared_count(db)) return DB_OK;
    if (stmt->kind == ST_VACUUM)
        return db_fail_state(db, "55000", DB_STATE, 0, "VACUUM waits for the prepared transactions to end");
    if (stmt->kind == ST_SELECT || stmt->kind >= ST_BEGIN) return DB_OK;
    name = stmt->table ? stmt->table->name : stmt->table_name;
    gid = db_prepared_holder(db, name);
    return gid ? held_failure(db, name, gid) : DB_OK;
}

/* After a statement ran: the changes it journaled from mark on, its
 * triggers' and cascades' included; one to a held table undoes them. */
db_status_t db_prepared_conflicts(db_t *db, size_t mark)
{
    size_t i;
    const db_change_t *entry;
    const char *gid;
    if (!db_prepared_count(db)) return DB_OK;
    for (i = mark; i < ds_vec_size(&db->journal); i++) {
        entry = (const db_change_t *)ds_vec_at(&db->journal, i);
        if (!entry->table) continue;
        gid = db_prepared_holder(db, entry->table->name);
        if (gid) {
            char name[200];
            sprintf(name, "%.190s", entry->table->name);
            db_undo_to(db, mark);
            return held_failure(db, name, gid);
        }
    }
    return DB_OK;
}

/* ---- the prepared file ------------------------------------------------- */

static void put32(unsigned char *p, unsigned long n)
{
    p[0] = (unsigned char)(n & 255);
    p[1] = (unsigned char)((n >> 8) & 255);
    p[2] = (unsigned char)((n >> 16) & 255);
    p[3] = (unsigned char)((n >> 24) & 255);
}

static unsigned long get32(const unsigned char *p)
{
    return (unsigned long)p[0] | (unsigned long)p[1] << 8 | (unsigned long)p[2] << 16 | (unsigned long)p[3] << 24;
}

typedef struct buffer {
    db_t *db;
    unsigned char *data;
    size_t used, room;
    int failed;
} buffer_t;

static void add(buffer_t *b, const void *bytes, size_t n)
{
    if (b->failed) return;
    if (b->used + n > b->room) {
        unsigned char *bigger;
        size_t room;
        room = b->room ? b->room : 256;
        while (room < b->used + n) room *= 2;
        bigger = (unsigned char *)db_alloc(b->db, room);
        if (!bigger) { b->failed = 1; return; }
        if (b->used) memcpy(bigger, b->data, b->used);
        db_free(b->db, b->data);
        b->data = bigger;
        b->room = room;
    }
    if (n) memcpy(b->data + b->used, bytes, n);
    b->used += n;
}

static void add32(buffer_t *b, unsigned long n)
{
    unsigned char p[4];
    put32(p, n);
    add(b, p, 4);
}

static void add_text(buffer_t *b, const char *text)
{
    add32(b, (unsigned long)strlen(text));
    add(b, text, strlen(text));
}

static int sync_fd(int fd)
{
    int rc;
    do { rc = fsync(fd); } while (rc < 0 && errno == EINTR);
    return rc;
}

static int write_all(int fd, const unsigned char *p, size_t n)
{
    ssize_t w;
    while (n) {
        w = write(fd, p, n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return -1;
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

/* dsadb.prepared/ in the live directory, made (and synced) on demand. */
static int prepared_dir(db_t *db, int make)
{
    int live, fd;
    live = db_live_directory(db);
    if (live < 0) return -1;
    fd = openat(live, PREPARED_DIR, O_RDONLY | O_DIRECTORY);
    if (fd >= 0 || !make || errno != ENOENT) return fd;
    if (mkdirat(live, PREPARED_DIR, 0700) != 0 && errno != EEXIST) return -1;
    if (sync_fd(live) != 0) return -1;
    return openat(live, PREPARED_DIR, O_RDONLY | O_DIRECTORY);
}

static db_status_t write_file(db_t *db, const db_prepared_xact_t *p)
{
    buffer_t b;
    char name[40], temporary[48];
    unsigned char tail[4];
    unsigned long seconds, micros, crc;
    size_t i;
    int dir, fd, ok;
    memset(&b, 0, sizeof(b));
    b.db = db;
    seconds = (unsigned long)p->prepared_at;
    micros = (unsigned long)((p->prepared_at - (double)seconds) * 1e6);
    add(&b, FILE_MAGIC, 4);
    add32(&b, 1);
    add32(&b, p->high);
    add32(&b, p->low);
    add32(&b, (seconds >> 16) >> 16);
    add32(&b, seconds & 0xFFFFFFFFUL);
    add32(&b, micros);
    add32(&b, (p->xid >> 16) >> 16);
    add32(&b, p->xid & 0xFFFFFFFFUL);
    add_text(&b, p->owner);
    add_text(&b, p->gid);
    add32(&b, (unsigned long)ds_vec_size(&p->held));
    for (i = 0; i < ds_vec_size(&p->held); i++) add_text(&b, *(char **)ds_vec_at((ds_vec_t *)&p->held, i));
    add32(&b, (unsigned long)p->size);
    if (b.failed) {
        db_free(db, b.data);
        return db_alloc_error(db);
    }
    /* The header, then the segment as it is, then their CRC. */
    crc = db_crc32(db_crc32(0, b.data, b.used), p->bytes, p->size);
    put32(tail, crc);
    sprintf(name, "%s.prepared", p->marker);
    sprintf(temporary, "%s.new", p->marker);
    dir = prepared_dir(db, 1);
    ok = dir >= 0;
    if (ok) {
        fd = openat(dir, temporary, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        ok = fd >= 0;
        if (ok) {
            ok = write_all(fd, b.data, b.used) == 0 && (!p->size || write_all(fd, p->bytes, p->size) == 0) &&
                 write_all(fd, tail, 4) == 0 && sync_fd(fd) == 0;
            (void)close(fd);
        }
        ok = ok && renameat(dir, temporary, dir, name) == 0 && sync_fd(dir) == 0;
        if (!ok) (void)unlinkat(dir, temporary, 0);
        (void)close(dir);
    }
    db_free(db, b.data);
    return ok ? DB_OK : db_fail(db, DB_IO, 0, "cannot write the prepared transaction's file");
}

static db_status_t remove_file(db_t *db, const db_prepared_xact_t *p)
{
    char name[40];
    int dir, ok;
    dir = prepared_dir(db, 0);
    if (dir < 0) return db_live_directory(db) < 0 ? DB_OK : db_fail(db, DB_IO, 0, "cannot open dsadb.prepared");
    sprintf(name, "%s.prepared", p->marker);
    ok = (unlinkat(dir, name, 0) == 0 || errno == ENOENT) && sync_fd(dir) == 0;
    (void)close(dir);
    return ok ? DB_OK : db_fail(db, DB_IO, 0, "cannot remove the prepared transaction's file");
}

/* ---- reading a prepared file -------------------------------------------- */

static db_status_t hold(db_t *db, db_prepared_xact_t *p, const char *name);

/* A prepared file read in order, a piece at a time: every byte but the
 * last four goes through the CRC, which those four must match. */
typedef struct file_reader {
    int fd;
    unsigned long crc;
    unsigned long left;             /* Bytes before the CRC not read yet. */
    int failed;
} file_reader_t;

static int take(file_reader_t *r, void *out, size_t n)
{
    unsigned char *p;
    ssize_t got;
    p = (unsigned char *)out;
    if (r->failed || n > r->left) {
        r->failed = 1;
        return 0;
    }
    while (n) {
        got = read(r->fd, p, n);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) {
            r->failed = 1;
            return 0;
        }
        r->crc = db_crc32(r->crc, p, (size_t)got);
        p += got;
        n -= (size_t)got;
        r->left -= (unsigned long)got;
    }
    return 1;
}

static int take32(file_reader_t *r, unsigned long *out)
{
    unsigned char b[4];
    if (!take(r, b, 4)) return 0;
    *out = get32(b);
    return 1;
}

static int take_text(file_reader_t *r, char *out, size_t room)
{
    unsigned long n;
    if (!take32(r, &n)) return 0;
    if (n >= room) {
        r->failed = 1;
        return 0;
    }
    if (!take(r, out, n)) return 0;
    out[n] = '\0';
    return 1;
}

static int take_skip(file_reader_t *r, unsigned long n)
{
    unsigned char chunk[4096];
    size_t k;
    while (n) {
        k = n < sizeof(chunk) ? (size_t)n : sizeof(chunk);
        if (!take(r, chunk, k)) return 0;
        n -= k;
    }
    return 1;
}

/* All read, and the CRC matches. */
static int take_end(file_reader_t *r)
{
    unsigned char b[4];
    ssize_t got;
    if (r->failed || r->left) return 0;
    do { got = read(r->fd, b, 4); } while (got < 0 && errno == EINTR);
    return got == 4 && get32(b) == (r->crc & 0xFFFFFFFFUL);
}

/* The file of p (its marker), open for reading at its start. */
static int open_file(db_t *db, const char *marker, file_reader_t *r)
{
    char name[40];
    struct stat info;
    int dir;
    memset(r, 0, sizeof(*r));
    r->fd = -1;
    dir = prepared_dir(db, 0);
    if (dir < 0) return 0;
    sprintf(name, "%s.prepared", marker);
    r->fd = openat(dir, name, O_RDONLY);
    (void)close(dir);
    if (r->fd < 0) return 0;
    if (fstat(r->fd, &info) != 0 || info.st_size < 48 || info.st_size > 0x40000000L) {
        (void)close(r->fd);
        r->fd = -1;
        return 0;
    }
    r->left = (unsigned long)info.st_size - 4;
    return 1;
}

/* The header up to the segment's length: into q (its held tables too,
 * when held). */
static int take_header(db_t *db, file_reader_t *r, db_prepared_xact_t *q, int held, unsigned long *size,
                       db_status_t *status)
{
    unsigned char magic[4];
    unsigned long version, high_s, low_s, micros, high_x, low_x, count, i;
    char text[GID_LIMIT];
    int ok;
    version = high_s = low_s = micros = high_x = low_x = count = 0;
    ok = take(r, magic, 4) && !memcmp(magic, FILE_MAGIC, 4) && take32(r, &version) && version == 1 &&
         take32(r, &q->high) && take32(r, &q->low) && take32(r, &high_s) && take32(r, &low_s) &&
         take32(r, &micros) && take32(r, &high_x) && take32(r, &low_x) && take_text(r, q->owner, sizeof(q->owner)) &&
         take_text(r, q->gid, sizeof(q->gid)) && take32(r, &count);
    for (i = 0; ok && i < count && *status == DB_OK; i++) {
        ok = take_text(r, text, sizeof(text));
        if (ok && held) *status = hold(db, q, text);
    }
    ok = ok && take32(r, size) && *size == r->left;
    q->prepared_at = (double)(((high_s << 16) << 16) | low_s) + (double)micros / 1e6;
    q->xid = ((high_x << 16) << 16) | low_x;
    return ok;
}

/* ---- markers ----------------------------------------------------------- */

static void new_marker(db_prepared_xact_t *p)
{
    unsigned char b[8];
    int fd, got, i;
    got = 0;
    fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        got = read(fd, b, sizeof(b)) == (ssize_t)sizeof(b);
        (void)close(fd);
    }
    if (!got) {
        struct timeval t;
        unsigned long mix;
        (void)gettimeofday(&t, NULL);
        mix = (unsigned long)t.tv_sec ^ ((unsigned long)t.tv_usec << 12) ^ ((unsigned long)getpid() << 20);
        for (i = 0; i < 8; i++) {
            mix = mix * 1103515245UL + 12345UL;
            b[i] = (unsigned char)(mix >> 16);
        }
    }
    p->high = get32(b) & 0xFFFFFFFFUL;
    p->low = get32(b + 4) & 0xFFFFFFFFUL;
    sprintf(p->marker, "%08lx%08lx", p->high, p->low);
}

db_status_t db_prepared_marker(db_t *db, unsigned long high, unsigned long low)
{
    unsigned long pair[2];
    if (ready(db) != DB_OK) return db->error.code;
    pair[0] = high;
    pair[1] = low;
    return ds_vec_push(&db->prepared_markers, pair) == DS_OK ? DB_OK : db_alloc_error(db);
}

static int marker_seen(const db_t *db, unsigned long high, unsigned long low)
{
    size_t i;
    const unsigned long *pair;
    for (i = 0; i < ds_vec_size((ds_vec_t *)&db->prepared_markers); i++) {
        pair = (const unsigned long *)ds_vec_at((ds_vec_t *)&db->prepared_markers, i);
        if (pair[0] == high && pair[1] == low) return 1;
    }
    return 0;
}

/* ---- PREPARE TRANSACTION ------------------------------------------------ */

static db_status_t hold(db_t *db, db_prepared_xact_t *p, const char *name)
{
    size_t i, n;
    char *copy;
    for (i = 0; i < ds_vec_size(&p->held); i++)
        if (!strcmp(*(char **)ds_vec_at(&p->held, i), name)) return DB_OK;
    n = strlen(name);
    copy = (char *)db_alloc(db, n + 1);
    if (!copy) return db_alloc_error(db);
    memcpy(copy, name, n + 1);
    if (ds_vec_push(&p->held, &copy) != DS_OK) {
        db_free(db, copy);
        return db_alloc_error(db);
    }
    return DB_OK;
}

/* The tables written, and their foreign-key neighbours both ways: what a
 * change elsewhere could make the kept segment wrong for. */
static db_status_t hold_tables(db_t *db, db_prepared_xact_t *p)
{
    size_t i, j, cursor;
    const db_change_t *entry;
    const void *key;
    void *value;
    db_status_t status;
    status = DB_OK;
    for (i = 0; i < ds_vec_size(&db->journal) && status == DB_OK; i++) {
        entry = (const db_change_t *)ds_vec_at(&db->journal, i);
        if (!entry->table) continue;
        status = hold(db, p, entry->table->name);
        for (j = 0; j < ds_vec_size(&entry->table->foreign_keys) && status == DB_OK; j++) {
            const db_foreign_key_t *fk;
            fk = *(const db_foreign_key_t **)ds_vec_at((ds_vec_t *)&entry->table->foreign_keys, j);
            if (fk->parent) status = hold(db, p, fk->parent->name);
        }
        cursor = 0;
        while (status == DB_OK && ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
            const db_table_t *other;
            other = *(const db_table_t **)value;
            for (j = 0; j < ds_vec_size((ds_vec_t *)&other->foreign_keys) && status == DB_OK; j++) {
                const db_foreign_key_t *fk;
                fk = *(const db_foreign_key_t **)ds_vec_at((ds_vec_t *)&other->foreign_keys, j);
                if (fk->parent == entry->table) status = hold(db, p, other->name);
            }
        }
    }
    return status;
}

static db_status_t preparable(db_t *db)
{
    size_t i;
    const db_change_t *entry;
    for (i = 0; i < ds_vec_size(&db->journal); i++) {
        entry = (const db_change_t *)ds_vec_at(&db->journal, i);
        if (entry->kind != ST_INSERT && entry->kind != ST_UPDATE && entry->kind != ST_DELETE &&
            entry->kind != ST_TRUNCATE)
            return db_fail_state(db, "0A000", DB_STATE, 0,
                                 "cannot PREPARE a transaction that changed the schema");
        if (entry->table && entry->table->temporary)
            return db_fail_state(db, "0A000", DB_STATE, 0,
                                 "cannot PREPARE a transaction that has operated on temporary objects");
        if (entry->name && entry->name[0] == '.')
            return db_fail_state(db, "0A000", DB_STATE, 0,
                                 "cannot PREPARE a transaction that changed roles or privileges");
    }
    return DB_OK;
}

/* The transaction ends in this session as ROLLBACK ends it: its changes
 * leave the tables (they wait in the prepared transaction's segment). */
static void leave(db_t *db)
{
    db_close_cursors(db, 0);
    db_undo_to(db, 0);
    ds_vec_clear(&db->savepoints);
    db->transaction = 0;
    db->read_only = 0;
    db_settings_end(db, 1);
}

db_status_t db_prepare_transaction(db_stmt_t *stmt)
{
    db_t *db;
    db_prepared_xact_t *p;
    db_status_t status;
    const char *owner;
    db = stmt->db;
    if (!db->transaction) return db_fail_state(db, "25P01", DB_STATE, 0, "there is no transaction in progress");
    if (db->max_prepared <= 0)
        return db_fail_state(db, "55000", DB_STATE, 0,
                             "prepared transactions are disabled (max_prepared_transactions is 0)");
    if (!stmt->gid || strlen(stmt->gid) >= GID_LIMIT)
        return db_fail_state(db, "22023", DB_RANGE, 0, "transaction identifier is too long");
    if (ready(db) != DB_OK) return db->error.code;
    if (find(db, stmt->gid) != DB_NONE) {
        char message[300];
        sprintf(message, "transaction identifier \"%.200s\" is already in use", stmt->gid);
        return db_fail_state(db, "42710", DB_CONSTRAINT, 0, message);
    }
    if ((long)db_prepared_count(db) >= db->max_prepared)
        return db_fail_state(db, "53400", DB_LIMIT, 0,
                             "maximum number of prepared transactions reached (max_prepared_transactions)");
    status = preparable(db);
    if (status != DB_OK) return status;
    if (db->notifies_pending || db_notify_waiting(db))
        return db_fail_state(db, "0A000", DB_STATE, 0,
                             "cannot PREPARE a transaction that has executed LISTEN, UNLISTEN, or NOTIFY");
    /* What COMMIT checks; a failure rolls the transaction back. */
    status = db_check_deferred(db, NULL);
    /* A check that waits for another transaction: PREPARE runs again. */
    if (status == DB_BUSY) return status;
    if (status == DB_OK) status = db_check_assertions(db, 0, 1, NULL);
    if (status == DB_OK && db->ssi) status = db_ssi_precommit(db);
    if (status == DB_OK && db->hidden) status = db_snapshot_rebase(db);
    if (status != DB_OK) {
        db_error_t error;
        error = db->error;
        leave(db);
        db->error = error;
        return status;
    }
    p = (db_prepared_xact_t *)db_calloc(db, 1, sizeof(*p));
    if (!p) return db_alloc_error(db);
    ds_vec_init(&p->held, sizeof(char *), &db->context);
    sprintf(p->gid, "%s", stmt->gid);
    owner = db_current_user(db);
    sprintf(p->owner, "%.63s", owner ? owner : "");
    p->prepared_at = db_wall_seconds();
    p->xid = db_stat_xid(db, 1);
    new_marker(p);
    status = db_delta_capture(db, &p->bytes, &p->size);
    if (status == DB_OK) status = hold_tables(db, p);
    if (status == DB_OK && db_live_directory(db) >= 0) {
        status = write_file(db, p);
        /* The file keeps the segment from now on. */
        if (status == DB_OK) {
            db_free(db, p->bytes);
            p->bytes = NULL;
        }
    }
    if (status == DB_OK && ds_vec_push(&db->prepared_xacts, &p) != DS_OK) {
        (void)remove_file(db, p);
        status = db_alloc_error(db);
    }
    if (status != DB_OK) {
        free_prepared(db, p);
        return status;
    }
    /* Prepared: parked transactions that wrote its rows lose, as at a
     * commit; then it leaves this session. */
    db_txn_committed(db);
    leave(db);
    return DB_OK;
}

/* ---- COMMIT PREPARED, ROLLBACK PREPARED ----------------------------------- */

/* The segment's records count and records, from the file, into place:
 * count at its start, the records at records. */
static db_status_t load(db_t *db, const db_prepared_xact_t *p, unsigned long *count, unsigned char *records)
{
    db_prepared_xact_t q;
    file_reader_t r;
    db_status_t status;
    unsigned long size;
    int ok;
    if (!open_file(db, p->marker, &r)) return db_fail(db, DB_IO, 0, "cannot read a prepared transaction's file");
    memset(&q, 0, sizeof(q));
    status = DB_OK;
    ok = take_header(db, &r, &q, 0, &size, &status) && q.high == p->high && q.low == p->low && size == p->size &&
         take32(&r, count) && take(&r, records, p->size - 4) && take_end(&r);
    (void)close(r.fd);
    return ok ? DB_OK : db_fail(db, DB_CORRUPT, 0, "a prepared transaction's file is damaged");
}

static db_status_t apply(db_t *db, db_prepared_xact_t *p)
{
    unsigned char *segment, *own;
    unsigned long count;
    size_t size;
    db_status_t status;
    if (p->size < 4) return DB_OK;
    count = 0;
    /* The records with the marker first: one more record. */
    size = p->size + 9;
    segment = (unsigned char *)db_alloc(db, 2 * size);
    if (!segment) return db_alloc_error(db);
    if (p->bytes) {
        count = get32(p->bytes);
        memcpy(segment + 13, p->bytes + 4, p->size - 4);
    } else if ((status = load(db, p, &count, segment + 13)) != DB_OK) {
        db_free(db, segment);
        return status;
    }
    put32(segment, count + 1);
    segment[4] = 17;
    put32(segment + 5, p->high);
    put32(segment + 9, p->low);
    /* The segment numbers slots as the store does; the tables, after a
     * background compaction, may number them otherwise (background.c). */
    own = segment + size;
    memcpy(own, segment, size);
    status = db_segment_to_memory(db, own, size);
    if (status == DB_OK) status = db_delta_replay_bytes(db, own, size);
    if (status == DB_OK && db->live) status = db_live_append_spanned(db, segment, size);
    else if (status == DB_OK) db->stream_serial++;
    db_free(db, segment);
    return status;
}

db_status_t db_finish_prepared(db_stmt_t *stmt, int commit)
{
    db_t *db;
    db_prepared_xact_t *p;
    db_status_t status;
    size_t i;
    db = stmt->db;
    if (db->transaction)
        return db_fail_state(db, "25001", DB_STATE, 0, commit ? "COMMIT PREPARED cannot run inside a transaction block" :
                             "ROLLBACK PREPARED cannot run inside a transaction block");
    i = stmt->gid ? find(db, stmt->gid) : DB_NONE;
    if (i == DB_NONE) {
        char message[300];
        sprintf(message, "prepared transaction with identifier \"%.200s\" does not exist", stmt->gid ? stmt->gid : "");
        return db_fail_state(db, "42704", DB_NOT_FOUND, 0, message);
    }
    p = prepared_at(db, i);
    if (strcmp(p->owner, db_current_user(db)) && !db_session_is_superuser(db))
        return db_fail_state(db, "42501", DB_DENIED, 0,
                             "permission denied to finish prepared transaction (only its owner or the superuser)");
    if (commit) {
        status = apply(db, p);
        if (status != DB_OK) return status;
        status = remove_file(db, p);
        if (status == DB_OK) db_stat_transaction_end(db, 1);
    } else status = remove_file(db, p);
    if (status != DB_OK) return status;
    ds_vec_erase(&db->prepared_xacts, i, NULL);
    free_prepared(db, p);
    db->ddl_serial++;
    return DB_OK;
}

/* ---- a restart ----------------------------------------------------------- */

/* A prepared file read back: its header, and its segment read through
 * for the CRC but left in the file. */
static db_status_t read_file(db_t *db, int dir, const char *name)
{
    struct stat info;
    file_reader_t r;
    db_prepared_xact_t *q;
    db_status_t status;
    unsigned long size;
    int ok;
    memset(&r, 0, sizeof(r));
    r.fd = openat(dir, name, O_RDONLY);
    if (r.fd < 0) return db_fail(db, DB_IO, 0, "cannot read a prepared transaction's file");
    if (fstat(r.fd, &info) != 0 || info.st_size < 48 || info.st_size > 0x40000000L) {
        (void)close(r.fd);
        return db_fail(db, DB_CORRUPT, 0, "a prepared transaction's file is damaged");
    }
    r.left = (unsigned long)info.st_size - 4;
    q = (db_prepared_xact_t *)db_calloc(db, 1, sizeof(*q));
    if (!q) {
        (void)close(r.fd);
        return db_alloc_error(db);
    }
    ds_vec_init(&q->held, sizeof(char *), &db->context);
    status = DB_OK;
    ok = take_header(db, &r, q, 1, &size, &status) && take_skip(&r, size) && take_end(&r);
    (void)close(r.fd);
    q->size = (size_t)size;
    if (!ok || status != DB_OK) {
        free_prepared(db, q);
        return status != DB_OK ? status : db_fail(db, DB_CORRUPT, 0, "a prepared transaction's file is damaged");
    }
    /* Named by its marker, as COMMIT PREPARED opens it. */
    sprintf(q->marker, "%08lx%08lx", q->high, q->low);
    if (strncmp(name, q->marker, 16)) {
        free_prepared(db, q);
        return db_fail(db, DB_CORRUPT, 0, "a prepared transaction's file is damaged");
    }
    if (marker_seen(db, q->high, q->low)) {
        /* Committed before a crash took the file's removal. */
        status = remove_file(db, q);
        free_prepared(db, q);
        return status;
    }
    if (ds_vec_push(&db->prepared_xacts, &q) != DS_OK) {
        free_prepared(db, q);
        return db_alloc_error(db);
    }
    return DB_OK;
}

db_status_t db_prepared_restore(db_t *db)
{
    DIR *d;
    struct dirent *e;
    db_status_t status;
    int dir, scan;
    size_t n;
    if (ready(db) != DB_OK) return db->error.code;
    dir = prepared_dir(db, 0);
    status = DB_OK;
    if (dir >= 0) {
        scan = dup(dir);
        d = scan >= 0 ? fdopendir(scan) : NULL;
        if (!d) {
            if (scan >= 0) (void)close(scan);
            (void)close(dir);
            return db_fail(db, DB_IO, 0, "cannot read dsadb.prepared");
        }
        rewinddir(d);
        while (status == DB_OK && (e = readdir(d)) != NULL) {
            n = strlen(e->d_name);
            if (n > 4 && !strcmp(e->d_name + n - 4, ".new")) (void)unlinkat(dir, e->d_name, 0);
            else if (n > 9 && !strcmp(e->d_name + n - 9, ".prepared")) status = read_file(db, dir, e->d_name);
        }
        closedir(d);
        (void)close(dir);
    }
    /* The markers mattered only for the files just read. */
    ds_vec_clear(&db->prepared_markers);
    return status;
}
