/* The change stream: every write of a live store, numbered, for an archive
 * (point-in-time recovery) and for replicas (streaming replication), as
 * PostgreSQL ships its WAL.
 *
 * A live store is a history of segments: each a commit's records, a
 * sequence's state, or a compaction's image of every table. The stream
 * numbers them. The serial counts the segments of the store's history,
 * and a compaction image carries it (tag 16), so opening the store, a copy
 * of it or a replica of it counts the same. A segment's bytes are captured
 * as written (the writer's tee) and handed out once the log is synced:
 * first to the archive, then to the consumer (a server's replicas). A
 * compaction goes out as a marker only: its renumbering of row slots is
 * deterministic, so a replica or a recovery compacts at the same point and
 * keeps the slots the primary's later records name.
 *
 * A replica applies records in order (db_stream_apply): a segment's
 * records replayed onto its tables and appended to its own store, a
 * compaction run as its own.
 *
 * A base backup is a copy of the store's pages (db_backup, or a server's
 * BASE_BACKUP through db_store_read), with the identity file that names
 * the history. Point-in-time recovery opens a backup and applies the
 * archive's records up to a time or a serial (db_recover).
 *
 * The archive is a directory with a directory per history (named by its
 * identity: a promoted replica or a recovery that stopped short begins
 * another, beside the first), each of files named by their first serial
 * (16 hex digits, .dsar). A file begins with "DSAR", a version, the
 * identity and its first serial; each record is its size, a CRC-32, its
 * serial, its time (UTC seconds and microseconds), its kind and its
 * bytes. A file is synced when it is full (DSADB_ARCHIVE_FILE_BYTES), when
 * switched (pg_switch_wal), at close, and at most a second after a
 * record. A torn record at a file's end (a crash while appending) ends the
 * history read from it and is cut off when archiving resumes. One writer
 * per history: its directory's .lock is held (fcntl) while archiving.
 *
 * An encrypted store's files are sealed (version 2): the head goes on
 * with the keys' check value (db_keyring_check), and each record's bytes
 * are sealed under the store's keys (ChaCha20-Poly1305) with the history's
 * identity and the record's serial, time and kind as associated data; its
 * CRC-32 then covers the head's fields alone, and the sealed bytes are
 * followed by the nonce, the tag and a CRC-32 of the three. Reading one
 * takes the keys that wrote it: the store's own, and its base backups'
 * (which keep them); or the history's copy of the writer's key file
 * (dsadb-CHECK.keys, by its check value in hex) and that store's
 * passphrase. */
#define _POSIX_C_SOURCE 200809L
#include "snapshot.h"
#include "cipher.h"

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

#define ARCHIVE_HEAD 32
#define SEALED_HEAD 48
#define RECORD_HEAD 29
#define SEAL_TRAILER 32
#ifndef DSADB_ARCHIVE_FILE_BYTES
#define DSADB_ARCHIVE_FILE_BYTES (16L * 1024L * 1024L)
#endif
#define RECORD_LIMIT 0x40000000UL
#define IDENTITY_NAME "dsadb.identity"
#define HISTORY_NAME "dsadb.history"
#define HISTORY_BYTES 4096
#define LABEL_NAME "backup_label"
#define INSTANCE_NAME DB_INSTANCE_NAME

typedef struct pending {
    int kind;
    unsigned long serial, seconds, micros;
    unsigned char *bytes;
    size_t size;
} pending_t;

struct db_archive {
    char path[1024];                /* The history's directory. */
    int fd;                         /* The file being written; -1 none. */
    int lock;                       /* The history's .lock, held; -1 none. */
    unsigned long first, last;      /* Its first serial; the last archived. */
    long size;                      /* Its bytes. */
    double synced;                  /* When it was last synced. */
    unsigned long archived, failed;
    char last_name[40], failed_name[40];
    double last_time, failed_time, reset_time;
    char error[200];
    db_keyring_t *keys;             /* The store's, when its files are sealed. */
    /* The store's own history for its replication slots (dsadb.slots):
     * synced before a compaction and at close, not every second, since
     * opening the store writes again what a crash took from its end. */
    int retained;
};

/* ---- bytes and time ---------------------------------------------------- */

static void put32(unsigned char *p, unsigned long n)
{
    p[0] = (unsigned char)n;
    p[1] = (unsigned char)(n >> 8);
    p[2] = (unsigned char)(n >> 16);
    p[3] = (unsigned char)(n >> 24);
}

static unsigned long get32(const unsigned char *p)
{
    return (unsigned long)p[0] | (unsigned long)p[1] << 8 | (unsigned long)p[2] << 16 | (unsigned long)p[3] << 24;
}

static unsigned long high_half(unsigned long n)
{
    return (n >> 16) >> 16;
}

static unsigned long join_halves(unsigned long high, unsigned long low)
{
    return ((high << 16) << 16) | low;
}

static void now_parts(unsigned long *seconds, unsigned long *micros)
{
    struct timeval t;
    if (gettimeofday(&t, NULL) != 0) {
        *seconds = (unsigned long)time(NULL);
        *micros = 0;
        return;
    }
    *seconds = (unsigned long)t.tv_sec;
    *micros = (unsigned long)t.tv_usec;
}

static double now_double(void)
{
    unsigned long s, us;
    now_parts(&s, &us);
    return (double)s + (double)us / 1e6;
}

static int sync_fd(int fd)
{
    int rc;
    do { rc = fsync(fd); } while (rc < 0 && errno == EINTR);
    return rc;
}

static int sync_directory(const char *path)
{
    int fd, rc;
    fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    rc = sync_fd(fd);
    (void)close(fd);
    return rc;
}

static int write_all(int fd, const void *data, size_t size)
{
    const unsigned char *p;
    p = (const unsigned char *)data;
    while (size) {
        ssize_t n;
        n = write(fd, p, size);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        p += n;
        size -= (size_t)n;
    }
    return 0;
}

static int read_all(int fd, void *data, size_t size)
{
    unsigned char *p;
    p = (unsigned char *)data;
    while (size) {
        ssize_t n;
        n = read(fd, p, size);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        p += n;
        size -= (size_t)n;
    }
    return 0;
}

/* ---- capture ------------------------------------------------------------ */

/* The writer's tee: the bytes of the segment it writes, while something
 * wants the stream. */
ds_vec_t *db_stream_tee(db_t *db)
{
    if (!db->stream_capture) return NULL;
    if (!db->stream_tee_ready) {
        ds_vec_init(&db->stream_tee, 1, &db->context);
        db->stream_tee_ready = 1;
    }
    ds_vec_clear(&db->stream_tee);
    return &db->stream_tee;
}

/* A segment was written: the next serial, and its record kept until the
 * log is synced. A record that cannot be kept fails the write, which is
 * then discarded with its serial. */
db_status_t db_stream_written(db_t *db, int kind)
{
    pending_t p;
    db->stream_serial++;
    /* A compaction ('P'), or a background one's renumbering ('R', its
     * bytes the tee's, background.c): the store's pages are new. */
    if (kind == 'P' || kind == 'R') db->store_generation++;
    if (!db->stream_capture) return DB_OK;
    memset(&p, 0, sizeof(p));
    p.kind = kind;
    p.serial = db->stream_serial;
    now_parts(&p.seconds, &p.micros);
    if (kind == 'S' || kind == 'R') {
        p.size = db->stream_tee_ready ? ds_vec_size(&db->stream_tee) : 0;
        p.bytes = (unsigned char *)db_alloc(db, p.size ? p.size : 1);
        if (!p.bytes) {
            db->stream_serial--;
            return db_alloc_error(db);
        }
        if (p.size) memcpy(p.bytes, ds_vec_data(&db->stream_tee), p.size);
    }
    if (!db->stream_pending_ready) {
        ds_vec_init(&db->stream_pending, sizeof(pending_t), &db->context);
        db->stream_pending_ready = 1;
    }
    if (ds_vec_push(&db->stream_pending, &p) != DS_OK) {
        db_free(db, p.bytes);
        db->stream_serial--;
        return db_alloc_error(db);
    }
    return DB_OK;
}

static void archive_append(db_t *db, struct db_archive *a, const pending_t *p);

/* A write the log discarded: the serials past serial, and their records
 * waiting for the sync, are given back. */
void db_stream_unwritten(db_t *db, unsigned long serial)
{
    size_t n;
    while (db->stream_pending_ready && (n = ds_vec_size(&db->stream_pending)) != 0) {
        pending_t *p;
        p = (pending_t *)ds_vec_at(&db->stream_pending, n - 1);
        if (p->serial <= serial) break;
        db_free(db, p->bytes);
        ds_vec_pop(&db->stream_pending, NULL);
    }
    if (db->stream_serial > serial) db->stream_serial = serial;
}

/* A sync that began after serial ended: the records up to it are
 * durable and go out, in order; those after wait for their own. */
void db_stream_synced_upto(db_t *db, unsigned long serial)
{
    size_t i, n, k;
    struct db_archive **retained;
    pending_t *all;
    if (!db->stream_pending_ready || !(n = ds_vec_size(&db->stream_pending))) return;
    all = (pending_t *)ds_vec_data(&db->stream_pending);
    for (k = 0; k < n && all[k].serial <= serial; k++) continue;
    if (k == n) {
        db_stream_synced(db);
        return;
    }
    for (i = 0; i < k; i++) {
        pending_t *p;
        db_stream_record_t r;
        p = (pending_t *)ds_vec_at(&db->stream_pending, i);
        if (db->archive) archive_append(db, db->archive, p);
        retained = db_live_retained(db);
        if (retained && *retained) archive_append(db, *retained, p);
        if (db->stream_fn) {
            r.kind = p->kind;
            r.serial = p->serial;
            r.seconds = p->seconds;
            r.micros = p->micros;
            r.bytes = p->bytes;
            r.size = p->size;
            db->stream_fn(db->stream_user, &r);
        }
        db_free(db, p->bytes);
    }
    if (!k) return;
    all = (pending_t *)ds_vec_data(&db->stream_pending);
    n = ds_vec_size(&db->stream_pending);
    memmove(all, all + k, (n - k) * sizeof(*all));
    for (i = 0; i < k; i++) ds_vec_pop(&db->stream_pending, NULL);
}

/* The log is synced: what was written is durable, and goes out. */
void db_stream_synced(db_t *db)
{
    size_t i, n;
    struct db_archive **retained;
    if (!db->stream_pending_ready || !(n = ds_vec_size(&db->stream_pending))) return;
    for (i = 0; i < n; i++) {
        pending_t *p;
        db_stream_record_t r;
        p = (pending_t *)ds_vec_at(&db->stream_pending, i);
        if (db->archive) archive_append(db, db->archive, p);
        retained = db_live_retained(db);
        if (retained && *retained) archive_append(db, *retained, p);
        if (db->stream_fn) {
            r.kind = p->kind;
            r.serial = p->serial;
            r.seconds = p->seconds;
            r.micros = p->micros;
            r.bytes = p->bytes;
            r.size = p->size;
            db->stream_fn(db->stream_user, &r);
        }
        db_free(db, p->bytes);
    }
    ds_vec_clear(&db->stream_pending);
}

db_status_t db_set_change_stream(db_t *db, db_stream_fn fn, void *user)
{
    if (!db) return DB_ERROR;
    db->stream_fn = fn;
    db->stream_user = user;
    db->stream_capture = fn != NULL || db->archive != NULL || db_retaining(db);
    return DB_OK;
}

unsigned long db_stream_serial(db_t *db)
{
    return db ? db->stream_serial : 0;
}

/* ---- the identity of a history ------------------------------------------ */

static void random_hex(char out[17])
{
    unsigned char b[8];
    unsigned long mix;
    int fd, i, got;
    got = 0;
    fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        got = read_all(fd, b, sizeof(b)) == 0;
        (void)close(fd);
    }
    if (!got) {
        mix = (unsigned long)time(NULL) ^ ((unsigned long)getpid() << 16) ^ (unsigned long)clock();
        for (i = 0; i < 8; i++) {
            mix = mix * 1103515245UL + 12345UL;
            b[i] = (unsigned char)(mix >> 16);
        }
    }
    for (i = 0; i < 8; i++) sprintf(out + 2 * i, "%02x", b[i]);
    out[16] = '\0';
}

static int read_hex_name(int dir, const char *name, char out[17])
{
    char text[64];
    int fd, n, i;
    struct stat info;
    fd = openat(dir, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return 0;
    if (fstat(fd, &info) || !S_ISREG(info.st_mode)) { (void)close(fd); return 0; }
    n = (int)read(fd, text, sizeof(text) - 1);
    (void)close(fd);
    if (n < 16) return 0;
    for (i = 0; i < 16; i++)
        if (!((text[i] >= '0' && text[i] <= '9') || (text[i] >= 'a' && text[i] <= 'f'))) return 0;
    memcpy(out, text, 16);
    out[16] = '\0';
    return 1;
}

static int write_hex_name(int dir, const char *name, const char *value)
{
    char text[32], temporary[64];
    int fd, ok;
    sprintf(text, "%.16s\n", value);
    sprintf(temporary, "%.40s.new", name);
    fd = openat(dir, temporary, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
    if (fd < 0) return 0;
    ok = write_all(fd, text, strlen(text)) == 0 && sync_fd(fd) == 0;
    (void)close(fd);
    ok = ok && renameat(dir, temporary, dir, name) == 0 && sync_fd(dir) == 0;
    return ok;
}

static int read_identity(int dir, char out[17])
{
    return read_hex_name(dir, IDENTITY_NAME, out);
}

static int write_identity(int dir, const char *identity)
{
    return write_hex_name(dir, IDENTITY_NAME, identity);
}

/* The physical store's own name (dsadb.instance): made anew whenever its
 * pages are rewritten other than by appending to them (a compaction, a
 * rewind, a base backup's copy or a refresh of one), so two stores of
 * one instance hold the same pages up to the shorter one's last. A base
 * backup's label keeps its source's and its own: a refresh copies only
 * the pages from the label's last on while neither changed. */
const char *db_store_instance(db_t *db)
{
    char name[DB_LIVE_NAME_BYTES];
    int dir;
    if (!db) return "";
    if (db->instance[0]) return db->instance;
    dir = db_live_directory(db);
    if (dir < 0) return "";
    /* A later generation's files have their own (dsadb.instance.N). */
    db_live_name(db, INSTANCE_NAME, name);
    if (read_hex_name(dir, name, db->instance)) return db->instance;
    if (db->read_store && !db->writer) return "";
    random_hex(db->instance);
    if (!write_hex_name(dir, name, db->instance)) db->instance[0] = '\0';
    return db->instance;
}

/* The instance as its file has it, never made: "" without one. */
const char *db_store_instance_peek(db_t *db)
{
    char name[DB_LIVE_NAME_BYTES];
    int dir;
    if (!db) return "";
    if (db->instance[0]) return db->instance;
    dir = db_live_directory(db);
    if (dir < 0) return "";
    db_live_name(db, INSTANCE_NAME, name);
    return read_hex_name(dir, name, db->instance) ? db->instance : "";
}

/* The instance of a generation an online compaction makes (live.c), in
 * its file before the generation is published. */
int db_store_instance_new(int dir, const char *name, char out[17])
{
    random_hex(out);
    return write_hex_name(dir, name, out);
}

db_status_t db_store_instance_renew(db_t *db)
{
    char name[DB_LIVE_NAME_BYTES];
    int dir;
    if (!db) return DB_ERROR;
    dir = db_live_directory(db);
    if (dir < 0) return DB_OK;
    /* A store that never had one: no base backup names it (a backup
     * reads it first, making it), so there is nothing to renew. */
    db_live_name(db, INSTANCE_NAME, name);
    if (!db->instance[0] && !read_hex_name(dir, name, db->instance)) return DB_OK;
    /* The pages are rewritten: the runs naming segments go first. */
    db_live_runs_forget(db);
    random_hex(db->instance);
    if (!write_hex_name(dir, name, db->instance)) {
        db->instance[0] = '\0';
        return db_fail(db, DB_IO, 0, "cannot write the store's instance");
    }
    return DB_OK;
}

/* The identity of the store's history: in its directory (made once),
 * copied by backups and replicas, made anew by a promotion. */
const char *db_identity(db_t *db)
{
    int dir;
    if (!db) return "";
    if (db->identity[0]) return db->identity;
    dir = db_live_directory(db);
    if (dir >= 0 && read_identity(dir, db->identity)) return db->identity;
    random_hex(db->identity);
    if (dir >= 0 && (!db->read_store || db->writer)) (void)write_identity(dir, db->identity);
    return db->identity;
}

db_status_t db_adopt_identity(db_t *db, const char *identity)
{
    int dir, i;
    if (!db || !identity || strlen(identity) != 16) return DB_ERROR;
    for (i = 0; i < 16; i++)
        if (!((identity[i] >= '0' && identity[i] <= '9') || (identity[i] >= 'a' && identity[i] <= 'f')))
            return db_fail(db, DB_RANGE, 0, "an identity is 16 hexadecimal digits");
    memcpy(db->identity, identity, 17);
    dir = db_live_directory(db);
    if (dir >= 0 && !write_identity(dir, db->identity))
        return db_fail(db, DB_IO, 0, "cannot write the store's identity");
    return DB_OK;
}

/* ---- a history's ancestors ------------------------------------------------ */

/* The histories a store's came from, oldest first, each where this one
 * left it: "identity:serial ..." (dsadb.history; empty for a first
 * history). A replica of an ancestor no further than that serial can
 * follow this history (a promoted replica's peers and cascaded replicas). */
int db_history_find(const char *history, const char *identity, unsigned long *serial)
{
    const char *p;
    if (!history || !identity || strlen(identity) != 16) return 0;
    for (p = history; *p; ) {
        while (*p == ' ' || *p == '\n') p++;
        if (!*p) break;
        if (!strncmp(p, identity, 16) && p[16] == ':') {
            *serial = strtoul(p + 17, NULL, 10);
            return 1;
        }
        while (*p && *p != ' ' && *p != '\n') p++;
    }
    return 0;
}

/* The history text well formed: entries of 16 hex digits, ':', a serial. */
static int history_valid(const char *history)
{
    const char *p;
    int i;
    if (strlen(history) >= HISTORY_BYTES) return 0;
    for (p = history; *p; ) {
        while (*p == ' ' || *p == '\n') p++;
        if (!*p) break;
        for (i = 0; i < 16; i++)
            if (!((p[i] >= '0' && p[i] <= '9') || (p[i] >= 'a' && p[i] <= 'f'))) return 0;
        if (p[16] != ':' || !(p[17] >= '0' && p[17] <= '9')) return 0;
        for (p += 17; *p >= '0' && *p <= '9'; p++) {}
        if (*p && *p != ' ' && *p != '\n') return 0;
    }
    return 1;
}

static int write_history(int dir, const char *history)
{
    int fd, ok;
    fd = openat(dir, HISTORY_NAME ".new", O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return 0;
    ok = write_all(fd, history, strlen(history)) == 0 && write_all(fd, "\n", 1) == 0 && sync_fd(fd) == 0;
    (void)close(fd);
    ok = ok && renameat(dir, HISTORY_NAME ".new", dir, HISTORY_NAME) == 0 && sync_fd(dir) == 0;
    return ok;
}

const char *db_identity_history(db_t *db)
{
    int dir, fd;
    ssize_t n;
    char text[HISTORY_BYTES];
    if (!db) return "";
    if (db->lineage) return db->lineage;
    text[0] = '\0';
    dir = db_live_directory(db);
    if (dir >= 0 && (fd = openat(dir, HISTORY_NAME, O_RDONLY)) >= 0) {
        n = read(fd, text, sizeof(text) - 1);
        (void)close(fd);
        text[n > 0 ? n : 0] = '\0';
        while (n > 0 && (text[n - 1] == '\n' || text[n - 1] == ' ')) text[--n] = '\0';
        if (!history_valid(text)) text[0] = '\0';
    }
    db->lineage = (char *)db_alloc(db, strlen(text) + 1);
    if (!db->lineage) return "";
    strcpy(db->lineage, text);
    return db->lineage;
}

static db_status_t set_history(db_t *db, const char *history)
{
    char *copy;
    int dir;
    if (!history_valid(history)) return db_fail(db, DB_RANGE, 0, "a history is identity:serial entries");
    copy = (char *)db_alloc(db, strlen(history) + 1);
    if (!copy) return db_alloc_error(db);
    strcpy(copy, history);
    dir = db_live_directory(db);
    if (dir >= 0 && !write_history(dir, copy)) {
        db_free(db, copy);
        return db_fail(db, DB_IO, 0, "cannot write the store's history");
    }
    if (db->lineage) db_free(db, db->lineage);
    db->lineage = copy;
    return DB_OK;
}

db_status_t db_adopt_history(db_t *db, const char *history)
{
    if (!db || !history) return DB_ERROR;
    return set_history(db, history);
}

db_status_t db_identity_renew(db_t *db)
{
    int dir;
    char *grown;
    const char *before;
    db_status_t status;
    /* The history left, and where: this one's first ancestor entry. */
    (void)db_identity(db);
    before = db_identity_history(db);
    grown = (char *)db_alloc(db, strlen(before) + 40);
    if (!grown) return db_alloc_error(db);
    sprintf(grown, "%s%s%s:%lu", before, before[0] ? " " : "", db->identity, db->stream_serial);
    if (strlen(grown) >= HISTORY_BYTES) {
        /* The oldest ancestors go: a replica that far behind is made anew. */
        char *cut;
        cut = strchr(grown + strlen(grown) - HISTORY_BYTES / 2, ' ');
        if (cut) memmove(grown, cut + 1, strlen(cut + 1) + 1);
    }
    random_hex(db->identity);
    dir = db_live_directory(db);
    if (dir >= 0 && !write_identity(dir, db->identity)) {
        db_free(db, grown);
        return db_fail(db, DB_IO, 0, "cannot write the store's new identity");
    }
    status = set_history(db, grown);
    db_free(db, grown);
    return status;
}

/* ---- the archive --------------------------------------------------------- */

static void archive_file_name(unsigned long first, char out[40])
{
    sprintf(out, "%08lx%08lx.dsar", high_half(first), first & 0xFFFFFFFFUL);
}

static int archive_file_first(const char *name, unsigned long *first)
{
    size_t i;
    unsigned long high, low;
    if (strlen(name) != 21 || strcmp(name + 16, ".dsar")) return 0;
    for (i = 0; i < 16; i++)
        if (!((name[i] >= '0' && name[i] <= '9') || (name[i] >= 'a' && name[i] <= 'f'))) return 0;
    {
        char part[9];
        memcpy(part, name, 8);
        part[8] = '\0';
        high = strtoul(part, NULL, 16);
        memcpy(part, name + 8, 8);
        low = strtoul(part, NULL, 16);
    }
    *first = join_halves(high, low);
    return 1;
}

/* A record's head; its CRC-32 covers the bytes too unless sealed. */
static void record_head(unsigned char *h, const pending_t *p, int sealed)
{
    put32(h + 8, high_half(p->serial));
    put32(h + 12, p->serial & 0xFFFFFFFFUL);
    put32(h + 16, high_half(p->seconds));
    put32(h + 20, p->seconds & 0xFFFFFFFFUL);
    put32(h + 24, p->micros);
    h[28] = (unsigned char)p->kind;
    put32(h, (unsigned long)p->size);
    put32(h + 4, db_crc32(db_crc32(0, h + 8, RECORD_HEAD - 8), p->bytes && !sealed ? p->bytes : h,
                          p->bytes && !sealed ? p->size : 0));
}

/* A sealed record's associated data: the history's identity, then the
 * head's serial, time and kind. */
static void record_aad(unsigned char aad[16 + RECORD_HEAD - 8], const char *identity, const unsigned char *h)
{
    memcpy(aad, identity, 16);
    memcpy(aad + 16, h + 8, RECORD_HEAD - 8);
}

/* The files of an archive, by first serial. */
typedef struct archive_files {
    unsigned long *firsts;
    size_t count;
} archive_files_t;

static int compare_serials(const void *a, const void *b)
{
    unsigned long x, y;
    x = *(const unsigned long *)a;
    y = *(const unsigned long *)b;
    return x < y ? -1 : x > y;
}

static int list_archive(const char *path, archive_files_t *out)
{
    DIR *d;
    struct dirent *e;
    size_t capacity;
    out->firsts = NULL;
    out->count = 0;
    capacity = 0;
    d = opendir(path);
    if (!d) return errno == ENOENT ? 0 : -1;
    while ((e = readdir(d)) != NULL) {
        unsigned long first;
        if (!archive_file_first(e->d_name, &first)) continue;
        if (out->count == capacity) {
            unsigned long *grown;
            capacity = capacity ? capacity * 2 : 64;
            grown = (unsigned long *)realloc(out->firsts, capacity * sizeof(unsigned long));
            if (!grown) {
                closedir(d);
                free(out->firsts);
                out->firsts = NULL;
                return -1;
            }
            out->firsts = grown;
        }
        out->firsts[out->count++] = first;
    }
    closedir(d);
    if (out->count) qsort(out->firsts, out->count, sizeof(unsigned long), compare_serials);
    return 0;
}

/* One file's records from its start: fn for each (a nonzero answer stops
 * the reading); the offset after the last whole record, its serial, the
 * file's identity and its format (ARCHIVE_PLAIN, ARCHIVE_OURS: sealed with
 * keys, or ARCHIVE_OTHER: sealed with others or none given). 0 ends
 * cleanly; -1 a header that is no archive's; -2 a sealed file whose
 * records fn would take and keys do not open (none read); -3 a sealed
 * record whose bytes are whole but whose tag does not hold (altered),
 * after the records before it. */
typedef int (*record_fn)(void *user, const db_stream_record_t *record);
enum { ARCHIVE_PLAIN, ARCHIVE_OURS, ARCHIVE_OTHER };

static int read_archive_file(const char *path, unsigned long first, char identity[17], unsigned long *last,
                             long *end, record_fn fn, void *user, int *stopped, const db_keyring_t *keys,
                             int *format, unsigned char sealed_by[16])
{
    char name[40], full[1100];
    unsigned char head[SEALED_HEAD], rec[RECORD_HEAD], trailer[SEAL_TRAILER], check[16];
    unsigned char aad[16 + RECORD_HEAD - 8];
    unsigned char *bytes;
    size_t capacity;
    unsigned long version;
    long at;
    int fd, altered;
    *stopped = 0;
    *format = ARCHIVE_PLAIN;
    archive_file_name(first, name);
    sprintf(full, "%.1000s/%s", path, name);
    fd = open(full, O_RDONLY);
    if (fd < 0) return -1;
    version = 0;
    if (read_all(fd, head, ARCHIVE_HEAD) == 0 && !memcmp(head, "DSAR", 4)) version = get32(head + 4);
    if ((version != 1 && version != 2) || join_halves(get32(head + 24), get32(head + 28)) != first ||
        (version == 2 && read_all(fd, head + ARCHIVE_HEAD, SEALED_HEAD - ARCHIVE_HEAD) != 0)) {
        (void)close(fd);
        return -1;
    }
    if (version == 2) {
        memcpy(sealed_by, head + ARCHIVE_HEAD, 16);
        if (keys) db_keyring_check(keys, check);
        *format = keys && !memcmp(check, head + ARCHIVE_HEAD, 16) ? ARCHIVE_OURS : ARCHIVE_OTHER;
        if (fn && *format != ARCHIVE_OURS) {
            (void)close(fd);
            return -2;
        }
    }
    memcpy(identity, head + 8, 16);
    identity[16] = '\0';
    at = version == 2 ? SEALED_HEAD : ARCHIVE_HEAD;
    *last = first - 1;
    bytes = NULL;
    capacity = 0;
    altered = 0;
    for (;;) {
        unsigned long size, serial;
        db_stream_record_t r;
        if (read_all(fd, rec, sizeof(rec)) != 0) break;
        size = get32(rec);
        serial = join_halves(get32(rec + 8), get32(rec + 12));
        if (size > RECORD_LIMIT || serial != *last + 1 || (rec[28] != 'S' && rec[28] != 'P' && rec[28] != 'R'))
            break;
        if (size > capacity) {
            unsigned char *grown;
            grown = (unsigned char *)realloc(bytes, size);
            if (!grown) break;
            bytes = grown;
            capacity = size;
        }
        if (size && read_all(fd, bytes, size) != 0) break;
        if (version == 1) {
            if (get32(rec + 4) != db_crc32(db_crc32(0, rec + 8, RECORD_HEAD - 8), size ? bytes : rec, size)) break;
        } else {
            /* The head's CRC, the trailer's over the sealed bytes, then
             * (when the records are read) the tag. */
            if (get32(rec + 4) != db_crc32(0, rec + 8, RECORD_HEAD - 8) ||
                read_all(fd, trailer, sizeof(trailer)) != 0 ||
                get32(trailer + SEAL_TRAILER - 4) !=
                    db_crc32(db_crc32(0, size ? bytes : rec, size), trailer, SEAL_TRAILER - 4))
                break;
            record_aad(aad, identity, rec);
            if (fn && !db_keyring_open_record(keys, aad, sizeof(aad), bytes, size, trailer)) {
                altered = 1;
                break;
            }
            at += SEAL_TRAILER;
        }
        *last = serial;
        at += RECORD_HEAD + (long)size;
        if (fn && !*stopped) {
            r.kind = rec[28];
            r.serial = serial;
            r.seconds = join_halves(get32(rec + 16), get32(rec + 20));
            r.micros = get32(rec + 24);
            r.bytes = size ? bytes : NULL;
            r.size = size;
            if (fn(user, &r)) {
                *stopped = 1;
                break;
            }
        }
    }
    free(bytes);
    (void)close(fd);
    *end = at;
    return altered ? -3 : 0;
}

static void archive_failed(struct db_archive *a, const char *what)
{
    a->failed++;
    a->failed_time = now_double();
    archive_file_name(a->first, a->failed_name);
    sprintf(a->error, "%.120s: %.60s", what, strerror(errno));
    if (a->fd >= 0) (void)close(a->fd);
    a->fd = -1;
}

static int archive_start_file(db_t *db, struct db_archive *a, unsigned long first)
{
    unsigned char head[SEALED_HEAD];
    char name[40], full[1100];
    archive_file_name(first, name);
    sprintf(full, "%.1000s/%s", a->path, name);
    a->fd = open(full, O_WRONLY | O_CREAT | O_TRUNC | O_APPEND, 0600);
    if (a->fd < 0) {
        archive_failed(a, "cannot create an archive file");
        return 0;
    }
    memset(head, 0, sizeof(head));
    memcpy(head, "DSAR", 4);
    put32(head + 4, a->keys ? 2 : 1);
    memcpy(head + 8, db_identity(db), 16);
    put32(head + 24, high_half(first));
    put32(head + 28, first & 0xFFFFFFFFUL);
    if (a->keys) db_keyring_check(a->keys, head + ARCHIVE_HEAD);
    if (write_all(a->fd, head, a->keys ? SEALED_HEAD : ARCHIVE_HEAD) != 0) {
        archive_failed(a, "cannot write an archive file");
        return 0;
    }
    (void)sync_directory(a->path);
    a->first = first;
    a->size = a->keys ? SEALED_HEAD : ARCHIVE_HEAD;
    return 1;
}

static void archive_sync_file(struct db_archive *a)
{
    if (a->fd >= 0 && sync_fd(a->fd) != 0) archive_failed(a, "cannot sync an archive file");
    a->synced = now_double();
}

/* A sealed record's bytes, written as they are sealed, under a CRC-32. */
typedef struct sealing {
    int fd;
    unsigned long crc;
} sealing_t;

static int put_sealed(void *user, const unsigned char *chunk, size_t size)
{
    sealing_t *w;
    w = (sealing_t *)user;
    w->crc = db_crc32(w->crc, chunk, size);
    return write_all(w->fd, chunk, size) != 0;
}

/* The head, the record's bytes sealed and the trailer: 1 when written. */
static int append_sealed(db_t *db, struct db_archive *a, const unsigned char *head, const pending_t *p)
{
    unsigned char aad[16 + RECORD_HEAD - 8], trailer[SEAL_TRAILER];
    sealing_t w;
    if (write_all(a->fd, head, RECORD_HEAD) != 0) return 0;
    record_aad(aad, db_identity(db), head);
    w.fd = a->fd;
    w.crc = 0;
    if (!db_keyring_seal_chunks(a->keys, aad, sizeof(aad), p->bytes, p->bytes ? p->size : 0, put_sealed, &w, trailer))
        return 0;
    put32(trailer + SEAL_TRAILER - 4, db_crc32(w.crc, trailer, SEAL_TRAILER - 4));
    return write_all(a->fd, trailer, sizeof(trailer)) == 0;
}

static void archive_append(db_t *db, struct db_archive *a, const pending_t *p)
{
    unsigned char head[RECORD_HEAD];
    if (p->serial <= a->last) return;
    if (a->fd < 0 || p->serial != a->last + 1) {
        /* A file of its own after a gap, or after a failure. */
        if (a->fd >= 0) {
            archive_sync_file(a);
            (void)close(a->fd);
            a->fd = -1;
        }
        if (!archive_start_file(db, a, p->serial)) return;
    }
    record_head(head, p, a->keys != NULL);
    if (a->keys) {
        if (!append_sealed(db, a, head, p)) {
            archive_failed(a, "cannot append to an archive file");
            return;
        }
        a->size += SEAL_TRAILER;
    } else if (write_all(a->fd, head, sizeof(head)) != 0 || (p->size && write_all(a->fd, p->bytes, p->size) != 0)) {
        archive_failed(a, "cannot append to an archive file");
        return;
    }
    a->size += RECORD_HEAD + (long)p->size;
    a->last = p->serial;
    a->archived++;
    a->last_time = now_double();
    archive_file_name(a->first, a->last_name);
    if (a->size >= DSADB_ARCHIVE_FILE_BYTES) {
        archive_sync_file(a);
        if (a->fd >= 0) (void)close(a->fd);
        a->fd = -1;
    } else if (!a->retained && a->last_time - a->synced >= 1.0) archive_sync_file(a);
}

/* The history's directory in an archive: DIR/identity when there is one
 * (or when making it); else DIR itself, as one history's directory named
 * outright. */
static void history_path(const char *directory, const char *identity, int making, char *out)
{
    struct stat st;
    size_t n;
    n = strlen(directory);
    if (n > 1000) n = 1000;
    memcpy(out, directory, n);
    out[n] = '\0';
    if (!identity || !identity[0]) return;
    out[n] = '/';
    memcpy(out + n + 1, identity, 16);
    out[n + 17] = '\0';
    if (making || (stat(out, &st) == 0 && S_ISDIR(st.st_mode))) return;
    out[n] = '\0';
}

/* Holds the history's .lock: one writer at a time. */
static int lock_history(const char *path)
{
    char full[1100];
    struct flock l;
    int fd;
    sprintf(full, "%.1000s/.lock", path);
    fd = open(full, O_RDWR | O_CREAT, 0600);
    if (fd < 0) return -1;
    memset(&l, 0, sizeof(l));
    l.l_type = F_WRLCK;
    l.l_whence = SEEK_SET;
    if (fcntl(fd, F_SETLK, &l) != 0) {
        (void)close(fd);
        return -2;
    }
    return fd;
}

/* A key file's name in a history's directory: by its keys' check value. */
static void keys_name(const unsigned char check[16], char out[48])
{
    static const char hex[] = "0123456789abcdef";
    int i;
    strcpy(out, "dsadb-");
    for (i = 0; i < 16; i++) {
        out[6 + 2 * i] = hex[check[i] >> 4];
        out[7 + 2 * i] = hex[check[i] & 15];
    }
    strcpy(out + 38, ".keys");
}

/* The store's key file beside the history's sealed files (replaced when
 * a new key wraps the same keys): a recovery that holds the store's
 * passphrase reads them with it. 1 when it is there. */
static int keep_keys(const db_keyring_t *keys, const char *path)
{
    unsigned char check[16], now[DB_KEYS_BYTES];
    char name[48], full[1100], temp[1100];
    const unsigned char *file;
    int fd, same;
    db_keyring_check(keys, check);
    keys_name(check, name);
    sprintf(full, "%.1000s/%s", path, name);
    file = db_keyring_file(keys);
    fd = open(full, O_RDONLY);
    if (fd >= 0) {
        same = read_all(fd, now, sizeof(now)) == 0 && !memcmp(now, file, sizeof(now));
        (void)close(fd);
        if (same) return 1;
    }
    sprintf(temp, "%.1000s/%s.new", path, name);
    fd = open(temp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return 0;
    if (write_all(fd, file, DB_KEYS_BYTES) != 0 || sync_fd(fd) != 0) {
        (void)close(fd);
        (void)unlink(temp);
        return 0;
    }
    (void)close(fd);
    if (rename(temp, full) != 0) {
        (void)unlink(temp);
        return 0;
    }
    (void)sync_directory(path);
    return 1;
}

void db_archive_keys_changed(db_t *db)
{
    if (db && db->archive && db->archive->keys && !keep_keys(db->archive->keys, db->archive->path))
        archive_failed(db->archive, "cannot keep the store's key file in the archive");
}

/* Archiving into directory (made if missing), in its directory for this
 * history: every synced write from now on, after its last record. A
 * history's archive ahead of this store, or another server writing it,
 * is refused. */
db_status_t db_set_archive(db_t *db, const char *directory)
{
    struct db_archive *a;
    archive_files_t files;
    char identity[17], path[1100];
    int lock;
    if (!db) return DB_ERROR;
    db_clear_error(db);
    if (!directory) {
        db_archive_close(db);
        db->stream_capture = db->stream_fn != NULL || db_retaining(db);
        return DB_OK;
    }
    if (!db->live) return db_fail(db, DB_STATE, 0, "archiving needs a live database (--database)");
    if (strlen(directory) + 18 >= sizeof(a->path)) return db_fail(db, DB_RANGE, 0, "archive path too long");
    if (mkdir(directory, 0700) != 0 && errno != EEXIST)
        return db_fail(db, DB_IO, 0, "cannot make the archive directory");
    history_path(directory, db_identity(db), 1, path);
    if (mkdir(path, 0700) != 0 && errno != EEXIST)
        return db_fail(db, DB_IO, 0, "cannot make the archive's directory for this history");
    (void)sync_directory(directory);
    if (list_archive(path, &files) != 0) return db_fail(db, DB_IO, 0, "cannot read the archive directory");
    db_archive_close(db);
    lock = lock_history(path);
    if (lock < 0) {
        free(files.firsts);
        return db_fail(db, lock == -2 ? DB_BUSY : DB_IO, 0, lock == -2 ?
                       "another server is archiving this database's history into that directory" :
                       "cannot lock the archive's directory for this history");
    }
    a = (struct db_archive *)db_alloc(db, sizeof(*a));
    if (!a) {
        free(files.firsts);
        (void)close(lock);
        return db_alloc_error(db);
    }
    memset(a, 0, sizeof(*a));
    strcpy(a->path, path);
    a->fd = -1;
    a->lock = lock;
    a->last = db->stream_serial;
    a->reset_time = now_double();
    a->keys = db_store_keys(db);
    if (a->keys && !keep_keys(a->keys, path)) {
        free(files.firsts);
        (void)close(lock);
        db_free(db, a);
        return db_fail(db, DB_IO, 0, "cannot keep the store's key file in the archive");
    }
    if (files.count) {
        unsigned long last, first;
        unsigned char sealed_by[16];
        long end;
        int stopped, format;
        first = files.firsts[files.count - 1];
        if (read_archive_file(path, first, identity, &last, &end, NULL, NULL, &stopped, a->keys, &format,
                              sealed_by) != 0) {
            free(files.firsts);
            (void)close(lock);
            db_free(db, a);
            return db_fail(db, DB_CORRUPT, 0, "the archive's last file is no archive file");
        }
        if (strcmp(identity, db_identity(db))) {
            free(files.firsts);
            (void)close(lock);
            db_free(db, a);
            return db_fail(db, DB_STATE, 0, "the archive belongs to another database's history");
        }
        if (last > db->stream_serial) {
            free(files.firsts);
            (void)close(lock);
            db_free(db, a);
            return db_fail(db, DB_STATE, 0, "the archive holds changes this database does not have: bring it "
                                            "forward from the archive (--recover-from) first");
        }
        /* Go on in that file, a torn record cut off: one sealed with these
         * keys, or plain if the store is (else the next record begins a
         * file of its own). */
        if (last == db->stream_serial && last >= first &&
            format == (a->keys ? ARCHIVE_OURS : ARCHIVE_PLAIN)) {
            char name[40], full[1100];
            archive_file_name(first, name);
            sprintf(full, "%.1000s/%s", path, name);
            a->fd = open(full, O_WRONLY | O_APPEND);
            if (a->fd >= 0 && ftruncate(a->fd, (off_t)end) != 0) {
                (void)close(a->fd);
                a->fd = -1;
            }
            if (a->fd >= 0) {
                a->first = first;
                a->size = end;
            }
        }
    }
    free(files.firsts);
    a->synced = now_double();
    db->archive = a;
    db->stream_capture = 1;
    (void)db_identity(db);
    return DB_OK;
}

/* pg_switch_wal: the file being written is synced and closed; the next
 * record starts another. */
db_status_t db_archive_switch(db_t *db)
{
    if (!db || !db->archive) return DB_OK;
    if (db->archive->fd >= 0) {
        archive_sync_file(db->archive);
        if (db->archive->fd >= 0) (void)close(db->archive->fd);
        db->archive->fd = -1;
    }
    return DB_OK;
}

void db_archive_close(db_t *db)
{
    if (!db || !db->archive) return;
    if (db->archive->fd >= 0) {
        archive_sync_file(db->archive);
        if (db->archive->fd >= 0) (void)close(db->archive->fd);
    }
    if (db->archive->lock >= 0) (void)close(db->archive->lock);
    db_free(db, db->archive);
    db->archive = NULL;
}

void db_archive_reset_stats(db_t *db)
{
    if (!db || !db->archive) return;
    db->archive->archived = db->archive->failed = 0;
    db->archive->reset_time = now_double();
}

/* pg_stat_archiver's row. */
int db_archive_stats(db_t *db, db_archive_stats_t *out)
{
    struct db_archive *a;
    memset(out, 0, sizeof(*out));
    if (!db || !db->archive) return 0;
    a = db->archive;
    out->archived = a->archived;
    out->failed = a->failed;
    out->last_name = a->archived ? a->last_name : NULL;
    out->failed_name = a->failed ? a->failed_name : NULL;
    out->last_time = a->last_time;
    out->failed_time = a->failed_time;
    out->reset_time = a->reset_time;
    out->error = a->failed ? a->error : NULL;
    out->last_serial = a->last;
    return 1;
}

/* One history's directory: its records from serial from up to limit, in
 * order, to fn until it answers nonzero (*stopped). identity, when given,
 * is the history the files must be of; *next is the serial after the last
 * record read. */
typedef struct bounded {
    record_fn fn;
    void *user;
    unsigned long limit;
    int past;
} bounded_t;

static int bounded_record(void *user, const db_stream_record_t *r)
{
    bounded_t *b;
    b = (bounded_t *)user;
    if (r->serial > b->limit) {
        b->past = 1;
        return 1;
    }
    return b->fn ? b->fn(b->user, r) : 0;
}

/* Keys for files a history sealed under another store's: that store's
 * key file in the history's directory, opened with pass (or, with none,
 * DSADB_TEST_KEY's, as a store made without a key takes it). */
static db_keyring_t *other_keys(db_t *db, const char *path, const unsigned char sealed_by[16],
                                const unsigned char *pass, size_t size)
{
    unsigned char file[DB_KEYS_BYTES];
    char name[48], full[1100];
    int fd, got;
    if (!pass) {
        pass = (const unsigned char *)getenv("DSADB_TEST_KEY");
        size = pass ? strlen((const char *)pass) : 0;
    }
    if (!pass || !size) return NULL;
    keys_name(sealed_by, name);
    sprintf(full, "%.1000s/%s", path, name);
    fd = open(full, O_RDONLY);
    if (fd < 0) return NULL;
    got = read_all(fd, file, sizeof(file)) == 0;
    (void)close(fd);
    return got ? db_keyring_unwrap(db, file, pass, size) : NULL;
}

static db_status_t read_history_dir(db_t *db, const char *path, const char *identity, unsigned long from,
                                    unsigned long limit, record_fn fn, void *user, unsigned long *next, int *stopped,
                                    const unsigned char *pass, size_t pass_size)
{
    archive_files_t files;
    size_t i;
    unsigned long expected;
    db_status_t status;
    bounded_t b;
    db_keyring_t *other;
    unsigned char other_check[16];
    *stopped = 0;
    *next = from;
    if (list_archive(path, &files) != 0) return db_fail(db, DB_IO, 0, "cannot read the archive directory");
    expected = from;
    status = DB_OK;
    b.fn = fn;
    b.user = user;
    b.limit = limit;
    b.past = 0;
    other = NULL;
    for (i = 0; i < files.count && status == DB_OK; i++) {
        char found[17];
        unsigned char sealed_by[16];
        unsigned long last;
        long end;
        int halted, rc, format;
        /* A later file starts past from: this one may hold it. */
        if (i + 1 < files.count && files.firsts[i + 1] <= from) continue;
        if (files.firsts[i] > expected) {
            if (expected <= limit) status = db_fail(db, DB_STATE, 0, "the archive has a gap before the records asked for");
            break;
        }
        rc = read_archive_file(path, files.firsts[i], found, &last, &end, bounded_record, &b, &halted,
                               db ? db_store_keys(db) : NULL, &format, sealed_by);
        if (rc == -2) {
            /* Sealed under another store's keys: its key file's. */
            if (other && memcmp(other_check, sealed_by, 16)) {
                db_keyring_free(db, other);
                other = NULL;
            }
            if (!other && (other = other_keys(db, path, sealed_by, pass, pass_size)) != NULL)
                db_keyring_check(other, other_check);
            if (other)
                rc = read_archive_file(path, files.firsts[i], found, &last, &end, bounded_record, &b, &halted,
                                       other, &format, sealed_by);
        }
        if (rc == -2) {
            status = db_fail_state(db, "28P01", DB_DENIED, 0, db && db_store_keys(db) ?
                                   "the archive is sealed with another store's key" :
                                   "the archive is sealed: read it from a store opened with its key");
            break;
        }
        if (rc == -3) {
            status = db_fail(db, DB_CORRUPT, 0, "an archive record was altered: it does not open under the key");
            break;
        }
        if (rc != 0) {
            status = db_fail(db, DB_CORRUPT, 0, "an archive file is no archive file");
            break;
        }
        if (identity && identity[0] && strcmp(found, identity)) {
            status = db_fail(db, DB_STATE, 0, "the archive belongs to another database's history");
            break;
        }
        if (last + 1 > expected) expected = last + 1;
        if (b.past) {
            /* The ancestor went on past where this history left it. */
            if (expected > limit + 1) expected = limit + 1;
            break;
        }
        if (halted) {
            *stopped = 1;
            break;
        }
    }
    free(files.firsts);
    if (other) db_keyring_free(db, other);
    *next = expected;
    return status;
}

/* Records of the archive in directory from serial from on, in order, to
 * fn until it answers nonzero; *next is the serial after the last one
 * read. The records are db's history's: each ancestor's (dsadb.history)
 * from its own directory up to where this history left it, then this
 * one's; with no directory for the history, directory itself is read as
 * one history's. No gap may follow from. */
db_status_t db_archive_read(db_t *db, const char *directory, unsigned long from,
                            int (*fn)(void *user, const db_stream_record_t *record), void *user,
                            unsigned long *next)
{
    return db_archive_read_keyed(db, directory, NULL, 0, from, fn, user, next);
}

db_status_t db_archive_read_keyed(db_t *db, const char *directory, const void *pass, size_t pass_size,
                                  unsigned long from, int (*fn)(void *user, const db_stream_record_t *record),
                                  void *user, unsigned long *next)
{
    char path[1100], own[17], ancestor[17];
    const char *history, *p;
    unsigned long at, fork;
    int stopped;
    db_status_t status;
    *next = from;
    if (strlen(directory) > 1000) return db_fail(db, DB_RANGE, 0, "archive path too long");
    own[0] = '\0';
    if (db && db->identity[0]) strcpy(own, db->identity);
    history = db ? db_identity_history(db) : "";
    at = from;
    /* The ancestors whose part of the history from falls in. */
    for (p = history; own[0] && *p; ) {
        while (*p == ' ') p++;
        if (!*p) break;
        memcpy(ancestor, p, 16);
        ancestor[16] = '\0';
        fork = strtoul(p + 17, NULL, 10);
        while (*p && *p != ' ') p++;
        if (at > fork) continue;
        sprintf(path, "%.1000s/%s", directory, ancestor);
        status = read_history_dir(db, path, ancestor, at, fork, fn, user, next, &stopped,
                                  (const unsigned char *)pass, pass_size);
        if (status != DB_OK || stopped || *next <= fork) return status;
        at = *next;
    }
    history_path(directory, own[0] ? own : NULL, 0, path);
    status = read_history_dir(db, path, own[0] ? own : NULL, at, (unsigned long)-1, fn, user, next, &stopped,
                              (const unsigned char *)pass, pass_size);
    return status;
}

/* ---- applying records (replicas, recovery) -------------------------------- */

db_status_t db_stream_apply(db_t *db, const db_stream_record_t *record)
{
    db_status_t status;
    if (!db || !record) return DB_ERROR;
    db_clear_error(db);
    if (db->read_store) return db_fail(db, DB_STATE, 0, "replica apply requires a resident database");
    if (db_check_usable(db) != DB_OK) return db->error.code;
    if (record->serial <= db->stream_serial) return DB_OK;
    if (record->serial != db->stream_serial + 1) {
        char message[120];
        sprintf(message, "the change stream skips from %lu to %lu", db->stream_serial, record->serial);
        return db_fail_state(db, "55000", DB_STATE, 0, message);
    }
    if (db->transaction || db->parked) return db_fail(db, DB_STATE, 0, "a transaction is open");
    /* A store that compacted in the background numbers its rows its own
     * way in memory: they take its store's slots, as the records do. */
    status = db_store_maps_settle(db);
    if (status != DB_OK) return status;
    db->applying = 1;
    if (record->kind == 'P') {
        status = db_vacuum(db);
        if (status == DB_OK) db->stream_serial = record->serial;
    } else if (record->kind == 'S') {
        status = db_delta_replay_bytes(db, record->bytes, record->size);
        if (status != DB_OK) {
            db->applying = 0;
            db->uncertain = 1;
            return status;
        }
        if (db->live) status = db_live_append(db, record->bytes, record->size);
        else db->stream_serial = record->serial;
    } else if (record->kind == 'R') {
        /* A background compaction's renumbering: the rows take the slots
         * the primary's store gives them. A replica's store records it
         * first, a segment of its own, and opens with them so. */
        status = db_renumber_rows(db, record->bytes, record->size, 0);
        if (status == DB_OK && db->live) status = db_live_append_renumbering(db, record->bytes, record->size);
        if (status == DB_OK) {
            status = db_renumber_rows(db, record->bytes, record->size, 1);
            if (status != DB_OK && db->live) {
                db->applying = 0;
                db->uncertain = 1;
                return status;
            }
        }
        if (status == DB_OK && !db->live) db->stream_serial = record->serial;
    } else status = db_fail(db, DB_CORRUPT, 0, "unknown change record");
    db->applying = 0;
    if (status == DB_OK) {
        db->applied_seconds = record->seconds;
        db->applied_micros = record->micros;
    }
    return status;
}

/* ---- the store's own history for its replication slots ---------------------- */

/* A live store with replication slots keeps the records they have not
 * confirmed in dsadb.slots, beside its pages: files as an archive's,
 * appended as the log is synced. Unlike an archive's they are not synced
 * every second. The store itself holds every segment since its last
 * compaction, so opening it writes again what a crash took from the end
 * of the files (db_retention_heal), and a compaction syncs them before it
 * rewrites the segments (db_retention_sync). The files every slot has
 * confirmed go (db_retention_prune); the last slot's drop removes the
 * directory. One process holds a store alone (resident), so one writer. */

#define RETAINED_NAME "dsadb.slots"
#define NO_SERIAL ((unsigned long)-1)

/* A directory of archive files the store keeps beside its pages. */
static int kept_dir(db_t *db, const char *name, char out[1100])
{
    const char *store;
    store = db_live_path(db);
    if (!store || strlen(store) + strlen(name) + 2 > 1000) return 0;
    sprintf(out, "%.900s/%.90s", store, name);
    return 1;
}

int db_retaining(db_t *db)
{
    struct db_archive **slot;
    slot = db_live_retained(db);
    return slot && *slot;
}

static struct db_archive *retained_of(db_t *db)
{
    struct db_archive **slot;
    slot = db_live_retained(db);
    return slot ? *slot : NULL;
}

/* The history's files go (its lock and directory stay). */
static void remove_retained_files(const char *path)
{
    archive_files_t files;
    size_t i;
    char name[40], full[1100];
    if (list_archive(path, &files) != 0) return;
    for (i = 0; i < files.count; i++) {
        archive_file_name(files.firsts[i], name);
        sprintf(full, "%.1000s/%s", path, name);
        (void)unlink(full);
    }
    free(files.firsts);
    (void)sync_directory(path);
}

/* A history that begins after serial last: its first file, empty, names
 * the next one. */
static db_status_t begin_kept(db_t *db, struct db_archive *a, unsigned long last)
{
    if (a->fd >= 0) (void)close(a->fd);
    a->fd = -1;
    remove_retained_files(a->path);
    a->last = last;
    if (!archive_start_file(db, a, a->last + 1)) return db_fail(db, DB_IO, 0, "cannot write the slots' history");
    archive_sync_file(a);
    return a->fd >= 0 ? DB_OK : db_fail(db, DB_IO, 0, "cannot sync the slots' history");
}

static void retained_free(db_t *db, struct db_archive *a)
{
    if (a->fd >= 0) {
        archive_sync_file(a);
        if (a->fd >= 0) (void)close(a->fd);
    }
    if (a->lock >= 0) (void)close(a->lock);
    db_free(db, a);
}

/* Archive files kept beside the store (name), opened: made (create) to
 * begin after serial begin, or found and gone on with after their last
 * whole record (a torn one cut off). Files of another history, or that do
 * not read, leave *slot's last NO_SERIAL. what names them in errors. */
static db_status_t kept_open(db_t *db, struct db_archive **slot, const char *name, const char *what, int create,
                             unsigned long begin)
{
    struct db_archive *a;
    archive_files_t files;
    char path[1100], identity[17], message[160];
    struct stat st;
    int lock;
    if (*slot) return DB_OK;
    if (!kept_dir(db, name, path)) {
        sprintf(message, "the store's path is too long for its %s", what);
        return db_fail(db, DB_RANGE, 0, message);
    }
    if (stat(path, &st) != 0) {
        if (!create) return DB_OK;
        if (mkdir(path, 0700) != 0 && errno != EEXIST) {
            sprintf(message, "cannot make the %s directory", what);
            return db_fail(db, DB_IO, 0, message);
        }
        (void)sync_directory(db_live_path(db));
    } else if (!S_ISDIR(st.st_mode)) {
        sprintf(message, "%.60s is not a directory", name);
        return db_fail(db, DB_FORMAT, 0, message);
    }
    lock = lock_history(path);
    if (lock < 0) {
        sprintf(message, "cannot lock the %s", what);
        return db_fail(db, lock == -2 ? DB_BUSY : DB_IO, 0, message);
    }
    a = (struct db_archive *)db_alloc(db, sizeof(*a));
    if (!a) {
        (void)close(lock);
        return db_alloc_error(db);
    }
    memset(a, 0, sizeof(*a));
    strcpy(a->path, path);
    a->fd = -1;
    a->lock = lock;
    a->retained = 1;
    a->last = NO_SERIAL;
    a->reset_time = a->synced = now_double();
    a->keys = db_store_keys(db);
    if (list_archive(path, &files) != 0) {
        retained_free(db, a);
        sprintf(message, "cannot read the %s", what);
        return db_fail(db, DB_IO, 0, message);
    }
    if (files.count) {
        unsigned long last, first;
        unsigned char sealed_by[16];
        long end;
        int stopped, format;
        first = files.firsts[files.count - 1];
        if (read_archive_file(path, first, identity, &last, &end, NULL, NULL, &stopped, a->keys, &format,
                              sealed_by) == 0 && !strcmp(identity, db_identity(db)) &&
            format == (a->keys ? ARCHIVE_OURS : ARCHIVE_PLAIN)) {
            char file[40], full[1100];
            archive_file_name(first, file);
            sprintf(full, "%.1000s/%s", path, file);
            a->fd = open(full, O_WRONLY | O_APPEND);
            if (a->fd >= 0 && ftruncate(a->fd, (off_t)end) != 0) {
                (void)close(a->fd);
                a->fd = -1;
            }
            if (a->fd >= 0) {
                a->first = first;
                a->size = end;
                a->last = last;
            }
        }
    }
    free(files.firsts);
    *slot = a;
    if (create && a->last == NO_SERIAL) return begin_kept(db, a, begin);
    return DB_OK;
}

/* The slots' history opened: made (create) to begin at the store's next
 * serial, or found beside the store and gone on with after its last whole
 * record (a torn one cut off). Files of another history, or that do not
 * read, begin again once the store is open (db_retention_settled). */
db_status_t db_retention_open(db_t *db, int create)
{
    struct db_archive **slot;
    db_status_t status;
    slot = db_live_retained(db);
    if (!slot) return create ? db_fail_state(db, "55000", DB_STATE, 0, "replication slots need a live database that "
                                             "one process holds (--database)") : DB_OK;
    if (*slot) return DB_OK;
    status = kept_open(db, slot, RETAINED_NAME, "slots' history", create, db->stream_serial);
    if (*slot) db->stream_capture = 1;
    return status;
}

/* Opening the store: the segments its replay reads that the history
 * lacks go to it (an image's as a marker, without its bytes). */
int db_retention_wants(db_t *db, unsigned long serial)
{
    struct db_archive *a;
    a = retained_of(db);
    return a && a->last != NO_SERIAL && serial > a->last;
}

void db_retention_heal(db_t *db, int kind, unsigned long serial, const unsigned char *bytes, size_t size)
{
    struct db_archive *a;
    pending_t p;
    a = retained_of(db);
    if (!a || a->last == NO_SERIAL || serial <= a->last) return;
    memset(&p, 0, sizeof(p));
    p.kind = kind;
    p.serial = serial;
    now_parts(&p.seconds, &p.micros);
    p.bytes = (unsigned char *)bytes;
    p.size = bytes ? size : 0;
    archive_append(db, a, &p);
}

/* The store open: what was healed made durable; a history ahead of the
 * store (an older copy of the store put back) or none readable begins
 * again at the store's serial. */
db_status_t db_retention_settled(db_t *db)
{
    struct db_archive *a;
    a = retained_of(db);
    if (!a) return DB_OK;
    if (a->last == NO_SERIAL || a->last > db->stream_serial) return begin_kept(db, a, db->stream_serial);
    archive_sync_file(a);
    return DB_OK;
}

/* Before a compaction rewrites the store's segments, the history holds
 * them durably. */
db_status_t db_retention_sync(db_t *db)
{
    struct db_archive *a;
    unsigned long failed;
    a = retained_of(db);
    if (!a) return DB_OK;
    failed = a->failed;
    if (a->fd >= 0) archive_sync_file(a);
    if (sync_directory(a->path) != 0 || a->failed != failed)
        return db_fail(db, DB_IO, 0, "cannot sync the slots' history before the compaction");
    return DB_OK;
}

/* The files whose records every slot has confirmed (all at or before
 * serial) go; the one being written stays. */
void db_retention_prune(db_t *db, unsigned long serial)
{
    struct db_archive *a;
    archive_files_t files;
    size_t i;
    char name[40], full[1100];
    a = retained_of(db);
    if (!a || list_archive(a->path, &files) != 0) return;
    for (i = 0; i + 1 < files.count; i++) {
        if (files.firsts[i + 1] > serial + 1 || files.firsts[i] == a->first) break;
        archive_file_name(files.firsts[i], name);
        sprintf(full, "%.1000s/%s", a->path, name);
        (void)unlink(full);
    }
    free(files.firsts);
}

/* At close; or (remove) when the last slot goes, with its directory. */
void db_retention_close(db_t *db, int remove)
{
    struct db_archive **slot;
    char path[1100];
    slot = db_live_retained(db);
    if (!slot || !*slot) return;
    strcpy(path, (*slot)->path);
    retained_free(db, *slot);
    *slot = NULL;
    if (remove) {
        char lock[1100];
        remove_retained_files(path);
        sprintf(lock, "%.1000s/.lock", path);
        (void)unlink(lock);
        (void)rmdir(path);
        (void)sync_directory(db_live_path(db));
    }
    db->stream_capture = db->stream_fn != NULL || db->archive != NULL;
}

db_status_t db_slot_history_read(db_t *db, unsigned long from,
                                 int (*fn)(void *user, const db_stream_record_t *record), void *user,
                                 unsigned long *next)
{
    struct db_archive *a;
    int stopped;
    if (!db || !next) return DB_ERROR;
    *next = from;
    a = retained_of(db);
    if (!a) return DB_OK;
    return read_history_dir(db, a->path, NULL, from, NO_SERIAL, fn, user, next, &stopped, NULL, 0);
}

int db_slot_history_first(db_t *db, unsigned long *first)
{
    struct db_archive *a;
    archive_files_t files;
    a = retained_of(db);
    if (!a || list_archive(a->path, &files) != 0) return 0;
    if (!files.count) {
        free(files.firsts);
        return 0;
    }
    *first = files.firsts[0];
    free(files.firsts);
    return 1;
}

/* ---- a standby's own log ---------------------------------------------------- */

/* A replica's records from its primary are kept in dsadb.received as they
 * arrive, and synced once per round (db_received_sync). The standby then
 * confirms a record as flushed once it holds it, before it applies it,
 * as PostgreSQL's walreceiver writes WAL before its replay: a synchronous
 * primary's commits need not wait for the standby's queries to let the
 * changes in. Opening the store again finds what was received and not yet
 * applied (db_received_read); applied files go (db_received_prune); a
 * promotion removes the log once all of it is applied. */

#define RECEIVED_NAME "dsadb.received"

static struct db_archive *received_of(db_t *db)
{
    struct db_archive **slot;
    slot = db_live_received(db);
    return slot ? *slot : NULL;
}

db_status_t db_received_open(db_t *db, int create)
{
    struct db_archive **slot, *a;
    archive_files_t files;
    db_status_t status;
    if (!db) return DB_ERROR;
    slot = db_live_received(db);
    if (!slot) return DB_OK;
    if (*slot) return DB_OK;
    status = kept_open(db, slot, RECEIVED_NAME, "standby's log", create, db->stream_serial);
    if (status != DB_OK || !*slot) return status;
    a = *slot;
    /* Its records must follow the store's on: a log of another history,
     * behind the store, or with a gap after it begins again. */
    if (a->last == NO_SERIAL || a->last < db->stream_serial) return begin_kept(db, a, db->stream_serial);
    if (list_archive(a->path, &files) != 0) return db_fail(db, DB_IO, 0, "cannot read the standby's log");
    if (!files.count || files.firsts[0] > db->stream_serial + 1) {
        free(files.firsts);
        return begin_kept(db, a, db->stream_serial);
    }
    free(files.firsts);
    return DB_OK;
}

db_status_t db_received_append(db_t *db, const db_stream_record_t *record)
{
    struct db_archive *a;
    pending_t p;
    unsigned long failed;
    a = received_of(db);
    if (!a) return DB_OK;
    memset(&p, 0, sizeof(p));
    p.kind = record->kind;
    p.serial = record->serial;
    p.seconds = record->seconds;
    p.micros = record->micros;
    p.bytes = (unsigned char *)record->bytes;
    p.size = record->bytes ? record->size : 0;
    failed = a->failed;
    archive_append(db, a, &p);
    return a->failed == failed ? DB_OK : db_fail(db, DB_IO, 0, "cannot write the standby's log");
}

db_status_t db_received_sync(db_t *db)
{
    struct db_archive *a;
    unsigned long failed;
    a = received_of(db);
    if (!a || a->fd < 0) return DB_OK;
    failed = a->failed;
    archive_sync_file(a);
    return a->failed == failed ? DB_OK : db_fail(db, DB_IO, 0, "cannot sync the standby's log");
}

/* The log begun again after serial after (what follows it went to
 * another history): the caller appends what it keeps again. */
db_status_t db_received_restart(db_t *db, unsigned long after)
{
    struct db_archive *a;
    a = received_of(db);
    return a ? begin_kept(db, a, after) : DB_OK;
}

unsigned long db_received_last(db_t *db)
{
    struct db_archive *a;
    a = received_of(db);
    return a && a->last != NO_SERIAL ? a->last : 0;
}

int db_receiving(db_t *db)
{
    return received_of(db) != NULL;
}

db_status_t db_received_read(db_t *db, unsigned long from, int (*fn)(void *user, const db_stream_record_t *record),
                             void *user, unsigned long *next)
{
    struct db_archive *a;
    int stopped;
    if (!db || !next) return DB_ERROR;
    *next = from;
    a = received_of(db);
    if (!a) return DB_OK;
    return read_history_dir(db, a->path, NULL, from, NO_SERIAL, fn, user, next, &stopped, NULL, 0);
}

void db_received_prune(db_t *db, unsigned long applied)
{
    struct db_archive *a;
    archive_files_t files;
    size_t i;
    char name[40], full[1100];
    a = received_of(db);
    if (!a || list_archive(a->path, &files) != 0) return;
    for (i = 0; i + 1 < files.count; i++) {
        if (files.firsts[i + 1] > applied + 1 || files.firsts[i] == a->first) break;
        archive_file_name(files.firsts[i], name);
        sprintf(full, "%.1000s/%s", a->path, name);
        (void)unlink(full);
    }
    free(files.firsts);
}

void db_received_close(db_t *db, int remove)
{
    struct db_archive **slot;
    char path[1100];
    slot = db ? db_live_received(db) : NULL;
    if (!slot || !*slot) return;
    strcpy(path, (*slot)->path);
    retained_free(db, *slot);
    *slot = NULL;
    if (remove) {
        char lock[1100];
        remove_retained_files(path);
        sprintf(lock, "%.1000s/.lock", path);
        (void)unlink(lock);
        (void)rmdir(path);
        (void)sync_directory(db_live_path(db));
    }
}

/* ---- base backups ------------------------------------------------------------ */

int db_backup_label_write(const char *directory, const db_backup_label_t *label)
{
    char path[1100], temporary[1100], text[400];
    unsigned long seconds, micros;
    int fd, ok, dir;
    if (!directory || !label) return 0;
    now_parts(&seconds, &micros);
    sprintf(path, "%.1000s/" LABEL_NAME, directory);
    sprintf(temporary, "%.1000s/" LABEL_NAME ".new", directory);
    sprintf(text, "identity %.16s\nserial %lu\npages %lu\ntime %lu.%06lu\nversion %.40s\n"
            "source %.16s\nstore %.16s\nfirst %lu\n", label->identity, label->serial, label->pages, seconds, micros,
            db_version(), label->source, label->store, label->first);
    fd = open(temporary, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return 0;
    ok = write_all(fd, text, strlen(text)) == 0 && sync_fd(fd) == 0;
    (void)close(fd);
    ok = ok && rename(temporary, path) == 0;
    if (ok) {
        dir = open(directory, O_RDONLY | O_DIRECTORY);
        ok = dir >= 0 && sync_fd(dir) == 0;
        if (dir >= 0) (void)close(dir);
    }
    return ok;
}

static void label_hex(const char *text, const char *key, char out[17])
{
    const char *p;
    size_t n, i;
    n = strlen(key);
    out[0] = '\0';
    for (p = text; *p; p = strchr(p, '\n') ? strchr(p, '\n') + 1 : p + strlen(p)) {
        if (strncmp(p, key, n) || p[n] != ' ') continue;
        for (i = 0; i < 16; i++) {
            char ch;
            ch = p[n + 1 + i];
            if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'))) {
                out[0] = '\0';
                return;
            }
            out[i] = ch;
        }
        out[16] = '\0';
        return;
    }
}

static int label_number(const char *text, const char *key, unsigned long *out)
{
    const char *p;
    char *end;
    size_t n;
    n = strlen(key);
    for (p = text; *p; p = strchr(p, '\n') ? strchr(p, '\n') + 1 : p + strlen(p)) {
        if (strncmp(p, key, n) || p[n] != ' ') continue;
        *out = strtoul(p + n + 1, &end, 10);
        return end != p + n + 1;
    }
    return 0;
}

int db_backup_label_read(const char *directory, db_backup_label_t *label)
{
    char path[1100], text[1024];
    int fd, n;
    if (!directory || !label) return 0;
    memset(label, 0, sizeof(*label));
    sprintf(path, "%.1000s/" LABEL_NAME, directory);
    fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    n = (int)read(fd, text, sizeof(text) - 1);
    (void)close(fd);
    if (n <= 0) return 0;
    text[n] = '\0';
    label_hex(text, "identity", label->identity);
    label_hex(text, "source", label->source);
    label_hex(text, "store", label->store);
    if (!label_number(text, "first", &label->first)) label->first = 0;
    return label->identity[0] && label_number(text, "serial", &label->serial) &&
           label_number(text, "pages", &label->pages);
}

static int write_label(const char *directory, db_t *source, db_t *copy, unsigned long serial, unsigned long pages,
                       unsigned long first)
{
    db_backup_label_t label;
    memset(&label, 0, sizeof(label));
    memcpy(label.identity, source->identity, 17);
    memcpy(label.source, db_store_instance(source), 17);
    label.serial = serial;
    label.pages = pages;
    label.first = first;
    memcpy(label.store, db_store_instance(copy), 17);
    return db_backup_label_write(directory, &label);
}

/* A base backup into directory (made, or empty): the store's pages as of
 * now, its identity and a label (backup_label: identity, serial, pages,
 * time). Opened, it is the database at this serial; an archive's later
 * records bring it forward (db_recover). */
/* Whether a backup's store still holds its source's pages up to the
 * label's last but one: both instances unchanged since the label, the
 * copy no shorter than the label says, page 0 alike on both. The first
 * page to copy then; else 0 (all of them). */
static unsigned long refresh_from(db_t *db, db_t *copy, const db_backup_label_t *label, unsigned long pages)
{
    unsigned char *a, *b;
    unsigned long from;
    if (!label->source[0] || !label->store[0] || label->pages == 0 || label->pages > pages) return 0;
    if (strcmp(label->source, db_store_instance(db)) || strcmp(label->store, db_store_instance(copy))) return 0;
    if (copy->restoring || db_store_pages(copy) < label->pages) return 0;
    a = (unsigned char *)db_alloc(db, 2 * DB_PAGE_BYTES);
    if (!a) return 0;
    b = a + DB_PAGE_BYTES;
    from = label->pages - 1;
    if (db_store_read(db, 0, a) != DB_OK || db_store_read(copy, 0, b) != DB_OK || memcmp(a, b, DB_PAGE_BYTES))
        from = 0;
    if (from > 1 && (db_store_read(db, from - 1, a) != DB_OK || db_store_read(copy, from - 1, b) != DB_OK ||
                     memcmp(a, b, DB_PAGE_BYTES)))
        from = 0;
    db_free(db, a);
    return from;
}

/* target NULL: the copy sealed as the source is (the same keys, or
 * plain); else under target's key (plain without one). */
static db_status_t backup_into(db_t *db, const char *directory, int refresh, unsigned long *first,
                               const db_config_t *target)
{
    db_t *copy;
    db_status_t status;
    db_backup_label_t label;
    unsigned long pages, page, serial, from;
    unsigned char *buffer;
    int dir;
    if (first) *first = 0;
    if (!db || !directory) return DB_ERROR;
    db_clear_error(db);
    if (!db->live) return db_fail(db, DB_STATE, 0, "a base backup needs a live database (--database)");
    if (db->transaction) return db_fail(db, DB_STATE, 0, "a base backup cannot run inside a transaction");
    status = db_sync(db);
    if (status != DB_OK) return status;
    serial = db->stream_serial;
    pages = db_store_pages(db);
    (void)db_identity(db);
    (void)db_store_instance(db);
    from = 0;
    copy = NULL;
    if (refresh && db_backup_label_read(directory, &label) &&
        db_open_backup_store(directory, db_store_keys(db), db_store_compressed(db), target, 1, &copy) == DB_OK) {
        from = refresh_from(db, copy, &label, pages);
        status = db_store_refresh_begin(copy);
        if (status != DB_OK) {
            status = db_fail(db, status, 0, db_last_error(copy)->message);
            db_close(copy);
            return status;
        }
    } else {
        status = db_open_backup_store(directory, db_store_keys(db), db_store_compressed(db), target, 0, &copy);
        if (status != DB_OK) return db_fail(db, status, 0, "cannot make the backup's live directory");
        if (db_store_pages(copy) != 0) {
            db_close(copy);
            return db_fail(db, DB_STATE, 0, refresh ? "the backup's directory holds a database without a backup_label" :
                           "the backup's directory holds a database already (--incremental refreshes a base backup)");
        }
    }
    buffer = (unsigned char *)db_alloc(db, DB_PAGE_BYTES);
    if (!buffer) {
        db_close(copy);
        return db_alloc_error(db);
    }
    status = DB_OK;
    for (page = from; page < pages && status == DB_OK; page++) {
        status = db_store_read(db, page, buffer);
        if (status == DB_OK && db_store_write(copy, page, buffer) != DB_OK)
            status = db_fail(db, DB_IO, 0, db_last_error(copy)->message);
    }
    db_free(db, buffer);
    if (status == DB_OK && db_store_truncate(copy, pages) != DB_OK)
        status = db_fail(db, DB_IO, 0, "cannot cut the backup's store to its source's pages");
    if (status == DB_OK && db_store_written(copy) != DB_OK)
        status = db_fail(db, DB_IO, 0, "cannot sync the backup's pages");
    dir = db_live_directory(copy);
    if (status == DB_OK && (dir < 0 || !write_identity(dir, db->identity)))
        status = db_fail(db, DB_IO, 0, "cannot write the backup's identity");
    if (status == DB_OK && !write_history(dir, db_identity_history(db)))
        status = db_fail(db, DB_IO, 0, "cannot write the backup's history");
    if (status == DB_OK && !write_label(directory, db, copy, serial, pages, from))
        status = db_fail(db, DB_IO, 0, "cannot write the backup's label");
    db_close(copy);
    if (status == DB_OK && first) *first = from;
    return status;
}

db_status_t db_backup(db_t *db, const char *directory)
{
    return backup_into(db, directory, 0, NULL, NULL);
}

db_status_t db_backup_with_key(db_t *db, const char *directory, const void *key, size_t size,
                               unsigned long iterations)
{
    db_config_t target;
    db_config_init(&target);
    target.encryption_key = key;
    target.encryption_key_size = key ? size : 0;
    target.encryption_iterations = iterations;
    target.page_compression = db_store_compressed(db);
    return backup_into(db, directory, 0, NULL, &target);
}

db_status_t db_backup_as(db_t *db, const char *directory, const db_config_t *target)
{
    db_config_t full;
    if (!target) return db_backup(db, directory);
    full = *target;
    if (!full.encryption_key) full.encryption_key_size = 0;
    return backup_into(db, directory, 0, NULL, &full);
}

int db_compressed(const db_t *db)
{
    return db_store_compressed(db);
}

db_status_t db_backup_refresh(db_t *db, const char *directory, unsigned long *first)
{
    return backup_into(db, directory, 1, first, NULL);
}

/* ---- point-in-time recovery -------------------------------------------------- */

typedef struct recovery {
    db_t *db;
    unsigned long target_serial;     /* 0: none */
    int has_time, inclusive;
    unsigned long target_seconds, target_micros;
    unsigned long applied;
    db_status_t status;
    int reached;
} recovery_t;

static int recover_record(void *user, const db_stream_record_t *r)
{
    recovery_t *rc;
    rc = (recovery_t *)user;
    if (r->serial <= rc->db->stream_serial) return 0;
    if (rc->target_serial && (r->serial > rc->target_serial || (!rc->inclusive && r->serial == rc->target_serial))) {
        rc->reached = 1;
        return 1;
    }
    if (rc->has_time) {
        int after, same;
        after = r->seconds > rc->target_seconds ||
                (r->seconds == rc->target_seconds && r->micros > rc->target_micros);
        same = r->seconds == rc->target_seconds && r->micros == rc->target_micros;
        /* A compaction belongs to the history before it. */
        if (r->kind == 'S' && (after || (same && !rc->inclusive))) {
            rc->reached = 1;
            return 1;
        }
    }
    rc->status = db_stream_apply(rc->db, r);
    if (rc->status != DB_OK) return 1;
    rc->applied++;
    return 0;
}

/* Recovery: the archive's records after the database's serial, applied
 * in order up to a target: a time (UTC seconds and microseconds; records
 * at it included unless exclusive), or a serial (0: none). With neither,
 * to the archive's end. *applied counts them. */
db_status_t db_recover_to(db_t *db, const char *archive, const void *pass, size_t pass_size, int has_time,
                          unsigned long seconds, unsigned long micros, unsigned long target_serial, int inclusive,
                          unsigned long *applied)
{
    recovery_t rc;
    unsigned long next;
    db_status_t status;
    long saved;
    if (!db || !archive) return DB_ERROR;
    db_clear_error(db);
    if (db->transaction) return db_fail(db, DB_STATE, 0, "recovery cannot run inside a transaction");
    if (target_serial && target_serial < db->stream_serial)
        return db_fail(db, DB_STATE, 0, "the recovery target precedes the database's own changes");
    (void)db_identity(db);
    memset(&rc, 0, sizeof(rc));
    rc.db = db;
    rc.target_serial = target_serial;
    rc.has_time = has_time;
    rc.target_seconds = seconds;
    rc.target_micros = micros;
    rc.inclusive = inclusive;
    rc.status = DB_OK;
    /* One sync at the end: recovery's commits wait for it. */
    saved = db->settings[DB_SETTING_SYNCHRONOUS_COMMIT];
    db->settings[DB_SETTING_SYNCHRONOUS_COMMIT] = 0;
    status = db_archive_read_keyed(db, archive, pass, pass_size, db->stream_serial + 1, recover_record, &rc, &next);
    db->settings[DB_SETTING_SYNCHRONOUS_COMMIT] = saved;
    if (status == DB_OK) status = rc.status;
    /* What was applied made durable; a failure's message kept. */
    if (db->live) {
        db_error_t failure;
        failure = db->error;
        if (db_sync(db) != DB_OK && status == DB_OK) status = db->error.code;
        else if (status != DB_OK) db->error = failure;
    }
    /* Stopped short of the archive's end: the archive goes on past this
     * point, and the database's later changes would take serials it has
     * already given other records. A history of its own begins here (as
     * PostgreSQL's new timeline): a new identity, an archive of its own. */
    if (status == DB_OK && rc.reached) status = db_identity_renew(db);
    if (applied) *applied = rc.applied;
    return status;
}

db_status_t db_recover(db_t *db, const char *archive, const char *target_time, unsigned long target_serial,
                       int inclusive, unsigned long *applied)
{
    return db_recover_with_key(db, archive, NULL, 0, target_time, target_serial, inclusive, applied);
}

db_status_t db_recover_with_key(db_t *db, const char *archive, const void *key, size_t key_size,
                                const char *target_time, unsigned long target_serial, int inclusive,
                                unsigned long *applied)
{
    db_value_t at;
    db_status_t status;
    unsigned long seconds, micros;
    if (applied) *applied = 0;
    if (!db) return DB_ERROR;
    if (db->read_store) return db_fail(db, DB_STATE, 0, "archive recovery requires a resident database");
    seconds = micros = 0;
    if (target_time) {
        status = db_parse_temporal(db, target_time, strlen(target_time), DB_TIMESTAMP_TZ, 0, &at);
        if (status != DB_OK) return status;
        /* The value's fields are UTC; day 719162 is 1970-01-01. */
        if (at.u.temporal.day < 719162L) return db_fail(db, DB_RANGE, 0, "the recovery target precedes 1970");
        seconds = (unsigned long)(at.u.temporal.day - 719162L) * 86400UL + (unsigned long)at.u.temporal.second;
        micros = (unsigned long)at.u.temporal.microsecond;
    }
    return db_recover_to(db, archive, key_size ? key : NULL, key_size, target_time != NULL, seconds, micros,
                         target_serial, inclusive, applied);
}

/* ---- standby ----------------------------------------------------------------- */

void db_set_standby(db_t *db, int on)
{
    if (!db) return;
    db->standby = on != 0;
    if (!on) db->promote_requested = db->replay_paused = 0;
}

int db_replay_paused(db_t *db)
{
    return db && db->standby && db->replay_paused;
}

int db_promote_requested(db_t *db)
{
    return db && db->promote_requested;
}

void db_set_replication_source(db_t *db, db_replication_fn fn, void *user)
{
    if (!db) return;
    db->replication = fn;
    db->replication_user = user;
}

int db_is_standby(db_t *db)
{
    return db && db->standby;
}

void db_request_promote(db_t *db)
{
    if (db && db->standby) db->promote_requested = 1;
}

void db_set_fenced(db_t *db, int on)
{
    if (db) db->fenced = on != 0;
}

int db_is_fenced(db_t *db)
{
    return db && db->fenced;
}

void db_stream_close(db_t *db)
{
    size_t i;
    db_archive_close(db);
    if (db->lineage) {
        db_free(db, db->lineage);
        db->lineage = NULL;
    }
    if (db->stream_pending_ready) {
        for (i = 0; i < ds_vec_size(&db->stream_pending); i++)
            db_free(db, ((pending_t *)ds_vec_at(&db->stream_pending, i))->bytes);
        ds_vec_destroy(&db->stream_pending);
        db->stream_pending_ready = 0;
    }
    if (db->stream_tee_ready) {
        ds_vec_destroy(&db->stream_tee);
        db->stream_tee_ready = 0;
    }
    db->stream_capture = 0;
    db->stream_fn = NULL;
}
