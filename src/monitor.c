/* Counters for PostgreSQL's monitoring views (pg_stat_database,
 * pg_stat_wal, pg_stat_bgwriter, pg_stat_user_tables' later columns,
 * pg_stat_user_indexes), read by pg_catalog.c: what the engine counts as
 * it works (transactions ended, the log's segments and syncs,
 * checkpoints, temporary files, ANALYZE and VACUUM), what a server
 * reports (db_note_event), the database's size on disk, and the numbers
 * txid_current hands out. */
#define _POSIX_C_SOURCE 200809L
#include "internal.h"

#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

double db_wall_seconds(void)
{
    struct timeval t;
    if (gettimeofday(&t, NULL) != 0) return (double)time(NULL);
    return (double)t.tv_sec + (double)t.tv_usec / 1e6;
}

void db_note_event(db_t *db, int event)
{
    if (!db) return;
    switch (event) {
    case DB_EVENT_DEADLOCK: db->stat_deadlocks++; break;
    case DB_EVENT_CONFLICT: db->stat_conflicts++; break;
    case DB_EVENT_SESSION: db->stat_sessions++; break;
    case DB_EVENT_KILLED: db->stat_sessions_killed++; break;
    case DB_EVENT_FATAL: db->stat_sessions_fatal++; break;
    case DB_EVENT_ABANDONED: db->stat_sessions_abandoned++; break;
    default: break;
    }
}

/* Every transaction's end (settings.c): committed or rolled back. */
void db_stat_transaction_end(db_t *db, int committed)
{
    if (committed) db->stat_commits++;
    else db->stat_rollbacks++;
    db->xid_current = 0;
}

void db_stat_temp_file(db_t *db, double bytes)
{
    db->stat_temp_files++;
    db->stat_temp_bytes += bytes;
}

/* A segment of the log written (snapshot.c). */
void db_stat_wal_write(db_t *db, double bytes)
{
    db->stat_wal_records++;
    db->stat_wal_writes++;
    db->stat_wal_bytes += bytes;
}

void db_stat_wal_sync(db_t *db, double ms)
{
    db->stat_wal_syncs++;
    db->stat_wal_sync_ms += ms;
}

void db_stat_checkpoint(db_t *db, double ms, unsigned long pages)
{
    db->stat_checkpoints++;
    db->stat_checkpoint_ms += ms;
    db->stat_checkpoint_pages += pages;
}

/* VACUUM, or a compaction the database ran by itself: every table. */
void db_stat_vacuumed(db_t *db, int automatic)
{
    size_t cursor;
    const void *key;
    void *value;
    double now;
    now = db_wall_seconds();
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        db_table_t *t;
        t = *(db_table_t **)value;
        if (t->info || t->view_text) continue;
        if (automatic) {
            t->stat_autovacuums++;
            t->stat_last_autovacuum = now;
        } else {
            t->stat_vacuums++;
            t->stat_last_vacuum = now;
        }
        t->stat_ins_at_vacuum = t->stat_inserted;
    }
}

void db_stat_analyzed(db_t *db, struct db_table *t, int automatic)
{
    double now;
    (void)db;
    now = db_wall_seconds();
    if (automatic) {
        t->stat_autoanalyzes++;
        t->stat_last_autoanalyze = now;
    } else {
        t->stat_analyzes++;
        t->stat_last_analyze = now;
    }
    t->stat_mods_at_analyze = t->stat_inserted + t->stat_updated + t->stat_deleted;
}

/* txid_current and pg_current_xact_id: a number for the open transaction
 * (or the statement's own), given once and kept until it ends; numbers
 * only grow, from the clock's microseconds, so they keep growing across
 * restarts. With assign 0, the one given or 0. */
unsigned long db_stat_xid(db_t *db, int assign)
{
    unsigned long now;
    double t;
    if (db->xid_current || !assign) return db->xid_current;
    t = db_wall_seconds() * 1000000.0;
    now = t > 0 && t < 9.0e18 ? (unsigned long)t : 0;
    db->xid_last = now > db->xid_last ? now : db->xid_last + 1;
    db->xid_current = db->xid_last;
    /* Outside a transaction the statement is one of its own. */
    if (!db->transaction) {
        unsigned long given;
        given = db->xid_current;
        db->xid_current = 0;
        return given;
    }
    return db->xid_current;
}

/* pg_database_size: a live database's files (its directory's), else the
 * memory its rows and structures take. */
db_status_t db_database_size(db_t *db, double *bytes)
{
    int dir, copy;
    DIR *d;
    struct dirent *e;
    *bytes = 0;
    dir = db->live ? db_live_directory(db) : -1;
    if (dir < 0) {
        *bytes = (double)db->used;
        return DB_OK;
    }
    copy = dup(dir);
    if (copy < 0) return db_fail(db, DB_IO, 0, "cannot read the database's directory");
    d = fdopendir(copy);
    if (!d) {
        (void)close(copy);
        return db_fail(db, DB_IO, 0, "cannot read the database's directory");
    }
    /* The descriptor shares its position with the store's own: from the start. */
    rewinddir(d);
    while ((e = readdir(d)) != NULL) {
        struct stat st;
        if (e->d_name[0] == '.' && (!e->d_name[1] || (e->d_name[1] == '.' && !e->d_name[2]))) continue;
        if (fstatat(dir, e->d_name, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(st.st_mode))
            *bytes += (double)st.st_size;
    }
    closedir(d);
    return DB_OK;
}

static void reset_table(db_table_t *t)
{
    t->stat_scans = t->stat_index_scans = t->stat_scanned = 0;
    t->stat_inserted = t->stat_updated = t->stat_deleted = 0;
    t->stat_index_fetched = t->stat_pk_scans = t->stat_mods_at_analyze = t->stat_ins_at_vacuum = 0;
    t->stat_vacuums = t->stat_autovacuums = t->stat_analyzes = t->stat_autoanalyzes = 0;
    t->stat_last_scan = t->stat_last_index_scan = t->stat_last_pk_scan = 0;
    t->stat_last_vacuum = t->stat_last_autovacuum = t->stat_last_analyze = t->stat_last_autoanalyze = 0;
}

double db_stats_reset_time(const db_t *db)
{
    return db ? db->stat_reset_time : 0;
}

void db_stat_reset(db_t *db, int shared, struct db_table *table)
{
    size_t cursor;
    const void *key;
    void *value;
    if (table) {
        reset_table(table);
        return;
    }
    if (shared == 1) {
        db->stat_checkpoints = db->stat_checkpoint_pages = 0;
        db->stat_checkpoint_ms = 0;
        db->stat_shared_reset_time = db_wall_seconds();
        return;
    }
    if (shared == 2) {
        db->stat_wal_records = db->stat_wal_writes = db->stat_wal_syncs = 0;
        db->stat_wal_bytes = db->stat_wal_sync_ms = 0;
        db->stat_shared_reset_time = db_wall_seconds();
        return;
    }
    if (shared == 3) {
        db_archive_reset_stats(db);
        return;
    }
    /* pg_stat_reset: the database's counters and its tables', and the
     * index advice they gave. */
    db_advice_free(db);
    db->stat_commits = db->stat_rollbacks = db->stat_deadlocks = db->stat_conflicts = 0;
    db->stat_temp_files = db->stat_sessions = db->stat_sessions_killed = 0;
    db->stat_sessions_fatal = db->stat_sessions_abandoned = 0;
    db->stat_temp_bytes = 0;
    db->stat_reset_time = db_wall_seconds();
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        db_table_t *t;
        t = *(db_table_t **)value;
        reset_table(t);
    }
}

db_status_t db_wal_files(db_t *db, db_status_t (*row)(void *user, const char *name, double size, double time),
                         void *user)
{
    static const char *const names[] = { "dsadb.wal", "dsadb.log" };
    char name[DB_LIVE_NAME_BYTES];
    struct stat st;
    size_t i;
    int dir;
    db_status_t status;
    dir = db->live ? db_live_directory(db) : -1;
    status = DB_OK;
    for (i = 0; dir >= 0 && status == DB_OK && i < sizeof(names) / sizeof(names[0]); i++) {
        /* The log of the generation the files are in (live.c). */
        if (!i) db_live_name(db, names[i], name);
        else sprintf(name, "%s", names[i]);
        if (fstatat(dir, name, &st, 0) == 0 && S_ISREG(st.st_mode))
            status = row(user, name, (double)st.st_size, (double)st.st_mtime);
    }
    return status;
}
