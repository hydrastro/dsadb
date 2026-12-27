/* CQL's system tables: system.local and system.peers, which drivers read
 * to find the cluster's nodes, and system_schema, where they read its
 * keyspaces, tables, columns and indexes (system_virtual_schema too, with
 * nothing in it). They are no stored tables: a SELECT from one is compiled
 * against its rows as SQL, made from the catalog when the statement is
 * prepared (cql.c's system_select), and a schema change prepares such a
 * statement again, as any other.
 *
 * This is a cluster of one node: system.peers is empty, system.local's
 * one token owns the ring, every keyspace replicates as SimpleStrategy
 * with one replica, and the schema version changes with the schema. */
#include "internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static const db_cql_system_column_t local_columns[] = {
    {"key", "text", 'p'}, {"bootstrapped", "text", 0}, {"broadcast_address", "inet", 0},
    {"broadcast_port", "int", 0}, {"cluster_name", "text", 0}, {"cql_version", "text", 0},
    {"data_center", "text", 0}, {"gossip_generation", "int", 0}, {"host_id", "uuid", 0},
    {"listen_address", "inet", 0}, {"listen_port", "int", 0}, {"native_protocol_version", "text", 0},
    {"partitioner", "text", 0}, {"rack", "text", 0}, {"release_version", "text", 0}, {"rpc_address", "inet", 0},
    {"rpc_port", "int", 0}, {"schema_version", "uuid", 0}, {"tokens", "set<text>", 0},
    {"truncated_at", "map<uuid, blob>", 0}
};

static const db_cql_system_column_t peers_columns[] = {
    {"peer", "inet", 'p'}, {"data_center", "text", 0}, {"host_id", "uuid", 0}, {"preferred_ip", "inet", 0},
    {"rack", "text", 0}, {"release_version", "text", 0}, {"rpc_address", "inet", 0}, {"schema_version", "uuid", 0},
    {"tokens", "set<text>", 0}
};

static const db_cql_system_column_t peers_v2_columns[] = {
    {"peer", "inet", 'p'}, {"peer_port", "int", 'c'}, {"data_center", "text", 0}, {"host_id", "uuid", 0},
    {"native_address", "inet", 0}, {"native_port", "int", 0}, {"preferred_ip", "inet", 0},
    {"preferred_port", "int", 0}, {"rack", "text", 0}, {"release_version", "text", 0},
    {"schema_version", "uuid", 0}, {"tokens", "set<text>", 0}
};

static const db_cql_system_column_t keyspaces_columns[] = {
    {"keyspace_name", "text", 'p'}, {"durable_writes", "boolean", 0},
    {"replication", "frozen<map<text, text>>", 0}
};

static const db_cql_system_column_t tables_columns[] = {
    {"keyspace_name", "text", 'p'}, {"table_name", "text", 'c'}, {"additional_write_policy", "text", 0},
    {"bloom_filter_fp_chance", "double", 0}, {"caching", "frozen<map<text, text>>", 0}, {"cdc", "boolean", 0},
    {"comment", "text", 0}, {"compaction", "frozen<map<text, text>>", 0},
    {"compression", "frozen<map<text, text>>", 0}, {"crc_check_chance", "double", 0},
    {"dclocal_read_repair_chance", "double", 0}, {"default_time_to_live", "int", 0},
    {"extensions", "frozen<map<text, blob>>", 0}, {"flags", "frozen<set<text>>", 0},
    {"gc_grace_seconds", "int", 0}, {"id", "uuid", 0}, {"max_index_interval", "int", 0},
    {"memtable_flush_period_in_ms", "int", 0}, {"min_index_interval", "int", 0}, {"read_repair", "text", 0},
    {"read_repair_chance", "double", 0}, {"speculative_retry", "text", 0}
};

static const db_cql_system_column_t columns_columns[] = {
    {"keyspace_name", "text", 'p'}, {"table_name", "text", 'c'}, {"column_name", "text", 'c'},
    {"clustering_order", "text", 0}, {"column_name_bytes", "blob", 0}, {"kind", "text", 0},
    {"position", "int", 0}, {"type", "text", 0}
};

static const db_cql_system_column_t indexes_columns[] = {
    {"keyspace_name", "text", 'p'}, {"table_name", "text", 'c'}, {"index_name", "text", 'c'},
    {"kind", "text", 0}, {"options", "frozen<map<text, text>>", 0}
};

static const db_cql_system_column_t views_columns[] = {
    {"keyspace_name", "text", 'p'}, {"view_name", "text", 'c'}, {"additional_write_policy", "text", 0},
    {"base_table_id", "uuid", 0}, {"base_table_name", "text", 0}, {"bloom_filter_fp_chance", "double", 0},
    {"caching", "frozen<map<text, text>>", 0}, {"cdc", "boolean", 0}, {"comment", "text", 0},
    {"compaction", "frozen<map<text, text>>", 0}, {"compression", "frozen<map<text, text>>", 0},
    {"crc_check_chance", "double", 0}, {"dclocal_read_repair_chance", "double", 0},
    {"default_time_to_live", "int", 0}, {"extensions", "frozen<map<text, blob>>", 0},
    {"gc_grace_seconds", "int", 0}, {"id", "uuid", 0}, {"include_all_columns", "boolean", 0},
    {"max_index_interval", "int", 0}, {"memtable_flush_period_in_ms", "int", 0}, {"min_index_interval", "int", 0},
    {"read_repair", "text", 0}, {"read_repair_chance", "double", 0}, {"speculative_retry", "text", 0},
    {"where_clause", "text", 0}
};

static const db_cql_system_column_t types_columns[] = {
    {"keyspace_name", "text", 'p'}, {"type_name", "text", 'c'}, {"field_names", "frozen<list<text>>", 0},
    {"field_types", "frozen<list<text>>", 0}
};

static const db_cql_system_column_t functions_columns[] = {
    {"keyspace_name", "text", 'p'}, {"function_name", "text", 'c'}, {"argument_types", "frozen<list<text>>", 'c'},
    {"argument_names", "frozen<list<text>>", 0}, {"body", "text", 0}, {"called_on_null_input", "boolean", 0},
    {"language", "text", 0}, {"return_type", "text", 0}
};

static const db_cql_system_column_t aggregates_columns[] = {
    {"keyspace_name", "text", 'p'}, {"aggregate_name", "text", 'c'}, {"argument_types", "frozen<list<text>>", 'c'},
    {"final_func", "text", 0}, {"initcond", "text", 0}, {"return_type", "text", 0}, {"state_func", "text", 0},
    {"state_type", "text", 0}
};

static const db_cql_system_column_t triggers_columns[] = {
    {"keyspace_name", "text", 'p'}, {"table_name", "text", 'c'}, {"trigger_name", "text", 'c'},
    {"options", "frozen<map<text, text>>", 0}
};

static const db_cql_system_column_t virtual_keyspaces_columns[] = {
    {"keyspace_name", "text", 'p'}
};

static const db_cql_system_column_t virtual_tables_columns[] = {
    {"keyspace_name", "text", 'p'}, {"table_name", "text", 'c'}, {"comment", "text", 0}
};

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

enum {
    T_LOCAL, T_PEERS, T_PEERS_V2, T_KEYSPACES, T_TABLES, T_COLUMNS, T_INDEXES, T_VIEWS, T_TYPES, T_FUNCTIONS,
    T_AGGREGATES, T_TRIGGERS, T_VIRTUAL_KEYSPACES, T_VIRTUAL_TABLES, T_VIRTUAL_COLUMNS
};

static const db_cql_system_t system_tables[] = {
    {"system", "local", local_columns, COUNT(local_columns), T_LOCAL},
    {"system", "peers", peers_columns, COUNT(peers_columns), T_PEERS},
    {"system", "peers_v2", peers_v2_columns, COUNT(peers_v2_columns), T_PEERS_V2},
    {"system_schema", "keyspaces", keyspaces_columns, COUNT(keyspaces_columns), T_KEYSPACES},
    {"system_schema", "tables", tables_columns, COUNT(tables_columns), T_TABLES},
    {"system_schema", "columns", columns_columns, COUNT(columns_columns), T_COLUMNS},
    {"system_schema", "indexes", indexes_columns, COUNT(indexes_columns), T_INDEXES},
    {"system_schema", "views", views_columns, COUNT(views_columns), T_VIEWS},
    {"system_schema", "types", types_columns, COUNT(types_columns), T_TYPES},
    {"system_schema", "functions", functions_columns, COUNT(functions_columns), T_FUNCTIONS},
    {"system_schema", "aggregates", aggregates_columns, COUNT(aggregates_columns), T_AGGREGATES},
    {"system_schema", "triggers", triggers_columns, COUNT(triggers_columns), T_TRIGGERS},
    {"system_virtual_schema", "keyspaces", virtual_keyspaces_columns, COUNT(virtual_keyspaces_columns),
     T_VIRTUAL_KEYSPACES},
    {"system_virtual_schema", "tables", virtual_tables_columns, COUNT(virtual_tables_columns), T_VIRTUAL_TABLES},
    {"system_virtual_schema", "columns", columns_columns, COUNT(columns_columns), T_VIRTUAL_COLUMNS}
};

const db_cql_system_t *db_cql_system_table(const char *keyspace, const char *name)
{
    size_t i;
    for (i = 0; i < COUNT(system_tables); i++)
        if (!strcmp(system_tables[i].keyspace, keyspace) && !strcmp(system_tables[i].name, name))
            return &system_tables[i];
    return NULL;
}

int db_cql_system_keyspace(const char *keyspace)
{
    return !strcmp(keyspace, "system") || !strcmp(keyspace, "system_schema") ||
           !strcmp(keyspace, "system_virtual_schema");
}

/* ---- values ------------------------------------------------------------- */

/* The SQL type a column of a CQL type is cast to. */
static void sql_type(const char *type, char *out)
{
    char inner[96];
    size_t n;
    if (!strncmp(type, "frozen<", 7)) {
        n = strlen(type);
        memcpy(inner, type + 7, n - 8);
        inner[n - 8] = '\0';
        sql_type(inner, out);
        return;
    }
    if (!strncmp(type, "set<", 4) || !strncmp(type, "list<", 5)) {
        const char *open;
        open = strchr(type, '<') + 1;
        n = strlen(open) - 1;
        memcpy(inner, open, n);
        inner[n] = '\0';
        sql_type(inner, out);
        strcat(out, type[0] == 's' ? " MULTISET" : " ARRAY");
        return;
    }
    if (!strcmp(type, "int")) strcpy(out, "INTEGER");
    else if (!strcmp(type, "bigint")) strcpy(out, "BIGINT");
    else if (!strcmp(type, "boolean")) strcpy(out, "BOOLEAN");
    else if (!strcmp(type, "double")) strcpy(out, "DOUBLE PRECISION");
    else if (!strcmp(type, "blob")) strcpy(out, "BLOB");
    else if (!strcmp(type, "uuid")) strcpy(out, "VARCHAR(36)");
    else if (!strcmp(type, "inet")) strcpy(out, "VARCHAR(45)");
    else strcpy(out, "TEXT");
}

/* A row being written: each value cast to its column's type. */
typedef struct row_writer {
    db_sql_text_t *out;
    const db_cql_system_t *t;
    size_t column, rows;
} row_writer_t;

static void row_begin(row_writer_t *w)
{
    db_sql_put(w->out, w->rows++ ? ", (" : "(");
    w->column = 0;
}

static void row_end(row_writer_t *w)
{
    db_sql_put(w->out, ")");
}

/* The next value, as SQL (NULL: null), cast to its column's type. */
static void value(row_writer_t *w, const char *sql)
{
    char type[96];
    if (w->column) db_sql_put(w->out, ", ");
    sql_type(w->t->columns[w->column].type, type);
    db_sql_put(w->out, "CAST(");
    db_sql_put(w->out, sql ? sql : "NULL");
    db_sql_put(w->out, " AS ");
    db_sql_put(w->out, type);
    db_sql_put(w->out, ")");
    w->column++;
}

static void text_value(row_writer_t *w, const char *text)
{
    char type[96];
    if (w->column) db_sql_put(w->out, ", ");
    sql_type(w->t->columns[w->column].type, type);
    db_sql_put(w->out, "CAST(");
    db_sql_text_literal(w->out, text, strlen(text));
    db_sql_put(w->out, " AS ");
    db_sql_put(w->out, type);
    db_sql_put(w->out, ")");
    w->column++;
}

/* A JSON string, for a map's keys and values. */
static void json_string(db_sql_text_t *b, const char *s)
{
    const char *p;
    db_sql_put(b, "\"");
    for (p = s; *p; p++) {
        if (*p == '"' || *p == '\\') db_sql_add(b, "\\", 1);
        db_sql_add(b, p, 1);
    }
    db_sql_put(b, "\"");
}

/* A map<text, text> as the JSON object CQL keeps a map as: keys sorted. */
static void map_value(row_writer_t *w, const char *const *pairs, size_t count)
{
    db_sql_text_t json;
    size_t i;
    memset(&json, 0, sizeof(json));
    json.db = w->out->db;
    db_sql_put(&json, "{");
    for (i = 0; i < count; i++) {
        if (i) db_sql_put(&json, ",");
        json_string(&json, pairs[2 * i]);
        db_sql_put(&json, ":");
        json_string(&json, pairs[2 * i + 1]);
    }
    db_sql_put(&json, "}");
    if (json.failed) w->out->failed = 1;
    text_value(w, json.data ? json.data : "{}");
    db_free(w->out->db, json.data);
}

/* ---- user types: domains whose check keeps their fields (cql.c) -------- */

static int by_keyspace(const void *a, const void *b);

#define UDT_CHECK "cql_udt(VALUE, '"
#define UDT_DOMAIN "cql udt "

/* A user type's fields text ("street text, zip int"), its quotes undone,
 * into a new buffer; NULL for any other entry. */
static char *udt_text(db_t *db, const db_table_t *t)
{
    const char *at, *k;
    char *out;
    size_t n;
    if (!t->name || !db_is_domain(t) || !t->view_text) return NULL;
    at = strstr(t->view_text, UDT_CHECK);
    if (!at) return NULL;
    at += strlen(UDT_CHECK);
    out = (char *)db_alloc(db, strlen(at) + 1);
    if (!out) return NULL;
    for (n = 0, k = at; *k; k++) {
        if (*k == '\'') {
            if (k[1] != '\'') break;
            k++;
        }
        out[n++] = *k;
    }
    out[n] = '\0';
    return out;
}

/* Field i of a fields text: its name, as written (quoted when it is no
 * lower-case name), and its type, into name[64] and type[DB_CQL_TYPE_SIZE]; 0 past the
 * last. */
static int udt_split(const char *fields, size_t i, char *name, char *type)
{
    const char *at, *end, *space;
    size_t k;
    int depth;
    at = fields;
    for (k = 0; k <= i; k++) {
        while (*at == ' ') at++;
        if (!*at) return 0;
        for (end = at, depth = 0; *end && !(*end == ',' && !depth); end++) {
            if (*end == '<') depth++;
            else if (*end == '>') depth--;
            else if (*end == '"')
                for (end++; *end && !(*end == '"' && end[1] != '"'); end++)
                    if (*end == '"') end++;
            if (!*end) break;
        }
        if (k < i) {
            if (!*end) return 0;
            at = end + 1;
        }
    }
    if (*at == '"') {
        for (space = at + 1; space < end && !(*space == '"' && space[1] != '"'); space++)
            if (*space == '"') space++;
        if (space < end) space++;
    } else
        for (space = at; space < end && *space != ' '; space++) {}
    if (space - at >= 64) return 0;
    memcpy(name, at, (size_t)(space - at));
    name[space - at] = '\0';
    while (space < end && *space == ' ') space++;
    while (end > space && end[-1] == ' ') end--;
    if (end - space >= DB_CQL_TYPE_SIZE || end == space) return 0;
    memcpy(type, space, (size_t)(end - space));
    type[end - space] = '\0';
    return 1;
}

/* A field's name without its quotes. */
static void udt_bare(const char *name, char *out)
{
    size_t i, k;
    if (name[0] != '"') {
        strcpy(out, name);
        return;
    }
    for (i = 1, k = 0; name[i] && name[i + 1]; i++) {
        out[k++] = name[i];
        if (name[i] == '"') i++;
    }
    out[k] = '\0';
}

/* The catalog's user types by keyspace, then name. */
static db_table_t **sorted_types(db_t *db, size_t *count)
{
    db_table_t **list;
    size_t cursor, n, room;
    const void *key;
    void *entry;
    n = 0;
    room = 8;
    *count = 0;
    list = (db_table_t **)db_alloc(db, room * sizeof(*list));
    if (!list) return NULL;
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &entry)) {
        db_table_t *t;
        t = *(db_table_t **)entry;
        if (!t->name || !db_is_domain(t) || !t->view_text || !strstr(t->view_text, UDT_CHECK) ||
            strncmp(db_bare_name(t->name), UDT_DOMAIN, strlen(UDT_DOMAIN))) continue;
        if (n == room) {
            db_table_t **grown;
            grown = (db_table_t **)db_alloc(db, room * 2 * sizeof(*list));
            if (!grown) {
                db_free(db, list);
                return NULL;
            }
            memcpy(grown, list, n * sizeof(*list));
            db_free(db, list);
            list = grown;
            room *= 2;
        }
        list[n++] = t;
    }
    if (n) qsort(list, n, sizeof(*list), by_keyspace);
    *count = n;
    return list;
}

/* A UUID made from two numbers, stable for the same ones. */
static void make_uuid(unsigned long a, unsigned long b, char *out)
{
    sprintf(out, "%08lx-%04lx-4%03lx-8%03lx-%08lx%04lx", a & 0xFFFFFFFFUL, (b >> 16) & 0xFFFFUL, b & 0xFFFUL,
            (a >> 4) & 0xFFFUL, (b * 2654435761UL) & 0xFFFFFFFFUL, (a ^ b) & 0xFFFFUL);
}

static unsigned long text_hash(const char *s)
{
    unsigned long h;
    h = 2166136261UL;
    for (; *s; s++) h = ((h ^ (unsigned char)*s) * 16777619UL) & 0xFFFFFFFFUL;
    return h;
}

/* ---- the catalog -------------------------------------------------------- */

/* A table's static columns' table ("name static", cql.c): part of its
 * table, no table of its own. */
static int static_part(const db_table_t *t)
{
    size_t n;
    n = strlen(t->name);
    return n > 7 && !strcmp(t->name + n - 7, " static");
}

static int user_table(db_t *db, const db_table_t *t)
{
    return t && t->name && t->name[0] != '.' && !t->info && !t->view_text && !t->sequence && !t->detached &&
           !db_is_schema(t) && !db_is_function(t) && !db_is_trigger(t) && !db_is_domain(t) &&
           !db_is_assertion(t) && !db_is_module(t) && !db_history_name(t->name) && !static_part(t) &&
           db_auth_visible(db, t);
}

/* A CQL materialized view (matview.c): its base table and WHERE clause. */
static const db_table_t *view_base(db_t *db, const db_table_t *t, db_text_t *where_clause)
{
    db_text_t base;
    char key[140];
    const char *k;
    db_table_t **found;
    if (!t || !t->name || !db_cql_view_of(db, t->name, &base, where_clause) || base.size >= sizeof(key)) return NULL;
    memcpy(key, base.data, base.size);
    key[base.size] = '\0';
    k = key;
    found = (db_table_t **)ds_rh_map_get(&db->catalog, &k);
    return found ? *found : NULL;
}

static int is_view(db_t *db, const db_table_t *t)
{
    db_text_t where_clause;
    return db_cql_view_count(db) && view_base(db, t, &where_clause) != NULL;
}

/* Whether a view has all of its base table's columns (SELECT *). */
static int all_columns(const db_table_t *view, const db_table_t *base)
{
    size_t i, k;
    for (i = 0; i < ds_vec_size(&base->columns); i++) {
        const db_column_t *column;
        column = (const db_column_t *)ds_vec_at((ds_vec_t *)&base->columns, i);
        if (db_hidden_column(column)) continue;
        for (k = 0; k < ds_vec_size(&view->columns); k++)
            if (!strcmp(((const db_column_t *)ds_vec_at((ds_vec_t *)&view->columns, k))->name, column->name)) break;
        if (k == ds_vec_size(&view->columns)) return 0;
    }
    return 1;
}

/* A table's static columns' table, or NULL. */
static const db_table_t *statics_of(db_t *db, const db_table_t *t)
{
    char key[160];
    const char *k;
    db_table_t **found;
    if (strlen(t->name) > 140) return NULL;
    sprintf(key, "%s static", t->name);
    k = key;
    found = (db_table_t **)ds_rh_map_get(&db->catalog, &k);
    return found && !(*found)->view_text && !(*found)->info ? *found : NULL;
}

/* Whether a column of a static table is one of its key's. */
static int static_key(db_t *db, const db_table_t *st, size_t i)
{
    db_key_layout_t layout;
    size_t k;
    db_key_layout(db, st, &layout);
    for (k = 0; k < layout.count; k++)
        if (layout.columns[k] == i) return 1;
    return 0;
}

static int by_name(const void *a, const void *b)
{
    return strcmp((*(const db_table_t *const *)a)->name, (*(const db_table_t *const *)b)->name);
}

/* Tables by keyspace (public's have bare names), then by name. */
static int by_keyspace(const void *a, const void *b)
{
    const char *x, *y, *kx, *ky;
    size_t nx, ny;
    int order;
    x = (*(const db_table_t *const *)a)->name;
    y = (*(const db_table_t *const *)b)->name;
    nx = db_schema_length(x);
    ny = db_schema_length(y);
    kx = nx ? x : "public";
    ky = ny ? y : "public";
    if (!nx) nx = 6;
    if (!ny) ny = 6;
    order = strncmp(kx, ky, nx < ny ? nx : ny);
    if (!order && nx != ny) order = nx < ny ? -1 : 1;
    if (order) return order;
    return strcmp(db_bare_name(x), db_bare_name(y));
}

/* The catalog's tables (or schemas) by name; NULL with *count 0 for none. */
static db_table_t **sorted_entries(db_t *db, int schemas, size_t *count)
{
    db_table_t **list;
    size_t cursor, n, room;
    const void *key;
    void *entry;
    n = 0;
    room = 16;
    list = (db_table_t **)db_alloc(db, room * sizeof(*list));
    if (!list) return NULL;
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &entry)) {
        db_table_t *t;
        t = *(db_table_t **)entry;
        if (schemas ? !db_is_schema(t) : !user_table(db, t)) continue;
        if (n == room) {
            db_table_t **grown;
            grown = (db_table_t **)db_alloc(db, room * 2 * sizeof(*list));
            if (!grown) {
                db_free(db, list);
                return NULL;
            }
            memcpy(grown, list, n * sizeof(*list));
            db_free(db, list);
            list = grown;
            room *= 2;
        }
        list[n++] = t;
    }
    if (n) qsort(list, n, sizeof(*list), schemas ? by_name : by_keyspace);
    *count = n;
    return list;
}

/* A table's keyspace and name: "ks.name", or public's bare name. */
static void split_key(const char *key, char *keyspace, char *name)
{
    size_t n;
    n = db_schema_length(key);
    if (n && n < 64) {
        memcpy(keyspace, key, n);
        keyspace[n] = '\0';
        strncpy(name, key + n + 1, 63);
    } else {
        strcpy(keyspace, "public");
        strncpy(name, key, 63);
    }
    name[63] = '\0';
}

/* A user type's keyspace and name, from its domain's catalog key. */
static void type_key(const char *key, char *keyspace, char *name)
{
    split_key(key, keyspace, name);
    if (!strncmp(name, UDT_DOMAIN, strlen(UDT_DOMAIN))) memmove(name, name + strlen(UDT_DOMAIN),
                                                                strlen(name) - strlen(UDT_DOMAIN) + 1);
}

static int by_text(const void *a, const void *b)
{
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

/* The schemas, and public, by name. */
/* system_schema.types: each user type's fields' names and types. */
static void type_rows(db_t *db, row_writer_t *w)
{
    db_table_t **list;
    size_t count, i, k;
    list = sorted_types(db, &count);
    for (i = 0; i < count; i++) {
        char keyspace[64], name[64], field[64], bare[64], type[DB_CQL_TYPE_SIZE];
        char *fields;
        db_sql_text_t names, types;
        fields = udt_text(db, list[i]);
        if (!fields) {
            w->out->failed = 1;
            continue;
        }
        type_key(list[i]->name, keyspace, name);
        memset(&names, 0, sizeof(names));
        memset(&types, 0, sizeof(types));
        names.db = types.db = db;
        db_sql_put(&names, "ARRAY[");
        db_sql_put(&types, "ARRAY[");
        for (k = 0; udt_split(fields, k, field, type); k++) {
            if (k) {
                db_sql_put(&names, ", ");
                db_sql_put(&types, ", ");
            }
            udt_bare(field, bare);
            db_sql_text_literal(&names, bare, strlen(bare));
            db_sql_text_literal(&types, type, strlen(type));
        }
        db_sql_put(&names, "]");
        db_sql_put(&types, "]");
        if (names.failed || types.failed) w->out->failed = 1;
        else {
            row_begin(w);
            text_value(w, keyspace);
            text_value(w, name);
            value(w, names.data);
            value(w, types.data);
            row_end(w);
        }
        db_free(db, names.data);
        db_free(db, types.data);
        db_free(db, fields);
    }
    db_free(db, list);
}

/* ---- functions and aggregates: SQL functions that hold them (cql.c) ---- */

static void put_list(db_sql_text_t *b, char items[][DB_CQL_TYPE_SIZE], size_t count)
{
    size_t i;
    db_sql_put(b, "ARRAY[");
    for (i = 0; i < count; i++) {
        if (i) db_sql_put(b, ", ");
        db_sql_text_literal(b, items[i], strlen(items[i]));
    }
    db_sql_put(b, "]");
}

/* system_schema.functions' rows (aggregate 0) or aggregates' (1), of one
 * keyspace and name or all. */
static void routine_rows(db_t *db, row_writer_t *w, int aggregate, const char *only_keyspace, const char *only)
{
    db_cql_udf_t *list;
    size_t n, i, k;
    if (db_cql_udfs(db, &list, &n) != DB_OK) {
        w->out->failed = 1;
        return;
    }
    for (i = 0; i < n; i++) {
        db_sql_text_t b;
        db_cql_udf_t *u;
        char names[DB_CQL_UDF_ARGS][DB_CQL_TYPE_SIZE];
        u = &list[i];
        if (u->aggregate != aggregate || (only_keyspace && strcmp(u->keyspace, only_keyspace)) ||
            (only && strcmp(u->name, only)))
            continue;
        memset(&b, 0, sizeof(b));
        b.db = db;
        row_begin(w);
        text_value(w, u->keyspace);
        text_value(w, u->name);
        put_list(&b, u->types, u->count);
        value(w, b.data);
        if (!aggregate) {
            for (k = 0; k < u->count; k++) strcpy(names[k], u->names[k]);
            b.size = 0;
            put_list(&b, names, u->count);
            value(w, b.data);
            text_value(w, u->body ? u->body : "");
            value(w, u->called ? "TRUE" : "FALSE");
            text_value(w, u->language[0] ? u->language : "java");
            text_value(w, u->returns);
        } else {
            if (u->final_func[0]) text_value(w, u->final_func);
            else value(w, NULL);
            if (u->initcond) text_value(w, u->initcond);
            else value(w, NULL);
            text_value(w, u->returns);
            text_value(w, u->state_func);
            text_value(w, u->state_type);
        }
        row_end(w);
        if (b.failed) w->out->failed = 1;
        db_free(db, b.data);
    }
    db_cql_udfs_free(db, list, n);
}

static void put_name(db_sql_text_t *b, const char *name);

/* CREATE FUNCTION and CREATE AGGREGATE as Cassandra's DESCRIBE writes
 * them. */
static void routine_statement(db_sql_text_t *b, const db_cql_udf_t *u)
{
    size_t k;
    db_sql_put(b, u->aggregate ? "CREATE AGGREGATE " : "CREATE FUNCTION ");
    put_name(b, u->keyspace);
    db_sql_put(b, ".");
    put_name(b, u->name);
    db_sql_put(b, "(");
    for (k = 0; k < u->count; k++) {
        if (k) db_sql_put(b, ", ");
        if (!u->aggregate) {
            put_name(b, u->names[k]);
            db_sql_put(b, " ");
        }
        db_sql_put(b, u->types[k]);
    }
    db_sql_put(b, ")\n");
    if (!u->aggregate) {
        db_sql_put(b, u->called ? "    CALLED ON NULL INPUT\n" : "    RETURNS NULL ON NULL INPUT\n");
        db_sql_put(b, "    RETURNS ");
        db_sql_put(b, u->returns);
        db_sql_put(b, "\n    LANGUAGE ");
        db_sql_put(b, u->language[0] ? u->language : "java");
        db_sql_put(b, "\n    AS $$");
        db_sql_put(b, u->body ? u->body : "");
        db_sql_put(b, "$$;");
        return;
    }
    db_sql_put(b, "    SFUNC ");
    put_name(b, u->state_func);
    db_sql_put(b, "\n    STYPE ");
    db_sql_put(b, u->state_type);
    if (u->final_func[0]) {
        db_sql_put(b, "\n    FINALFUNC ");
        put_name(b, u->final_func);
    }
    if (u->initcond) {
        db_sql_put(b, "\n    INITCOND ");
        db_sql_put(b, u->initcond);
    }
    db_sql_put(b, ";");
}

static void text_row(row_writer_t *w, const char *keyspace, const char *type, const char *name, const char *text);

/* DESCRIBE's rows of a keyspace's functions (aggregate 0) or aggregates:
 * names (statements 0) or statements, of one name or all; how many. */
static size_t describe_routines(db_t *db, row_writer_t *w, int aggregate, const char *keyspace, const char *only,
                                int statements)
{
    db_cql_udf_t *list;
    size_t n, i, k, rows;
    if (db_cql_udfs(db, &list, &n) != DB_OK) {
        w->out->failed = 1;
        return 0;
    }
    rows = 0;
    for (i = 0; i < n; i++) {
        db_sql_text_t text, name;
        const db_cql_udf_t *u;
        u = &list[i];
        if (u->aggregate != aggregate || (keyspace && strcmp(u->keyspace, keyspace)) || (only && strcmp(u->name, only)))
            continue;
        memset(&text, 0, sizeof(text));
        memset(&name, 0, sizeof(name));
        text.db = name.db = db;
        db_sql_put(&name, u->name);
        db_sql_put(&name, "(");
        for (k = 0; k < u->count; k++) {
            if (k) db_sql_put(&name, ", ");
            db_sql_put(&name, u->types[k]);
        }
        db_sql_put(&name, ")");
        if (statements) routine_statement(&text, u);
        text_row(w, u->keyspace, aggregate ? "aggregate" : "function", name.data ? name.data : "",
                 statements ? (text.data ? text.data : "") : NULL);
        if (text.failed || name.failed) w->out->failed = 1;
        db_free(db, text.data);
        db_free(db, name.data);
        rows++;
    }
    db_cql_udfs_free(db, list, n);
    return rows;
}

static void keyspace_rows(db_t *db, row_writer_t *w)
{
    static const char *const replication[] = {
        "class", "org.apache.cassandra.locator.SimpleStrategy", "replication_factor", "1"
    };
    db_table_t **list;
    const char **names;
    char last[64];
    size_t count, i, n;
    count = 0;
    list = sorted_entries(db, 1, &count);
    names = (const char **)db_alloc(db, (count + 1) * sizeof(*names));
    if (!names) {
        db_free(db, list);
        w->out->failed = 1;
        return;
    }
    n = 0;
    names[n++] = "public";
    for (i = 0; i < count; i++) names[n++] = list[i]->name;
    qsort(names, n, sizeof(*names), by_text);
    last[0] = '\0';
    for (i = 0; i < n; i++) {
        char name[64];
        size_t length;
        /* A schema's entry is "name.". */
        length = strlen(names[i]);
        if (length && names[i][length - 1] == '.') length--;
        if (!length || length > 63) continue;
        memcpy(name, names[i], length);
        name[length] = '\0';
        if (!strcmp(name, last)) continue;
        strcpy(last, name);
        row_begin(w);
        text_value(w, name);
        value(w, "TRUE");
        map_value(w, replication, 2);
        row_end(w);
    }
    db_free(db, names);
    db_free(db, list);
}

static void table_row(db_t *db, row_writer_t *w, const db_table_t *t, const char *keyspace, const char *name)
{
    static const char *const caching[] = {"keys", "ALL", "rows_per_partition", "NONE"};
    static const char *const compaction[] = {
        "class", "org.apache.cassandra.db.compaction.SizeTieredCompactionStrategy", "max_threshold", "32",
        "min_threshold", "4"
    };
    static const char *const compression[] = {
        "chunk_length_in_kb", "16", "class", "org.apache.cassandra.io.compress.LZ4Compressor"
    };
    char id[40], ttl[24];
    make_uuid(text_hash(t->name), (unsigned long)strlen(t->name), id);
    sprintf(ttl, "%ld", db_default_ttl(db, t));
    row_begin(w);
    text_value(w, keyspace);
    text_value(w, name);
    text_value(w, "99p");
    value(w, "0.01");
    map_value(w, caching, 2);
    value(w, "FALSE");
    text_value(w, "");
    map_value(w, compaction, 3);
    map_value(w, compression, 2);
    value(w, "1.0");
    value(w, "0.0");
    value(w, ttl);
    text_value(w, "{}");
    value(w, "MULTISET['compound']");
    value(w, "864000");
    text_value(w, id);
    value(w, "2048");
    value(w, "0");
    value(w, "128");
    text_value(w, "BLOCKING");
    value(w, "0.0");
    text_value(w, "99p");
    row_end(w);
}

static void view_row(db_t *db, row_writer_t *w, const db_table_t *t, const char *keyspace, const char *name)
{
    static const char *const caching[] = {"keys", "ALL", "rows_per_partition", "NONE"};
    static const char *const compaction[] = {
        "class", "org.apache.cassandra.db.compaction.SizeTieredCompactionStrategy", "max_threshold", "32",
        "min_threshold", "4"
    };
    static const char *const compression[] = {
        "chunk_length_in_kb", "16", "class", "org.apache.cassandra.io.compress.LZ4Compressor"
    };
    const db_table_t *base;
    db_text_t where_clause;
    char id[40], base_id[40], keyspace_of[64], base_name[64], *where;
    base = view_base(db, t, &where_clause);
    if (!base) return;
    split_key(base->name, keyspace_of, base_name);
    make_uuid(text_hash(t->name), (unsigned long)strlen(t->name), id);
    make_uuid(text_hash(base->name), (unsigned long)strlen(base->name), base_id);
    where = db_copy(db, where_clause.data, where_clause.size);
    if (!where) {
        w->out->failed = 1;
        return;
    }
    row_begin(w);
    text_value(w, keyspace);
    text_value(w, name);
    text_value(w, "99p");
    text_value(w, base_id);
    text_value(w, base_name);
    value(w, "0.01");
    map_value(w, caching, 2);
    value(w, "FALSE");
    text_value(w, "");
    map_value(w, compaction, 3);
    map_value(w, compression, 2);
    value(w, "1.0");
    value(w, "0.0");
    value(w, "0");
    text_value(w, "{}");
    value(w, "864000");
    text_value(w, id);
    value(w, all_columns(t, base) ? "TRUE" : "FALSE");
    value(w, "2048");
    value(w, "0");
    value(w, "128");
    text_value(w, "BLOCKING");
    value(w, "0.0");
    text_value(w, "99p");
    text_value(w, where);
    row_end(w);
    db_free(db, where);
}

static void column_rows(db_t *db, row_writer_t *w, const db_table_t *t, const char *keyspace, const char *name)
{
    db_key_layout_t layout;
    size_t i, k;
    db_key_layout(db, t, &layout);
    for (i = 0; i < ds_vec_size(&t->columns); i++) {
        const db_column_t *column;
        char type[DB_CQL_TYPE_SIZE], position[24], bytes[140];
        int place;
        size_t n;
        column = (const db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, i);
        if (db_hidden_column(column)) continue;
        place = -1;
        for (k = 0; k < layout.count; k++)
            if (layout.columns[k] == i) place = (int)k;
        db_cql_column_type(db, keyspace, column, type);
        row_begin(w);
        text_value(w, keyspace);
        text_value(w, name);
        text_value(w, column->name);
        text_value(w, place < 0 || (size_t)place < layout.partition ? "none" :
                   layout.descending[place] ? "desc" : "asc");
        n = strlen(column->name);
        if (n > 63) n = 63;
        strcpy(bytes, "X'");
        for (k = 0; k < n; k++) sprintf(bytes + 2 + 2 * k, "%02x", (unsigned char)column->name[k]);
        strcat(bytes, "'");
        value(w, bytes);
        text_value(w, place < 0 ? "regular" : (size_t)place < layout.partition ? "partition_key" : "clustering");
        sprintf(position, "%d", place < 0 ? -1 : (size_t)place < layout.partition ? place :
                place - (int)layout.partition);
        value(w, position);
        text_value(w, type);
        row_end(w);
    }
    {
        /* The static columns: kind static, as Cassandra's. */
        const db_table_t *st;
        st = statics_of(db, t);
        for (i = 0; st && i < ds_vec_size(&st->columns); i++) {
            const db_column_t *column;
            char type[DB_CQL_TYPE_SIZE], bytes[140];
            size_t n;
            column = (const db_column_t *)ds_vec_at((ds_vec_t *)&st->columns, i);
            if (db_hidden_column(column) || static_key(db, st, i)) continue;
            db_cql_column_type(db, keyspace, column, type);
            row_begin(w);
            text_value(w, keyspace);
            text_value(w, name);
            text_value(w, column->name);
            text_value(w, "none");
            n = strlen(column->name);
            if (n > 63) n = 63;
            strcpy(bytes, "X'");
            for (k = 0; k < n; k++) sprintf(bytes + 2 + 2 * k, "%02x", (unsigned char)column->name[k]);
            strcat(bytes, "'");
            value(w, bytes);
            text_value(w, "static");
            value(w, "-1");
            text_value(w, type);
            row_end(w);
        }
    }
}

/* A CQL index of a collection's elements (cql.c's create_index): an index
 * of the expression CAST(cql_terms("col", mode) AS JSONB), mode 1 for
 * values, 2 keys, 3 entries, 4 added for composite elements. Its column's
 * name into column (room for 64), and the mode; 0 for another index. */
int db_cql_index_target(const db_table_t *t, const db_index_t *ix, char *column, int *mode)
{
    db_text_t expr, predicate;
    const char *at, *end;
    size_t n;
    if (!ix || ix->count != 1 || !db_index_hidden_part(t, ix->columns[0], &expr, &predicate) || predicate.size)
        return 0;
    at = expr.data;
    end = expr.data + expr.size;
    if ((size_t)(end - at) < 32 || strncmp(at, "CAST(cql_terms(\"", 16)) return 0;
    at += 16;
    for (n = 0; at < end && n < 63; at++) {
        if (*at == '"') {
            if (at + 1 < end && at[1] == '"') at++;
            else break;
        }
        column[n++] = *at;
    }
    column[n] = '\0';
    if (!n || at + 6 > end || strncmp(at, "\", ", 3) || at[3] < '1' || at[3] > '7') return 0;
    *mode = at[3] - '0';
    return !strncmp(at + 4, ") AS JSONB)", 11) && at + 15 == end;
}

static void put_name(db_sql_text_t *b, const char *name);

/* An index's target as Cassandra writes it: a column's name, keys(m),
 * values(c), entries(m) or full(f), names quoted as CQL quotes them, into
 * out (room for 140); 0 for an index CQL did not make. */
static int index_target(db_t *db, const db_table_t *t, const db_index_t *ix, const char *keyspace, char *out)
{
    static const char *const kinds[] = {"values(", "keys(", "entries("};
    char column[64], type[DB_CQL_TYPE_SIZE];
    const char *kind;
    const db_column_t *c;
    db_sql_text_t b;
    int mode;
    kind = NULL;
    if (db_cql_index_target(t, ix, column, &mode)) kind = kinds[(mode - 1) & 3];
    else {
        c = (const db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, ix->columns[0]);
        if (c->name[0] == '.') return 0;
        strcpy(column, c->name);
        db_cql_column_type(db, keyspace, c, type);
        if (!strncmp(type, "frozen<", 7) && (!strncmp(type + 7, "list<", 5) || !strncmp(type + 7, "set<", 4) ||
                                             !strncmp(type + 7, "map<", 4)))
            kind = "full(";
    }
    memset(&b, 0, sizeof(b));
    b.db = db;
    if (kind) db_sql_put(&b, kind);
    put_name(&b, column);
    if (kind) db_sql_put(&b, ")");
    if (b.failed || b.size >= 140) {
        db_free(db, b.data);
        return 0;
    }
    memcpy(out, b.data, b.size + 1);
    db_free(db, b.data);
    return 1;
}

/* A vector index's similarity, as Cassandra names it; NULL for cosine,
 * its default, an index's options leaving it out. */
static const char *similarity_name(int metric)
{
    return metric == DB_VECTOR_L2 ? "euclidean" : metric == DB_VECTOR_IP ? "dot_product" : NULL;
}

static void index_rows(db_t *db, row_writer_t *w, const db_table_t *t, const char *keyspace, const char *name)
{
    char internal[80];
    size_t i;
    sprintf(internal, "%.48s_partition_key", name);
    for (i = 0; i < ds_vec_size(&t->indexes); i++) {
        const db_index_t *ix;
        const char *index_name;
        const char *options[2];
        char target[80];
        ix = *(const db_index_t *const *)ds_vec_at((ds_vec_t *)&t->indexes, i);
        if (!ix->name || ix->count < 1) continue;
        index_name = db_bare_name(ix->name);
        if (!strcmp(index_name, internal) || index_name[0] == '.' || !index_target(db, t, ix, keyspace, target))
            continue;
        row_begin(w);
        text_value(w, keyspace);
        text_value(w, name);
        text_value(w, index_name);
        if (ix->options.method == DB_METHOD_HNSW) {
            /* A vector's: Cassandra 5's storage-attached index. */
            const char *sai[6];
            size_t n;
            n = 0;
            sai[n++] = "class_name";
            sai[n++] = "org.apache.cassandra.index.sai.StorageAttachedIndex";
            if (similarity_name(ix->options.metric)) {
                sai[n++] = "similarity_function";
                sai[n++] = similarity_name(ix->options.metric);
            }
            sai[n++] = "target";
            sai[n++] = target;
            text_value(w, "CUSTOM");
            map_value(w, sai, n / 2);
        } else {
            options[0] = "target";
            options[1] = target;
            text_value(w, "COMPOSITES");
            map_value(w, options, 1);
        }
        row_end(w);
    }
}

/* The node's rows: system.local's one. */
static void local_row(db_t *db, row_writer_t *w)
{
    static unsigned long started;
    char number[32], host[40], schema[40];
    if (!started) started = (unsigned long)time(NULL);
    row_begin(w);
    text_value(w, "local");
    text_value(w, "COMPLETED");
    text_value(w, "127.0.0.1");
    value(w, "7000");
    text_value(w, "dsadb");
    text_value(w, "3.4.5");
    text_value(w, "datacenter1");
    sprintf(number, "%lu", started & 0x7FFFFFFFUL);
    value(w, number);
    make_uuid(0x5d5adb00UL, 1UL, host);
    text_value(w, host);
    text_value(w, "127.0.0.1");
    value(w, "7000");
    text_value(w, "4");
    text_value(w, "org.apache.cassandra.dht.Murmur3Partitioner");
    text_value(w, "rack1");
    text_value(w, "4.0.11");
    text_value(w, "127.0.0.1");
    value(w, "9042");
    make_uuid(0x5c4e3a00UL, db->ddl_serial, schema);
    text_value(w, schema);
    value(w, "MULTISET['-9223372036854775808']");
    value(w, NULL);
    row_end(w);
}

db_status_t db_cql_system_rows(db_t *db, const db_cql_system_t *t, const char *only_keyspace, const char *only_table,
                               db_sql_text_t *out, int *empty)
{
    row_writer_t w;
    size_t i;
    w.out = out;
    w.t = t;
    w.rows = 0;
    w.column = 0;
    db_sql_put(out, "(VALUES ");
    if (t->which == T_LOCAL) local_row(db, &w);
    else if (t->which == T_KEYSPACES) keyspace_rows(db, &w);
    else if (t->which == T_TYPES) type_rows(db, &w);
    else if (t->which == T_FUNCTIONS || t->which == T_AGGREGATES)
        routine_rows(db, &w, t->which == T_AGGREGATES, only_keyspace, only_table);
    else if (t->which == T_TABLES || t->which == T_COLUMNS || t->which == T_INDEXES || t->which == T_VIEWS) {
        db_table_t **list;
        size_t count;
        count = 0;
        list = sorted_entries(db, 0, &count);
        for (i = 0; i < count; i++) {
            char keyspace[64], name[64];
            int view;
            split_key(list[i]->name, keyspace, name);
            if ((only_keyspace && strcmp(keyspace, only_keyspace)) || (only_table && strcmp(name, only_table)))
                continue;
            view = is_view(db, list[i]);
            if (t->which == T_TABLES) {
                if (!view) table_row(db, &w, list[i], keyspace, name);
            } else if (t->which == T_VIEWS) {
                if (view) view_row(db, &w, list[i], keyspace, name);
            } else if (t->which == T_COLUMNS) column_rows(db, &w, list[i], keyspace, name);
            else index_rows(db, &w, list[i], keyspace, name);
        }
        db_free(db, list);
    }
    *empty = !w.rows;
    if (!w.rows) {
        /* No rows: one of nulls, for the caller's WHERE to take away. */
        row_begin(&w);
        for (i = 0; i < t->count; i++) value(&w, NULL);
        row_end(&w);
    }
    db_sql_put(out, ") AS \"");
    db_sql_put(out, t->name);
    db_sql_put(out, "\"(");
    for (i = 0; i < t->count; i++) {
        if (i) db_sql_put(out, ", ");
        db_sql_put(out, "\"");
        db_sql_put(out, t->columns[i].name);
        db_sql_put(out, "\"");
    }
    db_sql_put(out, ")");
    return out->failed ? db_alloc_error(db) : DB_OK;
}

/* ---- DESCRIBE ------------------------------------------------------------ */

/* A name as CQL writes it: bare when lower case letters, digits and
 * underscores starting with a letter, quoted otherwise. */
void db_cql_put_name(db_sql_text_t *b, const char *name)
{
    put_name(b, name);
}

static void put_name(db_sql_text_t *b, const char *name)
{
    static const char *const reserved[] = {
        "add", "allow", "alter", "and", "apply", "asc", "authorize", "batch", "begin", "by", "columnfamily",
        "create", "delete", "desc", "describe", "drop", "entries", "execute", "from", "full", "grant", "if", "in",
        "index", "infinity", "insert", "into", "is", "keyspace", "limit", "materialized", "mbean", "mbeans",
        "modify", "nan", "norecursive", "not", "null", "of", "on", "or", "order", "primary", "rename", "replace",
        "revoke", "schema", "select", "set", "table", "to", "token", "truncate", "unlogged", "unset", "update",
        "use", "using", "view", "where", "with"
    };
    const char *p;
    size_t i;
    int bare;
    bare = name[0] >= 'a' && name[0] <= 'z';
    for (p = name; *p && bare; p++)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '_')) bare = 0;
    for (i = 0; bare && i < COUNT(reserved); i++)
        if (!strcmp(reserved[i], name)) bare = 0;
    if (bare) {
        db_sql_put(b, name);
        return;
    }
    db_sql_put(b, "\"");
    for (p = name; *p; p++) db_sql_add(b, *p == '"' ? "\"\"" : p, *p == '"' ? 2 : 1);
    db_sql_put(b, "\"");
}

static void keyspace_statement(db_sql_text_t *b, const char *keyspace)
{
    db_sql_put(b, "CREATE KEYSPACE ");
    put_name(b, keyspace);
    db_sql_put(b, " WITH replication = {'class': 'org.apache.cassandra.locator.SimpleStrategy', "
               "'replication_factor': '1'}  AND durable_writes = true;");
}

/* CREATE TABLE as Cassandra's DESCRIBE writes it: the partition key, the
 * clustering columns, then the others by name. */
static void table_statement(db_t *db, db_sql_text_t *b, const db_table_t *t, const char *keyspace,
                            const char *name)
{
    db_key_layout_t layout;
    size_t i, k, n, ns, first;
    const char **order;
    const db_column_t **columns;
    const db_table_t *st;
    db_key_layout(db, t, &layout);
    n = ds_vec_size(&t->columns);
    st = statics_of(db, t);
    ns = st ? ds_vec_size(&st->columns) : 0;
    order = (const char **)db_alloc(db, (n + ns + 1) * sizeof(*order));
    columns = (const db_column_t **)db_alloc(db, (n + ns + 1) * sizeof(*columns));
    if (!order || !columns) {
        db_free(db, order);
        db_free(db, columns);
        b->failed = 1;
        return;
    }
    db_sql_put(b, "CREATE TABLE ");
    put_name(b, keyspace);
    db_sql_put(b, ".");
    put_name(b, name);
    db_sql_put(b, " (\n");
    for (i = 0; i < layout.count; i++) {
        columns[i] = (const db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, layout.columns[i]);
        order[i] = columns[i]->name;
    }
    k = layout.count;
    /* The static columns by name, then the others by name. */
    for (i = 0; i < ns; i++) {
        const db_column_t *column;
        size_t j;
        column = (const db_column_t *)ds_vec_at((ds_vec_t *)&st->columns, i);
        if (db_hidden_column(column) || static_key(db, st, i)) continue;
        for (j = k; j > layout.count && strcmp(order[j - 1], column->name) > 0; j--) {
            order[j] = order[j - 1];
            columns[j] = columns[j - 1];
        }
        order[j] = column->name;
        columns[j] = column;
        k++;
    }
    first = k;
    for (i = 0; i < n; i++) {
        const db_column_t *column;
        size_t j;
        int key;
        column = (const db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, i);
        for (j = 0, key = 0; j < layout.count; j++)
            if (layout.columns[j] == i) key = 1;
        if (key || db_hidden_column(column)) continue;
        for (j = k; j > first && strcmp(order[j - 1], column->name) > 0; j--) {
            order[j] = order[j - 1];
            columns[j] = columns[j - 1];
        }
        order[j] = column->name;
        columns[j] = column;
        k++;
    }
    for (i = 0; i < k; i++) {
        char type[DB_CQL_TYPE_SIZE];
        db_cql_column_type(db, keyspace, columns[i], type);
        db_sql_put(b, "    ");
        put_name(b, order[i]);
        db_sql_put(b, " ");
        db_sql_put(b, type);
        if (i >= layout.count && i < first) db_sql_put(b, " static");
        if (layout.count == 1 && i == 0) db_sql_put(b, " PRIMARY KEY");
        db_sql_put(b, i + 1 < k || layout.count > 1 ? ",\n" : "\n");
    }
    if (layout.count > 1) {
        db_sql_put(b, "    PRIMARY KEY (");
        if (layout.partition > 1) db_sql_put(b, "(");
        for (i = 0; i < layout.count; i++) {
            if (i) db_sql_put(b, i == layout.partition && layout.partition > 1 ? "), " : ", ");
            put_name(b, order[i]);
        }
        if (layout.partition > 1 && layout.partition == layout.count) db_sql_put(b, ")");
        db_sql_put(b, ")\n");
    }
    db_sql_put(b, ")");
    if (layout.partition < layout.count) {
        db_sql_put(b, " WITH CLUSTERING ORDER BY (");
        for (i = layout.partition; i < layout.count; i++) {
            if (i > layout.partition) db_sql_put(b, ", ");
            put_name(b, order[i]);
            db_sql_put(b, layout.descending[i] ? " DESC" : " ASC");
        }
        db_sql_put(b, ")");
    }
    if (db_default_ttl(db, t) > 0) {
        char ttl[64];
        sprintf(ttl, "%s default_time_to_live = %ld", layout.partition < layout.count ? "\n    AND" : " WITH",
                db_default_ttl(db, t));
        db_sql_put(b, ttl);
    }
    db_sql_put(b, ";");
    db_free(db, order);
    db_free(db, columns);
}

/* CREATE TYPE as Cassandra's DESCRIBE writes it. */
static void type_statement(db_sql_text_t *b, const char *keyspace, const char *name, const char *fields)
{
    char field[64], type[DB_CQL_TYPE_SIZE];
    size_t k;
    db_sql_put(b, "CREATE TYPE ");
    put_name(b, keyspace);
    db_sql_put(b, ".");
    put_name(b, name);
    db_sql_put(b, " (\n");
    for (k = 0; udt_split(fields, k, field, type); k++) {
        if (k) db_sql_put(b, ",\n");
        db_sql_put(b, "    ");
        db_sql_put(b, field);
        db_sql_put(b, " ");
        db_sql_put(b, type);
    }
    db_sql_put(b, "\n);");
}

/* Whether a fields text names the user type name. */
static int names_type(const char *fields, const char *name)
{
    const char *at;
    size_t n;
    n = strlen(name);
    for (at = strstr(fields, name); at; at = strstr(at + 1, name))
        if ((at == fields || at[-1] == '<' || at[-1] == ' ' || at[-1] == ',') &&
            (!at[n] || at[n] == '>' || at[n] == ',' || at[n] == ' '))
            return 1;
    return 0;
}

static void text_row(row_writer_t *w, const char *a, const char *b, const char *c, const char *d);

/* The keyspace's user types' statements onto w, each after those its
 * fields use; only the one named when only is given. */
static void type_rows_of(db_t *db, row_writer_t *w, const char *keyspace, const char *only)
{
    db_table_t **list;
    char **fields;
    unsigned char *done;
    size_t count, i, k, left;
    int moved;
    list = sorted_types(db, &count);
    fields = (char **)db_alloc(db, (count + 1) * sizeof(char *));
    done = (unsigned char *)db_alloc(db, count + 1);
    if (!fields || !done) {
        w->out->failed = 1;
        db_free(db, list);
        db_free(db, fields);
        db_free(db, done);
        return;
    }
    left = 0;
    for (i = 0; i < count; i++) {
        char ks[64], name[64];
        type_key(list[i]->name, ks, name);
        done[i] = (unsigned char)(strcmp(ks, keyspace) || (only && strcmp(name, only)));
        fields[i] = done[i] ? NULL : udt_text(db, list[i]);
        if (!done[i]) left++;
    }
    for (moved = 1; left && moved;) {
        moved = 0;
        for (i = 0; i < count; i++) {
            char ks[64], name[64];
            db_sql_text_t text;
            if (done[i]) continue;
            for (k = 0; k < count; k++) {
                char other[64];
                if (k == i || done[k] || !fields[i]) continue;
                type_key(list[k]->name, ks, other);
                if (names_type(fields[i], other)) break;
            }
            if (k < count && left > 1) continue;
            type_key(list[i]->name, ks, name);
            memset(&text, 0, sizeof(text));
            text.db = db;
            type_statement(&text, ks, name, fields[i] ? fields[i] : "");
            text_row(w, ks, "type", name, text.data ? text.data : "");
            if (text.failed) w->out->failed = 1;
            db_free(db, text.data);
            done[i] = 1;
            left--;
            moved = 1;
        }
    }
    for (i = 0; i < count; i++) db_free(db, fields[i]);
    db_free(db, fields);
    db_free(db, done);
    db_free(db, list);
}

/* CREATE INDEX as Cassandra's DESCRIBE writes it; a vector's (custom) as
 * Cassandra 5's storage-attached index, its options those not its
 * defaults. */
static void index_statement(db_sql_text_t *b, const char *keyspace, const char *table, const char *index,
                            const char *target, int custom, const char *similarity)
{
    db_sql_put(b, custom ? "CREATE CUSTOM INDEX " : "CREATE INDEX ");
    put_name(b, index);
    db_sql_put(b, " ON ");
    put_name(b, keyspace);
    db_sql_put(b, ".");
    put_name(b, table);
    db_sql_put(b, " (");
    db_sql_put(b, target);
    db_sql_put(b, custom ? ") USING 'org.apache.cassandra.index.sai.StorageAttachedIndex'" : ")");
    if (similarity) {
        db_sql_put(b, " WITH OPTIONS = {'similarity_function': '");
        db_sql_put(b, similarity);
        db_sql_put(b, "'}");
    }
    db_sql_put(b, ";");
}

/* CREATE MATERIALIZED VIEW as Cassandra's DESCRIBE writes it. */
static void view_statement(db_t *db, db_sql_text_t *b, const db_table_t *t, const char *keyspace,
                           const char *name)
{
    db_key_layout_t layout;
    const db_table_t *base;
    db_text_t where_clause;
    char base_keyspace[64], base_name[64];
    size_t i, k;
    base = view_base(db, t, &where_clause);
    if (!base) return;
    split_key(base->name, base_keyspace, base_name);
    db_key_layout(db, t, &layout);
    db_sql_put(b, "CREATE MATERIALIZED VIEW ");
    put_name(b, keyspace);
    db_sql_put(b, ".");
    put_name(b, name);
    db_sql_put(b, " AS\n    SELECT ");
    if (all_columns(t, base)) db_sql_put(b, "*");
    else {
        for (i = k = 0; i < ds_vec_size(&t->columns); i++) {
            const db_column_t *column;
            column = (const db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, i);
            if (db_hidden_column(column)) continue;
            if (k++) db_sql_put(b, ", ");
            put_name(b, column->name);
        }
    }
    db_sql_put(b, "\n    FROM ");
    put_name(b, base_keyspace);
    db_sql_put(b, ".");
    put_name(b, base_name);
    db_sql_put(b, "\n    WHERE ");
    db_sql_add(b, where_clause.data, where_clause.size);
    db_sql_put(b, "\n    PRIMARY KEY (");
    if (layout.partition > 1) db_sql_put(b, "(");
    for (i = 0; i < layout.count; i++) {
        if (i) db_sql_put(b, i == layout.partition && layout.partition > 1 ? "), " : ", ");
        put_name(b, ((const db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, layout.columns[i]))->name);
    }
    if (layout.partition > 1 && layout.partition == layout.count) db_sql_put(b, ")");
    db_sql_put(b, ")");
    if (layout.partition < layout.count) {
        db_sql_put(b, "\n WITH CLUSTERING ORDER BY (");
        for (i = layout.partition; i < layout.count; i++) {
            if (i > layout.partition) db_sql_put(b, ", ");
            put_name(b, ((const db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, layout.columns[i]))->name);
            db_sql_put(b, layout.descending[i] ? " DESC" : " ASC");
        }
        db_sql_put(b, ")");
    }
    db_sql_put(b, ";");
}

/* A row of text values (NULL ones end the list early: those columns null). */
static void text_row(row_writer_t *w, const char *a, const char *b, const char *c, const char *d)
{
    const char *values[4];
    size_t i;
    values[0] = a;
    values[1] = b;
    values[2] = c;
    values[3] = d;
    row_begin(w);
    for (i = 0; i < w->t->count; i++) {
        if (values[i]) text_value(w, values[i]);
        else value(w, NULL);
    }
    row_end(w);
}

static const db_cql_system_column_t describe_columns[] = {
    {"keyspace_name", "text", 0}, {"type", "text", 0}, {"name", "text", 0}, {"create_statement", "text", 0}
};

static const db_cql_system_column_t cluster_columns[] = {
    {"cluster", "text", 0}, {"partitioner", "text", 0}, {"snitch", "text", 0}
};

static const db_cql_system_t describe_names = {"", "describe", describe_columns, 3, -1};
static const db_cql_system_t describe_statements = {"", "describe", describe_columns, 4, -1};
static const db_cql_system_t describe_cluster = {"", "describe", cluster_columns, 3, -1};

/* A view's statement onto w. */
static void view_rows(db_t *db, row_writer_t *w, const db_table_t *t, const char *keyspace, const char *name)
{
    db_sql_text_t text;
    memset(&text, 0, sizeof(text));
    text.db = db;
    view_statement(db, &text, t, keyspace, name);
    text_row(w, keyspace, "materialized_view", name, text.data ? text.data : "");
    if (text.failed) w->out->failed = 1;
    db_free(db, text.data);
}

/* A table's statements, its indexes' and its views', onto w (one index's
 * alone with only_index). */
static void table_rows(db_t *db, row_writer_t *w, const db_table_t *t, const char *keyspace, const char *name,
                       const char *only_index)
{
    db_sql_text_t text;
    char internal[80], target[140];
    size_t i, n;
    memset(&text, 0, sizeof(text));
    text.db = db;
    if (!only_index) {
        table_statement(db, &text, t, keyspace, name);
        text_row(w, keyspace, "table", name, text.data ? text.data : "");
    }
    sprintf(internal, "%.48s_partition_key", name);
    for (i = 0; i < ds_vec_size(&t->indexes); i++) {
        const db_index_t *ix;
        const char *index_name;
        ix = *(const db_index_t *const *)ds_vec_at((ds_vec_t *)&t->indexes, i);
        if (!ix->name || ix->count < 1) continue;
        index_name = db_bare_name(ix->name);
        if (!strcmp(index_name, internal) || index_name[0] == '.' || (only_index && strcmp(index_name, only_index)) ||
            !index_target(db, t, ix, keyspace, target)) continue;
        text.size = 0;
        index_statement(&text, keyspace, name, index_name, target,
                        ix->options.method == DB_METHOD_HNSW,
                        ix->options.method == DB_METHOD_HNSW ? similarity_name(ix->options.metric) : NULL);
        text_row(w, keyspace, "index", index_name, text.data ? text.data : "");
    }
    if (text.failed) w->out->failed = 1;
    db_free(db, text.data);
    n = only_index ? 0 : db_cql_view_count(db);
    for (i = 0; i < n; i++) {
        db_text_t view, base, where_clause;
        const char *key;
        db_table_t **found;
        char vkey[140], vks[64], vname[64];
        if (!db_cql_view_at(db, i, &view, &base, &where_clause) || base.size != strlen(t->name) ||
            memcmp(base.data, t->name, base.size) || view.size >= sizeof(vkey)) continue;
        memcpy(vkey, view.data, view.size);
        vkey[view.size] = '\0';
        key = vkey;
        found = (db_table_t **)ds_rh_map_get(&db->catalog, &key);
        if (!found) continue;
        split_key(vkey, vks, vname);
        view_rows(db, w, *found, vks, vname);
    }
}

db_status_t db_cql_describe(db_t *db, int kind, const char *keyspace, const char *name, db_sql_text_t *out,
                            const db_cql_system_t **shape, int *empty)
{
    row_writer_t w;
    db_table_t **list, **schemas;
    size_t count, schema_count, i;
    char message[200];
    int found;
    w.out = out;
    w.rows = 0;
    w.column = 0;
    *shape = kind == DB_CQL_DESCRIBE_CLUSTER ? &describe_cluster :
             kind == DB_CQL_DESCRIBE_KEYSPACES || kind == DB_CQL_DESCRIBE_TABLES || kind == DB_CQL_DESCRIBE_TYPES ||
             kind == DB_CQL_DESCRIBE_FUNCTIONS || kind == DB_CQL_DESCRIBE_AGGREGATES ||
             kind == DB_CQL_DESCRIBE_NOTHING ? &describe_names : &describe_statements;
    w.t = *shape;
    count = schema_count = 0;
    list = sorted_entries(db, 0, &count);
    schemas = sorted_entries(db, 1, &schema_count);
    found = 0;
    db_sql_put(out, "(VALUES ");
    if (kind == DB_CQL_DESCRIBE_CLUSTER) {
        text_row(&w, "dsadb", "org.apache.cassandra.dht.Murmur3Partitioner",
                 "org.apache.cassandra.locator.SimpleSnitch", NULL);
        found = 1;
    } else if (kind == DB_CQL_DESCRIBE_KEYSPACES || kind == DB_CQL_DESCRIBE_SCHEMA ||
               (kind == DB_CQL_DESCRIBE_KEYSPACE)) {
        /* public, then the schemas, by name. */
        size_t k;
        for (k = 0; k <= schema_count; k++) {
            char ks[64];
            size_t n;
            if (k == schema_count) strcpy(ks, "public");
            else {
                n = strlen(schemas[k]->name);
                if (!n || n > 64) continue;
                memcpy(ks, schemas[k]->name, n - 1);
                ks[n - 1] = '\0';
                if (!strcmp(ks, "public")) continue;
            }
            if (kind == DB_CQL_DESCRIBE_KEYSPACE && strcmp(ks, keyspace)) continue;
            found = 1;
            if (kind == DB_CQL_DESCRIBE_KEYSPACES) {
                text_row(&w, ks, "keyspace", ks, NULL);
                continue;
            }
            {
                db_sql_text_t text;
                memset(&text, 0, sizeof(text));
                text.db = db;
                keyspace_statement(&text, ks);
                text_row(&w, ks, "keyspace", ks, text.data ? text.data : "");
                if (text.failed) out->failed = 1;
                db_free(db, text.data);
            }
            type_rows_of(db, &w, ks, NULL);
            (void)describe_routines(db, &w, 0, ks, NULL, 1);
            (void)describe_routines(db, &w, 1, ks, NULL, 1);
            for (i = 0; i < count; i++) {
                char tks[64], tname[64];
                split_key(list[i]->name, tks, tname);
                if (!strcmp(tks, ks) && !is_view(db, list[i])) table_rows(db, &w, list[i], ks, tname, NULL);
            }
        }
        if (kind == DB_CQL_DESCRIBE_KEYSPACE && !found) {
            sprintf(message, "'%.60s' not found in keyspaces", keyspace);
            db_free(db, list);
            db_free(db, schemas);
            return db_fail_state(db, "42000", DB_SYNTAX, 0, message);
        }
    } else if (kind == DB_CQL_DESCRIBE_TYPES) {
        db_table_t **types;
        size_t type_count;
        found = 1;
        types = sorted_types(db, &type_count);
        for (i = 0; i < type_count; i++) {
            char tks[64], tname[64];
            type_key(types[i]->name, tks, tname);
            if (!keyspace || !strcmp(tks, keyspace)) text_row(&w, tks, "type", tname, NULL);
        }
        db_free(db, types);
    } else if (kind == DB_CQL_DESCRIBE_FUNCTIONS || kind == DB_CQL_DESCRIBE_AGGREGATES) {
        found = 1;
        (void)describe_routines(db, &w, kind == DB_CQL_DESCRIBE_AGGREGATES, keyspace, NULL, 0);
    } else if (kind == DB_CQL_DESCRIBE_FUNCTION || kind == DB_CQL_DESCRIBE_AGGREGATE) {
        if (!describe_routines(db, &w, kind == DB_CQL_DESCRIBE_AGGREGATE, keyspace, name, 1) && !out->failed) {
            sprintf(message, "User defined %s '%.60s.%.60s' not found",
                    kind == DB_CQL_DESCRIBE_AGGREGATE ? "aggregate" : "function", keyspace, name);
            db_free(db, list);
            db_free(db, schemas);
            return db_fail_state(db, "42000", DB_SYNTAX, 0, message);
        }
        found = 1;
    } else if (kind == DB_CQL_DESCRIBE_TYPE) {
        type_rows_of(db, &w, keyspace, name);
        if (!w.rows) {
            sprintf(message, "Type '%.60s.%.60s' not found", keyspace, name);
            db_free(db, list);
            db_free(db, schemas);
            return db_fail_state(db, "42000", DB_SYNTAX, 0, message);
        }
        found = 1;
    } else if (kind == DB_CQL_DESCRIBE_TABLES) {
        found = 1;
        for (i = 0; i < count; i++) {
            char tks[64], tname[64];
            split_key(list[i]->name, tks, tname);
            if ((!keyspace || !strcmp(tks, keyspace)) && !is_view(db, list[i])) text_row(&w, tks, "table", tname, NULL);
        }
    } else if (kind == DB_CQL_DESCRIBE_TABLE || kind == DB_CQL_DESCRIBE_INDEX || kind == DB_CQL_DESCRIBE_VIEW) {
        for (i = 0; i < count && !found; i++) {
            char tks[64], tname[64];
            split_key(list[i]->name, tks, tname);
            if (strcmp(tks, keyspace)) continue;
            if (kind == DB_CQL_DESCRIBE_TABLE || kind == DB_CQL_DESCRIBE_VIEW) {
                if (strcmp(tname, name)) continue;
                /* A view by either name; a table only as a table. */
                if (is_view(db, list[i])) view_rows(db, &w, list[i], tks, tname);
                else if (kind == DB_CQL_DESCRIBE_TABLE) table_rows(db, &w, list[i], tks, tname, NULL);
                else continue;
                found = 1;
            } else {
                size_t before;
                before = w.rows;
                table_rows(db, &w, list[i], tks, tname, name);
                found = w.rows > before;
            }
        }
        if (!found) {
            sprintf(message, kind == DB_CQL_DESCRIBE_TABLE ? "Table '%.60s.%.60s' not found" :
                    kind == DB_CQL_DESCRIBE_VIEW ? "Materialized view '%.60s.%.60s' not found" :
                    "Index '%.60s.%.60s' not found", keyspace, name);
            db_free(db, list);
            db_free(db, schemas);
            return db_fail_state(db, "42000", DB_SYNTAX, 0, message);
        }
    } else found = 1;
    db_free(db, list);
    db_free(db, schemas);
    *empty = !w.rows;
    if (!w.rows) {
        row_begin(&w);
        for (i = 0; i < w.t->count; i++) value(&w, NULL);
        row_end(&w);
    }
    db_sql_put(out, ") AS \"describe\"(");
    for (i = 0; i < w.t->count; i++) {
        if (i) db_sql_put(out, ", ");
        db_sql_put(out, "\"");
        db_sql_put(out, w.t->columns[i].name);
        db_sql_put(out, "\"");
    }
    db_sql_put(out, ")");
    return out->failed ? db_alloc_error(db) : DB_OK;
}
