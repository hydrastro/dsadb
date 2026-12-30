#include "internal.h"
#include <stdio.h>

int db_in_transaction(const db_t *db)
{
    return db != NULL && db->transaction;
}

int db_string_escapes(const db_t *db)
{
    return db == NULL ? 0 : db->text_mode & (DB_TEXT_BACKSLASH | DB_TEXT_DQUOTE);
}

void db_session_set_like_backslash(db_session_t *session, int on)
{
    db_session_text_mode(session, DB_TEXT_LIKE_BACKSLASH, on);
}

db_status_t db_check_usable(db_t *db)
{
    if (db->uncertain)
        return db_fail(db, DB_IO_UNCERTAIN, 0, "commit outcome uncertain; close and reopen");
    return DB_OK;
}

/* db_set_commit_watch's hosts: the few handles a server serves, kept
 * here rather than in every handle; changed while one thread uses them. */
#define COMMIT_WATCHES 4
static struct {
    const db_t *db;
    db_commit_fn fn;
    void *user;
    char schema[64];
    int on;
} commit_watches[COMMIT_WATCHES];
static int commit_watch_count;

static int commit_watch_slot(const db_t *db)
{
    int i;
    if (!commit_watch_count) return -1;
    for (i = 0; i < COMMIT_WATCHES; i++)
        if (commit_watches[i].db == db) return i;
    return -1;
}

db_status_t db_set_commit_watch(db_t *db, const char *schema, db_commit_fn fn, void *user)
{
    int i;
    i = commit_watch_slot(db);
    if (!fn) {
        if (i >= 0) {
            memset(&commit_watches[i], 0, sizeof(commit_watches[i]));
            commit_watch_count--;
        }
        return DB_OK;
    }
    if (!schema || strlen(schema) >= sizeof(commit_watches[0].schema))
        return db_fail(db, DB_LIMIT, 0, "commit watch schema name too long");
    if (i < 0) {
        for (i = 0; i < COMMIT_WATCHES && commit_watches[i].db; i++) ;
        if (i == COMMIT_WATCHES) return db_fail(db, DB_LIMIT, 0, "too many commit watches");
        commit_watch_count++;
    }
    commit_watches[i].db = db;
    commit_watches[i].fn = fn;
    commit_watches[i].user = user;
    strcpy(commit_watches[i].schema, schema);
    commit_watches[i].on = 0;
    return DB_OK;
}

void db_commit_watch_on(db_t *db, int on)
{
    int i;
    i = commit_watch_slot(db);
    if (i >= 0) commit_watches[i].on = on != 0;
}

int db_commit_watching(const db_t *db)
{
    int i;
    i = commit_watch_slot(db);
    return i >= 0 && commit_watches[i].on;
}

/* A row's first column as the bytes fn sees, or NULL. */
static const db_text_t *watched_key(const db_value_t *row, db_text_t *out)
{
    if (!row || (row[0].type != DB_TEXT && row[0].type != DB_BINARY)) return NULL;
    *out = row[0].u.basic.text;
    return out;
}

/* The name's part after the watch's schema, or NULL for another schema. */
static const char *watched_table(const char *name, const char *schema)
{
    size_t n;
    if (!name) return NULL;
    n = db_schema_length(name);
    return n && n == strlen(schema) && !memcmp(name, schema, n) ? name + n + 1 : NULL;
}

/* The commit's changes of the watched schema's rows to its host. */
static void show_commit(db_t *db, int i)
{
    db_commit_fn fn;
    void *user;
    const char *schema, *name;
    db_text_t before, after;
    size_t e, j;
    fn = commit_watches[i].fn;
    user = commit_watches[i].user;
    schema = commit_watches[i].schema;
    for (e = 0; e < ds_vec_size(&db->journal); e++) {
        const db_change_t *entry;
        entry = (const db_change_t *)ds_vec_at(&db->journal, e);
        if (!entry->table || entry->table->temporary) continue;
        name = watched_table(entry->table->name, schema);
        if (db_schema_edit(entry->kind)) {
            if (!name) name = watched_table(entry->old_name, schema);
            if (!name) name = watched_table(entry->new_name, schema);
        }
        if (!name) continue;
        if (entry->kind == ST_INSERT) {
            for (j = 0; j < ds_vec_size((ds_vec_t *)&entry->items); j++)
                fn(user, name, NULL, watched_key(*(db_value_t **)ds_vec_at((ds_vec_t *)&entry->items, j), &after));
        } else if (entry->kind == ST_UPDATE || entry->kind == ST_DELETE) {
            for (j = 0; j < ds_vec_size((ds_vec_t *)&entry->items); j++) {
                const db_edit_t *edit;
                edit = (const db_edit_t *)ds_vec_at((ds_vec_t *)&entry->items, j);
                fn(user, name, watched_key(edit->before, &before),
                   entry->kind == ST_UPDATE ? watched_key(edit->after, &after) : NULL);
            }
        } else if (entry->kind == ST_TRUNCATE || db_schema_edit(entry->kind) || db_column_edit(entry->kind))
            fn(user, name, NULL, NULL);
    }
}

/* An INSERT's rows out of their table: holes where rows of other
 * sessions' transactions follow them, else popped. */
static void undo_insert(db_t *db, const db_change_t *entry)
{
    db_table_t *t;
    db_row_slot_t slot, *held;
    db_key_t key;
    size_t end, p;
    t = entry->table;
    end = entry->first + (entry->count ? entry->count : ds_vec_size((ds_vec_t *)&entry->items));
    if (ds_vec_size(&t->rows) > end && end > entry->first) {
        /* Slots of other sessions' transactions follow (concurrency.c):
         * these become holes and keep their ids. The transaction's own
         * rows: never evicted (evict.c). */
        for (p = entry->first; p < end; p++) {
            held = db_slot(t, p);
            if (!held->stored) continue;
            if (t->primary != DB_NONE) {
                db_primary_key(&held->stored[t->primary], &key);
                db_keymap_remove(&t->index, &key, NULL);
            }
            db_unique_remove(t, held->stored, p);
            db_row_drop(db, t, held->stored);
            held->stored = NULL;
            t->holes++;
        }
        t->write_serial++;
        return;
    }
    while (ds_vec_size(&t->rows) > entry->first) {
        ds_vec_pop(&t->rows, &slot);
        t->last_id--;
        if (t->primary != DB_NONE && slot.stored) {
            db_primary_key(&slot.stored[t->primary], &key);
            db_keymap_remove(&t->index, &key, NULL);
        }
        if (slot.stored) db_unique_remove(t, slot.stored, ds_vec_size(&t->rows));
        else if (t->holes) t->holes--;
        db_row_drop(db, t, slot.stored);
    }
}

/* A change of rows kept out of the journal (an INSERT's, UPDATE's or
 * DELETE's whose entry could not be journaled): undone, then let go. */
void db_undo_rows(db_t *db, db_change_t *entry)
{
    if (entry->table) entry->table->write_serial++;
    if (entry->kind == ST_UPDATE || entry->kind == ST_DELETE) (void)db_apply_edits(db, entry, 1);
    else if (entry->kind == ST_INSERT) undo_insert(db, entry);
    db_release_change(db, entry, 0);
}

void db_undo_to(db_t *db, size_t count)
{
    db_change_t entry;
    db_table_t *t;
    size_t n;
    int domains, resolved;
    domains = resolved = 0;
    /* Undone grants and roles (rows of hidden tables) or schema changes:
     * what the caches hold may be gone. Rows of the user's tables alone
     * change neither. */
    for (n = count; n < ds_vec_size(&db->journal); n++) {
        const db_change_t *e;
        e = (const db_change_t *)ds_vec_at(&db->journal, n);
        if ((e->kind != ST_INSERT && e->kind != ST_UPDATE && e->kind != ST_DELETE) || !e->table ||
            e->table->name[0] == '.') {
            db_auth_changed(db);
            db->ddl_serial++;
            break;
        }
    }
    while (ds_vec_size(&db->journal) > count) {
        ds_vec_pop(&db->journal, &entry);
        t = entry.table;
        if (t) t->write_serial++;
        /* Undone policies, partitions, foreign tables or property graphs:
         * statements that resolve through them are prepared again. */
        if (t && t->name[0] == '.' && !resolved &&
            (!strcmp(t->name, ".policies") || !strcmp(t->name, ".row_security") ||
             !strcmp(t->name, ".partitions") || !strcmp(t->name, ".foreign") ||
             !strcmp(t->name, ".property_graphs") || !strcmp(t->name, ".property_graph_members") ||
             !strcmp(t->name, ".property_graph_fields")))
            resolved = 1;
        /* Columns borrow their domain's default from the domain's entry. */
        if (t && db_is_domain(t)) domains = 1;
        if (entry.kind == ST_CREATE) {
            ds_rh_map_remove(&db->catalog, &t->name, NULL);
            db_note_name(db, t->name);
            t->detached = 1;
            if (t->plan_refs == 0) db_table_destroy(db, t);
        } else if (db_schema_edit(entry.kind)) {
            db_undo_schema(db, &entry);
        } else if (db_column_edit(entry.kind)) {
            db_undo_columns(db, &entry);
        } else if (entry.kind == ST_ADD_CONSTRAINT || entry.kind == ST_DROP_CONSTRAINT) {
            db_undo_constraint(db, &entry);
        } else if (entry.kind == ST_ALTER_SEQUENCE) {
            /* Restore the definition; values handed out stay used. */
            db_sequence_t *target;
            target = t->sequence ? t->sequence : t->identity;
            if (target && entry.saved) {
                *target = *entry.saved;
                db_sequence_range_drop(db, t);
            }
            if (t->identity && t->identity_always != entry.restart_identity) {
                t->identity_always = entry.restart_identity;
                t->version = ++db->layout_epoch;
            }
        } else if (entry.kind == ST_UPDATE || entry.kind == ST_DELETE) {
            (void)db_apply_edits(db, &entry, 1);
        } else if (entry.kind == ST_INSERT) undo_insert(db, &entry);
        db_release_change(db, &entry, 0);
    }
    if (domains) (void)db_domain_refresh(db);
    if (resolved) db->resolution_serial++;
}

/* Empty the rows of a table outright: ON COMMIT DELETE ROWS, after the
 * transaction committed. No journal entry; nothing to allocate. */
void db_clear_table(db_t *db, db_table_t *t)
{
    db_unique_t *u;
    db_index_t *ix;
    size_t i;
    t->write_serial++;
    for (i = 0; i < ds_vec_size(&t->rows); i++) db_row_drop(db, t, db_slot(t, i)->stored);
    ds_vec_clear(&t->rows);
    db_cache_reset(db, t);
    t->holes = 0;
    db_keymap_clear(&t->index);
    for (i = 0; i < ds_vec_size(&t->uniques); i++) {
        u = *(db_unique_t **)ds_vec_at(&t->uniques, i);
        if (!u->overlaps) db_map_clear(&u->map);
    }
    for (i = 0; i < ds_vec_size(&t->indexes); i++) {
        ix = *(db_index_t **)ds_vec_at(&t->indexes, i);
        db_map_clear(&ix->chains.heads);
    }
    db_unique_drop_companions(db, t);
    db_index_drop_orders(t);
    db_key_order_drop(db, t);
}

/* A committed change in its table's counts (pg_stat_user_tables). */
void db_count_change(const db_change_t *entry)
{
    if (!entry->table || entry->table->detached) return;
    if (entry->kind == ST_INSERT)
        entry->table->stat_inserted += entry->count ? entry->count : ds_vec_size((ds_vec_t *)&entry->items);
    else if (entry->kind == ST_UPDATE) entry->table->stat_updated += ds_vec_size((ds_vec_t *)&entry->items);
    else if (entry->kind == ST_DELETE) entry->table->stat_deleted += ds_vec_size((ds_vec_t *)&entry->items);
}

db_status_t db_finish_transaction(db_t *db)
{
    db_status_t status;
    db_change_t *entry;
    db_table_t *empty[16];
    size_t i, j, n, persistent;
    int overflow;
    /* An evicted row that could not come back: what read it is unsound. */
    if (db->row_fault != DB_OK) return db_row_fault_check(db);
    if (db->writer) {
        status = db_paged_commit(db);
        if (status != DB_OK) return status;
        if (commit_watch_count) {
            int w;
            w = commit_watch_slot(db);
            if (w >= 0 && commit_watches[w].on) commit_watches[w].fn(commit_watches[w].user, NULL, NULL, NULL);
        }
        db->commit_serial++;
        ds_vec_clear(&db->savepoints);
        db->transaction = db->read_only = 0;
        db_settings_end(db, 1);
        return DB_OK;
    }
    /* SERIALIZABLE: a pivot between transactions fails (ssi.c). */
    if (db->ssi) {
        status = db_ssi_precommit(db);
        if (status != DB_OK) return status;
    }
    /* A snapshot's view: its changes onto the latest rows first. */
    if (db->hidden) {
        status = db_snapshot_rebase(db);
        if (status != DB_OK) return status;
    }
    for (i = persistent = 0; i < ds_vec_size(&db->journal); i++)
        persistent += db_persistent_change((db_change_t *)ds_vec_at(&db->journal, i));
    /* pg_stat_user_tables counts what commits. */
    for (i = 0; i < ds_vec_size(&db->journal); i++) db_count_change((db_change_t *)ds_vec_at(&db->journal, i));
    if (db->live != NULL && persistent != 0) {
        status = db_live_commit(db);
        if (status != DB_OK) return status;
    }
    /* Committed: parked transactions that wrote its rows unlocked lose. */
    db_txn_committed(db);
    /* A host watching rows sees what this commit changed. */
    if (commit_watch_count) {
        int w;
        w = commit_watch_slot(db);
        if (w >= 0 && commit_watches[w].on) show_commit(db, w);
    }
    /* Temporary tables that empty at COMMIT and still exist. Only rows
     * this transaction wrote can be in them. */
    n = 0;
    overflow = 0;
    for (i = 0; i < ds_vec_size(&db->journal); i++) {
        entry = (db_change_t *)ds_vec_at(&db->journal, i);
        if (!entry->table || !entry->table->on_commit_delete || entry->table->detached) continue;
        for (j = 0; j < n && empty[j] != entry->table; j++) ;
        if (j < n) continue;
        if (n == sizeof(empty) / sizeof(empty[0])) { overflow = 1; continue; }
        empty[n++] = entry->table;
    }
    /* The journal goes to history while other sessions' snapshots may
     * need its undo; else its undo is released. */
    db->commit_serial++;
    if (!db_snapshot_keep(db, db->commit_serial)) {
        for (i = 0; i < ds_vec_size(&db->journal); i++)
            db_release_change(db, (db_change_t *)ds_vec_at(&db->journal, i), 1);
        ds_vec_clear(&db->journal);
    }
    for (i = 0; i < n; i++) db_clear_table(db, empty[i]);
    if (overflow) {
        size_t cursor;
        const void *key;
        void *value;
        cursor = 0;
        while (ds_rh_map_next(&db->catalog, &cursor, &key, &value))
            if ((*(db_table_t **)value)->on_commit_delete) db_clear_table(db, *(db_table_t **)value);
    }
    ds_vec_clear(&db->savepoints);
    db->transaction = 0;
    db->read_only = 0;
    db_settings_end(db, 1);
    return DB_OK;
}

/* The open transaction's isolation level: SERIALIZABLE beside the
 * others, a watched snapshot (ssi.c), or keeping the database
 * (serializable_isolation = exclusive); REPEATABLE READ a snapshot
 * (concurrency.c); READ COMMITTED parks while others run. */
static db_status_t begin_isolation(db_t *db, int level)
{
    db->isolation = level;
    db->snapshot_pending = 0;
    if (db->writer) return DB_OK; /* One paged writer. Readers pin their own generations. */
    db->pinned = level >= 3 && !db_ssi_wanted(db);
    /* Its first query takes the snapshot (db_transaction_snapshot). */
    db->snapshot_pending = level == 2 || (level >= 3 && !db->pinned);
    return DB_OK;
}

/* SET TRANSACTION SNAPSHOT 'id': the transaction's first query takes
 * the exported snapshot's serial (concurrency.c), as PostgreSQL's rules
 * say: before any query, at REPEATABLE READ or SERIALIZABLE. */
static db_status_t import_snapshot(db_t *db, const char *name)
{
    unsigned long serial;
    char message[120];
    int found;
    if (db->isolation < 2)
        return db_fail_state(db, "0A000", DB_UNSUPPORTED, 0, "a snapshot-importing transaction must have isolation "
                             "level SERIALIZABLE or REPEATABLE READ");
    /* Its snapshot taken (pending no more): a query came first. */
    if (db->txn_queried || !db->snapshot_pending)
        return db_fail_state(db, "25001", DB_STATE, 0, "SET TRANSACTION SNAPSHOT must be called before any query");
    found = db_snapshot_exported(db, name, &serial);
    if (found <= 0) {
        sprintf(message, found < 0 ? "invalid snapshot identifier: \"%.60s\"" : "snapshot \"%.60s\" does not exist",
                name);
        return db_fail_state(db, "22023", DB_NOT_FOUND, 0, message);
    }
    if (!db_paged_state_of(db)) return db_alloc_error(db);
    db->paged->snapshot_import = serial + 1;
    return DB_OK;
}

/* A REPEATABLE READ or SERIALIZABLE transaction's first query: its
 * snapshot, as of now, and under SERIALIZABLE its watch (ssi.c). */
db_status_t db_transaction_snapshot(db_t *db)
{
    db_status_t status;
    if (!db->snapshot_pending) return DB_OK;
    db->snapshot_pending = 0;
    status = db_snapshot_take(db);
    if (status == DB_OK && db->isolation >= 3) status = db_ssi_begin(db, 0);
    if (status != DB_OK) {
        db_snapshot_end(db);
        db->snapshot_pending = 1;
    }
    return status;
}

/* A transaction that names no level: the next one's (SET TRANSACTION
 * outside one), else default_transaction_isolation's. */
static int default_level(const db_t *db)
{
    long level;
    if (db->next_isolation) return db->next_isolation;
    level = db->settings[DB_SETTING_DEFAULT_ISOLATION];
    return level <= 1 ? 1 : (int)level;
}

/* COMMIT or ROLLBACK AND CHAIN: the next transaction starts at once,
 * with the access mode and isolation level of the one that ended. */
static db_status_t chain(db_t *db, int read_only, int level)
{
    db_status_t status;
    db->transaction = 1;
    db->txn_stamp = ++db->transaction_serial;
    db_constraint_modes_end(db);
    db->read_only = read_only;
    db->pinned = db->doomed = 0;
    db->txn_queried = 0;
    status = begin_isolation(db, level ? level : 1);
    if (status != DB_OK) db->transaction = db->read_only = 0;
    return status;
}

db_status_t db_control(db_stmt_t *stmt)
{
    db_t *db;
    db_savepoint_t mark;
    db_savepoint_t *found;
    size_t n;
    db = stmt->db;
    if ((stmt->kind == ST_VACUUM || stmt->kind == ST_CHECKPOINT) && db->hidden)
        return db_fail_state(db, "25001", DB_STATE, 0,
                             "VACUUM and CHECKPOINT cannot run in a REPEATABLE READ transaction that hides later commits");
    if (stmt->kind == ST_VACUUM) {
        int how, flags;
        flags = stmt->vacuum_indexed;
        how = flags & 3;
        stmt->vacuum_indexed = how | (flags & DB_VACUUM_FULL);
        /* Run again after the compaction it waited for (db_vacuum_waits). */
        if (flags & DB_VACUUM_FINISHED) return DB_OK;
        if (flags & DB_VACUUM_CANCELLED)
            return db_fail_state(db, "57014", DB_STATE, 0, "canceling statement due to user request");
        /* The server (whose statements run again): a plain VACUUM compacts
         * in the background, the other connections going on, and waits. */
        if (!(flags & (DB_VACUUM_GIVEN_UP | DB_VACUUM_FULL)) && !how && db->concurrent_builds && !db->hidden &&
            db_vacuum_concurrently(db)) {
            stmt->vacuum_indexed |= DB_VACUUM_WAITING;
            return db_fail(db, DB_BUSY, 0, "VACUUM waits for its compaction in the background");
        }
        return how == 2 ? db_vacuum_background(db) : how ? db_vacuum_indexed(db) : db_vacuum(db);
    }
    if (stmt->kind == ST_CHECKPOINT) return db_checkpoint(db);
    if (stmt->kind == ST_PREPARE || stmt->kind == ST_DEALLOCATE) return db_prepared_statement(stmt);
    if (stmt->kind == ST_DISCARD) return db_discard_statement(stmt);
    if (stmt->kind == ST_PREPARE_TRANSACTION) return db_prepare_transaction(stmt);
    if (stmt->kind == ST_LOGICAL) return db_logical_command(stmt);
    if (stmt->kind == ST_COMMIT_PREPARED || stmt->kind == ST_ROLLBACK_PREPARED)
        return db_finish_prepared(stmt, stmt->kind == ST_COMMIT_PREPARED);
    if (stmt->kind >= ST_DECLARE_CURSOR && stmt->kind <= ST_MOVE_CURSOR) return db_cursor_statement(stmt);
    if (stmt->kind == ST_SET_ZONE) return db_set_time_zone(db, stmt->zone_name, stmt->zone_minutes);
    if (stmt->kind == ST_BEGIN) {
        db_status_t status;
        if (db->transaction) return db_fail(db, DB_STATE, 0, "transaction already active");
        db->transaction = 1;
        db->txn_stamp = ++db->transaction_serial;
        db_constraint_modes_end(db);
        db->doomed = 0;
        db->txn_queried = 0;
        status = begin_isolation(db, stmt->isolation ? stmt->isolation : default_level(db));
        if (status != DB_OK) {
            db->transaction = 0;
            return status;
        }
        db->read_only = stmt->access_mode ? stmt->access_mode == 1 :
                        db->next_access_mode ? db->next_access_mode == 1 : db->session_read_only;
        db->next_access_mode = 0;
        db->next_isolation = 0;
        return DB_OK;
    }
    if (stmt->kind == ST_SET_CONSTRAINTS) return db_set_constraints(stmt);
    if (stmt->kind == ST_SET_TRANSACTION && stmt->session_modes) {
        /* The default for later transactions, implicit ones included:
         * SET SESSION CHARACTERISTICS sets default_transaction_isolation. */
        if (stmt->access_mode) db->session_read_only = stmt->access_mode == 1;
        return stmt->isolation ? db_setting_assign(db, DB_SETTING_DEFAULT_ISOLATION, stmt->isolation, 0) : DB_OK;
    }
    if (stmt->kind == ST_SET_TRANSACTION && stmt->cursor_name && !db->transaction)
        return db_fail_state(db, "25P01", DB_STATE, 0,
                             "SET TRANSACTION SNAPSHOT can only be used in transaction blocks");
    if (stmt->kind == ST_SET_TRANSACTION && !db->transaction) {
        /* Outside a transaction: the next transaction's modes (17.2). */
        db->next_access_mode = stmt->access_mode;
        db->next_isolation = stmt->isolation;
        return DB_OK;
    }
    if (stmt->kind == ST_SET_SCHEMA) return db_set_schema(db, stmt->cursor_name);
    if (stmt->kind == ST_MAINTENANCE && stmt->analyze) return db_analyze(db, stmt->analyze_names, stmt->analyze_count);
    if (stmt->kind == ST_MAINTENANCE && stmt->rare && stmt->rare->notify_channel) {
        const char *payload;
        payload = stmt->rare->notify_payload ? stmt->rare->notify_payload : "";
        return db_notify(db, stmt->rare->notify_channel, strlen(stmt->rare->notify_channel), payload,
                         strlen(payload));
    }
    if (stmt->kind == ST_MAINTENANCE && stmt->cursor_flags == 4) {
        /* ... OWNER TO: the object stays its schema owner's; the session
         * must be one that could change it. */
        return db_check_owner(db, stmt->table_name);
    }
    if (stmt->kind == ST_MAINTENANCE) {
        /* SET sql_mode, standard_conforming_strings, FOREIGN_KEY_CHECKS,
         * and engine settings (SET, RESET). */
        int i;
        if (stmt->reset_settings) {
            db_status_t status;
            for (i = 0; i < DB_SETTING_COUNT; i++) {
                status = db_setting_assign(db, i, db_setting_default(i), 0);
                if (status != DB_OK) return status;
            }
            (void)db_set_time_zone(db, NULL, 0);
            status = db_custom_reset_all(db);
            if (status != DB_OK) return status;
        }
        if (stmt->rare && stmt->rare->custom_kind) {
            /* A custom setting (session.c). */
            const char *value;
            value = stmt->rare->custom_kind == 3 ? NULL : stmt->rare->custom_value;
            return db_custom_set(db, stmt->rare->custom_name, strlen(stmt->rare->custom_name), value,
                                 value ? strlen(value) : 0, stmt->rare->custom_kind == 2);
        }
        for (i = 0; i < stmt->set_count; i++) {
            db_status_t status;
            status = db_setting_assign(db, stmt->set_which[i], stmt->set_value[i], stmt->set_local);
            if (status != DB_OK) return status;
        }
        if (stmt->set_text_mode)
            db->text_mode = (db->text_mode & DB_TEXT_LIKE_BACKSLASH) | (stmt->set_text_mode - 1);
        if (stmt->set_foreign_checks == 2) db->foreign_checks_off = 1;
        else if (stmt->set_foreign_checks == 1 && db->foreign_checks_off) {
            db_status_t status;
            db->foreign_checks_off = 0;
            status = db_pending_keys(db);
            if (status != DB_OK) db->foreign_checks_off = 1;
            return status;
        }
        return DB_OK;
    }
    if (stmt->kind == ST_LOCK) {
        /* PostgreSQL's LOCK holds until the transaction ends: it needs one,
         * and keeps the database (concurrency.c). */
        if (!db->transaction && !stmt->lock_any)
            return db_fail_state(db, "25P01", DB_STATE, 0, "LOCK TABLE can only be used in transaction blocks");
        if (db->transaction) db->pinned = 1;
        return DB_OK;
    }
    if (stmt->kind == ST_AUTHORIZATION) return db_authorization(stmt);
    if (stmt->kind == ST_SET_AUTHORIZATION) {
        /* SET SESSION AUTHORIZATION and SET ROLE (19.2, 19.3) change whose
         * privileges apply: a role must be applicable to the user, and a
         * new user starts with no role. */
        char **target;
        char *copy;
        const char *name;
        if (stmt->cursor_flags && stmt->cursor_name) {
            db_status_t status;
            status = db_check_role(db, stmt->cursor_name);
            if (status != DB_OK) return status;
        }
        name = stmt->cursor_name;
        if (!stmt->cursor_flags && db->login_user) {
            /* A server's login: another user needs the owner's login, as
             * PostgreSQL's needs a superuser's; RESET comes back to it. */
            if (!name) name = db_is_owner_user(db->login_user) ? NULL : db->login_user;
            else if (!db_is_owner_user(db->login_user) && strcmp(name, db->login_user))
                return db_fail_state(db, "42501", DB_DENIED, 0, "permission denied to set session authorization");
            if (name && db_is_owner_user(name)) name = NULL;
        }
        copy = NULL;
        if (name) {
            copy = db_copy(db, name, strlen(name));
            if (!copy) return db_alloc_error(db);
        }
        target = stmt->cursor_flags ? &db->session_role : &db->session_user;
        db_free(db, *target);
        *target = copy;
        if (!stmt->cursor_flags) {
            db_free(db, db->session_role);
            db->session_role = NULL;
        }
        db->resolution_serial++;
        db_auth_changed(db);
        return DB_OK;
    }
    if (stmt->kind == ST_SET_TRANSACTION) {
        if (ds_vec_size(&db->journal) || (db->writer && db_paged_pending(db)))
            return db_fail(db, DB_STATE, 0, "SET TRANSACTION must come before the transaction's first change");
        /* PostgreSQL's rule: the level is fixed by the first query. */
        if (stmt->isolation && db->txn_queried && stmt->isolation != db->isolation)
            return db_fail_state(db, "25001", DB_STATE, 0, "SET TRANSACTION ISOLATION LEVEL must be called before any query");
        if (stmt->access_mode) db->read_only = stmt->access_mode == 1;
        if (stmt->isolation && stmt->isolation != db->isolation) {
            db_status_t status;
            db_ssi_end(db, 0);
            db_snapshot_end(db);
            status = begin_isolation(db, stmt->isolation);
            if (status != DB_OK || !stmt->cursor_name) return status;
        }
        if (stmt->cursor_name) return import_snapshot(db, stmt->cursor_name);
        return DB_OK;
    }
    if (!db->transaction && stmt->chain && (stmt->kind == ST_COMMIT || stmt->kind == ST_ROLLBACK))
        return db_fail_state(db, "25P01", DB_STATE, 0, stmt->kind == ST_COMMIT ?
                             "COMMIT AND CHAIN can only be used in transaction blocks" :
                             "ROLLBACK AND CHAIN can only be used in transaction blocks");
    if (!db->transaction) return db_fail(db, DB_STATE, 0, "no active transaction");
    if (stmt->kind == ST_COMMIT) {
        /* Deferred constraints decide the commit; a violation rolls back. */
        db_status_t status;
        int read_only, level;
        read_only = db->read_only;
        status = db->settings[DB_SETTING_INCREMENTAL_MAINTENANCE] ? db_ivm_flush(db) : DB_OK;
        if (status == DB_OK) status = db_check_deferred(db, NULL);
        if (status == DB_OK) status = db_check_assertions(db, 0, 1, NULL);
        /* A check that waits for another transaction: COMMIT runs again. */
        if (status == DB_BUSY) return status;
        if (status != DB_OK) {
            if (db->writer) db_paged_undo(db, 0);
            else db_undo_to(db, 0);
            ds_vec_clear(&db->savepoints);
            db->transaction = 0;
            db->read_only = 0;
            db_settings_end(db, 0);
            return status;
        }
        level = db->isolation;
        status = db_finish_transaction(db);
        if (status == DB_OK) db_close_cursors(db, 1);
        if (status == DB_OK && stmt->chain) status = chain(db, read_only, level);
        return status;
    }
    if (stmt->kind == ST_ROLLBACK) {
        int read_only, level;
        read_only = db->read_only;
        level = db->isolation;
        db_close_cursors(db, 0);
        if (db->writer) {
            if (db_paged_undo(db, 0) != DB_OK) return db->error.code;
        }
        else db_undo_to(db, 0);
        ds_vec_clear(&db->savepoints);
        db->transaction = 0;
        db->read_only = 0;
        db_settings_end(db, 0);
        if (stmt->chain) return chain(db, read_only, level);
        return DB_OK;
    }
    if (stmt->kind == ST_SAVEPOINT) {
        strcpy(mark.name, stmt->savepoint_name);
        mark.change_count = db->writer ? db_paged_pending(db) : ds_vec_size(&db->journal);
        mark.mark_count = ds_vec_size(&db->marks);
        mark.advisory_serial = db_advisory_serial(db);
        mark.notify_serial = db_notify_serial(db);
        mark.mode_count = ds_vec_size(&db->constraint_modes);
        if (ds_vec_push(&db->savepoints, &mark) != DS_OK) return db_alloc_error(db);
        return DB_OK;
    }
    n = ds_vec_size(&db->savepoints);
    while (n > 0) {
        n--;
        found = (db_savepoint_t *)ds_vec_at(&db->savepoints, n);
        if (strcmp(found->name, stmt->savepoint_name) == 0) {
            if (stmt->kind == ST_ROLLBACK_TO) {
                if (db->writer) {
                    if (db_paged_undo(db, found->change_count) != DB_OK) return db->error.code;
                }
                else db_undo_to(db, found->change_count);
                db_marks_truncate(db, found->mark_count);
                if (ds_vec_size(&db->constraint_modes) > found->mode_count)
                    ds_vec_resize(&db->constraint_modes, found->mode_count, NULL);
                /* Transaction-level advisory locks taken since go too. */
                db_advisory_undo(db, found->advisory_serial, 1);
                db_notify_undo(db, found->notify_serial);
                n++; /* Retain the named savepoint for further rollbacks. */
            }
            ds_vec_resize(&db->savepoints, n, NULL);
            return DB_OK;
        }
    }
    return db_fail(db, DB_NOT_FOUND, 0, "unknown savepoint");
}
