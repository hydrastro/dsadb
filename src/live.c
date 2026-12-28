#define _POSIX_C_SOURCE 200809L
#include "snapshot.h"
#include "cipher.h"
#include "pack.h"
#include <dsa/structures/posix_store.h>
#include <dsa/structures/wal_store.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <pthread.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#define DATA_NAME "dsadb.pages"
#define LOG_NAME "dsadb.wal"
#define BOOT_NAME "dsadb.initializing"
#define READY_NAME "dsadb.ready"
#define RESTORING_NAME "dsadb.restoring"
/* The generation whose files are the store's, when an online compaction
 * has made one after the first (text: its number and a newline). */
#define GENERATION_NAME "dsadb.generation"
#define GENERATION_TEMP "dsadb.generation.new"
#define GENERATION_MAX 999999999UL
/* A paged writer's durable runs (runs.c): the manifest names them, one
 * per line under its head and the store's instance. */
#define RUNS_NAME "dsadb.runs"
#define RUNS_HEAD "dsadb runs 1"
#define RUN_PREFIX "dsadb.run-"
#define RUNS_MAX 4096
/* A base backup's pages are written through the WAL in runs of this many,
 * each synced and checkpointed, so the log never holds the whole store. */
#define RESTORE_RUN 1024UL

enum live_mode { LIVE_RESIDENT, LIVE_READER, LIVE_WRITER, LIVE_MIGRATION };

/* Paged opens hold a shared directory lock. Existing exclusive opens
 * (including maintenance and older binaries) therefore stay out.
 * dsadb.ready serializes writers. The data descriptor pins a checkpoint
 * generation. The log descriptor guards only capture and append. */
struct db_live {
    int directory;
    ds_page_store_t data, log, wal;
    enum live_mode mode;
    int writer_fd, data_fd, log_fd; /* data/log descriptors belong to the stores */
    unsigned long deferred, checkpoints;
    int opening, limit_hit;
    db_keyring_t *keys;             /* An encrypted store's (cipher.c). */
    char *path;                     /* As opened. */
    struct db_archive *retained;    /* Its replication slots' history (stream.c). */
    struct db_archive *received;    /* A standby's log of what it received (stream.c). */
    unsigned long generation;       /* Of the files open: 0 the first (their own names). */
    int packed;                     /* The data file holds compressed pages. */
    int index_fd;                   /* The same generation's index, until adopted. */
    int vanished;                   /* A member was missing while opening. */
    /* The manifest's runs, opened with the files (before a reader's log
     * capture), until taken (db_live_take_runs); a writer's next run. */
    int *run_fds;
    unsigned long *run_ids;
    size_t run_count;
    int runs_vanished;
    unsigned long next_run;
    /* Write-behind (db_set_write_behind): while behind is on, a commit's
     * last log page stays in the tail buffer (snapshot.c), its write and
     * the log's commit owed; owed_sync: one of those commits wanted its
     * sync (synchronous_commit), owed meanwhile as db->sync_owed. */
    int behind, owed, owed_sync;
};

/* The key a live directory opens or is made with. */
typedef struct live_key {
    const unsigned char *bytes;     /* A passphrase; NULL: none. */
    size_t size;
    unsigned long rounds;
    int given;                      /* The caller's, not DSADB_TEST_KEY's. */
    const db_keyring_t *adopt;      /* Another store's keys: a base backup's copy. */
    int compress;                   /* A new store's pages compressed (pack.c). */
} live_key_t;

static db_status_t checkpoint_committed(db_t *db);
static db_status_t live_settle(db_t *db);
static void close_runs(db_t *db);
static ds_status_t log_flush(db_t *db);
static int sync_fd(int fd);
static db_status_t open_live_keyed(const db_config_t *config, const live_key_t *key, const char *path,
                                   const char *snapshot, enum live_mode paged, db_t **out);
static db_status_t open_directory(db_t *db, const char *path, int existing, int restoring_ok, enum live_mode mode,
                                  const live_key_t *key);
static void key_of(const db_config_t *config, live_key_t *key);

/* Nonblocking for compatibility with the rest of the live API. An
 * overlapping capture can make a commit retryable, but a long-lived
 * reader never holds the append lock while running SQL. */
static db_status_t try_lock(int fd, int how)
{
    int rc;
    do { rc = flock(fd, how | LOCK_NB); } while (rc < 0 && errno == EINTR);
    if (!rc) return DB_OK;
    return errno == EWOULDBLOCK || errno == EAGAIN ? DB_BUSY : DB_IO;
}

void db_live_generation_name(const char *base, unsigned long generation, char out[DB_LIVE_NAME_BYTES])
{
    if (!generation) sprintf(out, "%.40s", base);
    else sprintf(out, "%.40s.%lu", base, generation);
}

void db_live_name(const db_t *db, const char *base, char out[DB_LIVE_NAME_BYTES])
{
    db_live_generation_name(base, db_live_generation(db), out);
}

unsigned long db_live_generation(const db_t *db)
{
    return db && db->live ? db->live->generation : 0;
}

static void remove_generation_later(int dir, unsigned long generation);

void db_live_retire(db_t *db, unsigned long generation)
{
    if (db && db->live) remove_generation_later(db->live->directory, generation);
}

int db_live_paged_writer(const db_t *db)
{
    return db && db->live && db->live->mode == LIVE_WRITER;
}

int db_live_resident(const db_t *db)
{
    return db && db->live && db->live->mode == LIVE_RESIDENT;
}

/* dsadb.generation's number: 1 with *out, 0 with *out zero when there is
 * none (the first generation), -1 when it cannot be read or is not one. */
static int read_generation(int dir, unsigned long *out)
{
    char text[16];
    ssize_t n;
    int fd, i;
    unsigned long g;
    *out = 0;
    do { fd = openat(dir, GENERATION_NAME, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK); }
    while (fd < 0 && errno == EINTR);
    if (fd < 0) return errno == ENOENT ? 0 : -1;
    do { n = read(fd, text, sizeof(text)); } while (n < 0 && errno == EINTR);
    (void)close(fd);
    if (n < 2 || n > 10 || text[n - 1] != '\n' || text[0] == '0') return -1;
    for (g = 0, i = 0; i < n - 1; i++) {
        if (text[i] < '0' || text[i] > '9') return -1;
        g = g * 10 + (unsigned long)(text[i] - '0');
    }
    *out = g;
    return 1;
}

/* The commit point of an online compaction: the new number in a file of
 * its own, synced, then renamed over dsadb.generation and the directory
 * synced. 0 when the rename did not happen, -1 when it is uncertain. */
static int write_generation(int dir, unsigned long generation)
{
    char text[16];
    size_t at, size;
    ssize_t n;
    int fd, ok;
    sprintf(text, "%lu\n", generation);
    size = strlen(text);
    do { fd = openat(dir, GENERATION_TEMP, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600); }
    while (fd < 0 && errno == EINTR);
    if (fd < 0) return 0;
    for (at = 0, ok = 1; ok && at < size; at += (size_t)n) {
        do { n = write(fd, text + at, size - at); } while (n < 0 && errno == EINTR);
        ok = n > 0;
    }
    ok = ok && sync_fd(fd) == 0;
    (void)close(fd);
    if (!ok || renameat(dir, GENERATION_TEMP, dir, GENERATION_NAME) != 0) return 0;
    return sync_fd(dir) == 0 ? 1 : -1;
}

/* The generation of a member's name (base, or base.N): 1 with *out, 0
 * for any other name. */
static int member_generation(const char *name, unsigned long *out)
{
    static const char *const bases[] = { DATA_NAME, LOG_NAME, DB_LIVE_INDEX_NAME, DB_INSTANCE_NAME, RUNS_NAME,
                                         NULL };
    const char *p;
    unsigned long g;
    size_t i, n, digits;
    for (i = 0; bases[i]; i++) {
        n = strlen(bases[i]);
        if (strncmp(name, bases[i], n)) continue;
        p = name + n;
        if (!*p) { *out = 0; return 1; }
        if (*p++ != '.' || *p < '1' || *p > '9') return 0;
        for (g = 0, digits = 0; *p >= '0' && *p <= '9'; p++) {
            if (++digits > 9) return 0;
            g = g * 10 + (unsigned long)(*p - '0');
        }
        if (*p) return 0;
        *out = g;
        return 1;
    }
    return 0;
}

/* A run file's name: dsadb.run-K, with the generation after a dot in a
 * later one. 1 with the run and generation a name gives, else 0. */
static void run_name(unsigned long generation, unsigned long id, char out[DB_LIVE_NAME_BYTES])
{
    char base[32];
    sprintf(base, RUN_PREFIX "%lu", id);
    db_live_generation_name(base, generation, out);
}

static int parse_number(const char **p, unsigned long *out)
{
    unsigned long v;
    size_t digits;
    if (**p < '1' || **p > '9') return 0;
    for (v = 0, digits = 0; **p >= '0' && **p <= '9'; (*p)++) {
        if (++digits > 9) return 0;
        v = v * 10 + (unsigned long)(**p - '0');
    }
    *out = v;
    return 1;
}

static int run_member(const char *name, unsigned long *id, unsigned long *generation)
{
    const char *p;
    if (strncmp(name, RUN_PREFIX, strlen(RUN_PREFIX))) return 0;
    p = name + strlen(RUN_PREFIX);
    if (!parse_number(&p, id)) return 0;
    *generation = 0;
    if (!*p) return 1;
    if (*p++ != '.' || !parse_number(&p, generation)) return 0;
    return !*p;
}

/* The manifest of a generation: its runs, oldest first, when it names the
 * instance; 1 with them (*count may be 0), 0 when there is none or it is
 * another instance's, -1 when it cannot be read or is damaged. */
static int read_runs(int dir, unsigned long generation, const char *instance, unsigned long *ids, size_t *count)
{
    char name[DB_LIVE_NAME_BYTES], *text, *line, *end;
    struct stat info;
    ssize_t n;
    int fd, ok;
    *count = 0;
    db_live_generation_name(RUNS_NAME, generation, name);
    do { fd = openat(dir, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK); } while (fd < 0 && errno == EINTR);
    if (fd < 0) return errno == ENOENT ? 0 : -1;
    if (fstat(fd, &info) || !S_ISREG(info.st_mode) || info.st_size > RUNS_MAX * 12 + 64) {
        (void)close(fd);
        return -1;
    }
    text = (char *)malloc((size_t)info.st_size + 1);
    if (!text) { (void)close(fd); return -1; }
    do { n = read(fd, text, (size_t)info.st_size); } while (n < 0 && errno == EINTR);
    (void)close(fd);
    ok = n == (ssize_t)info.st_size;
    if (ok) text[n] = '\0';
    line = text;
    end = ok ? strchr(line, '\n') : NULL;
    ok = end && (size_t)(end - line) == strlen(RUNS_HEAD) && !strncmp(line, RUNS_HEAD, strlen(RUNS_HEAD));
    if (ok) {
        line = end + 1;
        end = strchr(line, '\n');
        ok = end && end - line == 16;
        /* Another instance's: the store was rewritten since (its runs go). */
        if (ok && (!instance || strncmp(line, instance, 16))) { free(text); return 0; }
    }
    while (ok && (line = end + 1, *line)) {
        const char *p;
        unsigned long id;
        p = line;
        end = strchr(line, '\n');
        ok = end && *count < RUNS_MAX && parse_number(&p, &id) && p == end && (!*count || id > ids[*count - 1]);
        if (ok) ids[(*count)++] = id;
    }
    free(text);
    return ok ? 1 : -1;
}

/* A generation's files, removed (an online compaction's that did not
 * publish, or the one it replaced: readers that have them keep them),
 * its runs and their manifest too. */
static void remove_generation(int dir, unsigned long generation)
{
    static const char *const bases[] = { DATA_NAME, LOG_NAME, DB_LIVE_INDEX_NAME, DB_INSTANCE_NAME, RUNS_NAME,
                                         NULL };
    char name[DB_LIVE_NAME_BYTES];
    struct dirent *e;
    unsigned long id, g;
    DIR *d;
    size_t i;
    int removed, fd;
    for (i = 0, removed = 0; bases[i]; i++) {
        db_live_generation_name(bases[i], generation, name);
        if (unlinkat(dir, name, 0) == 0) removed = 1;
    }
    fd = dup(dir);
    d = fd >= 0 ? fdopendir(fd) : NULL;
    if (!d && fd >= 0) (void)close(fd);
    /* The duplicate shares the directory's position: from the start. */
    if (d) rewinddir(d);
    while (d && (e = readdir(d)) != NULL)
        if (run_member(e->d_name, &id, &g) && g == generation && unlinkat(dir, e->d_name, 0) == 0) removed = 1;
    if (d) (void)closedir(d);
    if (removed) (void)sync_fd(dir);
}

/* A generation's files removed by a thread of their own, with a directory
 * descriptor of its own: the writer goes on. Without a thread, here. */
typedef struct removal {
    int dir;
    unsigned long generation;
} removal_t;

static void *remove_detached(void *arg)
{
    removal_t *r;
    r = (removal_t *)arg;
    remove_generation(r->dir, r->generation);
    (void)close(r->dir);
    free(r);
    return NULL;
}

static void remove_generation_later(int dir, unsigned long generation)
{
    pthread_attr_t attr;
    pthread_t thread;
    removal_t *r;
    int started;
    r = (removal_t *)malloc(sizeof(*r));
    /* A descriptor of its own, not a duplicate: one would hold the
     * directory's lock until the thread is done. */
    if (r) {
        do { r->dir = openat(dir, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC); } while (r->dir < 0 && errno == EINTR);
    }
    if (!r || r->dir < 0) {
        free(r);
        remove_generation(dir, generation);
        return;
    }
    r->generation = generation;
    started = 0;
    if (pthread_attr_init(&attr) == 0) {
        if (pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED) == 0)
            started = pthread_create(&thread, &attr, remove_detached, r) == 0;
        (void)pthread_attr_destroy(&attr);
    }
    if (!started) (void)remove_detached(r);
}

/* Every other generation's files: what an online compaction left when it
 * stopped short (newer) or after it published (older). Only a writer or
 * an exclusive open sweeps; no one else makes or removes generations. */
static void sweep_generations(db_t *db)
{
    struct db_live *live;
    struct dirent *e;
    unsigned long g, id, *ids;
    size_t count, k;
    DIR *d;
    int fd, removed, listed, found;
    live = db->live;
    /* The runs the manifest names stay; any other run of this generation
     * is a flush or a merge that did not publish (or the runs a merge
     * replaced), or the manifest is another instance's. */
    ids = (unsigned long *)malloc(RUNS_MAX * sizeof(unsigned long));
    listed = ids ? read_runs(live->directory, live->generation, db_store_instance_peek(db), ids, &count) : -1;
    if (listed < 0) count = 0;
    fd = dup(live->directory);
    if (fd < 0) { free(ids); return; }
    d = fdopendir(fd);
    if (!d) { (void)close(fd); free(ids); return; }
    rewinddir(d);
    removed = 0;
    while ((e = readdir(d)) != NULL) {
        if (run_member(e->d_name, &id, &g)) {
            if (listed < 0 && g == live->generation) continue;
            for (k = 0, found = 0; g == live->generation && !found && k < count; k++) found = ids[k] == id;
            if (!found && unlinkat(live->directory, e->d_name, 0) == 0) removed = 1;
            continue;
        }
        if (member_generation(e->d_name, &g) && g != live->generation &&
            unlinkat(live->directory, e->d_name, 0) == 0) removed = 1;
    }
    (void)closedir(d);
    free(ids);
    if (!listed) {
        char name[DB_LIVE_NAME_BYTES];
        db_live_generation_name(RUNS_NAME, live->generation, name);
        if (unlinkat(live->directory, name, 0) == 0) removed = 1;
    }
    if (removed) (void)sync_fd(live->directory);
}

int db_live_view_stats(const db_t *db, db_live_view_stats_t *out)
{
    const struct db_live *live;
    ds_wal_store_stats_t wal;
    live = db ? db->live : NULL;
    if (out) memset(out, 0, sizeof(*out));
    if (!live || (live->mode != LIVE_READER && live->mode != LIVE_WRITER)) return 0;
    if (out) {
        out->reader = live->mode == LIVE_READER;
        out->serial = db->stream_serial;
        out->deferred = live->deferred;
        out->checkpoints = live->checkpoints;
        out->generation = live->generation;
        out->compactions = db->paged ? db->paged->online_compactions : 0;
        out->compaction_ms = db->paged ? db->paged->online_compaction_ms : 0;
        if (ds_wal_store_stats(&live->wal, &wal) == DS_OK) {
            out->epoch = wal.epoch;
            out->wal_pages = wal.log_pages;
            out->mapped_pages = wal.logged_pages;
        }
    }
    return 1;
}

/* The directory descriptor is also the lifetime of the directory lock.
 * Commits that synchronous_commit off left unsynced are synced first. */
int db_live_close(db_t *db)
{
    struct db_live *live;
    int failed;
    live = db->live;
    if (live == NULL) return 0;
    failed = live_settle(db) != DB_OK;
    failed |= log_flush(db) != DS_OK;
    /* A background compaction not finished by now goes (db_close finished
     * the one it could). */
    db_background_abandon(db, "the database closed");
    db_retention_close(db, 0);
    db_received_close(db, 0);
    db_paged_close(db);
    db_paged_state_free(db);
    db_live_index_close(db);
    if (live->index_fd >= 0) (void)close(live->index_fd);
    close_runs(db);
    ds_page_store_close(&live->wal);
    ds_page_store_close(&live->log);
    ds_page_store_close(&live->data);
    db_keyring_free(db, live->keys);
    if (live->writer_fd >= 0) (void)close(live->writer_fd);
    if (live->directory >= 0) (void)close(live->directory);
    db_free(db, live->path);
    db_free(db, live);
    db->live = NULL;
    return failed ? -1 : 0;
}

const char *db_live_path(db_t *db)
{
    return db && db->live && db->live->mode == LIVE_RESIDENT ? db->live->path : NULL;
}

struct db_archive **db_live_retained(db_t *db)
{
    return db && db->live && db->live->mode == LIVE_RESIDENT && db->live->path ? &db->live->retained : NULL;
}

struct db_archive **db_live_received(db_t *db)
{
    return db && db->live && db->live->mode == LIVE_RESIDENT && db->live->path ? &db->live->received : NULL;
}

static db_status_t wal_open(db_t *db)
{
    struct db_live *live;
    ds_status_t rc;
    ds_wal_store_config_t config;
    live = db->live;
    if (live->wal.ops != NULL) return DB_OK;
    /* The engine checkpoints (checkpoint_pages): after a lazy commit the
     * log must be synced before any page goes home. */
    ds_wal_store_config_init(&config);
    config.checkpoint_pages = 0;
    db->delta_tail_valid = 0;
    rc = ds_page_store_wal(&live->wal, &live->data, &live->log, &config, &db->context);
    return rc == DS_OK ? DB_OK : db_store_error(db, rc);
}

static ds_status_t commit_sync(db_t *db, int lazy);
static void auto_checkpoint(db_t *db);

static db_status_t write_live(db_t *db, int compact, db_isnap_t *index)
{
    struct db_live *live;
    db_status_t status;
    ds_page_store_t *wal;
    int defer;
    live = db->live;
    /* Write-behind: a commit's last page waits for the next one, or for
     * db_write_behind_flush, a sync it wants owed meanwhile (so nobody
     * hears of the commit before it); not where only its own sync would
     * pay it. Anything else first writes what is owed. */
    defer = !compact && live->behind && !db->writer &&
            (db->group_commit || !db->settings[DB_SETTING_SYNCHRONOUS_COMMIT]);
    if (!defer) {
        status = live_settle(db);
        if (status != DB_OK) return status;
    }
    status = wal_open(db);
    if (status != DB_OK) return status;
    wal = &live->wal;
    /* A compaction rewrites the store from page 0: another instance. */
    if (compact && !db->writer) status = db_store_instance_renew(db);
    if (status == DB_OK) status = compact ? db_delta_compact(db, wal, index) : db_delta_write(db, wal, defer);
    /* Keep the original sidecar usable if streaming fails before all
     * frames have been staged. Invalidate it before the commit marker. */
    if (status == DB_OK && compact && db->writer) status = db_store_instance_renew(db);
    if (status != DB_OK) {
        /* No commit record was requested. Discard unsynced WAL state;
         * commits that wait for a write-behind go with it, which nobody
         * heard of: the database must open again. */
        ds_page_store_close(wal);
        if (live->owed) {
            live->owed = live->owed_sync = 0;
            db->uncertain = 1;
        }
        return status;
    }
    if (defer) {
        live->owed = 1;
        if (db->settings[DB_SETTING_SYNCHRONOUS_COMMIT]) {
            live->owed_sync = 1;
            db->sync_owed = 1;
        }
        return DB_OK;
    }
    if (commit_sync(db, !compact) != DS_OK) {
        db->uncertain = 1;
        return db_check_usable(db);
    }
    auto_checkpoint(db);
    return DB_OK;
}

db_status_t db_live_commit(db_t *db)
{
    return write_live(db, 0, NULL);
}

/* A replica's or a recovery's segment: another store's bytes appended and
 * committed as this store's next segment (stream.c); a prepared
 * transaction's commit, after the empty segments (fillers) that hold the
 * rest of its places when it takes more than one span (twophase.c). */
static db_status_t append_locked(db_t *db, const unsigned char *bytes, size_t size, int renumbering, size_t fillers)
{
    db_status_t status;
    ds_page_store_t *wal;
    unsigned long before;
    status = live_settle(db);
    if (status != DB_OK) return status;
    status = wal_open(db);
    if (status != DB_OK) return status;
    wal = &db->live->wal;
    before = db->stream_serial;
    if (fillers) status = db_delta_fillers(db, wal, fillers);
    if (status == DB_OK && renumbering) status = db_delta_write_renumbering(db, wal, bytes, size);
    else if (status == DB_OK) status = db_delta_write_raw(db, wal, bytes, size);
    if (status != DB_OK) db_stream_unwritten(db, before);
    if (status != DB_OK) {
        ds_page_store_close(wal);
        /* A paged handle needs its committed page source even for the
         * next SELECT. Reopen after discarding all unsynced frames. */
        if (db->writer && wal_open(db) != DB_OK) {
            db->uncertain = 1;
            return db_check_usable(db);
        }
        return status;
    }
    if (commit_sync(db, 1) != DS_OK) {
        db->uncertain = 1;
        return db_check_usable(db);
    }
    auto_checkpoint(db);
    return DB_OK;
}

static db_status_t append_segment(db_t *db, const unsigned char *bytes, size_t size, int renumbering,
                                  size_t fillers)
{
    db_status_t status;
    if (db->live->mode != LIVE_WRITER) return append_locked(db, bytes, size, renumbering, fillers);
    status = try_lock(db->live->log_fd, LOCK_EX);
    if (status != DB_OK)
        return db_fail(db, status, 0, "cannot append while a reader captures the WAL");
    db->live->limit_hit = 0;
    status = append_locked(db, bytes, size, renumbering, fillers);
    if (status == DB_LIMIT && db->live->limit_hit) {
        ds_wal_store_stats_t info;
        /* The rejected append has no commit marker. DSA has reconstructed
         * its committed map. Checkpoint just that prefix, then retry once.
         * Staged row coordinates are logical pages and survive the reset. */
        if (ds_wal_store_stats(&db->live->wal, &info) == DS_OK && info.log_pages > 2) {
            db_clear_error(db);
            status = checkpoint_committed(db);
            if (status == DB_OK) {
                db->live->limit_hit = 0;
                status = append_locked(db, bytes, size, renumbering, fillers);
            }
        }
        if (status == DB_LIMIT && db->live->limit_hit)
            status = db_fail(db, DB_LIMIT, 0, "transaction exceeds paged_wal_pages");
    }
    /* A completed commit must not become a retryable failure if unlock
     * fails. Quarantine the connection until its descriptors close. */
    if (try_lock(db->live->log_fd, LOCK_UN) != DB_OK) {
        db->uncertain = 1;
        return db_check_usable(db);
    }
    return status;
}

db_status_t db_live_append(db_t *db, const unsigned char *bytes, size_t size)
{
    return append_segment(db, bytes, size, 0, 0);
}

db_status_t db_live_append_spanned(db_t *db, const unsigned char *bytes, size_t size)
{
    size_t spans;
    spans = db_logical_spans(bytes, size);
    return append_segment(db, bytes, size, 0, spans - 1);
}

db_status_t db_live_append_renumbering(db_t *db, const unsigned char *bytes, size_t size)
{
    return append_segment(db, bytes, size, 1, 0);
}

int db_live_directory(db_t *db)
{
    return db && db->live ? db->live->directory : -1;
}

/* A base backup's pages: the store's logical pages as of now. */
unsigned long db_store_pages(db_t *db)
{
    if (!db || !db->live || live_settle(db) != DB_OK || wal_open(db) != DB_OK) return 0;
    return ds_page_store_count(&db->live->wal);
}

db_status_t db_store_read(db_t *db, unsigned long page, void *out)
{
    ds_status_t rc;
    if (!db || !db->live) return DB_ERROR;
    if (live_settle(db) != DB_OK || wal_open(db) != DB_OK) return db->error.code;
    rc = ds_page_store_read(&db->live->wal, page, out);
    return rc == DS_OK ? DB_OK : db_store_error(db, rc);
}

/* Compactions so far: a backup that spans one starts again. */
unsigned long db_store_generation(db_t *db)
{
    return db ? db->store_generation : 0;
}

/* The store marked as being restored (dsadb.restoring: not a database
 * until db_store_written), and another instance: its pages are about to
 * be rewritten. */
static db_status_t mark_restoring(db_t *db)
{
    int fd;
    fd = openat(db->live->directory, RESTORING_NAME, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0 || sync_fd(fd) != 0) {
        if (fd >= 0) (void)close(fd);
        return db_fail(db, DB_IO, 0, "cannot mark the store as being restored");
    }
    (void)close(fd);
    if (sync_fd(db->live->directory) != 0) return db_fail(db, DB_IO, 0, "cannot sync the store's directory");
    db->restoring = 1;
    db->uncertain = 0;
    return db_store_instance_renew(db);
}

db_status_t db_store_refresh_begin(db_t *db)
{
    if (!db || !db->live) return DB_ERROR;
    if (db->read_store) return db_fail(db, DB_STATE, 0, "cannot restore over an active paged view");
    if (wal_open(db) != DB_OK) return db->error.code;
    return db->restoring ? DB_OK : mark_restoring(db);
}

db_status_t db_store_truncate(db_t *db, unsigned long pages)
{
    ds_status_t rc;
    if (!db || !db->live) return DB_ERROR;
    if (db->read_store) return db_fail(db, DB_STATE, 0, "cannot restore over an active paged view");
    if (live_settle(db) != DB_OK || wal_open(db) != DB_OK) return db->error.code;
    if (ds_page_store_count(&db->live->wal) <= pages) return DB_OK;
    if (!db->restoring) return db_fail(db, DB_STATE, 0, "only a store being restored is cut");
    rc = ds_page_store_truncate(&db->live->wal, pages);
    return rc == DS_OK ? DB_OK : db_store_error(db, rc);
}

/* A live directory's store alone, not replayed: a base backup refreshed
 * in place. One a refresh left unfinished opens too (still marked). */
static db_status_t open_store_only(const char *path, const live_key_t *key, db_t **out)
{
    db_t *db;
    db_status_t status;
    if (out == NULL) return DB_ERROR;
    *out = NULL;
    if (path == NULL || !*path) return DB_ERROR;
    status = db_open(NULL, &db);
    if (status != DB_OK) return status;
    status = open_directory(db, path, 1, 1, LIVE_RESIDENT, key);
    if (status == DB_OK) status = wal_open(db);
    if (status != DB_OK) { db_close(db); return status; }
    *out = db;
    return DB_OK;
}

db_status_t db_open_live_store(const char *path, db_t **out)
{
    live_key_t key;
    key_of(NULL, &key);
    return open_store_only(path, &key, out);
}

db_status_t db_open_live_store_keyed(const db_config_t *config, const char *path, db_t **out)
{
    live_key_t key;
    key_of(config, &key);
    return open_store_only(path, &key, out);
}

/* A base backup's directory (stream.c): its store alone when existing
 * (as db_open_live_store), else opened as db_open_live does (made when
 * missing). Sealed with config's key when config is given (NULL bytes:
 * plain), else with a copy of keys: an encrypted source's, so that the
 * backup opens with the same passphrase. */
db_status_t db_open_backup_store(const char *path, const db_keyring_t *keys, int compress,
                                 const db_config_t *config, int existing, db_t **out)
{
    live_key_t key;
    key_of(config, &key);
    if (!config) {
        key.adopt = keys;
        key.compress |= compress;
    }
    if (existing) return open_store_only(path, &key, out);
    return open_live_keyed(NULL, &key, path, NULL, LIVE_RESIDENT, out);
}

db_keyring_t *db_store_keys(const db_t *db)
{
    return db && db->live ? db->live->keys : NULL;
}

int db_encrypted(const db_t *db)
{
    return db_store_keys(db) != NULL;
}

unsigned long db_store_seal_failures(const db_t *db)
{
    return db_keyring_failures(db_store_keys(db));
}

int db_store_compressed(const db_t *db)
{
    return db && db->live && db_pack_stats(&db->live->data, NULL);
}

int db_store_pack_stats(const db_t *db, db_pack_stats_t *out)
{
    return db && db->live && db_pack_stats(&db->live->data, out);
}

db_status_t db_rekey(db_t *db, const void *key, size_t size, unsigned long iterations)
{
    db_status_t status;
    if (!db) return DB_ERROR;
    db_clear_error(db);
    if (!db_store_keys(db)) return db_fail(db, DB_STATE, 0, "only an encrypted live store takes a new key");
    if (!key || !size) return db_fail(db, DB_RANGE, 0, "a key has at least one byte");
    if (db->live->mode == LIVE_READER) return db_fail(db, DB_STATE, 0, "a reader cannot change the key");
    status = db_keyring_rewrap(db, db->live->keys, db->live->directory, (const unsigned char *)key, size,
                               iterations);
    if (status == DB_OK) db_archive_keys_changed(db);
    return status;
}

/* A base backup's pages written into an empty store (or one a refresh
 * marked), in runs committed and checkpointed; until db_store_written the
 * directory is marked as being restored, and no one opens it. */
db_status_t db_store_write(db_t *db, unsigned long page, const void *in)
{
    ds_status_t rc;
    if (!db || !db->live) return DB_ERROR;
    if (db->read_store) return db_fail(db, DB_STATE, 0, "cannot restore over an active paged view");
    if (live_settle(db) != DB_OK || wal_open(db) != DB_OK) return db->error.code;
    if (!db->restoring) {
        db_status_t status;
        if (ds_page_store_count(&db->live->wal) != 0)
            return db_fail(db, DB_STATE, 0, "a base backup goes into an empty store");
        status = mark_restoring(db);
        if (status != DB_OK) return status;
    }
    rc = ds_page_store_write(&db->live->wal, page, in);
    if (rc != DS_OK) return db_store_error(db, rc);
    if (++db->restored_pages % RESTORE_RUN == 0) {
        rc = ds_page_store_sync(&db->live->wal);
        if (rc == DS_OK) rc = ds_wal_store_checkpoint(&db->live->wal);
        if (rc != DS_OK) return db_store_error(db, rc);
    }
    return DB_OK;
}

db_status_t db_store_written(db_t *db)
{
    ds_status_t rc;
    if (!db || !db->live) return DB_ERROR;
    if (db->read_store) return db_fail(db, DB_STATE, 0, "cannot restore over an active paged view");
    if (live_settle(db) != DB_OK || wal_open(db) != DB_OK) return db->error.code;
    rc = ds_page_store_sync(&db->live->wal);
    if (rc == DS_OK) rc = ds_wal_store_checkpoint(&db->live->wal);
    if (rc != DS_OK) return db_store_error(db, rc);
    if (db->restoring) {
        if (unlinkat(db->live->directory, RESTORING_NAME, 0) != 0 && errno != ENOENT)
            return db_fail(db, DB_IO, 0, "cannot unmark the restored store");
        if (sync_fd(db->live->directory) != 0) return db_fail(db, DB_IO, 0, "cannot sync the store's directory");
    }
    db->restoring = 0;
    /* The rows are not loaded: the store is opened again to read them. */
    return DB_OK;
}

/* A schema change to the owner earlier in this transaction is not in the
 * log yet; its commit record will carry the sequence state instead. */
static int pending_schema(const db_t *db, const db_table_t *owner)
{
    const db_change_t *entry;
    size_t i;
    for (i = 0; i < ds_vec_size(&db->journal); i++) {
        entry = (const db_change_t *)ds_vec_at((ds_vec_t *)&db->journal, i);
        if (entry->table == owner && (entry->kind == ST_CREATE || entry->kind == ST_RENAME_TABLE ||
                                      entry->kind == ST_ALTER_SEQUENCE || db_column_edit(entry->kind)))
            return 1;
    }
    return 0;
}

/* Sequence states are logged when values are handed out, not at commit:
 * ROLLBACK does not return values to a sequence. */
db_status_t db_live_sequence(db_t *db, db_table_t *owner, const db_sequence_t *seq)
{
    ds_page_store_t *wal;
    db_status_t status;
    if (!db->live || owner->temporary || pending_schema(db, owner)) return DB_OK;
    if ((db->standby || db->fenced) && !db->applying)
        return db_fail_state(db, "25006", DB_STATE, 0, "cannot execute nextval() in a read-only transaction");
    status = live_settle(db);
    if (status != DB_OK) return status;
    status = wal_open(db);
    if (status != DB_OK) return status;
    wal = &db->live->wal;
    status = db_sequence_log(db, wal, owner, seq);
    if (status != DB_OK) {
        ds_page_store_close(wal);
        return status;
    }
    if (commit_sync(db, 1) != DS_OK) {
        db->uncertain = 1;
        return db_check_usable(db);
    }
    auto_checkpoint(db);
    return DB_OK;
}

static void log_shrink(db_t *db, int on);

static db_status_t checkpoint_lock(db_t *db)
{
    db_status_t status;
    if (db->live->mode != LIVE_WRITER) return DB_OK;
    status = try_lock(db->live->data_fd, LOCK_EX);
    if (status == DB_BUSY) db->live->deferred++;
    return status;
}

/* DSA can defer retrying a failed WAL reset to the next write. A
 * shared writer must not retry a reset once a new reader has pinned
 * the generation. Rebuild the map from the durable log under lock. */
static db_status_t checkpoint_finish(db_t *db, ds_status_t rc)
{
    struct db_live *live;
    live = db->live;
    if (live->mode == LIVE_WRITER) {
        if (rc == DS_OK) live->checkpoints++;
        else {
            ds_page_store_close(&live->wal);
            if (wal_open(db) != DB_OK || ds_page_store_sync(&live->log) != DS_OK)
                db->uncertain = 1;
        }
        if (try_lock(live->data_fd, LOCK_UN) != DB_OK) db->uncertain = 1;
        if (db->uncertain) return db_check_usable(db);
    }
    return rc == DS_OK ? DB_OK : db_store_error(db, rc);
}

db_status_t db_checkpoint(db_t *db)
{
    if (db == NULL) return DB_ERROR;
    db_clear_error(db);
    if (db_check_usable(db) != DB_OK) return db->error.code;
    if (db->read_store && !db->writer) return db_fail(db, DB_STATE, 0, "paged database is read-only");
    if (db->transaction || db->live == NULL)
        return db_fail(db, DB_STATE, 0, "checkpoint requires an idle live database");
    if (db->readers) return db_fail(db, DB_BUSY, 0, "finish read cursors before checkpoint");
    /* A paged writer's flush in the background ends first (snapshot.c). */
    db_paged_flush_finish(db);
    if (live_settle(db) != DB_OK) return db->error.code;
    return checkpoint_committed(db);
}

static db_status_t checkpoint_committed(db_t *db)
{
    ds_status_t rc;
    db_status_t status;
    /* A background compaction's child reads a paged store's log as the
     * fork left it: a checkpoint would reuse it, so the child goes first. */
    if (db_background_holds_log(db)) db_background_abandon(db, "a checkpoint was needed");
    status = wal_open(db);
    if (status != DB_OK) return status;
    /* Write-ahead: the log is durable before any page goes home. */
    if (log_flush(db) != DS_OK) {
        db->uncertain = 1;
        return db_check_usable(db);
    }
    status = checkpoint_lock(db);
    if (status != DB_OK)
        return db_fail(db, status, 0, "checkpoint deferred while paged readers pin this generation");
    {
        double began;
        began = db_wall_seconds();
        log_shrink(db, 1);
        rc = ds_wal_store_checkpoint(&db->live->wal);
        log_shrink(db, 0);
        if (rc == DS_OK)
            db_stat_checkpoint(db, (db_wall_seconds() - began) * 1000.0, ds_page_store_count(&db->live->wal));
    }
    return checkpoint_finish(db, rc);
}

/* Every commit durable now: the log of those synchronous_commit off left
 * unsynced is synced. A server syncs once for the commits of a batch. */
db_status_t db_sync(db_t *db)
{
    if (db == NULL) return DB_ERROR;
    db_clear_error(db);
    if (db->live == NULL || (db->read_store && !db->writer)) return DB_OK;
    if (db_check_usable(db) != DB_OK) return db->error.code;
    if (live_settle(db) != DB_OK) return db->error.code;
    db->sync_owed = 0;
    if (log_flush(db) != DS_OK) {
        db->uncertain = 1;
        return db_check_usable(db);
    }
    return DB_OK;
}

void db_set_group_commit(db_t *db, int on)
{
    if (db) db->group_commit = on != 0;
}

int db_sync_owed(const db_t *db)
{
    return db && db->sync_owed;
}

/* A table's slots packed to those keep names (its first n slots, a bit
 * each) and every one past them, in order (db_stream_renumber); 0 when a
 * slot it drops holds a row (nothing changes then). */
int db_table_drops_rows(db_table_t *table, const unsigned char *keep, unsigned long n)
{
    const db_row_slot_t *rows;
    size_t read, size;
    rows = (const db_row_slot_t *)ds_vec_data(&table->rows);
    size = ds_vec_size(&table->rows);
    for (read = 0; read < n && read < size; read++)
        if (!(keep[read >> 3] & (1U << (read & 7))) && rows[read].stored) return 1;
    return 0;
}

int db_table_keep_slots(db_t *db, db_table_t *table, const unsigned char *keep, unsigned long n)
{
    size_t read, write, size, holes;
    db_key_t key;
    db_row_slot_t *rows;
    db_row_holder_t held;
    const db_value_t *row;
    if (db_table_drops_rows(table, keep, n)) return 0;
    rows = (db_row_slot_t *)ds_vec_data(&table->rows);
    size = ds_vec_size(&table->rows);
    table->write_serial++;
    memset(&held, 0, sizeof(held));
    write = holes = 0;
    for (read = 0; read < size; read++) {
        if (read < n && !(keep[read >> 3] & (1U << (read & 7)))) continue;
        if (rows[read].stored == NULL) {
            holes++;
            if (write != read) rows[write] = rows[read];
        } else if (write != read) {
            row = db_row_peek(db, table, &rows[read], &held);
            rows[write] = rows[read];
            if (table->primary != DB_NONE) {
                db_primary_key(&row[table->primary], &key);
                *db_keymap_get(&table->index, &key) = write;
            }
            db_unique_repoint(table, row, read, write);
        }
        write++;
    }
    db_row_holder_release(db, &held);
    ds_vec_resize(&table->rows, write, NULL);
    table->holes = holes;
    db_cache_reset(db, table);
    return 1;
}

static void pack_slots(db_t *db, db_table_t *table)
{
    size_t read, write;
    db_key_t key;
    db_row_slot_t *rows;
    db_row_holder_t held;
    const db_value_t *row;
    table->write_serial++;
    if (!table->holes) return;
    memset(&held, 0, sizeof(held));
    rows = (db_row_slot_t *)ds_vec_data(&table->rows);
    write = 0;
    for (read = 0; read < ds_vec_size(&table->rows); read++) {
        if (rows[read].stored == NULL) continue;
        if (write != read) {
            /* An evicted row's keys, read from its copy (evict.c). */
            row = db_row_peek(db, table, &rows[read], &held);
            rows[write] = rows[read];
            if (table->primary != DB_NONE) {
                db_primary_key(&row[table->primary], &key);
                *db_keymap_get(&table->index, &key) = write;
            }
            db_unique_repoint(table, row, read, write);
        }
        write++;
    }
    db_row_holder_release(db, &held);
    ds_vec_resize(&table->rows, write, NULL);
    table->holes = 0;
    /* The clock's positions moved. */
    db_cache_reset(db, table);
}

/* After a commit: when the rows the log changed since its last rewrite
 * outnumber the live rows compact_ratio times (and 65536), the store is
 * rewritten as VACUUM does, so opening it replays a log in proportion to
 * the data. Only with no transaction open or parked and no cursor read. */
int db_compaction_due(db_t *db)
{
    unsigned long live, threshold;
    long ratio;
    size_t cursor;
    const void *key;
    void *value;
    /* A replica compacts when its primary does (stream.c), never alone;
     * a paged writer online (readers keep the files they have). */
    if (!db || !db->live || (db->read_store && !(db->writer && db_live_paged_writer(db))) || db->uncertain ||
        db->standby || db->logged_changes < db->compact_check || db_background_running(db)) return 0;
    ratio = db_setting_global(db, DB_SETTING_COMPACT_RATIO);
    live = 0;
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        db_table_t *t;
        t = *(db_table_t **)value;
        if (t->temporary) continue;
        live += t->disk ? (unsigned long)db_disk_count(t) : (unsigned long)(ds_vec_size(&t->rows) - t->holes);
    }
    threshold = ratio > 0 && live < (0xFFFFFFFFUL - 65536UL) / (unsigned long)ratio ?
                (unsigned long)ratio * live + 65536UL : 0xFFFFFFFFUL;
    if (ratio <= 0 || db->logged_changes < threshold) {
        db->compact_check = ratio <= 0 ? db->logged_changes + 65536UL : threshold;
        return 0;
    }
    return 1;
}

db_status_t db_compact(db_t *db)
{
    db_status_t status;
    if (!db) return DB_ERROR;
    if (db->parked) return db_fail(db, DB_BUSY, 0, "transactions of other sessions are open");
    if (db_prepared_count(db)) return db_fail(db, DB_BUSY, 0, "prepared transactions are open");
    /* In the background when it can: the writer goes on (background.c). */
    if (db_background_running(db)) return DB_OK;
    if (db_background_allowed(db) && db_background_start(db) == DB_OK) return DB_OK;
    db_clear_error(db);
    db->compacting = 1;
    status = db_vacuum(db);
    db->compacting = 0;
    if (status == DB_OK) db->compact_check = 65536UL;
    else db->compact_check = db->logged_changes + 65536UL;
    return status;
}

void db_maybe_compact(db_t *db)
{
    db_error_t saved;
    /* Not within a compaction's own statements (expired rows' DELETEs). */
    if (!db->live || db->transaction || db->compacting) return;
    /* A background compaction goes on a slice after each commit. */
    if (db_background_running(db)) {
        saved = db->error;
        db_background_poll(db, 0);
        db->error = saved;
        return;
    }
    if (db->parked || db->readers || db_prepared_count(db) || !db_compaction_due(db)) return;
    saved = db->error;
    (void)db_compact(db);
    db->error = saved;
}

static db_status_t finish_vacuum(db_t *db)
{
    db_status_t status;
    ds_status_t rc;
    unsigned long count;
    status = db_checkpoint(db);
    if (status != DB_OK) return status;
    /* DSA treats physical tail reclamation as best effort during checkpoint. */
    count = ds_page_store_count(&db->live->wal);
    if (ds_page_store_count(&db->live->data) > count) {
        rc = ds_page_store_truncate(&db->live->data, count);
        if (rc == DS_OK) rc = ds_page_store_sync(&db->live->data);
        if (rc != DS_OK) return db_store_error(db, rc);
    }
    if (ds_page_store_count(&db->live->log) > 2) {
        rc = ds_page_store_truncate(&db->live->log, 2);
        if (rc == DS_OK) rc = ds_page_store_sync(&db->live->log);
        if (rc != DS_OK) return db_store_error(db, rc);
    }
    return DB_OK;
}

db_status_t db_vacuum(db_t *db)
{
    db_status_t status;
    size_t cursor;
    const void *key;
    void *value;
    if (db == NULL) return DB_ERROR;
    db_clear_error(db);
    if (db_check_usable(db) != DB_OK) return db->error.code;
    /* An explicit compaction is the whole one: a background one gives way. */
    if (db_background_running(db) && !db->compacting) db_background_abandon(db, "VACUUM ran");
    /* A paged writer compacts online: readers keep the files they have. */
    if (db->writer && db_live_paged_writer(db)) return db_live_compact_online(db);
    if (db->read_store) return db_fail(db, DB_STATE, 0, "paged database is read-only");
    if (db->readers) return db_fail(db, DB_BUSY, 0, "finish read cursors before vacuum");
    if (db->transaction) return db_fail(db, DB_STATE, 0, "vacuum requires a committed database");
    /* Prepared transactions keep slot positions in their segments. */
    if (db_prepared_count(db)) return db_fail_state(db, "55000", DB_STATE, 0, "VACUUM waits for the prepared transactions to end");
    /* The cells and rows whose TTL has run out (write_times.c). */
    status = db_write_times_purge(db);
    if (status != DB_OK) return status;
    if (db->live != NULL) {
        /* The segments the compaction rewrites are in the slots' history,
         * durably, first: the lazy commits synced, then the history. */
        if (db->live->retained && log_flush(db) != DS_OK)
            return db_fail(db, DB_IO, 0, "cannot sync the log before the compaction");
        status = db_retention_sync(db);
        if (status != DB_OK) return status;
        status = write_live(db, 1, db->live_index);
        if (status != DB_OK) return status;
    }
    /* The durable row ordinals have changed. This step cannot allocate. */
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &value))
        pack_slots(db, *(db_table_t **)value);
    /* Packed, the slots are the store's own again. */
    db_store_maps_drop(db);
    db->logged_changes = 0;
    db_stat_vacuumed(db, db->compacting || db->applying);
    if (db->live == NULL) return DB_OK;
    return finish_vacuum(db);
}

/* This private handle is never returned to the caller. Checkpoint once
 * before writing so even overwritten source pages remain readable from
 * the data file until the new generation commits through the WAL. */
db_status_t db_write_paged_base(db_t *db, db_isnap_t *index)
{
    ds_page_store_t *saved;
    db_status_t status;
    status = db_checkpoint(db);
    if (status != DB_OK) return status;
    saved = db->read_store;
    db->read_store = &db->live->data;
    status = write_live(db, 1, index);
    db->read_store = saved;
    if (status != DB_OK) return status;
    return finish_vacuum(db);
}

static int sync_fd(int fd)
{
    int rc;
    do { rc = fsync(fd); } while (rc < 0 && errno == EINTR);
    return rc;
}

/* Return 1 for an existing entry, 0 for absent, -1 for a lookup error. */
static int entry(int dir, const char *name, struct stat *info)
{
    if (fstatat(dir, name, info, AT_SYMLINK_NOFOLLOW) == 0) return 1;
    return errno == ENOENT ? 0 : -1;
}

static db_status_t open_member(db_t *db, const char *name, int creating,
                               int *fd, struct stat *info)
{
    int flags, file;
    flags = O_RDWR | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK;
    if (creating) flags |= O_CREAT;
    do { file = openat(db->live->directory, name, flags, 0600); }
    while (file < 0 && errno == EINTR);
    if (file < 0 && !creating && errno == ENOENT) db->live->vanished = 1;
    if (file < 0) return !creating && errno == ENOENT ? DB_CORRUPT : DB_IO;
    *fd = file;
    if (fstat(file, info) != 0) return DB_IO;
    /* No link left: an online compaction removed it as it was opened. */
    if (S_ISREG(info->st_mode) && !info->st_nlink && !creating) {
        db->live->vanished = 1;
        return DB_CORRUPT;
    }
    if (!S_ISREG(info->st_mode) || info->st_nlink != 1) return DB_FORMAT;
    return DB_OK;
}

/* A member's blocks of size bytes (pages; a compressed data file's
 * blocks of four): plain, or sealed (an encrypted store's, each kept in
 * DB_CIPHER_TRAILER bytes more). */
static db_status_t attach_blocks(db_t *db, ds_page_store_t *store, int *fd, unsigned member, size_t size)
{
    ds_page_store_t inner;
    db_status_t status;
    ds_status_t rc;
    if (!db->live->keys) {
        rc = ds_page_store_posix_fd(store, *fd, size, &db->context);
        if (rc != DS_OK) return db_store_error(db, rc);
        *fd = -1;
        return DB_OK;
    }
    rc = ds_page_store_posix_fd(&inner, *fd, size + DB_CIPHER_TRAILER, &db->context);
    if (rc != DS_OK) return db_store_error(db, rc);
    *fd = -1;
    status = db_cipher_store(db, store, &inner, db->live->keys, member);
    if (status != DB_OK) ds_page_store_close(&inner);
    return status;
}

static db_status_t attach(db_t *db, ds_page_store_t *store, int *fd, unsigned member)
{
    return attach_blocks(db, store, fd, member, DB_PAGE_BYTES);
}

/* Whether a data file holds compressed pages: a superblock's magic in
 * either slot (read through the seal when the store is encrypted); -1
 * when it cannot be read, -2 without memory. */
static int packed_file(db_t *db, int fd)
{
    unsigned char *block, magic[4];
    unsigned long slot;
    ssize_t n;
    int found;
    found = 0;
    block = db->live->keys ? (unsigned char *)db_alloc(db, 2 * DB_PACK_BLOCK + DB_CIPHER_TRAILER) : NULL;
    if (db->live->keys && !block) return -2;
    for (slot = 0; slot < 2 && !found; slot++) {
        if (block) found = db_cipher_block(db->live->keys, fd, DB_MEMBER_DATA, slot, DB_PACK_BLOCK,
                                           block + DB_PACK_BLOCK, block) && !memcmp(block, "DSPK", 4);
        else {
            do { n = pread(fd, magic, 4, (off_t)(slot * DB_PACK_BLOCK)); } while (n < 0 && errno == EINTR);
            found = n == 4 && !memcmp(magic, "DSPK", 4);
        }
    }
    if (block) {
        db_wipe(block, 2 * DB_PACK_BLOCK + DB_CIPHER_TRAILER);
        db_free(db, block);
    }
    return found;
}

/* The bytes a page of the store's files takes. */
static size_t physical_page(const db_t *db)
{
    return db->live && db->live->keys ? DB_CIPHER_PAGE : DB_PAGE_BYTES;
}

/* The log keeps its blocks. A log restart after a checkpoint truncates it
 * logically only, and the file grows in zeroed runs of LOG_GROWTH pages,
 * so commits overwrite blocks the file already has: a sync then skips the
 * file system's allocation and size updates, about a third of an
 * appending sync's time here. Reading past the logical end, as recovery
 * does after a reopen, is safe: DSA's WAL ends the log at the first page
 * that is not a checksummed group header of the current epoch and
 * transaction, which zeros, older epochs' pages and DSA DB's own pages
 * (they begin with their magic) are not. */
#define LOG_GROWTH 256UL

typedef struct reuse_log {
    ds_page_store_t inner;          /* The POSIX store (sealed when encrypted); it owns the descriptor. */
    db_t *db;
    int fd;
    size_t page;                    /* A page's bytes in the file. */
    unsigned long count, physical;  /* Logical pages, and pages the file holds. */
    int shrink;                     /* An explicit CHECKPOINT: truncation frees blocks. */
    /* synchronous_commit off: a sync only marks the log unsynced, and
     * synced is when a sync last reached the disk. */
    int lazy, unsynced;
    struct timespec synced;
} reuse_log_t;

static char log_zeros[65536];

/* Zeros from the file's end to the end of the run holding page. A full
 * device leaves the file to grow by the page alone; another failure fails
 * the write, as a failed page write would. Zeros only ever cover pages
 * this handle has not written: the log writes at most one run ahead. */
static ds_status_t log_grow(reuse_log_t *r, unsigned long page)
{
    unsigned long end;
    off_t at, stop;
    size_t n;
    ssize_t done;
    end = (page / LOG_GROWTH + 1) * LOG_GROWTH;
    if (r->db->live->mode == LIVE_WRITER && r->db->settings[DB_SETTING_PAGED_WAL_PAGES] > 0 &&
        end > (unsigned long)r->db->settings[DB_SETTING_PAGED_WAL_PAGES])
        end = (unsigned long)r->db->settings[DB_SETTING_PAGED_WAL_PAGES];
    at = (off_t)r->physical * (off_t)r->page;
    stop = (off_t)end * (off_t)r->page;
    if (stop / (off_t)r->page != (off_t)end) return DS_OK;
    while (at < stop) {
        n = stop - at < (off_t)sizeof(log_zeros) ? (size_t)(stop - at) : sizeof(log_zeros);
        done = pwrite(r->fd, log_zeros, n, at);
        if (done < 0 && errno == EINTR) continue;
        if (done < 0 && errno == ENOSPC) return DS_OK;
        if (done <= 0) return DS_ERR_IO;
        at += done;
    }
    r->physical = end;
    return DS_OK;
}

static ds_status_t log_read(void *impl, unsigned long page, void *buf)
{
    reuse_log_t *r;
    r = (reuse_log_t *)impl;
    if (page >= r->count) {
        memset(buf, 0, DB_PAGE_BYTES);
        return DS_OK;
    }
    return ds_page_store_read(&r->inner, page, buf);
}

static ds_status_t log_write(void *impl, unsigned long page, const void *buf)
{
    reuse_log_t *r;
    ds_status_t rc;
    r = (reuse_log_t *)impl;
    /* Do not let DSA's initial format path mutate an existing store
     * while recovering a shared handle. */
    if (r->db->live->opening || r->db->live->mode == LIVE_READER) return DS_ERR_INVALID;
    /* DSA writes each group's data ahead of its header at a lower
     * offset. Reject an over-budget frame before the commit marker.
     * Always allow superblock writes needed to recycle a full log. */
    if (page >= 2 && r->db->live->mode == LIVE_WRITER &&
        r->db->settings[DB_SETTING_PAGED_WAL_PAGES] > 0 &&
        page >= (unsigned long)r->db->settings[DB_SETTING_PAGED_WAL_PAGES]) {
        r->db->live->limit_hit = 1;
        return DS_ERR_RANGE;
    }
    /* The superblocks (pages 0 and 1) never grow the file. */
    if (page >= r->physical && page >= 2) {
        rc = log_grow(r, page);
        if (rc != DS_OK) return rc;
    }
    rc = ds_page_store_write(&r->inner, page, buf);
    if (rc != DS_OK) return rc;
    if (page >= r->count) r->count = page + 1;
    if (page >= r->physical) r->physical = page + 1;
    return DS_OK;
}

/* A commit makes the log's data and length durable, fdatasync where
 * POSIX offers it: the log's blocks are allocated and zeroed ahead of the
 * commits, so a commit changes no other metadata, and the file system
 * then has no journal transaction to write for the inode's times as fsync
 * would. A failure is reported, never retried: after a failed sync the
 * kernel may have dropped the pages a retry would claim to have synced. */
static ds_status_t log_sync(void *impl)
{
    reuse_log_t *r;
    ds_status_t rc;
    r = (reuse_log_t *)impl;
    if (r->lazy) {
        r->unsynced = 1;
        return DS_OK;
    }
#if defined(_POSIX_SYNCHRONIZED_IO) && _POSIX_SYNCHRONIZED_IO > 0
    {
        int done;
        struct timespec began;
        (void)clock_gettime(CLOCK_MONOTONIC, &began);
        do { done = fdatasync(r->fd); } while (done < 0 && errno == EINTR);
        if (done == 0) {
            r->unsynced = 0;
            (void)clock_gettime(CLOCK_MONOTONIC, &r->synced);
            db_stat_wal_sync(r->db, (double)(r->synced.tv_sec - began.tv_sec) * 1000.0 +
                                    (double)(r->synced.tv_nsec - began.tv_nsec) / 1e6);
            /* Durable: the change stream's records go out. */
            db_stream_synced(r->db);
            return DS_OK;
        }
        /* A descriptor or file system without fdatasync: fsync instead. */
        if (errno != EINVAL && errno != ENOSYS) return DS_ERR_IO;
    }
#endif
    rc = ds_page_store_sync(&r->inner);
    if (rc == DS_OK) {
        r->unsynced = 0;
        (void)clock_gettime(CLOCK_MONOTONIC, &r->synced);
        db_stat_wal_sync(r->db, 0);
        db_stream_synced(r->db);
    }
    return rc;
}

static unsigned long log_count(const void *impl)
{
    return ((const reuse_log_t *)impl)->count;
}

/* Pages past the old end must read as zeros: a longer log gets them. An
 * explicit CHECKPOINT or VACUUM gives the blocks back to the system. */
static ds_status_t log_truncate(void *impl, unsigned long pages)
{
    reuse_log_t *r;
    unsigned long page, held;
    ds_status_t rc;
    r = (reuse_log_t *)impl;
    if (r->db->live->opening || r->db->live->mode == LIVE_READER) return DS_ERR_INVALID;
    if (r->shrink && pages < r->physical) {
        held = ds_page_store_count(&r->inner);
        rc = ds_page_store_truncate(&r->inner, pages);
        if (rc != DS_OK) return rc;
        if (held > pages) r->physical = pages;
    }
    for (page = r->count; page < pages && page < r->physical; page++) {
        rc = ds_page_store_write(&r->inner, page, log_zeros);
        if (rc != DS_OK) return rc;
    }
    r->count = pages;
    return DS_OK;
}

static void log_close(void *impl)
{
    reuse_log_t *r;
    r = (reuse_log_t *)impl;
    ds_page_store_close(&r->inner);
    db_free(r->db, r);
}

static const ds_page_store_ops_t reuse_log_ops = {
    "dsadb_log", DS_PAGE_STORE_DURABLE_SYNC, log_read, log_write, log_sync, log_count, log_truncate, log_close
};

static void log_shrink(db_t *db, int on)
{
    if (db->live->log.ops == &reuse_log_ops) ((reuse_log_t *)db->live->log.impl)->shrink = on;
}

static reuse_log_t *reuse_of(db_t *db)
{
    return db->live && db->live->log.ops == &reuse_log_ops ? (reuse_log_t *)db->live->log.impl : NULL;
}

/* A sync apart (db_sync_begin): the log's descriptor, its own duplicate
 * (the log may be replaced meanwhile), the change stream's last serial it
 * covers, and what the sync found. */
struct db_sync_ticket {
    int fd, error;
    unsigned long serial;
    struct timespec began, ended;
};

db_status_t db_sync_begin(db_t *db, db_sync_ticket_t **ticket)
{
    reuse_log_t *r;
    db_sync_ticket_t *t;
    if (db == NULL || ticket == NULL) return DB_ERROR;
    *ticket = NULL;
    db_clear_error(db);
    if (db->live == NULL || (db->read_store && !db->writer)) return DB_OK;
    if (db_check_usable(db) != DB_OK) return db->error.code;
    if (live_settle(db) != DB_OK) return db->error.code;
    r = reuse_of(db);
    if (!r || !r->unsynced) return db_sync(db);
    t = (db_sync_ticket_t *)calloc(1, sizeof(*t));
    if (t) t->fd = dup(r->fd);
    if (!t || t->fd < 0) {
        free(t);
        return db_sync(db);
    }
    /* The log stays unsynced for every other sync, which syncs it again. */
    t->serial = db_stream_serial(db);
    db->sync_owed = 0;
    *ticket = t;
    return DB_OK;
}

int db_sync_run(db_sync_ticket_t *ticket)
{
    int done;
    if (ticket == NULL) return EINVAL;
    (void)clock_gettime(CLOCK_MONOTONIC, &ticket->began);
    done = -1;
#if defined(_POSIX_SYNCHRONIZED_IO) && _POSIX_SYNCHRONIZED_IO > 0
    do { done = fdatasync(ticket->fd); } while (done < 0 && errno == EINTR);
    if (done < 0 && errno != EINVAL && errno != ENOSYS) {
        ticket->error = errno;
        (void)clock_gettime(CLOCK_MONOTONIC, &ticket->ended);
        return ticket->error;
    }
#endif
    /* A descriptor or file system without fdatasync: fsync instead. */
    if (done < 0) do { done = fsync(ticket->fd); } while (done < 0 && errno == EINTR);
    ticket->error = done < 0 ? errno : 0;
    (void)clock_gettime(CLOCK_MONOTONIC, &ticket->ended);
    return ticket->error;
}

db_status_t db_sync_end(db_t *db, db_sync_ticket_t *ticket)
{
    int error;
    if (db == NULL || ticket == NULL) return DB_ERROR;
    db_clear_error(db);
    error = ticket->error;
    (void)close(ticket->fd);
    if (!error) {
        db_stat_wal_sync(db, (double)(ticket->ended.tv_sec - ticket->began.tv_sec) * 1000.0 +
                             (double)(ticket->ended.tv_nsec - ticket->began.tv_nsec) / 1e6);
        /* Durable: the change stream's records up to it go out. */
        db_stream_synced_upto(db, ticket->serial);
    }
    free(ticket);
    if (!error) return DB_OK;
    db->uncertain = 1;
    return db_check_usable(db);
}

/* Syncs the commits synchronous_commit off left unsynced. */
static ds_status_t log_flush(db_t *db)
{
    reuse_log_t *r;
    r = reuse_of(db);
    if (!r || !r->unsynced) return DS_OK;
    return log_sync(r);
}

/* A commit's sync: lazy under synchronous_commit off (wants_sync 0),
 * unless the last real sync is older than wal_writer_delay. A real sync
 * also makes the earlier lazy commits durable: they are in the same file
 * before it. */
static ds_status_t commit_sync_as(db_t *db, int may_wait, int wants_sync)
{
    reuse_log_t *r;
    ds_status_t rc;
    r = reuse_of(db);
    if (r && may_wait && db->group_commit && wants_sync) {
        /* Group commit: the sync is owed, and db_sync pays it. */
        r->lazy = 1;
        rc = ds_page_store_sync(&db->live->wal);
        r->lazy = 0;
        if (rc == DS_OK && r->unsynced) db->sync_owed = 1;
        return rc;
    }
    if (!r || !may_wait || wants_sync) {
        rc = ds_page_store_sync(&db->live->wal);
        if (rc == DS_OK && !r) db_stream_synced(db);
        return rc;
    }
    r->lazy = 1;
    rc = ds_page_store_sync(&db->live->wal);
    r->lazy = 0;
    if (rc == DS_OK && r->unsynced && db->settings[DB_SETTING_WAL_WRITER_DELAY] > 0) {
        struct timespec now;
        long elapsed;
        (void)clock_gettime(CLOCK_MONOTONIC, &now);
        elapsed = (long)(now.tv_sec - r->synced.tv_sec) * 1000L + (now.tv_nsec - r->synced.tv_nsec) / 1000000L;
        if (elapsed >= db->settings[DB_SETTING_WAL_WRITER_DELAY]) rc = log_sync(r);
    }
    return rc;
}

static ds_status_t commit_sync(db_t *db, int may_wait)
{
    return commit_sync_as(db, may_wait, db->settings[DB_SETTING_SYNCHRONOUS_COMMIT] != 0);
}

/* The page commits left owed (write-behind): written, and the log's
 * commit synced as theirs would have been, one sync for them all. Every
 * other use of the store comes after this. */
static db_status_t live_settle(db_t *db)
{
    struct db_live *live;
    int wants_sync;
    live = db->live;
    if (!live || !live->owed) return DB_OK;
    wants_sync = live->owed_sync;
    live->owed = live->owed_sync = 0;
    if (db_delta_write_tail(db, &live->wal) != DB_OK || commit_sync_as(db, 1, wants_sync) != DS_OK) {
        db->uncertain = 1;
        return db_check_usable(db);
    }
    auto_checkpoint(db);
    return DB_OK;
}

void db_set_write_behind(db_t *db, int on)
{
    if (db && db->live) db->live->behind = on != 0;
}

int db_write_behind_owed(const db_t *db)
{
    return db && db->live && db->live->owed;
}

db_status_t db_write_behind_flush(db_t *db)
{
    if (!db_write_behind_owed(db)) return DB_OK;
    db_clear_error(db);
    return live_settle(db);
}

/* checkpoint_pages: a checkpoint once the log has grown to the setting.
 * The commit has succeeded either way: a checkpoint that fails leaves
 * the log as it was, to try again after the next commit. */
static void auto_checkpoint(db_t *db)
{
    ds_wal_store_stats_t stats;
    long limit;
    limit = db->settings[DB_SETTING_CHECKPOINT_PAGES];
    /* Not while a background compaction's child reads the log as it was. */
    if (limit <= 0 || db->live->wal.ops == NULL || db_background_holds_log(db)) return;
    if (ds_wal_store_stats(&db->live->wal, &stats) != DS_OK || stats.log_pages < (unsigned long)limit) return;
    if (log_flush(db) != DS_OK) {
        db->uncertain = 1;
        return;
    }
    if (checkpoint_lock(db) == DB_OK) {
        ds_status_t rc;
        rc = ds_wal_store_checkpoint(&db->live->wal);
        if (db->live->mode == LIVE_WRITER) (void)checkpoint_finish(db, rc);
    }
}

static db_status_t attach_log(db_t *db, ds_page_store_t *store, int *fd)
{
    reuse_log_t *r;
    db_status_t status;
    r = (reuse_log_t *)db_alloc(db, sizeof(*r));
    if (!r) return db_alloc_error(db);
    r->db = db;
    r->fd = *fd;
    r->page = physical_page(db);
    status = attach(db, &r->inner, fd, DB_MEMBER_LOG);
    if (status != DB_OK) { db_free(db, r); return status; }
    r->count = r->physical = ds_page_store_count(&r->inner);
    r->shrink = r->lazy = r->unsynced = 0;
    (void)clock_gettime(CLOCK_MONOTONIC, &r->synced);
    store->ops = &reuse_log_ops;
    store->impl = r;
    store->page_size = DB_PAGE_BYTES;
    return DB_OK;
}

/* The index of the generation whose files were just opened, taken now:
 * a later online compaction may remove it (opening its successor's then
 * would mismatch the pages). Missing, it may have been just that. */
static void open_index_member(db_t *db)
{
    char name[DB_LIVE_NAME_BYTES];
    unsigned long now;
    int fd;
    db_live_generation_name(DB_LIVE_INDEX_NAME, db->live->generation, name);
    do { fd = openat(db->live->directory, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK); }
    while (fd < 0 && errno == EINTR);
    if (fd >= 0) db->live->index_fd = fd;
    else if (errno == ENOENT && read_generation(db->live->directory, &now) >= 0 && now != db->live->generation)
        db->live->vanished = 1;
}

int db_live_index_descriptor(db_t *db)
{
    int fd;
    if (!db || !db->live) return -1;
    fd = db->live->index_fd;
    db->live->index_fd = -1;
    if (fd >= 0) return fd;
    return db_live_generation_index(db, db->live->generation);
}

int db_live_generation_index(db_t *db, unsigned long generation)
{
    char name[DB_LIVE_NAME_BYTES];
    int fd;
    if (!db || !db->live) return -1;
    db_live_generation_name(DB_LIVE_INDEX_NAME, generation, name);
    do { fd = openat(db->live->directory, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK); }
    while (fd < 0 && errno == EINTR);
    return fd;
}

static void close_runs(db_t *db)
{
    struct db_live *live;
    size_t k;
    live = db->live;
    for (k = 0; k < live->run_count; k++) (void)close(live->run_fds[k]);
    db_free(db, live->run_fds);
    db_free(db, live->run_ids);
    live->run_fds = NULL;
    live->run_ids = NULL;
    live->run_count = 0;
}

/* The manifest's runs, opened before a reader captures the log: the
 * segments a run covers are in any later capture. One missing, a merge
 * replaced it: the open starts again. A damaged manifest is passed over:
 * the segments it would have spared are replayed. */
static void open_runs(db_t *db)
{
    struct db_live *live;
    char name[DB_LIVE_NAME_BYTES];
    unsigned long *ids;
    size_t count, k;
    int fd;
    live = db->live;
    live->next_run = 1;
    ids = (unsigned long *)malloc(RUNS_MAX * sizeof(unsigned long));
    if (!ids) return;
    if (read_runs(live->directory, live->generation, db_store_instance_peek(db), ids, &count) <= 0 || !count) {
        free(ids);
        return;
    }
    live->run_fds = (int *)db_alloc(db, count * sizeof(int));
    live->run_ids = (unsigned long *)db_alloc(db, count * sizeof(unsigned long));
    for (k = 0; live->run_fds && live->run_ids && k < count; k++) {
        run_name(live->generation, ids[k], name);
        do { fd = openat(live->directory, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK); }
        while (fd < 0 && errno == EINTR);
        if (fd < 0) {
            if (errno == ENOENT) live->runs_vanished = 1;
            break;
        }
        live->run_fds[k] = fd;
        live->run_ids[k] = ids[k];
        live->run_count++;
    }
    if (live->run_count != count) close_runs(db);
    else live->next_run = ids[count - 1] + 1;
    free(ids);
}

size_t db_live_take_runs(db_t *db, int **fds, unsigned long **ids)
{
    struct db_live *live;
    size_t n;
    live = db->live;
    *fds = NULL;
    *ids = NULL;
    if (!live || !live->run_count) return 0;
    *fds = live->run_fds;
    *ids = live->run_ids;
    n = live->run_count;
    live->run_fds = NULL;
    live->run_ids = NULL;
    live->run_count = 0;
    return n;
}

/* A new run's file (a writer's), its descriptor or -1; its number then
 * goes to the next. */
int db_live_run_create(db_t *db, unsigned long *id)
{
    char name[DB_LIVE_NAME_BYTES];
    int fd;
    *id = db->live->next_run;
    run_name(db->live->generation, *id, name);
    (void)unlinkat(db->live->directory, name, 0);
    do { fd = openat(db->live->directory, name, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600); }
    while (fd < 0 && errno == EINTR);
    if (fd >= 0) db->live->next_run++;
    return fd;
}

int db_live_run_open(db_t *db, unsigned long id)
{
    char name[DB_LIVE_NAME_BYTES];
    int fd;
    run_name(db->live->generation, id, name);
    do { fd = openat(db->live->directory, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK); }
    while (fd < 0 && errno == EINTR);
    return fd;
}

void db_live_run_remove(db_t *db, unsigned long id)
{
    char name[DB_LIVE_NAME_BYTES];
    run_name(db->live->generation, id, name);
    (void)unlinkat(db->live->directory, name, 0);
}

/* The manifest naming ids (oldest first), synced and renamed into place:
 * from then on opening reads them. */
db_status_t db_live_runs_publish(db_t *db, const unsigned long *ids, size_t count)
{
    char name[DB_LIVE_NAME_BYTES], temp[DB_LIVE_NAME_BYTES + 8], line[32];
    const char *instance;
    size_t k, at, size;
    ssize_t n;
    int fd, dir, ok;
    dir = db->live->directory;
    instance = db_store_instance(db);
    if (strlen(instance) != 16) return db_fail(db, DB_STATE, 0, "the store has no instance for its runs");
    db_live_generation_name(RUNS_NAME, db->live->generation, name);
    sprintf(temp, "%s.new", name);
    do { fd = openat(dir, temp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600); }
    while (fd < 0 && errno == EINTR);
    if (fd < 0) return db_fail(db, DB_IO, 0, "cannot write the runs' manifest");
    ok = 1;
    for (k = 0; ok && k < count + 2; k++) {
        if (!k) sprintf(line, "%s\n", RUNS_HEAD);
        else if (k == 1) sprintf(line, "%.16s\n", instance);
        else sprintf(line, "%lu\n", ids[k - 2]);
        size = strlen(line);
        for (at = 0; ok && at < size; at += (size_t)n) {
            do { n = write(fd, line + at, size - at); } while (n < 0 && errno == EINTR);
            ok = n > 0;
        }
    }
    ok = ok && sync_fd(fd) == 0;
    (void)close(fd);
    if (!ok || renameat(dir, temp, dir, name) != 0) {
        (void)unlinkat(dir, temp, 0);
        return db_fail(db, DB_IO, 0, "cannot publish the runs' manifest");
    }
    return sync_fd(dir) == 0 ? DB_OK : db_fail(db, DB_IO_UNCERTAIN, 0, "cannot sync the store's directory");
}

/* The store's pages were rewritten in place (a compaction, a rewind, a
 * refresh): the runs of its generation name segments no longer there. */
void db_live_runs_forget(db_t *db)
{
    if (db && db->live && db->live->directory >= 0 && db->live->mode != LIVE_READER) {
        char name[DB_LIVE_NAME_BYTES];
        db_live_generation_name(RUNS_NAME, db->live->generation, name);
        (void)unlinkat(db->live->directory, name, 0);
        (void)sync_fd(db->live->directory);
    }
}

static void close_stores(db_t *db)
{
    struct db_live *live;
    live = db->live;
    ds_page_store_close(&live->wal);
    ds_page_store_close(&live->log);
    ds_page_store_close(&live->data);
    if (live->index_fd >= 0) (void)close(live->index_fd);
    live->index_fd = live->data_fd = live->log_fd = -1;
    close_runs(db);
}

static db_status_t open_stores(db_t *db, int creating, int compress)
{
    struct db_live *live;
    struct stat data_info, log_info;
    int data_fd, log_fd;
    db_status_t status;
    off_t page;
    char data_name[DB_LIVE_NAME_BYTES], log_name[DB_LIVE_NAME_BYTES];
    live = db->live;
    data_fd = log_fd = -1;
    page = (off_t)physical_page(db);
    db_live_generation_name(DATA_NAME, live->generation, data_name);
    db_live_generation_name(LOG_NAME, live->generation, log_name);
    status = open_member(db, data_name, creating, &data_fd, &data_info);
    if (status == DB_OK) status = open_member(db, log_name, creating, &log_fd, &log_info);
    if (status != DB_OK) goto done;
    if (creating) {
        /* An initializing directory has never admitted a transaction
         * (its log may hold the two pages a plain attempt wrote, its data
         * file the superblocks a compressed one did). */
        if (data_info.st_size > 2 * (off_t)(DB_PACK_BLOCK + DB_CIPHER_TRAILER) ||
            log_info.st_size > 2 * (off_t)DB_CIPHER_PAGE) {
            status = DB_CORRUPT; goto done;
        }
        if (ftruncate(log_fd, 0) != 0 || ftruncate(data_fd, 0) != 0 || sync_fd(data_fd) != 0) {
            status = DB_IO; goto done;
        }
    } else if (log_info.st_size < 2 * page) {
        status = DB_CORRUPT; goto done;
    }
    live->data_fd = data_fd;
    live->log_fd = log_fd;
    /* The runs before the log: what they cover, the capture holds. */
    if (!creating && live->mode != LIVE_RESIDENT) open_runs(db);
    if (live->runs_vanished) { status = DB_CORRUPT; goto done; }
    if (live->mode == LIVE_READER) {
        /* Once DSA has recovered its own frame map, it reads only old
         * frames and the data file. New append groups cannot change it. */
        status = try_lock(data_fd, LOCK_SH);
        if (status == DB_OK) status = try_lock(log_fd, LOCK_SH);
        if (status != DB_OK) goto done;
    }
    live->opening = live->mode == LIVE_READER || live->mode == LIVE_WRITER;
    /* Compressed pages: made so with the store, found by their superblock. */
    {
        int packed;
        packed = creating ? compress : packed_file(db, data_fd);
        live->packed = packed > 0;
        if (packed < 0) status = packed == -2 ? db_alloc_error(db) : DB_IO;
        else if (!packed) status = attach(db, &live->data, &data_fd, DB_MEMBER_DATA);
        else {
            ds_page_store_t inner;
            status = attach_blocks(db, &inner, &data_fd, DB_MEMBER_DATA, DB_PACK_BLOCK);
            if (status == DB_OK) {
                status = db_pack_open(db, &live->data, &inner, creating, live->mode == LIVE_READER);
                if (status != DB_OK) ds_page_store_close(&inner);
            }
        }
    }
    if (status == DB_OK) status = attach_log(db, &live->log, &log_fd);
    if (status == DB_OK) status = wal_open(db);
    /* A recovered commit marker may have survived an earlier failed sync
     * only in the kernel cache. Establish durability before serving it. */
    if (status == DB_OK && ds_page_store_sync(&live->log) != DS_OK) status = DB_IO;
    live->opening = 0;
    if (status == DB_OK && live->mode == LIVE_READER)
        status = try_lock(live->log_fd, LOCK_UN);
    if (status == DB_OK) open_index_member(db);
    if (status == DB_OK && live->vanished) status = DB_CORRUPT;
done:
    if (data_fd >= 0) (void)close(data_fd);
    if (log_fd >= 0) (void)close(log_fd);
    return status;
}

/* The config's key, or DSADB_TEST_KEY's (every suite then runs over
 * encrypted stores: make test-encrypted), with few rounds. */
static void key_of(const db_config_t *config, live_key_t *key)
{
    const char *test;
    memset(key, 0, sizeof(*key));
    /* DSADB_TEST_COMPRESS: every store made compressed (make
     * test-compressed). */
    test = getenv("DSADB_TEST_COMPRESS");
    key->compress = (config && config->page_compression > 0) || (test && *test && strcmp(test, "0"));
    if (config && config->encryption_key && config->encryption_key_size) {
        key->bytes = (const unsigned char *)config->encryption_key;
        key->size = config->encryption_key_size;
        key->rounds = config->encryption_iterations;
        key->given = 1;
        return;
    }
    test = getenv("DSADB_TEST_KEY");
    if (test && *test) {
        key->bytes = (const unsigned char *)test;
        key->size = strlen(test);
        key->rounds = 64;
    }
}

/* An encrypted store's keys, made with a new store (dsadb.keys) or read
 * from an existing one. A plain store refuses a key its caller gave. */
static db_status_t open_keys(db_t *db, int dir, int creating, const live_key_t *key)
{
    struct stat info;
    int present;
    present = entry(dir, DB_KEYS_NAME, &info);
    if (present < 0) return DB_IO;
    if (creating) {
        if (key && key->adopt) db->live->keys = db_keyring_copy(db, key->adopt, dir);
        else if (key && key->bytes) db->live->keys = db_keyring_create(db, dir, key->bytes, key->size, key->rounds);
        else {
            /* A plain store: no keys left over from an earlier attempt. */
            if (present && (unlinkat(dir, DB_KEYS_NAME, 0) != 0 || sync_fd(dir) != 0))
                return db_fail(db, DB_IO, 0, "cannot remove an unused dsadb.keys");
            return DB_OK;
        }
        return db->live->keys ? DB_OK : db->error.code;
    }
    if (!present) {
        if (key && key->adopt) return db_fail(db, DB_STATE, 0, "the backup is plain and its source encrypted");
        if (key && key->given)
            return db_fail(db, DB_STATE, 0, "the store is not encrypted (a base backup into a new directory "
                                            "with a key makes an encrypted copy)");
        return DB_OK;
    }
    if (key && key->adopt) {
        if (!db_keyring_matches(key->adopt, dir))
            return db_fail(db, DB_STATE, 0, "the backup is sealed with another key than its source");
        db->live->keys = db_keyring_copy(db, key->adopt, -1);
        return db->live->keys ? DB_OK : db->error.code;
    }
    if (!key || !key->bytes)
        return db_fail_state(db, "28000", DB_DENIED, 0, "the store is encrypted: open it with its key");
    db->live->keys = db_keyring_open(db, dir, key->bytes, key->size);
    return db->live->keys ? DB_OK : db->error.code;
}

static db_status_t open_directory(db_t *db, const char *path, int existing, int restoring_ok, enum live_mode mode,
                                  const live_key_t *key)
{
    struct db_live *live;
    struct stat info;
    db_status_t status;
    int dir, parent, ready, boot, rc;
    live = (struct db_live *)db_calloc(db, 1, sizeof(*live));
    if (live == NULL) return db_alloc_error(db);
    live->directory = live->writer_fd = live->data_fd = live->log_fd = live->index_fd = -1;
    live->mode = mode;
    db->live = live;
    live->path = db_copy(db, path, strlen(path));
    if (!live->path) return db_alloc_error(db);
    if (!existing && mkdir(path, 0700) != 0 && errno != EEXIST) return DB_IO;
    dir = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir < 0) return errno == ENOENT ? DB_NOT_FOUND : DB_IO;
    live->directory = dir;
    status = try_lock(dir, mode == LIVE_WRITER || mode == LIVE_READER ? LOCK_SH : LOCK_EX);
    if (status != DB_OK) return status;
    /* The buffer pool's heap file goes beside the store (evict.c). */
    if (db->buffer_pool_size && !db->heap_directory) {
        db->heap_directory = db_copy(db, path, strlen(path));
        if (!db->heap_directory) return db_alloc_error(db);
    }
    ready = entry(dir, READY_NAME, &info);
    if (ready < 0) return DB_IO;
    if (ready && !S_ISDIR(info.st_mode)) return DB_FORMAT;
    boot = entry(dir, BOOT_NAME, &info);
    if (boot < 0) return DB_IO;
    rc = entry(dir, RESTORING_NAME, &info);
    if (rc < 0) return DB_IO;
    /* A base backup that did not finish: not a database (but a refresh
     * of one may go on with it). */
    if (rc && !restoring_ok) return DB_FORMAT;
    if (rc) db->restoring = 1;
    if (boot && (!S_ISDIR(info.st_mode) || ready)) return DB_FORMAT;
    if (!ready && existing) return DB_FORMAT;
    if (!ready) {
        if (!boot) {
            if (entry(dir, DATA_NAME, &info) != 0 || entry(dir, LOG_NAME, &info) != 0)
                return DB_FORMAT;
            if (mkdirat(dir, BOOT_NAME, 0700) != 0) return DB_IO;
        }
        parent = openat(dir, "..", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (parent < 0) return DB_IO;
        rc = sync_fd(parent);
        (void)close(parent);
        if (rc != 0 || sync_fd(dir) != 0) return DB_IO;
    }
    if (mode == LIVE_WRITER) {
        live->writer_fd = openat(dir, READY_NAME, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (live->writer_fd < 0) return DB_IO;
        status = try_lock(live->writer_fd, LOCK_EX);
        if (status != DB_OK) return status;
    }
    if (read_generation(dir, &live->generation) < 0)
        return db_fail(db, DB_CORRUPT, 0, "dsadb.generation does not name a generation");
    /* Only a writer or an exclusive open makes generations: it removes
     * the files of any other. */
    if (mode != LIVE_READER) sweep_generations(db);
    status = open_keys(db, dir, !ready, key);
    if (status != DB_OK) return status;
    for (rc = 0;; rc++) {
        unsigned long now;
        int runs;
        live->vanished = live->runs_vanished = 0;
        status = open_stores(db, !ready, key ? key->compress : 0);
        runs = live->runs_vanished;
        if (status == DB_OK || !(live->vanished || runs) || mode != LIVE_READER) break;
        /* A member was gone: an online compaction published the next
         * generation and removed this one, or a merge replaced a run,
         * while the reader opened it. */
        close_stores(db);
        if (read_generation(dir, &now) < 0 || (now == live->generation && !runs) || rc == 16) break;
        live->generation = now;
        db->instance[0] = '\0';
    }
    if (status != DB_OK) return status;
    if (!ready) {
        /* Persist both member names before publishing the ready marker. */
        if (sync_fd(dir) != 0 || renameat(dir, BOOT_NAME, dir, READY_NAME) != 0) return DB_IO;
    }
    return sync_fd(dir) == 0 ? DB_OK : DB_IO;
}

/* ---- Online compaction: the store's next generation of files ---- */

/* Tests stop the process at a step of a flush or a merge of durable runs:
 * 1 a flush's run written, 2 its manifest published, 3 a merge's run
 * written, 4 its manifest published (DSADB_TEST_RUN_KILL). */
void db_live_run_crash_point(db_t *db, int point)
{
    const char *at;
    (void)db;
    at = getenv("DSADB_TEST_RUN_KILL");
    if (at && atoi(at) == point) _exit(86);
}

/* Tests stop the process at a step of an online compaction: 1 its image
 * and index written, 2 the generation complete, 3 just published, 4 the
 * old files removed (DSADB_TEST_COMPACTION_KILL). */
void db_live_crash_point(db_t *db, int point)
{
    const char *at;
    (void)db;
    at = getenv("DSADB_TEST_COMPACTION_KILL");
    if (at && atoi(at) == point) _exit(86);
}

static db_status_t next_files(db_t *db, db_live_next_t *next);

db_status_t db_live_next_begin(db_t *db, db_live_next_t *next)
{
    struct db_live *live;
    memset(next, 0, sizeof(*next));
    next->data_fd = -1;
    live = db->live;
    if (!live || live->mode != LIVE_WRITER)
        return db_fail(db, DB_STATE, 0, "an online compaction needs a paged writer");
    if (live->generation >= GENERATION_MAX) return db_fail(db, DB_LIMIT, 0, "the store's generations are exhausted");
    /* What lazy commits left unsynced goes into the new base: durable
     * here first, as before any compaction. */
    if (log_flush(db) != DS_OK) {
        db->uncertain = 1;
        return db_check_usable(db);
    }
    return next_files(db, next);
}

/* In a background compaction's child: the writer synced its log before
 * the fork, and only the writer writes it. */
db_status_t db_live_next_create(db_t *db, db_live_next_t *next)
{
    struct db_live *live;
    memset(next, 0, sizeof(*next));
    next->data_fd = -1;
    live = db->live;
    if (!live || (live->mode != LIVE_WRITER && live->mode != LIVE_RESIDENT))
        return db_fail(db, DB_STATE, 0, "a background compaction needs a live store's writer");
    if (live->generation >= GENERATION_MAX) return db_fail(db, DB_LIMIT, 0, "the store's generations are exhausted");
    return next_files(db, next);
}

/* The data file of a generation not yet published, as the child that made
 * it left it: synced, to append to. */
db_status_t db_live_next_attach(db_t *db, db_live_next_t *next, unsigned long generation)
{
    struct db_live *live;
    char name[DB_LIVE_NAME_BYTES];
    db_status_t status;
    int fd;
    memset(next, 0, sizeof(*next));
    next->data_fd = -1;
    live = db->live;
    if (!live || !generation) return db_fail(db, DB_STATE, 0, "no next generation to open");
    db_live_generation_name(DATA_NAME, generation, name);
    do { fd = openat(live->directory, name, O_RDWR | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK); }
    while (fd < 0 && errno == EINTR);
    if (fd < 0) return db_fail(db, DB_IO, 0, "cannot open the next generation's pages");
    next->data_fd = fd;
    if (!live->packed) status = attach(db, &next->data, &fd, DB_MEMBER_DATA);
    else {
        ds_page_store_t inner;
        status = attach_blocks(db, &inner, &fd, DB_MEMBER_DATA, DB_PACK_BLOCK);
        if (status == DB_OK) {
            status = db_pack_open(db, &next->data, &inner, 0, 0);
            if (status != DB_OK) ds_page_store_close(&inner);
        }
    }
    if (fd >= 0) (void)close(fd);
    if (status != DB_OK) {
        next->data_fd = -1;
        return status;
    }
    next->generation = generation;
    next->open = 1;
    return DB_OK;
}

ds_page_store_t *db_live_wal(db_t *db)
{
    return db && db->live && db->live->wal.ops ? &db->live->wal : NULL;
}

static db_status_t next_files(db_t *db, db_live_next_t *next)
{
    struct db_live *live;
    char name[DB_LIVE_NAME_BYTES];
    db_status_t status;
    int fd;
    live = db->live;
    next->generation = live->generation + 1;
    remove_generation(live->directory, next->generation);
    db_live_generation_name(DATA_NAME, next->generation, name);
    do { fd = openat(live->directory, name, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0600); }
    while (fd < 0 && errno == EINTR);
    if (fd < 0) return db_fail(db, DB_IO, 0, "cannot create the next generation's pages");
    next->data_fd = fd;
    /* Sealed and compressed as the store's pages are. */
    if (!live->packed) status = attach(db, &next->data, &fd, DB_MEMBER_DATA);
    else {
        ds_page_store_t inner;
        status = attach_blocks(db, &inner, &fd, DB_MEMBER_DATA, DB_PACK_BLOCK);
        if (status == DB_OK) {
            status = db_pack_open(db, &next->data, &inner, 1, 0);
            if (status != DB_OK) ds_page_store_close(&inner);
        }
    }
    if (fd >= 0) (void)close(fd);
    if (status != DB_OK) {
        remove_generation(live->directory, next->generation);
        next->generation = 0;
        return status;
    }
    next->open = 1;
    return DB_OK;
}

void db_live_next_discard(db_t *db, db_live_next_t *next)
{
    if (next->open) ds_page_store_close(&next->data);
    next->open = 0;
    if (next->generation && db->live) remove_generation(db->live->directory, next->generation);
    next->generation = 0;
}

/* The next generation's pages and index are complete: its log made and
 * formatted, everything durable, then dsadb.generation names it. The
 * writer then goes on with its files; the old ones are removed (readers
 * that opened them keep them until they close). */
db_status_t db_live_next_publish(db_t *db, db_live_next_t *next, const char *instance)
{
    struct db_live *live;
    ds_page_store_t log, wal;
    ds_wal_store_config_t config;
    char name[DB_LIVE_NAME_BYTES];
    unsigned long old;
    ds_status_t rc;
    db_status_t status;
    int fd, log_fd, committed;
    live = db->live;
    memset(&log, 0, sizeof(log));
    rc = ds_page_store_sync(&next->data);
    if (rc != DS_OK) return db_store_error(db, rc);
    db_live_generation_name(LOG_NAME, next->generation, name);
    do { fd = openat(live->directory, name, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0600); }
    while (fd < 0 && errno == EINTR);
    if (fd < 0) return db_fail(db, DB_IO, 0, "cannot create the next generation's log");
    log_fd = fd;
    status = attach_log(db, &log, &fd);
    if (fd >= 0) (void)close(fd);
    if (status != DB_OK) return status;
    /* An empty log formatted over the pages: they are its committed state. */
    ds_wal_store_config_init(&config);
    config.checkpoint_pages = 0;
    rc = ds_page_store_wal(&wal, &next->data, &log, &config, &db->context);
    if (rc == DS_OK) ds_page_store_close(&wal);
    if (rc != DS_OK || sync_fd(live->directory) != 0) {
        ds_page_store_close(&log);
        return rc != DS_OK ? db_store_error(db, rc) : db_fail(db, DB_IO, 0, "cannot sync the store's directory");
    }
    db_live_crash_point(db, 2);
    committed = write_generation(live->directory, next->generation);
    if (!committed) {
        ds_page_store_close(&log);
        return db_fail(db, DB_IO, 0, "cannot publish the store's next generation");
    }
    db_live_crash_point(db, 3);
    old = live->generation;
    ds_page_store_close(&live->wal);
    ds_page_store_close(&live->log);
    ds_page_store_close(&live->data);
    live->data = next->data;
    live->data_fd = next->data_fd;
    live->log = log;
    live->log_fd = log_fd;
    live->generation = next->generation;
    next->open = 0;
    next->generation = 0;
    memcpy(db->instance, instance, 16);
    db->instance[16] = '\0';
    if (committed < 0 || wal_open(db) != DB_OK) {
        db->uncertain = 1;
        return db_fail(db, DB_IO_UNCERTAIN, 0, "the store's next generation may be published: reopen the database");
    }
    if (next->remove_later == 2) next->retired = old;
    else if (next->remove_later) remove_generation_later(live->directory, old);
    else remove_generation(live->directory, old);
    db_live_crash_point(db, 4);
    return DB_OK;
}

int db_live_member_name(const char *name)
{
    unsigned long g;
    return member_generation(name, &g) && strncmp(name, DB_INSTANCE_NAME, strlen(DB_INSTANCE_NAME)) != 0;
}

int db_directory_has_live_store(int fd)
{
    struct stat info;
    return entry(fd, READY_NAME, &info) != 0 || entry(fd, BOOT_NAME, &info) != 0;
}

static db_status_t seed(db_t *db)
{
    db_change_t change;
    size_t cursor;
    const void *key;
    void *value;
    if (ds_page_store_count(&db->live->wal) != 0)
        return db_fail(db, DB_STATE, 0, "snapshot import requires an empty live database");
    memset(&change, 0, sizeof(change));
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        change.table = *(db_table_t **)value;
        change.kind = ST_CREATE; change.first = 0; change.full_table_image = 1;
        change.count = ds_vec_size(&change.table->rows);
        if (ds_vec_push(&db->journal, &change) != DS_OK) return db_alloc_error(db);
    }
    return db_finish_transaction(db);
}

static db_status_t open_live_keyed(const db_config_t *config, const live_key_t *key, const char *path,
                                   const char *snapshot, enum live_mode paged, db_t **out)
{
    db_t *db;
    db_status_t status;
    if (out == NULL) return DB_ERROR;
    *out = NULL;
    if (path == NULL || !*path) return DB_ERROR;
    status = snapshot ? db_open_snapshot(config, snapshot, &db) : db_open(config, &db);
    if (status != DB_OK) return status;
    status = open_directory(db, path, paged != LIVE_RESIDENT, 0, paged, key);
    if (status == DB_OK && paged) {
        db->read_store = &db->live->wal;
        db_live_index_open(db);
        if (paged == LIVE_WRITER && !db->live_index)
            status = db_fail(db, DB_STATE, 0, "paged writes require a live index");
    }
    /* The replication slots' history: what a crash took from its end is
     * written again as the replay reads the store's segments. */
    if (status == DB_OK && !paged && !snapshot) status = db_retention_open(db, 0);
    if (status == DB_OK)
        status = snapshot ? seed(db) : db_delta_replay(db, &db->live->wal);
    if (status == DB_OK && !paged && !snapshot) status = db_retention_settled(db);
    if (status == DB_OK && (paged == LIVE_WRITER || paged == LIVE_MIGRATION)) {
        struct stat info;
        if (!fstatat(db_live_directory(db), "dsadb.prepared", &info, AT_SYMLINK_NOFOLLOW) || errno != ENOENT)
            status = db_fail(db, DB_STATE, 0, "prepared transaction stores need a resident writer");
        else status = db_paged_enable(db);
    }
    /* Prepared transactions that a restart keeps (twophase.c). */
    if (status == DB_OK && !paged && !snapshot) status = db_prepared_restore(db);
    /* Publications make commits write their changes in logical form. */
    if (status == DB_OK && !paged) status = db_logical_refresh(db);
    if (status != DB_OK) { db_close(db); return status; }
    *out = db;
    return DB_OK;
}

static db_status_t open_live(const db_config_t *config, const char *path,
                             const char *snapshot, enum live_mode paged, db_t **out)
{
    live_key_t key;
    key_of(config, &key);
    return open_live_keyed(config, &key, path, snapshot, paged, out);
}

db_status_t db_open_live_sized(const db_config_t *config, size_t size, const char *path, db_t **out)
{
    db_config_t full;
    return open_live(db_config_complete(config, size, &full), path, NULL, LIVE_RESIDENT, out);
}

db_status_t (db_open_live)(const db_config_t *config, const char *path, db_t **out)
{
    return db_open_live_sized(config, DB_CONFIG_SIZE_1_0, path, out);
}

db_status_t (db_open_live_rewound)(const db_config_t *config, const char *path, unsigned long serial, db_t **out,
                                   char *error, size_t room)
{
    return db_open_live_rewound_sized(config, DB_CONFIG_SIZE_1_0, path, serial, out, error, room);
}

db_status_t db_open_live_rewound_sized(const db_config_t *config, size_t size, const char *path,
                                       unsigned long serial, db_t **out, char *error, size_t room)
{
    db_t *db;
    db_status_t status;
    ds_status_t rc;
    db_config_t full;
    live_key_t key;
    if (error && room) error[0] = '\0';
    if (out == NULL) return DB_ERROR;
    *out = NULL;
    if (path == NULL || !*path || !serial) return DB_ERROR;
    status = db_open(db_config_complete(config, size, &full), &db);
    if (status != DB_OK) return status;
    key_of(db_config_complete(config, size, &full), &key);
    status = open_directory(db, path, 0, 0, LIVE_RESIDENT, &key);
    if (status == DB_OK) {
        db->rewind_to = serial;
        status = db_delta_replay(db, &db->live->wal);
        db->rewind_to = 0;
    }
    if (status == DB_OK && db->rewind_cut && ds_page_store_count(&db->live->wal) > 0) {
        /* The cut, then made durable and checkpointed together. */
        status = wal_open(db);
        if (status == DB_OK) status = db_store_instance_renew(db);
        if (status == DB_OK) status = db_delta_cut(db, &db->live->wal);
        if (status == DB_OK) {
            rc = ds_page_store_sync(&db->live->wal);
            if (rc == DS_OK) rc = ds_wal_store_checkpoint(&db->live->wal);
            if (rc != DS_OK) status = db_store_error(db, rc);
        }
    }
    db->rewind_cut = 0;
    if (status != DB_OK) {
        if (error && room > 1) {
            size_t n;
            n = strlen(db_last_error(db)->message);
            if (n >= room) n = room - 1;
            memcpy(error, db_last_error(db)->message, n);
            error[n] = '\0';
        }
        db_close(db);
        return status;
    }
    *out = db;
    return DB_OK;
}

db_status_t db_compact_paged_sized(const db_config_t *config, size_t size, const char *path,
                                   const char *archive, db_paged_compact_stats_t *stats)
{
    db_t *db;
    db_status_t status, closed;
    db_live_index_stats_t live;
    db_config_t full;
    if (stats) memset(stats, 0, sizeof(*stats));
    /* Only the offline operation can use ordinary paged replay when
     * no indexed generation exists. Never expose this handle for SQL. */
    status = open_live(db_config_complete(config, size, &full), path, NULL, LIVE_MIGRATION, &db);
    if (status != DB_OK) return status;
    if (stats) {
        stats->indexed_before = db_live_index_stats(db, &live);
        stats->pages_before = db_store_pages(db);
        stats->serial_before = db_stream_serial(db);
        stats->segments = live.tail_segments;
        stats->changed_slots = live.changed_slots;
    }
    status = db_integrity_check(db);
    if (status == DB_OK && archive) status = db_set_archive(db, archive);
    if (status == DB_OK) status = db_live_index_publish(db, NULL, 1);
    if (stats) {
        if (status == DB_OK) {
            stats->pages_after = db_store_pages(db);
            stats->serial_after = db_stream_serial(db);
        }
        db_memory_stats(db, &stats->memory);
    }
    closed = db_close(db);
    return status == DB_OK ? closed : status;
}

db_status_t (db_compact_paged)(const db_config_t *config, const char *path, const char *archive,
                               db_paged_compact_stats_t *stats)
{
    return db_compact_paged_sized(config, DB_CONFIG_SIZE_1_0, path, archive, stats);
}

db_status_t db_rebuild_live_index_sized(const db_config_t *config, size_t size, const char *path)
{
    db_config_t full;
    db_t *db;
    db_status_t status, closed;
    live_key_t key;
    int attempt, key64;
    if (!path || !*path) return DB_ERROR;
    key64 = 0;
    status = closed = DB_OK;
    /* A table keyed by BIGINT met with paged_bigint_keys on: again, in a
     * fresh database, with 64-bit keys from the start. */
    for (attempt = 0; attempt < 2; attempt++) {
        status = db_open(db_config_complete(config, size, &full), &db);
        if (status != DB_OK) return status;
        db->rebuild_key64 = key64;
        key_of(db_config_complete(config, size, &full), &key);
        status = open_directory(db, path, 1, 0, LIVE_RESIDENT, &key);
        if (status == DB_OK) status = db_live_index_publish(db, &db->live->wal, 0);
        key64 = status != DB_OK && !key64 && db->rebuild_key64;
        closed = db_close(db);
        if (!key64) break;
    }
    return status == DB_OK ? closed : status;
}

db_status_t (db_rebuild_live_index)(const db_config_t *config, const char *path)
{
    return db_rebuild_live_index_sized(config, DB_CONFIG_SIZE_1_0, path);
}

db_status_t db_open_paged_writer_sized(const db_config_t *config, size_t size, const char *path, db_t **out)
{
    db_config_t full;
    return open_live(db_config_complete(config, size, &full), path, NULL, LIVE_WRITER, out);
}

db_status_t (db_open_paged_writer)(const db_config_t *config, const char *path, db_t **out)
{
    return db_open_paged_writer_sized(config, DB_CONFIG_SIZE_1_0, path, out);
}

db_status_t db_open_live_reader_sized(const db_config_t *config, size_t size, const char *path, db_t **out)
{
    db_config_t full;
    return open_live(db_config_complete(config, size, &full), path, NULL, LIVE_READER, out);
}

db_status_t (db_open_live_reader)(const db_config_t *config, const char *path, db_t **out)
{
    return db_open_live_reader_sized(config, DB_CONFIG_SIZE_1_0, path, out);
}

db_status_t db_seed_live_sized(const db_config_t *config, size_t size, const char *path,
                               const char *snapshot, db_t **out)
{
    db_config_t full;
    if (snapshot == NULL) { if (out != NULL) *out = NULL; return DB_ERROR; }
    return open_live(db_config_complete(config, size, &full), path, snapshot, LIVE_RESIDENT, out);
}

db_status_t (db_seed_live)(const db_config_t *config, const char *path,
                           const char *snapshot, db_t **out)
{
    return db_seed_live_sized(config, DB_CONFIG_SIZE_1_0, path, snapshot, out);
}
