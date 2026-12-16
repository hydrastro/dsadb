#define _POSIX_C_SOURCE 200809L
#include "snapshot.h"
#include <dsa/structures/posix_store.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

/* DSA takes ownership of fd on success. */
static db_status_t adopt(db_t *db, ds_page_store_t *store, int fd)
{
    ds_status_t rc;
    rc = ds_page_store_posix_fd(store, fd, DB_PAGE_BYTES, &db->context);
    if (rc == DS_OK) return DB_OK;
    (void)close(fd);
    return db_store_error(db, rc);
}

static db_status_t read_file(db_t *db, const char *path, db_snapshot_visitor_t *visitor, int paged)
{
    db_status_t status;
    ds_page_store_t store;
    struct stat info;
    int fd;
    do { fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC); } while (fd < 0 && errno == EINTR);
    if (fd < 0) status = errno == ENOENT ? DB_NOT_FOUND : DB_IO;
    else if (fstat(fd, &info) != 0 || !S_ISREG(info.st_mode)) {
        (void)close(fd); status = DB_IO;
    } else if (info.st_size == 0 || info.st_size % DB_PAGE_BYTES != 0) {
        (void)close(fd); status = DB_CORRUPT;
    } else {
        status = adopt(db, &store, fd);
        if (status == DB_OK) {
            if (ds_page_store_count(&store) > 4294967295UL) status = DB_LIMIT;
            else status = db_isnap_wrap(db, &store, paged);
            if (status == DB_OK && paged) {
                db->read_store = (ds_page_store_t *)db_alloc(db, sizeof(store));
                if (!db->read_store) status = db_alloc_error(db);
                else {
                    *db->read_store = store;
                    return db_snapshot_read(db, db->read_store, NULL);
                }
            } else if (status == DB_OK) status = db_snapshot_read(db, &store, visitor);
            ds_page_store_close(&store);
        }
    }
    return status;
}

db_status_t db_visit_snapshot_stats_sized(const db_config_t *config, size_t size, const char *path,
    const char *table, db_snapshot_table_fn on_table, db_snapshot_row_fn on_row,
    void *user, db_memory_stats_t *memory)
{
    db_t *db;
    db_snapshot_visitor_t visitor;
    db_status_t status;
    db_config_t full;
    config = db_config_complete(config, size, &full);
    if (memory) memset(memory, 0, sizeof(*memory));
    if (!path || !*path) return DB_ERROR;
    memset(&visitor, 0, sizeof(visitor));
    visitor.name = table;
    visitor.table = on_table;
    visitor.row = on_row;
    visitor.user = user;
    status = db_open(config, &db);
    if (status != DB_OK) return status;
    status = read_file(db, path, &visitor, 0);
    if (status == DB_OK && table && !visitor.found) status = DB_NOT_FOUND;
    if (memory) db_memory_stats(db, memory);
    db_close(db);
    return status;
}

db_status_t (db_visit_snapshot_stats)(const db_config_t *config, const char *path,
    const char *table, db_snapshot_table_fn on_table, db_snapshot_row_fn on_row,
    void *user, db_memory_stats_t *memory)
{
    return db_visit_snapshot_stats_sized(config, DB_CONFIG_SIZE_1_0, path, table, on_table, on_row, user, memory);
}

db_status_t (db_visit_snapshot)(const db_config_t *config, const char *path,
    const char *table, db_snapshot_table_fn on_table, db_snapshot_row_fn on_row,
    void *user)
{
    return db_visit_snapshot_stats_sized(config, DB_CONFIG_SIZE_1_0, path, table, on_table, on_row, user, NULL);
}

static db_status_t open_snapshot(const db_config_t *config, const char *path, int paged, db_t **out)
{
    db_t *db;
    db_status_t status;
    if (out == NULL) return DB_ERROR;
    *out = NULL;
    if (!path || !*path) return DB_ERROR;
    status = db_open(config, &db);
    if (status != DB_OK) return status;
    status = read_file(db, path, NULL, paged);
    if (status != DB_OK) { db_close(db); return status; }
    *out = db;
    return DB_OK;
}

db_status_t db_open_snapshot_sized(const db_config_t *config, size_t size, const char *path, db_t **out)
{
    db_config_t full;
    return open_snapshot(db_config_complete(config, size, &full), path, 0, out);
}

db_status_t (db_open_snapshot)(const db_config_t *config, const char *path, db_t **out)
{
    return db_open_snapshot_sized(config, DB_CONFIG_SIZE_1_0, path, out);
}

db_status_t db_open_snapshot_reader_sized(const db_config_t *config, size_t size, const char *path, db_t **out)
{
    db_config_t full;
    return open_snapshot(db_config_complete(config, size, &full), path, 1, out);
}

db_status_t (db_open_snapshot_reader)(const db_config_t *config, const char *path, db_t **out)
{
    return db_open_snapshot_reader_sized(config, DB_CONFIG_SIZE_1_0, path, out);
}

void db_reader_close(db_t *db)
{
    if (db->read_store && !db->live) {
        ds_page_store_close(db->read_store);
        db_free(db, db->read_store);
    }
    db->read_store = NULL;
}

static db_status_t save_snapshot(db_t *db, const char *path, int indexed)
{
    const char *slash;
    const char *suffix;
    size_t dir_bytes;
    char *temp;
    int dir, fd, rc;
    db_status_t status;
    ds_page_store_t store;
    if (db == NULL) return DB_ERROR;
    db_clear_error(db);
    if (db_check_usable(db) != DB_OK) return db->error.code;
    if (db->read_store) return db_fail(db, DB_STATE, 0, "export requires a resident database");
    if (db->transaction) return db_fail(db, DB_STATE, 0, "end transaction before exporting");
    if (path == NULL || *path == '\0') return db_fail(db, DB_ERROR, 0, "missing snapshot path");
    slash = strrchr(path, '/');
    if (slash != NULL && !slash[1]) return db_fail(db, DB_IO, 0, "expected a snapshot file path");
    dir_bytes = slash == NULL ? 0 : (size_t)(slash - path) + 1;
    /* Keep the unpublished name distinct even for a .dsadb-* destination. */
    suffix = strncmp(slash ? slash + 1 : path, ".dsadb-x", 8) == 0
        ? ".dsadb-yXXXXXX" : ".dsadb-xXXXXXX";
    if (dir_bytes > DB_NONE - strlen(suffix) - 1)
        return db_fail(db, DB_LIMIT, 0, "snapshot path too long");
    temp = (char *)db_alloc(db, dir_bytes + strlen(suffix) + 1);
    if (temp == NULL) return db_alloc_error(db);
    memcpy(temp, path, dir_bytes); temp[dir_bytes] = '\0';
    do { dir = open(dir_bytes ? temp : ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC); }
    while (dir < 0 && errno == EINTR);
    if (dir < 0) {
        db_free(db, temp); return db_fail(db, DB_IO, 0, "cannot open snapshot directory");
    }
    if (db_live_member_name(slash ? slash + 1 : path) && db_directory_has_live_store(dir)) {
        (void)close(dir); db_free(db, temp);
        return db_fail(db, DB_STATE, 0, "snapshot destination is a live storage member");
    }
    strcpy(temp + dir_bytes, suffix);
    fd = mkstemp(temp);
    if (fd < 0) status = db_fail(db, DB_IO, 0, "cannot create snapshot temporary file");
    else {
        status = adopt(db, &store, fd);
        if (status == DB_OK) {
            status = indexed ? db_isnap_encode(db, &store) : db_snapshot_encode(db, &store);
            ds_page_store_close(&store);
        }
        if (status == DB_OK && rename(temp, path) != 0)
            status = db_fail(db, DB_IO, 0, "cannot publish snapshot");
        if (status != DB_OK) (void)unlink(temp);
        else {
            do { rc = fsync(dir); } while (rc != 0 && errno == EINTR);
            if (rc != 0)
                status = db_fail(db, DB_IO_UNCERTAIN, 0, "snapshot published; directory sync failed");
        }
    }
    (void)close(dir);
    db_free(db, temp);
    return status;
}

db_status_t db_save_snapshot(db_t *db, const char *path)
{
    return save_snapshot(db, path, 0);
}

db_status_t db_save_indexed_snapshot(db_t *db, const char *path)
{
    return save_snapshot(db, path, 1);
}
