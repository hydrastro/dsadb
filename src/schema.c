#include "internal.h"
#include <stdio.h>

/* Schemas (SQL:2023 4.20, 11.1, 11.2, 19.6). The catalog stays one map:
 * an object of schema s is keyed "s.name" and one of public by its bare
 * name, so every existing lookup, journal record and stored form works on
 * keys unchanged. Schema s itself is the entry "s.", whose view_text is
 * "SCHEMA owner"; new names cannot contain '.', so keys never collide. */

int db_is_schema(const db_table_t *t)
{
    return t->view_text && !strncmp(t->view_text, "SCHEMA ", 7);
}

/* The object's own name: what follows its schema's '.' (empty for the
 * schema's own entry). */
const char *db_bare_name(const char *key)
{
    const char *dot;
    dot = key ? strchr(key, '.') : NULL;
    return dot ? dot + 1 : key;
}

/* Bytes of the key's schema name; 0 for public (a bare key). */
size_t db_schema_length(const char *key)
{
    const char *dot;
    dot = strchr(key, '.');
    return dot ? (size_t)(dot - key) : 0;
}

/* A new key in a schema may be what an unqualified name now finds. */
void db_note_name(db_t *db, const char *key)
{
    if (strchr(key, '.')) db->resolution_serial++;
}

const char *db_name_schema(const db_t *db)
{
    return db->scope_set ? db->scope_schema : db->session_schema;
}

int db_schema_exists(db_t *db, const char *schema, size_t length)
{
    char key[66];
    const char *k;
    if (length > 63) return 0;
    memcpy(key, schema, length);
    key[length] = '.';
    key[length + 1] = '\0';
    k = key;
    return ds_rh_map_contains(&db->catalog, &k);
}

/* Unqualified names inside the definition of the object keyed key look in
 * its schema first: the scope lasts until db_scope_leave. */
void db_scope_enter(db_t *db, db_scope_t *saved, const char *key)
{
    size_t n;
    saved->schema = db->scope_schema;
    saved->set = db->scope_set;
    n = key ? db_schema_length(key) : 0;
    if (n > 63) n = 0;
    memcpy(saved->buffer, key, n);
    saved->buffer[n] = '\0';
    db->scope_schema = n ? saved->buffer : NULL;
    db->scope_set = 1;
}

void db_scope_leave(db_t *db, const db_scope_t *saved)
{
    db->scope_schema = saved->schema;
    db->scope_set = saved->set;
}

/* SET SCHEMA name (19.6): unqualified names now look in name first. */
db_status_t db_set_schema(db_t *db, const char *name)
{
    char *copy;
    if (!strcmp(name, "information_schema"))
        return db_fail(db, DB_TYPE, 0, "information_schema is read-only");
    if (strcmp(name, "public") && !db_schema_exists(db, name, strlen(name)))
        return db_fail(db, DB_NOT_FOUND, 0, "unknown schema");
    copy = NULL;
    if (strcmp(name, "public")) {
        copy = db_copy(db, name, strlen(name));
        if (!copy) return db_alloc_error(db);
    }
    db_free(db, db->session_schema);
    db->session_schema = copy;
    db->resolution_serial++;
    return DB_OK;
}
