/* Logical replication: PostgreSQL's publications and subscriptions,
 * between DSA DB servers.
 *
 * A publication names tables (FOR TABLE a, b) or all of them (FOR ALL
 * TABLES); it lives in the hidden table ".publications", so it is kept,
 * logged and replicated like any row. While one exists, every commit's
 * segment opens with a record of its row changes in logical form (tag
 * 18, written by db_logical_encode): per change the table's name, its
 * columns' names, and each row's values as CAST (x AS TEXT) writes them,
 * an UPDATE's and a DELETE's rows before the change too. Opening a store
 * passes over it; a walsender in logical mode reads it from the segments
 * it streams or archived, keeps the changes of its publication's tables
 * (db_logical_filter), and sends them; a subscription's first stream is a
 * copy of those tables' rows as they stand (db_logical_snapshot).
 *
 * A subscription (".subscriptions": its connection, publication, whether
 * it is enabled, whether the first copy is still to come, and the last
 * serial applied) is followed by the server: each record goes through
 * db_logical_apply in one transaction with the serial it reached, so a
 * restart resumes where it stopped and applies nothing twice. Rows are
 * matched by the subscriber's primary key when it has one, else by all
 * their columns; columns are matched by name, values read as the
 * subscriber's columns' types. As in PostgreSQL, DDL is not replicated
 * and the subscriber's tables must exist; an error stops the stream (the
 * server tries again), and the subscriber stays writable. */
#include "internal.h"
#include "jsonb.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PUBLICATIONS "\".publications\""
#define SUBSCRIPTIONS "\".subscriptions\""

/* ---- byte buffers ---------------------------------------------------- */

typedef struct buf {
    db_t *db;
    unsigned char *data;
    size_t used, room;
    int failed;
} buf_t;

static void put(buf_t *b, const void *bytes, size_t n)
{
    if (b->failed) return;
    if (b->used + n > b->room) {
        unsigned char *bigger;
        size_t room;
        room = b->room ? b->room : 512;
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

static void put8(buf_t *b, int n)
{
    unsigned char c;
    c = (unsigned char)n;
    put(b, &c, 1);
}

static void put16(buf_t *b, size_t n)
{
    unsigned char p[2];
    p[0] = (unsigned char)(n & 255);
    p[1] = (unsigned char)((n >> 8) & 255);
    put(b, p, 2);
}

static void put32(buf_t *b, unsigned long n)
{
    unsigned char p[4];
    p[0] = (unsigned char)(n & 255);
    p[1] = (unsigned char)((n >> 8) & 255);
    p[2] = (unsigned char)((n >> 16) & 255);
    p[3] = (unsigned char)((n >> 24) & 255);
    put(b, p, 4);
}

static void put_text(buf_t *b, const char *text, size_t n)
{
    put16(b, n);
    put(b, text, n);
}

static unsigned long get32(const unsigned char *p)
{
    return (unsigned long)p[0] | (unsigned long)p[1] << 8 | (unsigned long)p[2] << 16 | (unsigned long)p[3] << 24;
}

/* A reader over a change record. */
typedef struct reader {
    const unsigned char *at, *end;
    int bad;
} reader_t;

static unsigned long take(reader_t *r, size_t n)
{
    unsigned long v;
    size_t i;
    if (r->bad || (size_t)(r->end - r->at) < n) { r->bad = 1; return 0; }
    for (v = 0, i = n; i > 0; i--) v = v << 8 | r->at[i - 1];
    r->at += n;
    return v;
}

static const char *take_bytes(reader_t *r, size_t n)
{
    const char *p;
    if (r->bad || (size_t)(r->end - r->at) < n) { r->bad = 1; return NULL; }
    p = (const char *)r->at;
    r->at += n;
    return p;
}

/* ---- encoding a commit's changes ---------------------------------------- */

static int published_kind(const db_table_t *t)
{
    return t && !t->temporary && t->name && t->name[0] != '.' && !t->info;
}

static void put_columns(buf_t *b, const db_table_t *t)
{
    size_t i, n;
    const db_column_t *col;
    n = ds_vec_size((ds_vec_t *)&t->columns);
    put16(b, n);
    for (i = 0; i < n; i++) {
        col = (const db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, i);
        put_text(b, col->name, strlen(col->name));
    }
}

static void put_row(buf_t *b, const db_table_t *t, const db_value_t *row)
{
    size_t i, n;
    char number[DB_NUMBER_BUFFER];
    db_text_t text;
    n = ds_vec_size((ds_vec_t *)&t->columns);
    for (i = 0; i < n; i++) {
        if (!row || row[i].type == DB_NULL) {
            put8(b, 0);
            continue;
        }
        if (row[i].type == DB_JSONB) {
            /* A document as its JSON text, which a subscriber reads back. */
            char *json;
            size_t n;
            n = db_jsonb_value_text(&row[i], DB_JSONB_TEXT_DOCUMENT, NULL, 0);
            json = (char *)malloc(n + 1);
            if (!json) {
                b->failed = 1;
                continue;
            }
            (void)db_jsonb_value_text(&row[i], DB_JSONB_TEXT_DOCUMENT, json, n);
            put8(b, 1);
            put32(b, (unsigned long)n);
            put(b, json, n);
            free(json);
            continue;
        }
        if (db_is_collection(row[i].type)) {
            /* An array as PostgreSQL's array text, {...}. */
            char *array;
            size_t n;
            if (db_collection_text(b->db, row[i].type, &row[i].u.basic.text, &array, &n) != DB_OK) {
                db_clear_error(b->db);
                b->failed = 1;
                continue;
            }
            put8(b, 1);
            put32(b, (unsigned long)n);
            put(b, array, n);
            db_free(b->db, array);
            continue;
        }
        text = db_text_form(&row[i], number);
        put8(b, 1);
        put32(b, (unsigned long)text.size);
        put(b, text.data, text.size);
    }
}

static void put_change(buf_t *b, int kind, const db_table_t *t, size_t rows)
{
    put8(b, kind);
    put_text(b, t->name, strlen(t->name));
    put_columns(b, t);
    put32(b, (unsigned long)rows);
}

int db_logical_wanted(const db_t *db)
{
    return db && db->logical_publications;
}

db_status_t db_logical_encode(db_t *db, unsigned char **out, size_t *size)
{
    buf_t b;
    size_t i, j, changes, count_at;
    const db_change_t *entry;
    const db_edit_t *edit;
    *out = NULL;
    *size = 0;
    memset(&b, 0, sizeof(b));
    b.db = db;
    put32(&b, 0);
    changes = 0;
    count_at = 0;
    for (i = 0; i < ds_vec_size(&db->journal); i++) {
        entry = (const db_change_t *)ds_vec_at(&db->journal, i);
        if (!published_kind(entry->table) || !db_persistent_change(entry)) continue;
        if (entry->kind == ST_INSERT && entry->count) {
            put_change(&b, 'I', entry->table, entry->count);
            for (j = 0; j < entry->count; j++)
                put_row(&b, entry->table, *(db_value_t **)ds_vec_at((ds_vec_t *)&entry->items, j));
        } else if ((entry->kind == ST_UPDATE || entry->kind == ST_DELETE) && entry->count) {
            put_change(&b, entry->kind == ST_UPDATE ? 'U' : 'D', entry->table, entry->count);
            for (j = 0; j < entry->count; j++) {
                edit = (const db_edit_t *)ds_vec_at((ds_vec_t *)&entry->items, j);
                put_row(&b, entry->table, edit->before);
                if (entry->kind == ST_UPDATE) put_row(&b, entry->table, edit->after);
            }
        } else if (entry->kind == ST_TRUNCATE) put_change(&b, 'T', entry->table, 0);
        else continue;
        changes++;
    }
    if (b.failed) {
        db_free(db, b.data);
        return db_alloc_error(db);
    }
    if (!changes) {
        db_free(db, b.data);
        return DB_OK;
    }
    b.data[count_at] = (unsigned char)(changes & 255);
    b.data[count_at + 1] = (unsigned char)((changes >> 8) & 255);
    b.data[count_at + 2] = (unsigned char)((changes >> 16) & 255);
    b.data[count_at + 3] = (unsigned char)((changes >> 24) & 255);
    *out = b.data;
    *size = b.used;
    return DB_OK;
}

/* ---- running SQL of this file's own -------------------------------------- */

typedef db_status_t (*row_fn)(db_t *db, const db_batch_t *batch, size_t r, void *user);

static db_status_t run(db_t *db, const char *sql, const char *const *args, size_t count, row_fn fn, void *user)
{
    db_stmt_t *s;
    const db_batch_t *batch;
    db_status_t status;
    size_t i, r;
    int saved;
    saved = db->internal_auth;
    db->internal_auth = 1;
    s = NULL;
    status = db_prepare(db, sql, &s);
    for (i = 0; status == DB_OK && i < count; i++)
        status = args[i] ? db_bind_text(s, i + 1, args[i], strlen(args[i])) : db_bind_null(s, i + 1);
    if (status == DB_OK) {
        status = db_execute(s);
        while (status == DB_OK && fn && (status = db_next(s, &batch)) == DB_ROW)
            for (r = 0; r < batch->row_count && status == DB_ROW; r++) {
                status = fn(db, batch, r, user);
                if (status == DB_OK) status = DB_ROW;
            }
        if (status == DB_DONE || status == DB_ROW) status = DB_OK;
    }
    if (s) {
        db_error_t error;
        error = db->error;
        db_finalize(s);
        if (status != DB_OK) db->error = error;
    }
    db->internal_auth = saved;
    return status;
}

static int hidden(db_t *db, const char *key)
{
    return ds_rh_map_contains(&db->catalog, &key);
}

static db_status_t ensure_tables(db_t *db)
{
    db_status_t status;
    status = DB_OK;
    if (!hidden(db, ".publications"))
        status = run(db, "CREATE TABLE " PUBLICATIONS " (name TEXT PRIMARY KEY, all_tables BOOLEAN, tables TEXT)",
                     NULL, 0, NULL, NULL);
    if (status == DB_OK && !hidden(db, ".subscriptions"))
        status = run(db, "CREATE TABLE " SUBSCRIPTIONS " (name TEXT PRIMARY KEY, conninfo TEXT, publication TEXT, "
                     "enabled BOOLEAN, copy BOOLEAN, serial BIGINT)", NULL, 0, NULL, NULL);
    return status;
}

static db_status_t count_row(db_t *db, const db_batch_t *batch, size_t r, void *user)
{
    (void)db;
    *(long *)user = batch->columns[0].valid[r] ? batch->columns[0].integers[r] : 0;
    return DB_OK;
}

/* Whether commits write their changes in logical form: a publication. */
db_status_t db_logical_refresh(db_t *db)
{
    long n;
    db_status_t status;
    n = 0;
    status = DB_OK;
    if (hidden(db, ".publications")) status = run(db, "SELECT count(*) FROM " PUBLICATIONS, NULL, 0, count_row, &n);
    db->logical_publications = n > 0;
    return status;
}

/* ---- the statements ------------------------------------------------------ */

typedef struct lexer {
    const char *at;
    char word[256];
    int quoted, string, end;
} lexer_t;

/* The next token: a word (lowercased unless quoted), a string, or one
 * punctuation character. */
static void lex(lexer_t *x)
{
    size_t n;
    const char *p;
    p = x->at;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    x->quoted = x->string = 0;
    x->end = *p == '\0' || *p == ';';
    n = 0;
    if (x->end) {
        x->word[0] = '\0';
        x->at = p;
        return;
    }
    if (*p == '"' || *p == '\'') {
        char q;
        q = *p++;
        x->quoted = q == '"';
        x->string = q == '\'';
        while (*p) {
            if (*p == q && p[1] == q) { if (n < sizeof(x->word) - 1) x->word[n++] = q; p += 2; continue; }
            if (*p == q) { p++; break; }
            if (n < sizeof(x->word) - 1) x->word[n++] = *p;
            p++;
        }
    } else if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || *p == '_' || (*p >= '0' && *p <= '9') ||
               (unsigned char)*p >= 128) {
        while ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || *p == '_' || (*p >= '0' && *p <= '9') ||
               *p == '.' || *p == '$' || (unsigned char)*p >= 128) {
            if (n < sizeof(x->word) - 1) x->word[n++] = (char)(*p >= 'A' && *p <= 'Z' ? *p + 32 : *p);
            p++;
        }
    } else x->word[n++] = *p++;
    x->word[n] = '\0';
    x->at = p;
}

static int is(const lexer_t *x, const char *word)
{
    return !x->quoted && !x->string && !strcmp(x->word, word);
}

static db_status_t syntax(db_t *db, const char *what)
{
    char message[200];
    sprintf(message, "syntax error in %.160s", what);
    return db_fail_state(db, "42601", DB_SYNTAX, 0, message);
}

static db_status_t text_row(db_t *db, const db_batch_t *batch, size_t r, void *user)
{
    char **out;
    out = (char **)user;
    if (*out || !batch->columns[0].valid[r]) return DB_OK;
    *out = db_copy(db, batch->columns[0].texts[r].data, batch->columns[0].texts[r].size);
    return *out ? DB_OK : db_alloc_error(db);
}

/* A comma list of tables after FOR TABLE, ADD TABLE...: each must exist. */
static db_status_t table_list(db_t *db, lexer_t *x, buf_t *names)
{
    const char *key;
    while (!x->end) {
        if (!x->word[0] || x->string) return syntax(db, "a table list");
        key = x->word;
        if (!ds_rh_map_contains(&db->catalog, &key) || x->word[0] == '.') {
            char message[320];
            sprintf(message, "relation \"%.256s\" does not exist", x->word);
            return db_fail_state(db, "42P01", DB_NOT_FOUND, 0, message);
        }
        if (names->used) put(names, ",", 1);
        put(names, x->word, strlen(x->word));
        lex(x);
        if (!is(x, ",")) break;
        lex(x);
    }
    put(names, "", 1);
    return names->failed ? db_alloc_error(db) : DB_OK;
}

/* Whether a comma list holds a name. */
static int listed(const char *list, const char *name)
{
    size_t n;
    const char *p, *comma;
    n = strlen(name);
    for (p = list; p && *p; p = comma ? comma + 1 : NULL) {
        comma = strchr(p, ',');
        if ((comma ? (size_t)(comma - p) : strlen(p)) == n && !strncmp(p, name, n)) return 1;
    }
    return 0;
}

static db_status_t publication_statement(db_t *db, int verb, lexer_t *x)
{
    char name[256];
    const char *args[3];
    char *tables;
    buf_t names;
    db_status_t status;
    int all, if_exists;
    if_exists = 0;
    if (verb == 'D' && is(x, "if")) {
        lex(x);
        if (!is(x, "exists")) return syntax(db, "DROP PUBLICATION");
        lex(x);
        if_exists = 1;
    }
    if (!x->word[0] || x->string) return syntax(db, "a publication's name");
    sprintf(name, "%.255s", x->word);
    lex(x);
    args[0] = name;
    tables = NULL;
    status = run(db, "SELECT name FROM " PUBLICATIONS " WHERE name = ?", args, 1, text_row, &tables);
    if (status != DB_OK) return status;
    if (verb == 'C' && tables) {
        char message[320];
        db_free(db, tables);
        sprintf(message, "publication \"%.255s\" already exists", name);
        return db_fail_state(db, "42710", DB_CONSTRAINT, 0, message);
    }
    if (verb != 'C' && !tables) {
        char message[320];
        if (if_exists) return DB_OK;
        sprintf(message, "publication \"%.255s\" does not exist", name);
        return db_fail_state(db, "42704", DB_NOT_FOUND, 0, message);
    }
    db_free(db, tables);
    tables = NULL;
    if (verb == 'D') {
        status = run(db, "DELETE FROM " PUBLICATIONS " WHERE name = ?", args, 1, NULL, NULL);
        return status == DB_OK ? db_logical_refresh(db) : status;
    }
    memset(&names, 0, sizeof(names));
    names.db = db;
    all = 0;
    if (verb == 'C') {
        if (is(x, "for")) {
            lex(x);
            if (is(x, "all")) {
                lex(x);
                if (!is(x, "tables")) return syntax(db, "CREATE PUBLICATION ... FOR ALL TABLES");
                lex(x);
                all = 1;
                put(&names, "", 1);
            } else if (is(x, "table")) {
                lex(x);
                status = table_list(db, x, &names);
            } else return syntax(db, "CREATE PUBLICATION ... FOR");
        } else put(&names, "", 1);
        if (status == DB_OK && is(x, "with")) while (!x->end) lex(x);
        if (status == DB_OK && !x->end) status = syntax(db, "CREATE PUBLICATION");
        args[1] = all ? "true" : "false";
        args[2] = names.failed ? "" : (const char *)names.data;
        if (status == DB_OK)
            status = run(db, "INSERT INTO " PUBLICATIONS " VALUES (?, CAST(? AS BOOLEAN), ?)", args, 3, NULL, NULL);
    } else {
        /* ALTER PUBLICATION name ADD | DROP | SET TABLE list. */
        int action;
        char *list;
        action = is(x, "add") ? 'A' : is(x, "drop") ? 'D' : is(x, "set") ? 'S' : 0;
        if (!action) return syntax(db, "ALTER PUBLICATION");
        lex(x);
        if (!is(x, "table")) return syntax(db, "ALTER PUBLICATION ... TABLE");
        lex(x);
        status = table_list(db, x, &names);
        if (status == DB_OK && !x->end) status = syntax(db, "ALTER PUBLICATION");
        list = NULL;
        if (status == DB_OK)
            status = run(db, "SELECT tables FROM " PUBLICATIONS " WHERE name = ?", args, 1, text_row, &list);
        if (status == DB_OK) {
            buf_t merged;
            const char *p, *comma;
            char item[256];
            memset(&merged, 0, sizeof(merged));
            merged.db = db;
            if (action != 'S') {
                for (p = list; p && *p; p = comma ? comma + 1 : NULL) {
                    size_t n;
                    comma = strchr(p, ',');
                    n = comma ? (size_t)(comma - p) : strlen(p);
                    sprintf(item, "%.*s", (int)(n < 255 ? n : 255), p);
                    if (action == 'D' && listed((const char *)names.data, item)) continue;
                    if (merged.used) put(&merged, ",", 1);
                    put(&merged, item, strlen(item));
                }
            }
            if (action != 'D') {
                for (p = (const char *)names.data; p && *p; p = comma ? comma + 1 : NULL) {
                    size_t n;
                    comma = strchr(p, ',');
                    n = comma ? (size_t)(comma - p) : strlen(p);
                    sprintf(item, "%.*s", (int)(n < 255 ? n : 255), p);
                    if (action == 'A' && list && listed(list, item)) continue;
                    if (merged.used) put(&merged, ",", 1);
                    put(&merged, item, strlen(item));
                }
            }
            put(&merged, "", 1);
            args[0] = merged.failed ? "" : (const char *)merged.data;
            args[1] = name;
            status = merged.failed ? db_alloc_error(db) :
                     run(db, "UPDATE " PUBLICATIONS " SET tables = ?, all_tables = FALSE WHERE name = ?", args, 2,
                         NULL, NULL);
            db_free(db, merged.data);
        }
        db_free(db, list);
    }
    db_free(db, names.data);
    return status == DB_OK ? db_logical_refresh(db) : status;
}

static db_status_t subscription_statement(db_t *db, int verb, lexer_t *x)
{
    char name[256], *found;
    const char *args[6];
    char conninfo[1024], publication[256];
    db_status_t status;
    int if_exists, copy, enabled;
    if_exists = 0;
    if (verb == 'D' && is(x, "if")) {
        lex(x);
        if (!is(x, "exists")) return syntax(db, "DROP SUBSCRIPTION");
        lex(x);
        if_exists = 1;
    }
    if (!x->word[0] || x->string) return syntax(db, "a subscription's name");
    sprintf(name, "%.255s", x->word);
    lex(x);
    args[0] = name;
    found = NULL;
    status = run(db, "SELECT name FROM " SUBSCRIPTIONS " WHERE name = ?", args, 1, text_row, &found);
    if (status != DB_OK) return status;
    if (verb == 'C' && found) {
        char message[320];
        db_free(db, found);
        sprintf(message, "subscription \"%.255s\" already exists", name);
        return db_fail_state(db, "42710", DB_CONSTRAINT, 0, message);
    }
    if (verb != 'C' && !found) {
        char message[320];
        if (if_exists) return DB_OK;
        sprintf(message, "subscription \"%.255s\" does not exist", name);
        return db_fail_state(db, "42704", DB_NOT_FOUND, 0, message);
    }
    db_free(db, found);
    if (verb == 'D') {
        status = run(db, "DELETE FROM " SUBSCRIPTIONS " WHERE name = ?", args, 1, NULL, NULL);
        if (status == DB_OK) db->subscriptions_serial++;
        return status;
    }
    if (verb == 'A') {
        if (is(x, "enable") || is(x, "disable")) {
            args[0] = is(x, "enable") ? "true" : "false";
            args[1] = name;
            lex(x);
            if (!x->end) return syntax(db, "ALTER SUBSCRIPTION");
            status = run(db, "UPDATE " SUBSCRIPTIONS " SET enabled = CAST(? AS BOOLEAN) WHERE name = ?", args, 2,
                         NULL, NULL);
        } else if (is(x, "connection")) {
            lex(x);
            if (!x->string) return syntax(db, "ALTER SUBSCRIPTION ... CONNECTION");
            sprintf(conninfo, "%.1023s", x->word);
            lex(x);
            if (!x->end) return syntax(db, "ALTER SUBSCRIPTION");
            args[0] = conninfo;
            args[1] = name;
            status = run(db, "UPDATE " SUBSCRIPTIONS " SET conninfo = ? WHERE name = ?", args, 2, NULL, NULL);
        } else return syntax(db, "ALTER SUBSCRIPTION");
        if (status == DB_OK) db->subscriptions_serial++;
        return status;
    }
    /* CREATE SUBSCRIPTION name CONNECTION 'conninfo' PUBLICATION pub
     * [WITH (copy_data = false, enabled = false)]. */
    if (!is(x, "connection")) return syntax(db, "CREATE SUBSCRIPTION ... CONNECTION");
    lex(x);
    if (!x->string) return syntax(db, "CREATE SUBSCRIPTION ... CONNECTION 'conninfo'");
    sprintf(conninfo, "%.1023s", x->word);
    lex(x);
    if (!is(x, "publication")) return syntax(db, "CREATE SUBSCRIPTION ... PUBLICATION");
    lex(x);
    if (!x->word[0] || x->string) return syntax(db, "CREATE SUBSCRIPTION ... PUBLICATION name");
    sprintf(publication, "%.255s", x->word);
    lex(x);
    copy = enabled = 1;
    if (is(x, "with")) {
        lex(x);
        if (!is(x, "(")) return syntax(db, "CREATE SUBSCRIPTION ... WITH (");
        lex(x);
        while (!x->end && !is(x, ")")) {
            char option[64];
            int on;
            sprintf(option, "%.63s", x->word);
            lex(x);
            on = 1;
            if (is(x, "=")) {
                lex(x);
                on = !(is(x, "false") || is(x, "off") || !strcmp(x->word, "0") ||
                       (x->string && (!strcmp(x->word, "false") || !strcmp(x->word, "off"))));
                lex(x);
            }
            if (!strcmp(option, "copy_data")) copy = on;
            else if (!strcmp(option, "enabled") || !strcmp(option, "connect")) enabled = enabled && on;
            if (is(x, ",")) lex(x);
        }
        if (!is(x, ")")) return syntax(db, "CREATE SUBSCRIPTION ... WITH (...)");
        lex(x);
    }
    if (!x->end) return syntax(db, "CREATE SUBSCRIPTION");
    args[1] = conninfo;
    args[2] = publication;
    args[3] = enabled ? "true" : "false";
    args[4] = copy ? "true" : "false";
    status = run(db, "INSERT INTO " SUBSCRIPTIONS " VALUES (?, ?, ?, CAST(? AS BOOLEAN), CAST(? AS BOOLEAN), 0)", args,
                 5, NULL, NULL);
    if (status == DB_OK) db->subscriptions_serial++;
    return status;
}

db_status_t db_logical_command(db_stmt_t *stmt)
{
    db_t *db;
    lexer_t x;
    db_status_t status;
    int verb;
    db = stmt->db;
    if (!db_session_is_superuser(db))
        return db_fail_state(db, "42501", DB_DENIED, 0, "must be the database owner to change publications or subscriptions");
    memset(&x, 0, sizeof(x));
    x.at = stmt->gid;
    lex(&x);
    verb = is(&x, "create") ? 'C' : is(&x, "drop") ? 'D' : is(&x, "alter") ? 'A' : 0;
    lex(&x);
    if (!verb || (!is(&x, "publication") && !is(&x, "subscription"))) return syntax(db, "a logical replication statement");
    status = ensure_tables(db);
    if (status != DB_OK) return status;
    if (is(&x, "publication")) {
        lex(&x);
        return publication_statement(db, verb, &x);
    }
    if (verb == 'C' && db->transaction)
        return db_fail_state(db, "25001", DB_STATE, 0, "CREATE SUBSCRIPTION cannot run inside a transaction block");
    lex(&x);
    return subscription_statement(db, verb, &x);
}

/* ---- a walsender's side ---------------------------------------------------- */

typedef struct tables_of {
    char *list;
    int all, found;
} tables_of_t;

static db_status_t publication_row(db_t *db, const db_batch_t *batch, size_t r, void *user)
{
    tables_of_t *t;
    t = (tables_of_t *)user;
    t->found = 1;
    t->all = batch->columns[0].valid[r] && batch->columns[0].integers[r];
    if (batch->columns[1].valid[r]) {
        t->list = db_copy(db, batch->columns[1].texts[r].data, batch->columns[1].texts[r].size);
        if (!t->list) return db_alloc_error(db);
    }
    return DB_OK;
}

static db_status_t publication_tables(db_t *db, const char *publication, tables_of_t *out)
{
    const char *args[1];
    db_status_t status;
    memset(out, 0, sizeof(*out));
    args[0] = publication;
    status = hidden(db, ".publications") ?
             run(db, "SELECT all_tables, tables FROM " PUBLICATIONS " WHERE name = ?", args, 1, publication_row, out) :
             DB_OK;
    if (status == DB_OK && !out->found) {
        char message[320];
        sprintf(message, "publication \"%.255s\" does not exist", publication);
        status = db_fail_state(db, "42704", DB_NOT_FOUND, 0, message);
    }
    return status;
}

static int in_publication(const tables_of_t *t, const char *table, size_t n)
{
    char name[256];
    if (t->all) return 1;
    sprintf(name, "%.*s", (int)(n < 255 ? n : 255), table);
    return listed(t->list, name);
}

/* The logical changes record of a segment (its first, or second after a
 * prepared commit's marker), or NULL. */
static const unsigned char *changes_record(const unsigned char *segment, size_t size, size_t *length)
{
    const unsigned char *p, *end;
    p = segment + 4;
    end = segment + size;
    if (size < 9) return NULL;
    if (*p == 17) {
        if (end - p < 9) return NULL;
        p += 9;
    }
    if (end - p < 5 || *p != 18) return NULL;
    *length = (size_t)get32(p + 1);
    if ((size_t)(end - p - 5) < *length) return NULL;
    return p + 5;
}

/* One change of a record: its extent, kind and table. */
static int next_change(reader_t *r, const unsigned char **start, int *kind, const char **table, size_t *n)
{
    size_t columns, rows, i, k, width;
    *start = r->at;
    *kind = (int)take(r, 1);
    *n = (size_t)take(r, 2);
    *table = take_bytes(r, *n);
    columns = (size_t)take(r, 2);
    for (i = 0; i < columns && !r->bad; i++) take_bytes(r, (size_t)take(r, 2));
    rows = (size_t)take(r, 4);
    width = *kind == 'U' ? 2 : 1;
    for (i = 0; i < rows * width * columns && !r->bad; i++) {
        k = (size_t)take(r, 1);
        if (k) take_bytes(r, (size_t)take(r, 4));
    }
    return !r->bad;
}

db_status_t db_logical_filter(db_t *db, const char *publication, const unsigned char *segment, size_t size,
                              unsigned char **out, size_t *out_size)
{
    tables_of_t tables;
    const unsigned char *record, *start;
    const char *table;
    size_t length, count, i, n, kept;
    reader_t r;
    buf_t b;
    db_status_t status;
    int kind;
    *out = NULL;
    *out_size = 0;
    record = changes_record(segment, size, &length);
    if (!record || length < 4) return DB_OK;
    status = publication_tables(db, publication, &tables);
    if (status != DB_OK) return status;
    memset(&b, 0, sizeof(b));
    b.db = db;
    put32(&b, 0);
    r.at = record;
    r.end = record + length;
    r.bad = 0;
    count = (size_t)take(&r, 4);
    kept = 0;
    for (i = 0; i < count && !r.bad; i++) {
        if (!next_change(&r, &start, &kind, &table, &n)) break;
        if (!in_publication(&tables, table, n)) continue;
        put(&b, start, (size_t)(r.at - start));
        kept++;
    }
    db_free(db, tables.list);
    if (r.bad || b.failed) {
        db_free(db, b.data);
        return r.bad ? db_fail(db, DB_CORRUPT, 0, "a damaged logical change record") : db_alloc_error(db);
    }
    if (!kept) {
        db_free(db, b.data);
        return DB_OK;
    }
    b.data[0] = (unsigned char)(kept & 255);
    b.data[1] = (unsigned char)((kept >> 8) & 255);
    b.data[2] = (unsigned char)((kept >> 16) & 255);
    b.data[3] = (unsigned char)((kept >> 24) & 255);
    *out = b.data;
    *out_size = b.used;
    return DB_OK;
}

db_status_t db_logical_snapshot(db_t *db, const char *publication, unsigned char **out, size_t *out_size)
{
    tables_of_t tables;
    buf_t b;
    size_t cursor, i, rows, changes;
    const void *key;
    void *value;
    db_table_t *t;
    db_status_t status;
    db_row_holder_t held;
    memset(&held, 0, sizeof(held));
    *out = NULL;
    *out_size = 0;
    status = publication_tables(db, publication, &tables);
    if (status != DB_OK) return status;
    memset(&b, 0, sizeof(b));
    b.db = db;
    put32(&b, 0);
    changes = 0;
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        t = *(db_table_t **)value;
        if (!published_kind(t) || t->disk || !in_publication(&tables, t->name, strlen(t->name))) continue;
        for (i = rows = 0; i < ds_vec_size(&t->rows); i++) rows += ((db_row_slot_t *)ds_vec_at(&t->rows, i))->stored != NULL;
        put_change(&b, 'I', t, rows);
        for (i = 0; i < ds_vec_size(&t->rows); i++) {
            const db_value_t *row;
            row = db_row_peek(db, t, (db_row_slot_t *)ds_vec_at(&t->rows, i), &held);
            if (row) put_row(&b, t, row);
        }
        db_row_holder_release(db, &held);
        changes++;
    }
    db_free(db, tables.list);
    if (b.failed) {
        db_free(db, b.data);
        return db_alloc_error(db);
    }
    b.data[0] = (unsigned char)(changes & 255);
    b.data[1] = (unsigned char)((changes >> 8) & 255);
    b.data[2] = (unsigned char)((changes >> 16) & 255);
    b.data[3] = (unsigned char)((changes >> 24) & 255);
    *out = b.data;
    *out_size = b.used;
    return DB_OK;
}

/* ---- a subscriber's side ----------------------------------------------------- */

typedef struct value_ref {
    const char *text;
    size_t size;
    int null;
} value_ref_t;

static void quote(buf_t *b, const char *name, size_t n)
{
    size_t i;
    put(b, "\"", 1);
    for (i = 0; i < n; i++) {
        put(b, &name[i], 1);
        if (name[i] == '"') put(b, "\"", 1);
    }
    put(b, "\"", 1);
}

static db_status_t bind_value(db_stmt_t *s, size_t parameter, const value_ref_t *v)
{
    return v->null ? db_bind_null(s, parameter) : db_bind_untyped(s, parameter, v->text, v->size);
}

static void read_row(reader_t *r, value_ref_t *row, size_t columns)
{
    size_t i;
    for (i = 0; i < columns; i++) {
        row[i].null = !take(r, 1);
        row[i].size = 0;
        row[i].text = "";
        if (!row[i].null) {
            row[i].size = (size_t)take(r, 4);
            row[i].text = take_bytes(r, row[i].size);
            if (!row[i].text) row[i].text = "";
        }
    }
}

static db_status_t apply_change(db_t *db, reader_t *r)
{
    int kind;
    size_t n, columns, rows, i, j, k, key, width;
    const char *table;
    const char *names[DB_MAX_COLUMNS];
    size_t sizes[DB_MAX_COLUMNS];
    value_ref_t before[DB_MAX_COLUMNS], after[DB_MAX_COLUMNS];
    char name[256];
    db_table_t **found, *t;
    const char *lookup;
    buf_t sql;
    db_stmt_t *s;
    db_status_t status;
    int saved;
    kind = (int)take(r, 1);
    n = (size_t)take(r, 2);
    table = take_bytes(r, n);
    columns = (size_t)take(r, 2);
    if (r->bad || columns > DB_MAX_COLUMNS || n > 255) return db_fail(db, DB_CORRUPT, 0, "a damaged logical change");
    for (i = 0; i < columns; i++) {
        sizes[i] = (size_t)take(r, 2);
        names[i] = take_bytes(r, sizes[i]);
    }
    rows = (size_t)take(r, 4);
    if (r->bad) return db_fail(db, DB_CORRUPT, 0, "a damaged logical change");
    sprintf(name, "%.*s", (int)n, table);
    lookup = name;
    found = (db_table_t **)ds_rh_map_get(&db->catalog, &lookup);
    if (!found) {
        char message[400];
        sprintf(message, "logical replication target relation \"%.255s\" does not exist", name);
        return db_fail_state(db, "42P01", DB_NOT_FOUND, 0, message);
    }
    t = *found;
    memset(&sql, 0, sizeof(sql));
    sql.db = db;
    /* The subscriber's key: its primary key column, when the publisher
     * sends it; else every column. */
    key = DB_NONE;
    if (t->primary != DB_NONE) {
        const db_column_t *pk;
        pk = (const db_column_t *)ds_vec_at(&t->columns, t->primary);
        for (i = 0; i < columns; i++)
            if (strlen(pk->name) == sizes[i] && !strncmp(pk->name, names[i], sizes[i])) key = i;
    }
    if (kind == 'I') {
        put(&sql, "INSERT INTO ", 12);
        quote(&sql, name, strlen(name));
        put(&sql, " (", 2);
        for (i = 0; i < columns; i++) {
            if (i) put(&sql, ", ", 2);
            quote(&sql, names[i], sizes[i]);
        }
        put(&sql, ") VALUES (", 10);
        for (i = 0; i < columns; i++) put(&sql, i ? ", ?" : "?", i ? 3 : 1);
        put(&sql, ")", 1);
    } else if (kind == 'U' || kind == 'D') {
        if (kind == 'U') {
            put(&sql, "UPDATE ", 7);
            quote(&sql, name, strlen(name));
            put(&sql, " SET ", 5);
            for (i = 0; i < columns; i++) {
                if (i) put(&sql, ", ", 2);
                quote(&sql, names[i], sizes[i]);
                put(&sql, " = ?", 4);
            }
        } else {
            put(&sql, "DELETE FROM ", 12);
            quote(&sql, name, strlen(name));
        }
        put(&sql, " WHERE ", 7);
        for (i = 0; i < columns; i++) {
            if (key != DB_NONE && i != key) continue;
            if (key == DB_NONE && i) put(&sql, " AND ", 5);
            quote(&sql, names[i], sizes[i]);
            put(&sql, " IS NOT DISTINCT FROM ?", 23);
        }
    } else if (kind == 'T') {
        put(&sql, "TRUNCATE TABLE ", 15);
        quote(&sql, name, strlen(name));
    } else {
        return db_fail(db, DB_CORRUPT, 0, "an unknown logical change");
    }
    put(&sql, "", 1);
    if (sql.failed) {
        db_free(db, sql.data);
        return db_alloc_error(db);
    }
    saved = db->internal_auth;
    db->internal_auth = 1;
    s = NULL;
    status = db_prepare(db, (const char *)sql.data, &s);
    db_free(db, sql.data);
    width = kind == 'U' ? 2 : 1;
    for (j = 0; status == DB_OK && j < (kind == 'T' ? 1 : rows); j++) {
        if (kind != 'T') {
            if (kind == 'I') read_row(r, after, columns);
            else {
                read_row(r, before, columns);
                if (width == 2) read_row(r, after, columns);
            }
            if (r->bad) { status = db_fail(db, DB_CORRUPT, 0, "a damaged logical change"); break; }
            k = 1;
            if (kind == 'I' || kind == 'U')
                for (i = 0; status == DB_OK && i < columns; i++) status = bind_value(s, k++, &after[i]);
            if (kind == 'U' || kind == 'D')
                for (i = 0; status == DB_OK && i < columns; i++)
                    if (key == DB_NONE || i == key) status = bind_value(s, k++, &before[i]);
        }
        if (status == DB_OK) status = db_execute(s);
        if (status == DB_DONE || status == DB_ROW) status = DB_OK;
        if (status == DB_OK && (kind == 'U' || kind == 'D') && db_changes(s) == 0) {
            /* PostgreSQL logs a missing row and goes on. */
        }
        db_reset(s);
    }
    if (s) db_finalize(s);
    db->internal_auth = saved;
    return status;
}

static db_status_t statement(db_t *db, const char *sql)
{
    return run(db, sql, NULL, 0, NULL, NULL);
}

db_status_t db_logical_apply(db_t *db, const char *subscription, unsigned long serial, int copied,
                             const unsigned char *changes, size_t size)
{
    reader_t r;
    size_t count, i;
    char number[32];
    const char *args[2];
    db_status_t status;
    db_error_t error;
    if (db && db->read_store) return db_fail(db, DB_STATE, 0, "logical apply requires a resident database");
    status = statement(db, "BEGIN");
    if (status != DB_OK) return status;
    r.at = changes;
    r.end = changes + size;
    r.bad = 0;
    count = size >= 4 ? (size_t)take(&r, 4) : 0;
    for (i = 0; i < count && status == DB_OK; i++) status = apply_change(db, &r);
    if (status == DB_OK) {
        sprintf(number, "%lu", serial);
        args[0] = number;
        args[1] = subscription;
        status = run(db, copied ? "UPDATE " SUBSCRIPTIONS " SET serial = CAST(? AS BIGINT), copy = FALSE WHERE name = ?" :
                     "UPDATE " SUBSCRIPTIONS " SET serial = CAST(? AS BIGINT) WHERE name = ?", args, 2, NULL, NULL);
    }
    if (status == DB_OK) return statement(db, "COMMIT");
    error = db->error;
    (void)statement(db, "ROLLBACK");
    db->error = error;
    return status;
}

/* ---- what the catalog views read ---------------------------------------------- */

typedef struct pub_walk {
    db_publication_fn fn;
    void *user;
} pub_walk_t;

static db_status_t publication_list_row(db_t *db, const db_batch_t *b, size_t r, void *user)
{
    pub_walk_t *w;
    char *name, *tables;
    w = (pub_walk_t *)user;
    name = db_copy(db, b->columns[0].texts[r].data, b->columns[0].texts[r].size);
    tables = b->columns[2].valid[r] ? db_copy(db, b->columns[2].texts[r].data, b->columns[2].texts[r].size) : NULL;
    if (name) w->fn(w->user, name, b->columns[1].valid[r] && b->columns[1].integers[r], tables ? tables : "");
    db_free(db, name);
    db_free(db, tables);
    return name ? DB_OK : db_alloc_error(db);
}

db_status_t db_publications(db_t *db, db_publication_fn fn, void *user)
{
    pub_walk_t w;
    if (!hidden(db, ".publications")) return DB_OK;
    w.fn = fn;
    w.user = user;
    return run(db, "SELECT name, all_tables, tables FROM " PUBLICATIONS " ORDER BY name", NULL, 0,
               publication_list_row, &w);
}

/* ---- what the server reads -------------------------------------------------- */

typedef struct sub_walk {
    db_subscription_fn fn;
    void *user;
} sub_walk_t;

static db_status_t subscription_row(db_t *db, const db_batch_t *b, size_t r, void *user)
{
    sub_walk_t *w;
    db_subscription_t sub;
    char name[256], conninfo[1024], publication[256];
    (void)db;
    w = (sub_walk_t *)user;
    sprintf(name, "%.*s", (int)(b->columns[0].texts[r].size < 255 ? b->columns[0].texts[r].size : 255),
            b->columns[0].texts[r].data);
    sprintf(conninfo, "%.*s", (int)(b->columns[1].texts[r].size < 1023 ? b->columns[1].texts[r].size : 1023),
            b->columns[1].valid[r] ? b->columns[1].texts[r].data : "");
    sprintf(publication, "%.*s", (int)(b->columns[2].texts[r].size < 255 ? b->columns[2].texts[r].size : 255),
            b->columns[2].valid[r] ? b->columns[2].texts[r].data : "");
    sub.name = name;
    sub.conninfo = conninfo;
    sub.publication = publication;
    sub.enabled = b->columns[3].valid[r] && b->columns[3].integers[r];
    sub.copy = b->columns[4].valid[r] && b->columns[4].integers[r];
    sub.serial = b->columns[5].valid[r] ? strtoul(b->columns[5].texts[r].data, NULL, 10) : 0;
    w->fn(w->user, &sub);
    return DB_OK;
}

db_status_t db_subscriptions(db_t *db, db_subscription_fn fn, void *user)
{
    sub_walk_t w;
    if (!db || !fn) return DB_ERROR;
    if (!hidden(db, ".subscriptions")) return DB_OK;
    w.fn = fn;
    w.user = user;
    return run(db, "SELECT name, conninfo, publication, enabled, copy, CAST(serial AS TEXT) FROM " SUBSCRIPTIONS
               " ORDER BY name", NULL, 0, subscription_row, &w);
}

void db_free_bytes(db_t *db, void *bytes)
{
    if (db) db_free(db, bytes);
}

unsigned long db_subscriptions_serial(const db_t *db)
{
    return db ? db->subscriptions_serial : 0;
}
