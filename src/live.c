#define _POSIX_C_SOURCE 200809L
#include "snapshot.h"
#include <dsa/structures/posix_store.h>
#include <dsa/structures/wal_store.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#define DATA_NAME "dsadb.pages"
#define LOG_NAME "dsadb.wal"
#define BOOT_NAME "dsadb.initializing"
#define READY_NAME "dsadb.ready"

struct db_live {
    int directory;
    ds_page_store_t data, log, wal;
};

/* The directory descriptor is also the lifetime of the exclusive flock. */
void db_live_close(db_t *db)
{
    struct db_live *live;
    live = db->live;
    if (live == NULL) return;
    ds_page_store_close(&live->wal);
    ds_page_store_close(&live->log);
    ds_page_store_close(&live->data);
    if (live->directory >= 0) (void)close(live->directory);
    db_free(db, live);
    db->live = NULL;
}

static db_status_t wal_open(db_t *db)
{
    struct db_live *live;
    ds_status_t rc;
    live = db->live;
    if (live->wal.ops != NULL) return DB_OK;
    rc = ds_page_store_wal(&live->wal, &live->data, &live->log, NULL, &db->context);
    return rc == DS_OK ? DB_OK : db_store_error(db, rc);
}

static db_status_t write_live(db_t *db, int compact)
{
    db_status_t status;
    ds_page_store_t *wal;
    status = wal_open(db);
    if (status != DB_OK) return status;
    wal = &db->live->wal;
    status = compact ? db_delta_compact(db, wal) : db_delta_write(db, wal);
    if (status != DB_OK) {
        /* No commit record was requested. Discard unsynced WAL state. */
        ds_page_store_close(wal);
        return status;
    }
    if (ds_page_store_sync(wal) != DS_OK) {
        db->uncertain = 1;
        return db_check_usable(db);
    }
    return DB_OK;
}

db_status_t db_live_commit(db_t *db)
{
    return write_live(db, 0);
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
    status = wal_open(db);
    if (status != DB_OK) return status;
    wal = &db->live->wal;
    status = db_sequence_log(db, wal, owner, seq);
    if (status != DB_OK) {
        ds_page_store_close(wal);
        return status;
    }
    if (ds_page_store_sync(wal) != DS_OK) {
        db->uncertain = 1;
        return db_check_usable(db);
    }
    return DB_OK;
}

db_status_t db_checkpoint(db_t *db)
{
    ds_status_t rc;
    db_status_t status;
    if (db == NULL) return DB_ERROR;
    db_clear_error(db);
    if (db_check_usable(db) != DB_OK) return db->error.code;
    if (db->read_store) return db_fail(db, DB_STATE, 0, "paged database is read-only");
    if (db->transaction || db->live == NULL)
        return db_fail(db, DB_STATE, 0, "checkpoint requires an idle live database");
    if (db->readers) return db_fail(db, DB_BUSY, 0, "finish read cursors before checkpoint");
    status = wal_open(db);
    if (status != DB_OK) return status;
    rc = ds_wal_store_checkpoint(&db->live->wal);
    return rc == DS_OK ? DB_OK : db_store_error(db, rc);
}

static void pack_slots(db_table_t *table)
{
    size_t read, write;
    db_key_t key;
    db_row_slot_t *rows;
    if (!table->holes) return;
    rows = (db_row_slot_t *)ds_vec_data(&table->rows);
    write = 0;
    for (read = 0; read < ds_vec_size(&table->rows); read++) {
        if (rows[read].row == NULL) continue;
        if (write != read) {
            rows[write] = rows[read];
            if (table->primary != DB_NONE) {
                db_primary_key(&rows[read].row[table->primary], &key);
                *(size_t *)ds_rh_map_get(&table->index, &key) = write;
            }
            db_unique_repoint(table, rows[read].row, read, write);
        }
        write++;
    }
    ds_vec_resize(&table->rows, write, NULL);
    table->holes = 0;
}

db_status_t db_vacuum(db_t *db)
{
    db_status_t status;
    size_t cursor;
    const void *key;
    void *value;
    ds_status_t rc;
    unsigned long count;
    if (db == NULL) return DB_ERROR;
    db_clear_error(db);
    if (db_check_usable(db) != DB_OK) return db->error.code;
    if (db->read_store) return db_fail(db, DB_STATE, 0, "paged database is read-only");
    if (db->readers) return db_fail(db, DB_BUSY, 0, "finish read cursors before vacuum");
    if (db->transaction) return db_fail(db, DB_STATE, 0, "vacuum requires a committed database");
    if (db->live != NULL) {
        status = write_live(db, 1);
        if (status != DB_OK) return status;
    }
    /* The durable row ordinals have changed. This step cannot allocate. */
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &value))
        pack_slots(*(db_table_t **)value);
    if (db->live == NULL) return DB_OK;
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
    if (file < 0) return !creating && errno == ENOENT ? DB_CORRUPT : DB_IO;
    *fd = file;
    if (fstat(file, info) != 0) return DB_IO;
    if (!S_ISREG(info->st_mode) || info->st_nlink != 1) return DB_FORMAT;
    return DB_OK;
}

static db_status_t attach(db_t *db, ds_page_store_t *store, int *fd)
{
    ds_status_t rc;
    rc = ds_page_store_posix_fd(store, *fd, DB_PAGE_BYTES, &db->context);
    if (rc != DS_OK) return db_store_error(db, rc);
    *fd = -1;
    return DB_OK;
}

static db_status_t open_stores(db_t *db, int creating)
{
    struct db_live *live;
    struct stat data_info, log_info;
    int data_fd, log_fd;
    db_status_t status;
    live = db->live;
    data_fd = log_fd = -1;
    status = open_member(db, DATA_NAME, creating, &data_fd, &data_info);
    if (status == DB_OK) status = open_member(db, LOG_NAME, creating, &log_fd, &log_info);
    if (status != DB_OK) goto done;
    if (creating) {
        /* An initializing directory has never admitted a transaction. */
        if (data_info.st_size != 0 || log_info.st_size > 2 * DB_PAGE_BYTES) {
            status = DB_CORRUPT; goto done;
        }
        if (ftruncate(log_fd, 0) != 0 || sync_fd(data_fd) != 0) { status = DB_IO; goto done; }
    } else if (log_info.st_size < 2 * DB_PAGE_BYTES) {
        status = DB_CORRUPT; goto done;
    }
    status = attach(db, &live->data, &data_fd);
    if (status == DB_OK) status = attach(db, &live->log, &log_fd);
    if (status == DB_OK) status = wal_open(db);
    /* A recovered commit marker may have survived an earlier failed sync
     * only in the kernel cache. Establish durability before serving it. */
    if (status == DB_OK && ds_page_store_sync(&live->log) != DS_OK) status = DB_IO;
done:
    if (data_fd >= 0) (void)close(data_fd);
    if (log_fd >= 0) (void)close(log_fd);
    return status;
}

static db_status_t open_directory(db_t *db, const char *path, int existing)
{
    struct db_live *live;
    struct stat info;
    db_status_t status;
    int dir, parent, ready, boot, rc;
    live = (struct db_live *)db_calloc(db, 1, sizeof(*live));
    if (live == NULL) return db_alloc_error(db);
    live->directory = -1;
    db->live = live;
    if (!existing && mkdir(path, 0700) != 0 && errno != EEXIST) return DB_IO;
    dir = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir < 0) return errno == ENOENT ? DB_NOT_FOUND : DB_IO;
    live->directory = dir;
    do { rc = flock(dir, LOCK_EX | LOCK_NB); } while (rc < 0 && errno == EINTR);
    if (rc < 0) return errno == EWOULDBLOCK ? DB_BUSY : DB_IO;
    ready = entry(dir, READY_NAME, &info);
    if (ready < 0) return DB_IO;
    if (ready && !S_ISDIR(info.st_mode)) return DB_FORMAT;
    boot = entry(dir, BOOT_NAME, &info);
    if (boot < 0) return DB_IO;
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
    status = open_stores(db, !ready);
    if (status != DB_OK) return status;
    if (!ready) {
        /* Persist both member names before publishing the ready marker. */
        if (sync_fd(dir) != 0 || renameat(dir, BOOT_NAME, dir, READY_NAME) != 0) return DB_IO;
    }
    return sync_fd(dir) == 0 ? DB_OK : DB_IO;
}

int db_live_member_name(const char *name)
{
    return strcmp(name, DATA_NAME) == 0 || strcmp(name, LOG_NAME) == 0;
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

static db_status_t open_live(const db_config_t *config, const char *path,
                             const char *snapshot, int paged, db_t **out)
{
    db_t *db;
    db_status_t status;
    if (out == NULL) return DB_ERROR;
    *out = NULL;
    if (path == NULL || !*path) return DB_ERROR;
    status = snapshot ? db_open_snapshot(config, snapshot, &db) : db_open(config, &db);
    if (status != DB_OK) return status;
    status = open_directory(db, path, paged);
    if (status == DB_OK && paged) db->read_store = &db->live->wal;
    if (status == DB_OK)
        status = snapshot ? seed(db) : db_delta_replay(db, &db->live->wal);
    if (status != DB_OK) { db_close(db); return status; }
    *out = db;
    return DB_OK;
}

db_status_t db_open_live(const db_config_t *config, const char *path, db_t **out)
{
    return open_live(config, path, NULL, 0, out);
}

db_status_t db_open_live_reader(const db_config_t *config, const char *path, db_t **out)
{
    return open_live(config, path, NULL, 1, out);
}

db_status_t db_seed_live(const db_config_t *config, const char *path,
                         const char *snapshot, db_t **out)
{
    if (snapshot == NULL) { if (out != NULL) *out = NULL; return DB_ERROR; }
    return open_live(config, path, snapshot, 0, out);
}
