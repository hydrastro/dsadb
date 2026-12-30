/* PostgreSQL's catalog: the relations psql's \d commands and drivers'
 * introspection read (pg_class, pg_attribute, pg_type, pg_index,
 * pg_constraint, pg_attrdef, pg_proc, pg_roles, ...), made from the
 * database's own catalog when a statement reads them, and the functions
 * over them (format_type, pg_get_indexdef, pg_get_constraintdef, ...).
 * Objects get stable oids from their names (FNV-1a, above PostgreSQL's
 * system oids, as pg_namespace and pg_stat_user_tables already give them);
 * built-in types, access methods, the owner (10) and the schemas
 * pg_catalog (11) and public (2200) keep PostgreSQL's own. */
#include "internal.h"
#include "pack.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- types ---------------------------------------------------------------- */

typedef struct pg_type {
    long oid;
    const char *name, *display;     /* typname; format_type's name. */
    int length;
    char category;
    long array, element;
} pg_type_t;

static const pg_type_t types[] = {
    {16, "bool", "boolean", 1, 'B', 1000, 0}, {17, "bytea", "bytea", -1, 'U', 1001, 0},
    {18, "char", "\"char\"", 1, 'Z', 1002, 0}, {19, "name", "name", 64, 'S', 1003, 0},
    {20, "int8", "bigint", 8, 'N', 1016, 0}, {21, "int2", "smallint", 2, 'N', 1005, 0},
    {22, "int2vector", "int2vector", -1, 'A', 1006, 21}, {23, "int4", "integer", 4, 'N', 1007, 0},
    {24, "regproc", "regproc", 4, 'N', 1008, 0}, {25, "text", "text", -1, 'S', 1009, 0},
    {26, "oid", "oid", 4, 'N', 1028, 0}, {30, "oidvector", "oidvector", -1, 'A', 1013, 26},
    {114, "json", "json", -1, 'U', 199, 0}, {650, "cidr", "cidr", -1, 'I', 651, 0},
    {700, "float4", "real", 4, 'N', 1021, 0}, {774, "macaddr8", "macaddr8", 8, 'U', 775, 0},
    {829, "macaddr", "macaddr", 6, 'U', 1040, 0}, {869, "inet", "inet", -1, 'I', 1041, 0},
    {701, "float8", "double precision", 8, 'N', 1022, 0}, {705, "unknown", "unknown", -2, 'X', 0, 0},
    {1042, "bpchar", "character", -1, 'S', 1014, 0}, {1043, "varchar", "character varying", -1, 'S', 1015, 0},
    {1082, "date", "date", 4, 'D', 1182, 0}, {1083, "time", "time without time zone", 8, 'D', 1183, 0},
    {1114, "timestamp", "timestamp without time zone", 8, 'D', 1115, 0},
    {1184, "timestamptz", "timestamp with time zone", 8, 'D', 1185, 0},
    {1186, "interval", "interval", 16, 'T', 1187, 0}, {1266, "timetz", "time with time zone", 12, 'D', 1270, 0},
    {1700, "numeric", "numeric", -1, 'N', 1231, 0}, {2205, "regclass", "regclass", 4, 'N', 2210, 0},
    {2206, "regtype", "regtype", 4, 'N', 2211, 0}, {2249, "record", "record", -1, 'P', 2287, 0},
    {2278, "void", "void", 4, 'P', 0, 0}, {2279, "trigger", "trigger", 4, 'P', 0, 0},
    {2950, "uuid", "uuid", 16, 'U', 2951, 0}, {3614, "tsvector", "tsvector", -1, 'U', 3643, 0},
    {3904, "int4range", "int4range", -1, 'R', 3905, 0}, {3906, "numrange", "numrange", -1, 'R', 3907, 0},
    {3908, "tsrange", "tsrange", -1, 'R', 3909, 0}, {3910, "tstzrange", "tstzrange", -1, 'R', 3911, 0},
    {3912, "daterange", "daterange", -1, 'R', 3913, 0}, {3926, "int8range", "int8range", -1, 'R', 3927, 0},
    {3615, "tsquery", "tsquery", -1, 'U', 3645, 0}, {3802, "jsonb", "jsonb", -1, 'U', 3807, 0},
    {4451, "int4multirange", "int4multirange", -1, 'R', 6150, 0},
    {4532, "nummultirange", "nummultirange", -1, 'R', 6151, 0},
    {4533, "tsmultirange", "tsmultirange", -1, 'R', 6152, 0},
    {4534, "tstzmultirange", "tstzmultirange", -1, 'R', 6153, 0},
    {4535, "datemultirange", "datemultirange", -1, 'R', 6155, 0},
    {4536, "int8multirange", "int8multirange", -1, 'R', 6157, 0},
    {4089, "regnamespace", "regnamespace", 4, 'N', 4090, 0},
    {199, "_json", NULL, -1, 'A', 0, 114}, {651, "_cidr", NULL, -1, 'A', 0, 650},
    {775, "_macaddr8", NULL, -1, 'A', 0, 774}, {1040, "_macaddr", NULL, -1, 'A', 0, 829},
    {1041, "_inet", NULL, -1, 'A', 0, 869}, {1000, "_bool", NULL, -1, 'A', 0, 16},
    {1001, "_bytea", NULL, -1, 'A', 0, 17}, {1002, "_char", NULL, -1, 'A', 0, 18},
    {1003, "_name", NULL, -1, 'A', 0, 19}, {1005, "_int2", NULL, -1, 'A', 0, 21},
    {1007, "_int4", NULL, -1, 'A', 0, 23}, {1009, "_text", NULL, -1, 'A', 0, 25},
    {1014, "_bpchar", NULL, -1, 'A', 0, 1042}, {1015, "_varchar", NULL, -1, 'A', 0, 1043},
    {1016, "_int8", NULL, -1, 'A', 0, 20}, {1021, "_float4", NULL, -1, 'A', 0, 700},
    {1022, "_float8", NULL, -1, 'A', 0, 701}, {1028, "_oid", NULL, -1, 'A', 0, 26},
    {1115, "_timestamp", NULL, -1, 'A', 0, 1114}, {1182, "_date", NULL, -1, 'A', 0, 1082},
    {1183, "_time", NULL, -1, 'A', 0, 1083}, {1185, "_timestamptz", NULL, -1, 'A', 0, 1184},
    {1187, "_interval", NULL, -1, 'A', 0, 1186}, {1231, "_numeric", NULL, -1, 'A', 0, 1700},
    {1270, "_timetz", NULL, -1, 'A', 0, 1266}, {2951, "_uuid", NULL, -1, 'A', 0, 2950},
    {3807, "_jsonb", NULL, -1, 'A', 0, 3802}, {3905, "_int4range", NULL, -1, 'A', 0, 3904},
    {3907, "_numrange", NULL, -1, 'A', 0, 3906}, {3909, "_tsrange", NULL, -1, 'A', 0, 3908},
    {3911, "_tstzrange", NULL, -1, 'A', 0, 3910}, {3913, "_daterange", NULL, -1, 'A', 0, 3912},
    {3927, "_int8range", NULL, -1, 'A', 0, 3926}, {6150, "_int4multirange", NULL, -1, 'A', 0, 4451},
    {6151, "_nummultirange", NULL, -1, 'A', 0, 4532}, {6152, "_tsmultirange", NULL, -1, 'A', 0, 4533},
    {6153, "_tstzmultirange", NULL, -1, 'A', 0, 4534}, {6155, "_datemultirange", NULL, -1, 'A', 0, 4535},
    {6157, "_int8multirange", NULL, -1, 'A', 0, 4536}
};

/* A multirange's entry: a range category's, typtype m. */
#define MULTIRANGE_TYPE(t) ((t)->category == 'R' && (t)->oid >= 4451 && (t)->oid <= 4536)
#define TYPE_COUNT (sizeof(types) / sizeof(types[0]))

/* A type's input and output functions, by PostgreSQL's names: array_in
 * for arrays, name_in for the types whose functions have an underscore,
 * namein for the rest (int4in, textin). */
static void type_io(const pg_type_t *t, char in[80], char out[80])
{
    static const char *const underscored[] = {
        "json", "date", "time", "timestamp", "timestamptz", "interval", "timetz", "numeric", "record", "void",
        "trigger", "uuid", "jsonb", "inet", "cidr", "macaddr", "macaddr8"
    };
    size_t i;
    if (t->name[0] == '_') {
        strcpy(in, "array_in");
        strcpy(out, "array_out");
        return;
    }
    if (t->category == 'R') {
        strcpy(in, MULTIRANGE_TYPE(t) ? "multirange_in" : "range_in");
        strcpy(out, MULTIRANGE_TYPE(t) ? "multirange_out" : "range_out");
        return;
    }
    for (i = 0; i < sizeof(underscored) / sizeof(underscored[0]); i++)
        if (!strcmp(t->name, underscored[i])) {
            sprintf(in, "%.60s_in", t->name);
            sprintf(out, "%.60s_out", t->name);
            return;
        }
    sprintf(in, "%.60sin", t->name);
    sprintf(out, "%.60sout", t->name);
}

static const pg_type_t *type_of(long oid)
{
    size_t i;
    for (i = 0; i < TYPE_COUNT; i++)
        if (types[i].oid == oid) return &types[i];
    return NULL;
}

unsigned long db_column_pg_type(db_stmt_t *stmt, size_t column, int *size, long *typmod)
{
    db_column_t c;
    int type, bigint;
    long oid;
    *typmod = -1;
    *size = -1;
    type = (int)db_column_type(stmt, column);
    if (type == DB_RECORD) {
        /* A composite type's value: its oid; an anonymous one record's. */
        db_result_wire(stmt, column, &c, &bigint);
        return c.domain ? (unsigned long)db_pg_name_oid(c.domain) : 2249UL;
    }
    if (type == DB_ARRAY + DB_TEXT || type == DB_ARRAY + DB_INTEGER) {
        /* An array of uuids, addresses or SMALLINTs: PostgreSQL's array
         * type of them. */
        db_result_wire(stmt, column, &c, &bigint);
        if ((int)c.type != type || (!c.pg_type && !c.smallint)) return 0;
        c.domain = NULL;
        return (unsigned long)db_pg_type_oid(&c, typmod);
    }
    if (type != DB_INTEGER && type != DB_TEXT && type != DB_DECIMAL) return 0;
    db_result_wire(stmt, column, &c, &bigint);
    if ((int)c.type != type) return 0;
    c.domain = NULL;
    if (bigint) {
        *size = 8;
        return 20;
    }
    oid = db_pg_type_oid(&c, typmod);
    *size = oid == 21 ? 2 : oid == 23 ? 4 : -1;
    return (unsigned long)oid;
}

/* A column's type oid and typmod, as PostgreSQL's catalog gives them. */
long db_pg_type_oid(const db_column_t *c, long *typmod)
{
    int base;
    long oid;
    *typmod = -1;
    base = db_is_collection(c->type) ? db_element_type(c->type) : c->type;
    switch (base) {
    case DB_INTEGER: oid = c->smallint ? 21 : 23; break;
    case DB_BIGINT: oid = 20; break;
    case DB_BOOLEAN: oid = 16; break;
    case DB_TEXT:
        if (c->pg_type) {
            static const long oids[DB_PG_TYPES] = {25, 2950, 114, 869, 650, 829, 774, 3904, 3926, 3906, 3912,
                                                   3908, 3910, 4451, 4536, 4532, 4535, 4533, 4534};
            oid = c->pg_type < DB_PG_TYPES ? oids[c->pg_type] : 25;
        } else if (c->fixed_char) {
            oid = 1042;
            if (c->char_limit > 0) *typmod = c->char_limit + 4;
        } else if (c->char_limit) {
            oid = 1043;
            if (c->char_limit > 0) *typmod = c->char_limit + 4;
        } else oid = 25;
        break;
    case DB_DECIMAL:
        oid = 1700;
        if (c->precision) *typmod = (((long)c->precision << 16) | c->scale) + 4;
        break;
    case DB_DOUBLE: oid = 701; break;
    case DB_DATE: oid = 1082; break;
    case DB_TIME: oid = 1083; break;
    case DB_TIME_TZ: oid = 1266; break;
    case DB_TIMESTAMP: oid = 1114; break;
    case DB_TIMESTAMP_TZ: oid = 1184; break;
    case DB_INTERVAL_YM: case DB_INTERVAL_DT: case DB_INTERVAL: oid = 1186; break;
    case DB_BINARY: oid = 17; break;
    case DB_JSONB: oid = 3802; break;
    case DB_RECORD: oid = 2249; break;
    default: oid = 25; break;
    }
    if (c->domain && !db_is_collection(c->type)) return db_pg_name_oid(c->domain);
    if (db_is_collection(c->type)) {
        const pg_type_t *t;
        t = type_of(oid);
        return t && t->array ? t->array : 1009;
    }
    return oid;
}

const char *db_pg_udt_name(const db_column_t *c)
{
    db_column_t base;
    const pg_type_t *t;
    long typmod;
    base = *c;
    base.domain = NULL;
    t = type_of(db_pg_type_oid(&base, &typmod));
    return t ? t->name : "text";
}

/* format_type(oid, typmod): its name with its modifiers. A domain's or an
 * enumerated type's is its name. */
static void format_type(db_t *db, long oid, long typmod, char *out)
{
    const pg_type_t *t;
    size_t cursor;
    const void *key;
    void *entry;
    t = type_of(oid);
    if (t && t->element && t->category == 'A' && !t->display) {
        format_type(db, t->element, typmod, out);
        strcat(out, "[]");
        return;
    }
    if (t) {
        strcpy(out, t->display);
        if (typmod >= 4 && (oid == 1042 || oid == 1043)) sprintf(out + strlen(out), "(%ld)", typmod - 4);
        else if (typmod >= 4 && oid == 1700)
            sprintf(out + strlen(out), "(%ld,%ld)", ((typmod - 4) >> 16) & 0xFFFF, (typmod - 4) & 0xFFFF);
        return;
    }
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &entry)) {
        db_table_t *d;
        d = *(db_table_t **)entry;
        if (db_is_domain(d) && db_pg_name_oid(d->name) == oid) {
            strcpy(out, db_bare_name(d->name));
            return;
        }
    }
    strcpy(out, "???");
}

/* ---- oids ------------------------------------------------------------------ */

/* FNV-1a over a, a tag byte, and b: an object that lives in a table. */
static long tagged_oid(const char *a, int tag, const char *b)
{
    unsigned long h;
    h = 2166136261UL;
    while (*a) {
        h ^= (unsigned char)*a++;
        h = (h * 16777619UL) & 0xFFFFFFFFUL;
    }
    h ^= (unsigned char)tag;
    h = (h * 16777619UL) & 0xFFFFFFFFUL;
    while (*b) {
        h ^= (unsigned char)*b++;
        h = (h * 16777619UL) & 0xFFFFFFFFUL;
    }
    return (long)(16384 + h % 2000000000UL);
}

static long namespace_oid(const char *key)
{
    char schema[70];
    size_t n;
    n = db_schema_length(key);
    if (!n || n > 63) return 2200;
    memcpy(schema, key, n);
    schema[n] = '.';
    schema[n + 1] = '\0';
    return db_pg_name_oid(schema);
}

long db_pg_role_oid(const char *name)
{
    if (!name || !strcmp(name, "dsadb")) return 10;
    return tagged_oid("role", 3, name);
}

/* ---- relations ------------------------------------------------------------ */

/* Tables, views, sequences and indexes of the catalog as pg_class lists
 * them: one at a time (relation_next). An index is a unique constraint's
 * or index's, a CREATE INDEX's, or an INTEGER primary key's. */
typedef struct relation {
    db_table_t *table;
    char kind;                      /* r v m f S p, or i for an index. */
    long oid;
    /* An index: */
    const char *index_name;
    char pk_name[72];
    int unique, primary, constraint;
    size_t count;
    const size_t *columns;
    size_t single;                  /* An INTEGER primary key's column. */
    db_text_t expression, predicate;
    size_t expression_at;          /* The one expression key, if present. */
    int nulls_not_distinct;
    const size_t *include;          /* INCLUDE columns, after the key's (pg_index's indnatts). */
    size_t include_count;
    long table_oid;
    const db_index_t *ix;           /* A secondary index's own: its method and structures. */
    const db_unique_t *u;           /* A UNIQUE index's or key's own. */
    /* An identity column's sequence (kind S, table its owner): its key. */
    int identity;
    char sequence[160];
} relation_t;

typedef struct walk {
    size_t cursor, step;
    db_table_t *table;
} walk_t;

static int listed(db_t *db, db_table_t *t)
{
    if (db_history_name(t->name) || t->name[0] == '.') return 0;
    if (t->temporary && !strncmp(t->name, "dsadb cursor ", 13)) return 0;
    if (db_is_schema(t) || db_is_function(t) || db_is_trigger(t) || db_is_assertion(t) ||
        (db_is_domain(t) && !db_is_composite(t)) || db_is_module(t) || t->info)
        return 0;
    return db_auth_visible(db, t);
}

static char table_kind(db_t *db, db_table_t *t)
{
    if (db_is_composite(t)) return 'c';
    if (t->sequence) return 'S';
    if (t->view_text) return 'v';
    if (!t->temporary && db_is_matview(db, t->name)) return 'm';
    if (!t->temporary && db_is_foreign_table(db, t->name)) return 'f';
    return 'r';
}

static size_t index_count(const db_table_t *t)
{
    return (t->primary != DB_NONE ? 1 : 0) + ds_vec_size((ds_vec_t *)&t->uniques) +
           ds_vec_size((ds_vec_t *)&t->indexes);
}

/* The k-th index of t into r. */
static void index_at(db_table_t *t, size_t k, relation_t *r)
{
    size_t i;
    memset(r, 0, sizeof(*r));
    r->expression_at = DB_NONE;
    r->table = t;
    r->kind = 'i';
    r->table_oid = db_pg_name_oid(t->name);
    if (t->primary != DB_NONE) {
        if (!k) {
            db_primary_name(t, r->pk_name);
            r->index_name = r->pk_name;
            r->unique = r->primary = r->constraint = 1;
            r->single = t->primary;
            r->columns = &r->single;
            r->count = 1;
            r->oid = tagged_oid(t->name, 1, r->index_name);
            return;
        }
        k--;
    }
    if (k < ds_vec_size(&t->uniques)) {
        db_unique_t *u;
        u = *(db_unique_t **)ds_vec_at(&t->uniques, k);
        r->u = u;
        r->index_name = u->name;
        r->unique = !u->exclusion;
        r->primary = u->primary;
        r->constraint = !u->index;
        r->columns = u->columns;
        r->count = u->count;
        r->nulls_not_distinct = u->nulls_not_distinct;
        r->include = u->include;
        r->include_count = u->include_count;
    } else {
        db_index_t *ix;
        ix = *(db_index_t **)ds_vec_at(&t->indexes, k - ds_vec_size(&t->uniques));
        r->index_name = ix->name;
        r->columns = ix->columns;
        r->count = ix->count;
        r->ix = ix;
    }
    /* A hidden expression occupies its logical key position. A hidden
     * predicate alone is an extra, trailing physical key. */
    for (i = 0; i < r->count && ds_vec_size(&t->generated); i++) {
        if (!db_hidden_column((db_column_t *)ds_vec_at(&t->columns, r->columns[i]))) continue;
        if (db_index_hidden_part(t, r->columns[i], &r->expression, &r->predicate)) r->expression_at = i;
        else r->count--;
        break;
    }
    r->oid = tagged_oid(t->name, 1, r->index_name);
}

/* A relation's catalog key: a table's, an index's bare name, an
 * identity sequence's. */
static const char *relation_key(const relation_t *r)
{
    return r->kind == 'i' ? r->index_name : r->identity ? r->sequence : r->table->name;
}

static int relation_next(db_t *db, walk_t *w, relation_t *r)
{
    const void *key;
    void *entry;
    for (;;) {
        if (w->table && w->step < index_count(w->table)) {
            index_at(w->table, w->step++, r);
            return 1;
        }
        if (w->table && w->step == index_count(w->table) && w->table->identity) {
            /* Its identity's sequence, as PostgreSQL lists one. */
            w->step++;
            memset(r, 0, sizeof(*r));
            r->table = w->table;
            r->kind = 'S';
            r->identity = 1;
            db_identity_sequence_name(db, w->table, r->sequence, sizeof(r->sequence));
            r->oid = db_pg_name_oid(r->sequence);
            r->table_oid = db_pg_name_oid(w->table->name);
            if (r->sequence[0]) return 1;
        }
        w->table = NULL;
        if (!ds_rh_map_next(&db->catalog, &w->cursor, &key, &entry)) return 0;
        if (!listed(db, *(db_table_t **)entry)) continue;
        memset(r, 0, sizeof(*r));
        r->table = *(db_table_t **)entry;
        r->kind = table_kind(db, r->table);
        r->oid = db_pg_name_oid(r->table->name);
        /* A composite type's relation: its fields as columns. */
        if (r->kind == 'c' && !(r->table = db_composite_shape(db, r->table->name))) continue;
        if (r->kind == 'r' || r->kind == 'm' || r->kind == 'f') {
            w->table = r->table;
            w->step = 0;
        }
        return 1;
    }
}

/* An index REPLICA IDENTITY USING INDEX names (pg_index.indisreplident). */
static int identity_index(db_t *db, const relation_t *r)
{
    size_t key[DB_MAX_COLUMNS], keys;
    char index[128];
    if (r->kind != 'i' || !r->index_name || db_replica_identity(db, r->table, key, &keys, index) != 'i') return 0;
    return !strcmp(db_bare_name(r->index_name), index);
}

static int relation_by_oid(db_t *db, long oid, relation_t *r)
{
    walk_t w;
    memset(&w, 0, sizeof(w));
    while (relation_next(db, &w, r))
        if (r->oid == oid) return 1;
    return 0;
}

static size_t visible_count(const db_table_t *t)
{
    size_t i, n;
    for (i = n = 0; i < ds_vec_size((ds_vec_t *)&t->columns); i++)
        n += !db_hidden_column((db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, i));
    return n;
}

/* attnum: the column's position among the visible ones, from 1. */
static long attnum(const db_table_t *t, size_t column)
{
    size_t i, n;
    for (i = n = 0; i < column; i++) n += !db_hidden_column((db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, i));
    return (long)n + 1;
}

static const char *column_name(const db_table_t *t, size_t column)
{
    return ((db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, column))->name;
}

/* "name" quoted when PostgreSQL would quote it. */
static void put_ident(char *out, const char *name)
{
    const char *c;
    int plain;
    plain = (*name >= 'a' && *name <= 'z') || *name == '_';
    for (c = name; *c && plain; c++)
        if (!((*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') || *c == '_')) plain = 0;
    out += strlen(out);
    if (plain) {
        strcpy(out, name);
        return;
    }
    *out++ = '"';
    for (c = name; *c; c++) {
        if (*c == '"') *out++ = '"';
        *out++ = *c;
    }
    *out++ = '"';
    *out = '\0';
}

/* A relation's name as regclass writes it: schema-qualified outside public. */
static void qualified(const char *key, char *out)
{
    size_t n;
    out[0] = '\0';
    n = db_schema_length(key);
    if (n && n < 64) {
        char schema[64];
        memcpy(schema, key, n);
        schema[n] = '\0';
        put_ident(out, schema);
        strcat(out, ".");
    }
    put_ident(out, db_bare_name(key));
}

static void column_list(const db_table_t *t, const size_t *columns, size_t count, char *out)
{
    size_t i;
    strcat(out, "(");
    for (i = 0; i < count; i++) {
        if (i) strcat(out, ", ");
        put_ident(out, column_name(t, columns[i]));
    }
    strcat(out, ")");
}

/* An index's access method as PostgreSQL names it (rtree is GiST's old
 * name), and its pg_am oid. */
static int relation_method(const relation_t *r)
{
    if (r->u && r->u->exclusion > 0 && r->u->exclusion <= DB_METHODS) return r->u->exclusion - 1;
    return r->ix ? r->ix->options.method : DB_METHOD_BTREE;
}

static const char *method_name(const relation_t *r)
{
    int method;
    method = relation_method(r);
    return method == DB_METHOD_RTREE ? "gist" : db_index_method_name(method);
}

static long method_oid(const relation_t *r)
{
    static const long oids[DB_METHODS] = {403, 405, 783, 2742, 3580, 4000, 16380, 16381, 783};
    return oids[relation_method(r)];
}

/* An index's " INCLUDE (columns)", as pg_get_indexdef writes it. */
static void include_text(db_sql_text_t *b, const relation_t *r)
{
    char name[320];
    size_t i;
    if (!r->include_count) return;
    db_sql_put(b, " INCLUDE (");
    for (i = 0; i < r->include_count; i++) {
        if (i) db_sql_put(b, ", ");
        name[0] = '\0';
        put_ident(name, column_name(r->table, r->include[i]));
        db_sql_put(b, name);
    }
    db_sql_put(b, ")");
}

/* Preserve the parts as written even for long expressions. */
static db_status_t index_definition(db_t *db, const relation_t *r, char **out)
{
    size_t i;
    char *parts, name[320];
    db_sql_text_t b;
    db_status_t status;
    *out = NULL;
    parts = NULL;
    if (r->expression.data || r->predicate.data) {
        status = db_index_expression_text(db, r->index_name, &parts);
        if (status != DB_OK) { db_free(db, parts); return status; }
    }
    memset(&b, 0, sizeof(b));
    b.db = db;
    db_sql_put(&b, r->unique ? "CREATE UNIQUE INDEX " : "CREATE INDEX ");
    name[0] = '\0';
    put_ident(name, r->index_name);
    db_sql_put(&b, name);
    db_sql_put(&b, " ON ");
    qualified(r->table->name, name);
    db_sql_put(&b, name);
    db_sql_put(&b, " USING ");
    db_sql_put(&b, method_name(r));
    db_sql_put(&b, " ");
    if (parts) db_sql_put(&b, parts);
    else {
        db_sql_put(&b, "(");
        for (i = 0; i < r->count; i++) {
            if (i) db_sql_put(&b, ", ");
            if (i == r->expression_at) db_sql_add(&b, r->expression.data, r->expression.size);
            else {
                name[0] = '\0';
                put_ident(name, column_name(r->table, r->columns[i]));
                db_sql_put(&b, name);
            }
        }
        if (r->ix && r->count == 1 && db_vector_metric_name(r->ix->options.metric)) {
            db_sql_put(&b, " ");
            db_sql_put(&b, db_vector_metric_name(r->ix->options.metric));
        }
        db_sql_put(&b, ")");
        include_text(&b, r);
        if (r->predicate.data) {
            db_sql_put(&b, " WHERE ");
            db_sql_add(&b, r->predicate.data, r->predicate.size);
        }
    }
    if (parts) include_text(&b, r);
    db_free(db, parts);
    if (r->nulls_not_distinct) db_sql_put(&b, " NULLS NOT DISTINCT");
    if (r->ix) {
        char with[200];
        db_index_with_text(&r->ix->options, with, sizeof(with));
        if (with[0]) {
            db_sql_put(&b, " ");
            db_sql_put(&b, with);
        }
    }
    if (b.failed) { db_free(db, b.data); return db_alloc_error(db); }
    *out = b.data;
    return DB_OK;
}

/* ---- constraints ----------------------------------------------------------- */

typedef struct constraint {
    db_table_t *table;
    char type;                      /* p u f c */
    long oid;
    const char *name;
    char pk_name[72];
    relation_t index;               /* p, u: its index. */
    db_foreign_key_t *fk;
    db_check_t *check;
} constraint_t;

/* The k-th constraint of t: its indexes' (primary and unique ones), its
 * foreign keys, its checks. 0 past the end. */
static int constraint_at(db_table_t *t, size_t k, constraint_t *c)
{
    size_t i, n;
    memset(c, 0, sizeof(*c));
    c->table = t;
    n = index_count(t);
    for (i = 0; i < n; i++) {
        index_at(t, i, &c->index);
        if (!c->index.constraint) continue;
        if (k--) continue;
        c->type = c->index.primary ? 'p' : c->index.u && c->index.u->exclusion ? 'x' : 'u';
        c->name = c->index.index_name;
        c->oid = tagged_oid(t->name, 2, c->name);
        return 1;
    }
    if (k < ds_vec_size(&t->foreign_keys)) {
        c->fk = *(db_foreign_key_t **)ds_vec_at(&t->foreign_keys, k);
        c->type = 'f';
        c->name = c->fk->name;
        c->oid = tagged_oid(t->name, 2, c->name);
        return 1;
    }
    k -= ds_vec_size(&t->foreign_keys);
    if (k < ds_vec_size(&t->checks)) {
        c->check = (db_check_t *)ds_vec_at(&t->checks, k);
        c->type = 'c';
        c->name = c->check->name;
        c->oid = tagged_oid(t->name, 2, c->name);
        return 1;
    }
    return 0;
}

static const char *rule_text(int rule)
{
    switch (rule) {
    case REF_CASCADE: return " CASCADE";
    case REF_SET_NULL: return " SET NULL";
    case REF_SET_DEFAULT: return " SET DEFAULT";
    case REF_RESTRICT: return " RESTRICT";
    default: return NULL;
    }
}

static char rule_code(int rule)
{
    switch (rule) {
    case REF_CASCADE: return 'c';
    case REF_SET_NULL: return 'n';
    case REF_SET_DEFAULT: return 'd';
    case REF_RESTRICT: return 'r';
    default: return 'a';
    }
}

/* A column list's last item: ", PERIOD p)" for a temporal foreign key, or
 * ", p WITHOUT OVERLAPS)" for its key (PostgreSQL 18's spellings). */
static void period_suffix(char *out, const char *period, const char *after)
{
    out[strlen(out) - 1] = '\0';
    strcat(out, after ? ", " : ", PERIOD ");
    put_ident(out, period);
    strcat(out, after ? after : ")");
}

/* An EXCLUDE constraint's: EXCLUDE USING method (column WITH op, ...)
 * with its INCLUDE columns. */
static void exclusion_definition(const constraint_t *c, char *out)
{
    static const char *const ops[] = {"", "=", "<>", "&&", "-|-"};
    const db_unique_t *u;
    size_t j;
    u = c->index.u;
    strcpy(out, "EXCLUDE USING ");
    strcat(out, method_name(&c->index));
    strcat(out, " (");
    for (j = 0; j < u->count; j++) {
        if (j) strcat(out, ", ");
        put_ident(out, column_name(c->table, u->columns[j]));
        strcat(out, " WITH ");
        strcat(out, ops[u->exclude[j] <= DB_EXCLUDE_ADJACENT ? u->exclude[j] : 0]);
    }
    strcat(out, ")");
    if (c->index.include_count) {
        strcat(out, " INCLUDE ");
        column_list(c->table, c->index.include, c->index.include_count, out);
    }
}

/* pg_get_constraintdef's text; out has room for 1,000 bytes. */
static void constraint_definition(const constraint_t *c, char *out, size_t capacity)
{
    out[0] = '\0';
    if (c->type == 'x') exclusion_definition(c, out);
    else if (c->type == 'p' || c->type == 'u') {
        strcpy(out, c->type == 'p' ? "PRIMARY KEY " : "UNIQUE ");
        if (c->index.nulls_not_distinct) strcpy(out, "UNIQUE NULLS NOT DISTINCT ");
        column_list(c->table, c->index.columns, c->index.count, out);
        if (c->index.u && c->index.u->overlaps && c->table->period_name)
            period_suffix(out, c->table->period_name, " WITHOUT OVERLAPS)");
        if (c->index.include_count) {
            strcat(out, " INCLUDE ");
            column_list(c->table, c->index.include, c->index.include_count, out);
        }
        if (c->index.u && c->index.u->deferrable)
            strcat(out, c->index.u->initially_deferred ? " DEFERRABLE INITIALLY DEFERRED" : " DEFERRABLE");
    } else if (c->type == 'f') {
        const db_foreign_key_t *fk;
        const char *rule;
        fk = c->fk;
        strcpy(out, "FOREIGN KEY ");
        column_list(c->table, fk->columns, fk->count, out);
        if (fk->temporal && c->table->period_name) period_suffix(out, c->table->period_name, NULL);
        strcat(out, " REFERENCES ");
        if (fk->parent) {
            qualified(fk->parent->name, out + strlen(out));
            column_list(fk->parent, fk->parent_columns, fk->count, out);
            if (fk->temporal && fk->parent->period_name) period_suffix(out, fk->parent->period_name, NULL);
        } else if (fk->parent_name) put_ident(out, fk->parent_name);
        if (fk->match_full) strcat(out, " MATCH FULL");
        rule = rule_text(fk->on_update);
        if (rule) {
            strcat(out, " ON UPDATE");
            strcat(out, rule);
        }
        rule = rule_text(fk->on_delete);
        if (rule) {
            strcat(out, " ON DELETE");
            strcat(out, rule);
        }
        if (fk->deferrable) strcat(out, fk->initially_deferred ? " DEFERRABLE INITIALLY DEFERRED" : " DEFERRABLE");
    } else if (c->type == 'c') {
        const char *condition;
        size_t room;
        condition = db_check_condition(c->check->text);
        room = capacity - 16;
        strcpy(out, "CHECK (");
        strncat(out, condition, room - strlen(out));
        strcat(out, ")");
        if (!db_check_enforced(c->check->text)) strcat(out, " NOT VALID");
    }
}

static int constraint_by_oid(db_t *db, long oid, constraint_t *c)
{
    walk_t w;
    relation_t r;
    size_t k;
    memset(&w, 0, sizeof(w));
    while (relation_next(db, &w, &r)) {
        if (r.kind != 'r' && r.kind != 'f' && r.kind != 'm') continue;
        for (k = 0; constraint_at(r.table, k, c); k++)
            if (c->oid == oid) return 1;
    }
    return 0;
}

/* ---- the relations' fields -------------------------------------------- */

#define I DB_INTEGER
#define T DB_TEXT
#define B DB_BOOLEAN
#define L DB_BIGINT
#define D DB_DOUBLE
#define IA (DB_ARRAY + DB_INTEGER)
#define TA (DB_ARRAY + DB_TEXT)

static const db_info_field_t pg_class[] = {
    {"oid", I}, {"relname", T}, {"relnamespace", I}, {"reltype", I}, {"reloftype", I}, {"relowner", I},
    {"relam", I}, {"relfilenode", I}, {"reltablespace", I}, {"relpages", I}, {"reltuples", D},
    {"relallvisible", I}, {"reltoastrelid", I}, {"relhasindex", B}, {"relisshared", B}, {"relpersistence", T},
    {"relkind", T}, {"relnatts", I}, {"relchecks", I}, {"relhasrules", B}, {"relhastriggers", B},
    {"relhassubclass", B}, {"relrowsecurity", B}, {"relforcerowsecurity", B}, {"relispopulated", B},
    {"relreplident", T}, {"relispartition", B}, {"relrewrite", I}, {"relfrozenxid", I}, {"relminmxid", I},
    {"relacl", TA}, {"reloptions", TA}, {"relpartbound", T}
};
static const db_info_field_t pg_attribute[] = {
    {"attrelid", I}, {"attname", T}, {"atttypid", I}, {"attstattarget", I}, {"attlen", I}, {"attnum", I},
    {"attndims", I}, {"attcacheoff", I}, {"atttypmod", I}, {"attbyval", B}, {"attalign", T}, {"attstorage", T},
    {"attcompression", T}, {"attnotnull", B}, {"atthasdef", B}, {"atthasmissing", B}, {"attidentity", T},
    {"attgenerated", T}, {"attisdropped", B}, {"attislocal", B}, {"attinhcount", I}, {"attcollation", I},
    {"attacl", TA}, {"attoptions", TA}, {"attfdwoptions", TA}, {"attmissingval", T}
};
static const db_info_field_t pg_type_fields[] = {
    {"oid", I}, {"typname", T}, {"typnamespace", I}, {"typowner", I}, {"typlen", I}, {"typbyval", B},
    {"typtype", T}, {"typcategory", T}, {"typispreferred", B}, {"typisdefined", B}, {"typdelim", T},
    {"typrelid", I}, {"typsubscript", T}, {"typelem", I}, {"typarray", I}, {"typinput", T}, {"typoutput", T},
    {"typreceive", T}, {"typsend", T}, {"typmodin", T}, {"typmodout", T}, {"typanalyze", T}, {"typalign", T},
    {"typstorage", T}, {"typnotnull", B}, {"typbasetype", I}, {"typtypmod", I}, {"typndims", I},
    {"typcollation", I}, {"typdefaultbin", T}, {"typdefault", T}, {"typacl", TA}
};
static const db_info_field_t pg_index[] = {
    {"indexrelid", I}, {"indrelid", I}, {"indnatts", I}, {"indnkeyatts", I}, {"indisunique", B},
    {"indnullsnotdistinct", B}, {"indisprimary", B}, {"indisexclusion", B}, {"indimmediate", B},
    {"indisclustered", B}, {"indisvalid", B}, {"indcheckxmin", B}, {"indisready", B}, {"indislive", B},
    {"indisreplident", B}, {"indkey", T}, {"indcollation", T}, {"indclass", T}, {"indoption", T},
    {"indexprs", T}, {"indpred", T}
};
static const db_info_field_t pg_constraint[] = {
    {"oid", I}, {"conname", T}, {"connamespace", I}, {"contype", T}, {"condeferrable", B}, {"condeferred", B},
    {"convalidated", B}, {"conrelid", I}, {"contypid", I}, {"conindid", I}, {"conparentid", I},
    {"confrelid", I}, {"confupdtype", T}, {"confdeltype", T}, {"confmatchtype", T}, {"conislocal", B},
    {"coninhcount", I}, {"connoinherit", B}, {"conkey", IA}, {"confkey", IA}, {"conpfeqop", IA},
    {"conppeqop", IA}, {"conffeqop", IA}, {"confdelsetcols", IA}, {"conexclop", IA}, {"conbin", T}
};
static const db_info_field_t pg_attrdef[] = {{"oid", I}, {"adrelid", I}, {"adnum", I}, {"adbin", T}};
static const db_info_field_t pg_am[] = {{"oid", I}, {"amname", T}, {"amhandler", T}, {"amtype", T}};
static const db_info_field_t pg_roles[] = {
    {"rolname", T}, {"rolsuper", B}, {"rolinherit", B}, {"rolcreaterole", B}, {"rolcreatedb", B},
    {"rolcanlogin", B}, {"rolreplication", B}, {"rolconnlimit", I}, {"rolpassword", T}, {"rolvaliduntil", T},
    {"rolbypassrls", B}, {"rolconfig", TA}, {"oid", I}
};
static const db_info_field_t pg_user[] = {
    {"usename", T}, {"usesysid", I}, {"usecreatedb", B}, {"usesuper", B}, {"userepl", B}, {"usebypassrls", B},
    {"passwd", T}, {"valuntil", T}, {"useconfig", TA}
};
static const db_info_field_t pg_auth_members[] = {
    {"oid", I}, {"roleid", I}, {"member", I}, {"grantor", I}, {"admin_option", B}, {"inherit_option", B},
    {"set_option", B}
};
static const db_info_field_t pg_inherits[] = {
    {"inhrelid", I}, {"inhparent", I}, {"inhseqno", I}, {"inhdetachpending", B}
};
static const db_info_field_t pg_description[] = {
    {"objoid", I}, {"classoid", I}, {"objsubid", I}, {"description", T}
};
static const db_info_field_t pg_policy[] = {
    {"oid", I}, {"polname", T}, {"polrelid", I}, {"polcmd", T}, {"polpermissive", B}, {"polroles", IA},
    {"polqual", T}, {"polwithcheck", T}
};
static const db_info_field_t pg_trigger[] = {
    {"oid", I}, {"tgrelid", I}, {"tgparentid", I}, {"tgname", T}, {"tgfoid", I}, {"tgtype", I},
    {"tgenabled", T}, {"tgisinternal", B}, {"tgconstrrelid", I}, {"tgconstrindid", I}, {"tgconstraint", I},
    {"tgdeferrable", B}, {"tginitdeferred", B}, {"tgnargs", I}, {"tgattr", T}, {"tgargs", T}, {"tgqual", T},
    {"tgoldtable", T}, {"tgnewtable", T}
};
static const db_info_field_t pg_proc[] = {
    {"oid", I}, {"proname", T}, {"pronamespace", I}, {"proowner", I}, {"prolang", I}, {"procost", D},
    {"prorows", D}, {"provariadic", I}, {"prosupport", T}, {"prokind", T}, {"prosecdef", B},
    {"proleakproof", B}, {"proisstrict", B}, {"proretset", B}, {"provolatile", T}, {"proparallel", T},
    {"pronargs", I}, {"pronargdefaults", I}, {"prorettype", I}, {"proargtypes", T}, {"proallargtypes", IA},
    {"proargmodes", TA}, {"proargnames", TA}, {"proargdefaults", T}, {"protrftypes", IA}, {"prosrc", T},
    {"probin", T}, {"prosqlbody", T}, {"proconfig", TA}, {"proacl", TA}
};
static const db_info_field_t pg_collation[] = {
    {"oid", I}, {"collname", T}, {"collnamespace", I}, {"collowner", I}, {"collprovider", T},
    {"collisdeterministic", B}, {"collencoding", I}, {"collcollate", T}, {"collctype", T},
    {"colliculocale", T}, {"collicurules", T}, {"collversion", T}
};
static const db_info_field_t pg_sequence[] = {
    {"seqrelid", I}, {"seqtypid", I}, {"seqstart", L}, {"seqincrement", L}, {"seqmax", L}, {"seqmin", L},
    {"seqcache", L}, {"seqcycle", B}
};
static const db_info_field_t pg_tablespace[] = {
    {"oid", I}, {"spcname", T}, {"spcowner", I}, {"spcacl", TA}, {"spcoptions", TA}
};
static const db_info_field_t pg_language[] = {
    {"oid", I}, {"lanname", T}, {"lanowner", I}, {"lanispl", B}, {"lanpltrusted", B}, {"lanplcallfoid", I},
    {"laninline", I}, {"lanvalidator", I}, {"lanacl", TA}
};
static const db_info_field_t pg_enum[] = {{"oid", I}, {"enumtypid", I}, {"enumsortorder", D}, {"enumlabel", T}};
static const db_info_field_t pg_statistic_ext[] = {
    {"oid", I}, {"stxrelid", I}, {"stxname", T}, {"stxnamespace", I}, {"stxowner", I}, {"stxstattarget", I},
    {"stxkeys", T}, {"stxkind", TA}, {"stxexprs", T}
};
static const db_info_field_t pg_publication[] = {
    {"oid", I}, {"pubname", T}, {"pubowner", I}, {"puballtables", B}, {"pubinsert", B}, {"pubupdate", B},
    {"pubdelete", B}, {"pubtruncate", B}, {"pubviaroot", B}
};
static const db_info_field_t pg_publication_rel[] = {
    {"oid", I}, {"prpubid", I}, {"prrelid", I}, {"prqual", T}, {"prattrs", IA}
};
static const db_info_field_t pg_publication_namespace[] = {{"oid", I}, {"pnpubid", I}, {"pnnspid", I}};
static const db_info_field_t pg_depend[] = {
    {"classid", I}, {"objid", I}, {"objsubid", I}, {"refclassid", I}, {"refobjid", I}, {"refobjsubid", I},
    {"deptype", T}
};
static const db_info_field_t pg_rewrite[] = {
    {"oid", I}, {"rulename", T}, {"ev_class", I}, {"ev_type", T}, {"ev_enabled", T}, {"is_instead", B},
    {"ev_qual", T}, {"ev_action", T}
};
/* Catalogs of what dsadb has none of: PostgreSQL's columns, no rows. */
static const db_info_field_t pg_operator[] = {
    {"oid", I}, {"oprname", T}, {"oprnamespace", I}, {"oprowner", I}, {"oprkind", T}, {"oprcanmerge", B},
    {"oprcanhash", B}, {"oprleft", I}, {"oprright", I}, {"oprresult", I}, {"oprcom", I}, {"oprnegate", I},
    {"oprcode", I}, {"oprrest", I}, {"oprjoin", I}
};
static const db_info_field_t pg_opclass[] = {
    {"oid", I}, {"opcmethod", I}, {"opcname", T}, {"opcnamespace", I}, {"opcowner", I}, {"opcfamily", I},
    {"opcintype", I}, {"opcdefault", B}, {"opckeytype", I}
};
static const db_info_field_t pg_opfamily[] = {
    {"oid", I}, {"opfmethod", I}, {"opfname", T}, {"opfnamespace", I}, {"opfowner", I}
};
static const db_info_field_t pg_conversion[] = {
    {"oid", I}, {"conname", T}, {"connamespace", I}, {"conowner", I}, {"conforencoding", I},
    {"contoencoding", I}, {"conproc", I}, {"condefault", B}
};
static const db_info_field_t pg_cast[] = {
    {"oid", I}, {"castsource", I}, {"casttarget", I}, {"castfunc", I}, {"castcontext", T}, {"castmethod", T}
};
static const db_info_field_t pg_aggregate[] = {
    {"aggfnoid", I}, {"aggkind", T}, {"aggnumdirectargs", I}, {"aggtransfn", I}, {"aggfinalfn", I},
    {"aggcombinefn", I}, {"aggserialfn", I}, {"aggdeserialfn", I}, {"aggmtransfn", I}, {"aggminvtransfn", I},
    {"aggmfinalfn", I}, {"aggfinalextra", B}, {"aggmfinalextra", B}, {"aggfinalmodify", T},
    {"aggmfinalmodify", T}, {"aggsortop", I}, {"aggtranstype", I}, {"aggtransspace", I}, {"aggmtranstype", I},
    {"aggmtransspace", I}, {"agginitval", T}, {"aggminitval", T}
};
static const db_info_field_t pg_event_trigger[] = {
    {"oid", I}, {"evtname", T}, {"evtevent", T}, {"evtowner", I}, {"evtfoid", I}, {"evtenabled", T},
    {"evttags", TA}
};
static const db_info_field_t pg_transform[] = {
    {"oid", I}, {"trftype", I}, {"trflang", I}, {"trffromsql", I}, {"trftosql", I}
};
static const db_info_field_t pg_ts_parser[] = {
    {"oid", I}, {"prsname", T}, {"prsnamespace", I}, {"prsstart", I}, {"prstoken", I}, {"prsend", I},
    {"prsheadline", I}, {"prslextype", I}
};
static const db_info_field_t pg_ts_dict[] = {
    {"oid", I}, {"dictname", T}, {"dictnamespace", I}, {"dictowner", I}, {"dicttemplate", I},
    {"dictinitoption", T}
};
static const db_info_field_t pg_ts_template[] = {
    {"oid", I}, {"tmplname", T}, {"tmplnamespace", I}, {"tmplinit", I}, {"tmpllexize", I}
};
static const db_info_field_t pg_ts_config[] = {
    {"oid", I}, {"cfgname", T}, {"cfgnamespace", I}, {"cfgowner", I}, {"cfgparser", I}
};
static const db_info_field_t pg_ts_config_map[] = {
    {"mapcfg", I}, {"maptokentype", I}, {"mapseqno", I}, {"mapdict", I}
};
static const db_info_field_t pg_foreign_data_wrapper[] = {
    {"oid", I}, {"fdwname", T}, {"fdwowner", I}, {"fdwhandler", I}, {"fdwvalidator", I}, {"fdwacl", TA},
    {"fdwoptions", TA}
};
static const db_info_field_t pg_foreign_server[] = {
    {"oid", I}, {"srvname", T}, {"srvowner", I}, {"srvfdw", I}, {"srvtype", T}, {"srvversion", T},
    {"srvacl", TA}, {"srvoptions", TA}
};
static const db_info_field_t pg_foreign_table[] = {
    {"ftrelid", I}, {"ftserver", I}, {"ftoptions", TA}
};
static const db_info_field_t pg_user_mapping[] = {
    {"oid", I}, {"umuser", I}, {"umserver", I}, {"umoptions", TA}
};
static const db_info_field_t pg_default_acl[] = {
    {"oid", I}, {"defaclrole", I}, {"defaclnamespace", I}, {"defaclobjtype", T}, {"defaclacl", TA}
};
static const db_info_field_t pg_init_privs[] = {
    {"objoid", I}, {"classoid", I}, {"objsubid", I}, {"privtype", T}, {"initprivs", TA}
};
static const db_info_field_t pg_largeobject_metadata[] = {
    {"oid", I}, {"lomowner", I}, {"lomacl", TA}
};
static const db_info_field_t pg_partitioned_table[] = {
    {"partrelid", I}, {"partstrat", T}, {"partnatts", I}, {"partdefid", I}, {"partattrs", IA},
    {"partclass", IA}, {"partcollation", IA}, {"partexprs", T}
};
static const db_info_field_t pg_seclabel[] = {
    {"objoid", I}, {"classoid", I}, {"objsubid", I}, {"provider", T}, {"label", T}
};
static const db_info_field_t pg_shseclabel[] = {
    {"objoid", I}, {"classoid", I}, {"provider", T}, {"label", T}
};
static const db_info_field_t pg_seclabels[] = {
    {"objoid", I}, {"classoid", I}, {"objsubid", I}, {"objtype", T}, {"objnamespace", I}, {"objname", T},
    {"provider", T}, {"label", T}
};
static const db_info_field_t pg_shdescription[] = {
    {"objoid", I}, {"classoid", I}, {"description", T}
};
static const db_info_field_t pg_range[] = {
    {"rngtypid", I}, {"rngsubtype", I}, {"rngmultitypid", I}, {"rngcollation", I}, {"rngsubopc", I},
    {"rngcanonical", I}, {"rngsubdiff", I}
};
static const db_info_field_t pg_shdepend[] = {
    {"dbid", I}, {"classid", I}, {"objid", I}, {"objsubid", I}, {"refclassid", I}, {"refobjid", I},
    {"deptype", T}
};
static const db_info_field_t pg_amop[] = {
    {"oid", I}, {"amopfamily", I}, {"amoplefttype", I}, {"amoprighttype", I}, {"amopstrategy", I},
    {"amoppurpose", T}, {"amopopr", I}, {"amopmethod", I}, {"amopsortfamily", I}
};
static const db_info_field_t pg_amproc[] = {
    {"oid", I}, {"amprocfamily", I}, {"amproclefttype", I}, {"amprocrighttype", I}, {"amprocnum", I},
    {"amproc", I}
};
static const db_info_field_t pg_extension[] = {
    {"oid", I}, {"extname", T}, {"extowner", I}, {"extnamespace", I}, {"extrelocatable", B}, {"extversion", T},
    {"extconfig", IA}, {"extcondition", TA}
};
static const db_info_field_t pg_indexes[] = {
    {"schemaname", T}, {"tablename", T}, {"indexname", T}, {"tablespace", T}, {"indexdef", T}
};
static const db_info_field_t pg_matviews[] = {
    {"schemaname", T}, {"matviewname", T}, {"matviewowner", T}, {"tablespace", T}, {"hasindexes", B},
    {"ispopulated", B}, {"definition", T}
};
static const db_info_field_t pg_stat_statements[] = {
    {"userid", I}, {"dbid", I}, {"toplevel", B}, {"queryid", L}, {"query", T}, {"calls", L},
    {"total_exec_time", D}, {"min_exec_time", D}, {"max_exec_time", D}, {"mean_exec_time", D},
    {"stddev_exec_time", D}, {"rows", L}
};
/* This engine's own: every index's structures and their state, and the
 * structures a setting or CREATE INDEX can choose. An HNSW index's graph,
 * while it has one: its nodes, those of rows, those left by rows that
 * changed or went, the rows noted for the next search, its layers. */
static const db_info_field_t dsadb_indexes[] = {
    {"schemaname", T}, {"tablename", T}, {"indexname", T}, {"kind", T}, {"method", T}, {"map", T},
    {"map_entries", L}, {"ordered_view", T}, {"view_built", B}, {"view_structure", T}, {"view_entries", L},
    {"view_pending", L}, {"view_height", L},
    {"declared_method", T}, {"physical_index", T}, {"inverted_built", B}, {"rtree_built", B},
    {"graph_nodes", L}, {"graph_live", L}, {"graph_dead", L}, {"graph_pending", L}, {"graph_levels", I},
    {"graph_quantization", T}
};
/* The buffer pool (heap.c, evict.c): its frames, the heap file's pages
 * and evicted rows, and what moved in and out. */
static const db_info_field_t dsadb_buffer_pool_fields[] = {
    {"buffer_pool_size", L}, {"page_size", I}, {"frames", L}, {"replacement", T}, {"heap_pages", L},
    {"evicted_rows", L}, {"evicted_bytes", L}, {"hits", L}, {"reads", L}, {"writes", L},
    {"rows_evicted", L}, {"rows_restored", L}, {"rows_read_evicted", L}, {"eviction_passes", L},
    {"memory_used", L}, {"memory_limit", L}, {"eviction_threshold", I}, {"eviction_target", I}
};
/* The live store: encryption (cipher.c), compression (pack.c) and what
 * the compressed data file holds; the generation of its files and its
 * background compactions (background.c, db_compaction_stats). */
static const db_info_field_t dsadb_store_fields[] = {
    {"live", B}, {"encryption", T}, {"compression", T}, {"pages", L}, {"stored_pages", L},
    {"plain_pages", L}, {"blocks", L}, {"free_blocks", L}, {"record_bytes", L}, {"checksum_failures", L},
    {"generation", L}, {"background_started", L}, {"background_finished", L}, {"background_abandoned", L},
    {"background_running", I}, {"background_start_ms", D}, {"background_ms", D}, {"background_switch_ms", D},
    {"background_abandoned_why", T}
};
/* Each table's storage: its policy and its column mirror (columnar.c). */
static const db_info_field_t dsadb_storage_fields[] = {
    {"schemaname", T}, {"relname", T}, {"storage", T}, {"mirror_current", B}, {"mirror_rows", L},
    {"mirror_columns", I}, {"mirror_bytes", L}, {"mirror_builds", L}, {"mirror_catch_ups", L}
};
/* The cubes MDX reads (cube.c): each one's parts and its CREATE CUBE. */
static const db_info_field_t dsadb_cubes_fields[] = {
    {"cube_name", T}, {"owner", T}, {"fact_table", T}, {"dimensions", T}, {"hierarchies", T}, {"levels", T},
    {"measures", T}, {"definition", T}
};
/* Indexes the scans it has seen would have used (analyze.c). */
static const db_info_field_t dsadb_index_advice_fields[] = {
    {"schemaname", T}, {"relname", T}, {"column_name", T}, {"condition", T}, {"scans", L}, {"rows_read", L},
    {"rows_kept", L}, {"saving", L}, {"last_scan", DB_TIMESTAMP_TZ}, {"suggestion", T}
};
/* Each ledger table's rows and the hash a digest records (ledger.c). */
static const db_info_field_t dsadb_ledger_fields[] = {
    {"ledger_id", L}, {"schemaname", T}, {"relname", T}, {"rows", L}, {"hash", T}
};
/* The engines behind the planner and their costs (engine.c). */
static const db_info_field_t dsadb_engines_fields[] = {
    {"engine", T}, {"model", T}, {"answers", T}, {"cost", T}, {"in_build", B}
};
static const db_info_field_t dsadb_structures[] = {
    {"family", T}, {"name", T}, {"parameters", T}, {"settings", T}, {"description", T}
};
static const db_info_field_t pg_stats_fields[] = {
    {"schemaname", T}, {"tablename", T}, {"attname", T}, {"inherited", B}, {"null_frac", D}, {"avg_width", I},
    {"n_distinct", D}, {"most_common_vals", T}, {"most_common_freqs", T}, {"histogram_bounds", T},
    {"correlation", D}, {"most_common_elems", T}, {"most_common_elem_freqs", T}, {"elem_count_histogram", T}
};
/* The statistics views of PostgreSQL 16 that monitoring tools read
 * (postgres_exporter, pgwatch, Datadog's): the engine's counters
 * (monitor.c) under PostgreSQL's names. */
#define Z DB_TIMESTAMP_TZ
static const db_info_field_t pg_stat_database_fields[] = {
    {"datid", I}, {"datname", T}, {"numbackends", I}, {"xact_commit", L}, {"xact_rollback", L},
    {"blks_read", L}, {"blks_hit", L}, {"tup_returned", L}, {"tup_fetched", L}, {"tup_inserted", L},
    {"tup_updated", L}, {"tup_deleted", L}, {"conflicts", L}, {"temp_files", L}, {"temp_bytes", L},
    {"deadlocks", L}, {"checksum_failures", L}, {"checksum_last_failure", Z}, {"blk_read_time", D},
    {"blk_write_time", D}, {"session_time", D}, {"active_time", D}, {"idle_in_transaction_time", D},
    {"sessions", L}, {"sessions_abandoned", L}, {"sessions_fatal", L}, {"sessions_killed", L}, {"stats_reset", Z}
};
static const db_info_field_t pg_stat_database_conflicts_fields[] = {
    {"datid", I}, {"datname", T}, {"confl_tablespace", L}, {"confl_lock", L}, {"confl_snapshot", L},
    {"confl_bufferpin", L}, {"confl_deadlock", L}, {"confl_active_logicalslot", L}
};
static const db_info_field_t pg_stat_bgwriter_fields[] = {
    {"checkpoints_timed", L}, {"checkpoints_req", L}, {"checkpoint_write_time", D}, {"checkpoint_sync_time", D},
    {"buffers_checkpoint", L}, {"buffers_clean", L}, {"maxwritten_clean", L}, {"buffers_backend", L},
    {"buffers_backend_fsync", L}, {"buffers_alloc", L}, {"stats_reset", Z}
};
static const db_info_field_t pg_stat_wal_fields[] = {
    {"wal_records", L}, {"wal_fpi", L}, {"wal_bytes", L}, {"wal_buffers_full", L}, {"wal_write", L},
    {"wal_sync", L}, {"wal_write_time", D}, {"wal_sync_time", D}, {"stats_reset", Z}
};
static const db_info_field_t pg_stat_indexes_fields[] = {
    {"relid", I}, {"indexrelid", I}, {"schemaname", T}, {"relname", T}, {"indexrelname", T}, {"idx_scan", L},
    {"last_idx_scan", Z}, {"idx_tup_read", L}, {"idx_tup_fetch", L}
};
static const db_info_field_t pg_statio_tables_fields[] = {
    {"relid", I}, {"schemaname", T}, {"relname", T}, {"heap_blks_read", L}, {"heap_blks_hit", L},
    {"idx_blks_read", L}, {"idx_blks_hit", L}, {"toast_blks_read", L}, {"toast_blks_hit", L},
    {"tidx_blks_read", L}, {"tidx_blks_hit", L}
};
static const db_info_field_t pg_statio_indexes_fields[] = {
    {"relid", I}, {"indexrelid", I}, {"schemaname", T}, {"relname", T}, {"indexrelname", T},
    {"idx_blks_read", L}, {"idx_blks_hit", L}
};
static const db_info_field_t pg_replication_slots_fields[] = {
    {"slot_name", T}, {"plugin", T}, {"slot_type", T}, {"datoid", I}, {"database", T}, {"temporary", B},
    {"active", B}, {"active_pid", I}, {"xmin", I}, {"catalog_xmin", I}, {"restart_lsn", T},
    {"confirmed_flush_lsn", T}, {"wal_status", T}, {"safe_wal_size", L}, {"two_phase", B}, {"conflicting", B}
};
static const db_info_field_t pg_prepared_xacts_fields[] = {
    {"transaction", L}, {"gid", T}, {"prepared", Z}, {"owner", T}, {"database", T}
};
/* PostgreSQL's regtype[] columns are text[] of the same names. */
static const db_info_field_t pg_prepared_statements_fields[] = {
    {"name", T}, {"statement", T}, {"prepare_time", Z}, {"parameter_types", DB_ARRAY + DB_TEXT},
    {"result_types", DB_ARRAY + DB_TEXT}, {"from_sql", B}, {"generic_plans", L}, {"custom_plans", L}
};
static const db_info_field_t pg_publication_tables_fields[] = {
    {"pubname", T}, {"schemaname", T}, {"tablename", T}
};
static const db_info_field_t pg_subscription_fields[] = {
    {"oid", I}, {"subdbid", I}, {"subname", T}, {"subowner", I}, {"subenabled", B}, {"subconninfo", T},
    {"subslotname", T}, {"subsynccommit", T}, {"subpublications", T}, {"subskiplsn", T}, {"subbinary", B},
    {"substream", T}, {"subtwophasestate", T}, {"subdisableonerr", B}, {"subpasswordrequired", B},
    {"subrunasowner", B}, {"suborigin", T}
};
static const db_info_field_t pg_ls_waldir_fields[] = {
    {"name", T}, {"size", L}, {"modification", DB_TIMESTAMP_TZ}
};
static const db_info_field_t pg_stat_user_functions_fields[] = {
    {"funcid", I}, {"schemaname", T}, {"funcname", T}, {"calls", L}, {"total_time", D}, {"self_time", D}
};
#undef Z
static const db_info_field_t pg_sequences[] = {
    {"schemaname", T}, {"sequencename", T}, {"sequenceowner", T}, {"data_type", T}, {"start_value", L},
    {"min_value", L}, {"max_value", L}, {"increment_by", L}, {"cycle", B}, {"cache_size", L}, {"last_value", L}
};

static const struct {
    const char *name;
    db_info_kind_t kind;
    const db_info_field_t *fields;
    size_t count;
} relations[] = {
#define R(n, k, f) {n, k, f, sizeof(f) / sizeof(f[0])}
    R("pg_class", INFO_PG_CLASS, pg_class), R("pg_attribute", INFO_PG_ATTRIBUTE, pg_attribute),
    R("pg_type", INFO_PG_TYPE, pg_type_fields), R("pg_index", INFO_PG_INDEX, pg_index),
    R("pg_constraint", INFO_PG_CONSTRAINT, pg_constraint), R("pg_attrdef", INFO_PG_ATTRDEF, pg_attrdef),
    R("pg_am", INFO_PG_AM, pg_am), R("pg_roles", INFO_PG_ROLES, pg_roles), R("pg_authid", INFO_PG_AUTHID, pg_roles),
    R("pg_user", INFO_PG_USER, pg_user), R("pg_shadow", INFO_PG_SHADOW, pg_user),
    R("pg_auth_members", INFO_PG_AUTH_MEMBERS, pg_auth_members), R("pg_inherits", INFO_PG_INHERITS, pg_inherits),
    R("pg_description", INFO_PG_DESCRIPTION, pg_description), R("pg_policy", INFO_PG_POLICY, pg_policy),
    R("pg_trigger", INFO_PG_TRIGGER, pg_trigger), R("pg_proc", INFO_PG_PROC, pg_proc),
    R("pg_collation", INFO_PG_COLLATION, pg_collation), R("pg_sequence", INFO_PG_SEQUENCE, pg_sequence),
    R("pg_tablespace", INFO_PG_TABLESPACE, pg_tablespace), R("pg_language", INFO_PG_LANGUAGE, pg_language),
    R("pg_enum", INFO_PG_ENUM, pg_enum), R("pg_statistic_ext", INFO_PG_STATISTIC_EXT, pg_statistic_ext),
    R("pg_publication", INFO_PG_PUBLICATION, pg_publication),
    R("pg_publication_rel", INFO_PG_PUBLICATION_REL, pg_publication_rel),
    R("pg_publication_namespace", INFO_PG_PUBLICATION_NAMESPACE, pg_publication_namespace),
    R("pg_depend", INFO_PG_DEPEND, pg_depend), R("pg_rewrite", INFO_PG_REWRITE, pg_rewrite),
    R("pg_extension", INFO_PG_EXTENSION, pg_extension), R("pg_indexes", INFO_PG_INDEXES, pg_indexes),
    R("pg_matviews", INFO_PG_MATVIEWS, pg_matviews), R("pg_sequences", INFO_PG_SEQUENCES, pg_sequences),
    R("pg_stat_statements", INFO_PG_STAT_STATEMENTS, pg_stat_statements),
    R("dsadb_indexes", INFO_DSADB_INDEXES, dsadb_indexes), R("dsadb_structures", INFO_DSADB_STRUCTURES, dsadb_structures),
    R("dsadb_buffer_pool", INFO_DSADB_BUFFER_POOL, dsadb_buffer_pool_fields),
    R("dsadb_storage", INFO_DSADB_STORAGE, dsadb_storage_fields),
    R("dsadb_store", INFO_DSADB_STORE, dsadb_store_fields),
    R("dsadb_engines", INFO_DSADB_ENGINES, dsadb_engines_fields),
    R("dsadb_cubes", INFO_DSADB_CUBES, dsadb_cubes_fields),
    R("dsadb_index_advice", INFO_DSADB_INDEX_ADVICE, dsadb_index_advice_fields),
    R("dsadb_ledger", INFO_DSADB_LEDGER, dsadb_ledger_fields),
    R("pg_stats", INFO_PG_STATS, pg_stats_fields),
    R("pg_stat_database", INFO_PG_STAT_DATABASE, pg_stat_database_fields),
    R("pg_stat_database_conflicts", INFO_PG_STAT_DATABASE_CONFLICTS, pg_stat_database_conflicts_fields),
    R("pg_stat_bgwriter", INFO_PG_STAT_BGWRITER, pg_stat_bgwriter_fields),
    R("pg_stat_wal", INFO_PG_STAT_WAL, pg_stat_wal_fields),
    R("pg_stat_user_indexes", INFO_PG_STAT_INDEXES, pg_stat_indexes_fields),
    R("pg_stat_all_indexes", INFO_PG_STAT_INDEXES, pg_stat_indexes_fields),
    R("pg_statio_user_tables", INFO_PG_STATIO_TABLES, pg_statio_tables_fields),
    R("pg_statio_all_tables", INFO_PG_STATIO_TABLES, pg_statio_tables_fields),
    R("pg_statio_user_indexes", INFO_PG_STATIO_INDEXES, pg_statio_indexes_fields),
    R("pg_statio_all_indexes", INFO_PG_STATIO_INDEXES, pg_statio_indexes_fields),
    R("pg_replication_slots", INFO_PG_REPLICATION_SLOTS, pg_replication_slots_fields),
    R("pg_prepared_xacts", INFO_PG_PREPARED_XACTS, pg_prepared_xacts_fields),
    R("pg_prepared_statements", INFO_PG_PREPARED_STATEMENTS, pg_prepared_statements_fields),
    R("pg_stat_user_functions", INFO_PG_STAT_USER_FUNCTIONS, pg_stat_user_functions_fields),
    R("dsadb_wal_files", INFO_PG_LS_WALDIR, pg_ls_waldir_fields),
    R("pg_publication_tables", INFO_PG_PUBLICATION_TABLES, pg_publication_tables_fields),
    R("pg_subscription", INFO_PG_SUBSCRIPTION, pg_subscription_fields),
    R("pg_operator", INFO_PG_OPERATOR, pg_operator), R("pg_opclass", INFO_PG_OPCLASS, pg_opclass),
    R("pg_opfamily", INFO_PG_OPFAMILY, pg_opfamily), R("pg_conversion", INFO_PG_CONVERSION, pg_conversion),
    R("pg_cast", INFO_PG_CAST, pg_cast), R("pg_aggregate", INFO_PG_AGGREGATE, pg_aggregate),
    R("pg_event_trigger", INFO_PG_EVENT_TRIGGER, pg_event_trigger),
    R("pg_transform", INFO_PG_TRANSFORM, pg_transform), R("pg_ts_parser", INFO_PG_TS_PARSER, pg_ts_parser),
    R("pg_ts_dict", INFO_PG_TS_DICT, pg_ts_dict), R("pg_ts_template", INFO_PG_TS_TEMPLATE, pg_ts_template),
    R("pg_ts_config", INFO_PG_TS_CONFIG, pg_ts_config),
    R("pg_ts_config_map", INFO_PG_TS_CONFIG_MAP, pg_ts_config_map),
    R("pg_foreign_data_wrapper", INFO_PG_FOREIGN_DATA_WRAPPER, pg_foreign_data_wrapper),
    R("pg_foreign_server", INFO_PG_FOREIGN_SERVER, pg_foreign_server),
    R("pg_foreign_table", INFO_PG_FOREIGN_TABLE, pg_foreign_table),
    R("pg_user_mapping", INFO_PG_USER_MAPPING, pg_user_mapping),
    R("pg_default_acl", INFO_PG_DEFAULT_ACL, pg_default_acl), R("pg_init_privs", INFO_PG_INIT_PRIVS, pg_init_privs),
    R("pg_largeobject_metadata", INFO_PG_LARGEOBJECT_METADATA, pg_largeobject_metadata),
    R("pg_partitioned_table", INFO_PG_PARTITIONED_TABLE, pg_partitioned_table),
    R("pg_seclabel", INFO_PG_SECLABEL, pg_seclabel), R("pg_shseclabel", INFO_PG_SHSECLABEL, pg_shseclabel),
    R("pg_shdescription", INFO_PG_SHDESCRIPTION, pg_shdescription), R("pg_range", INFO_PG_RANGE, pg_range),
    R("pg_shdepend", INFO_PG_SHDEPEND, pg_shdepend), R("pg_amop", INFO_PG_AMOP, pg_amop),
    R("pg_amproc", INFO_PG_AMPROC, pg_amproc), R("pg_seclabels", INFO_PG_SECLABELS, pg_seclabels)
#undef R
};
#define RELATION_COUNT (sizeof(relations) / sizeof(relations[0]))

db_info_kind_t db_pg_catalog_kind(const char *name)
{
    size_t i;
    for (i = 0; i < RELATION_COUNT; i++)
        if (!strcmp(relations[i].name, name)) return relations[i].kind;
    return INFO_NONE;
}

int db_pg_catalog_vector(db_info_kind_t kind, const char *field)
{
    static const struct { db_info_kind_t kind; const char *name; } vectors[] = {
        {INFO_PG_INDEX, "indkey"}, {INFO_PG_INDEX, "indcollation"}, {INFO_PG_INDEX, "indclass"},
        {INFO_PG_INDEX, "indoption"}, {INFO_PG_TRIGGER, "tgattr"}, {INFO_PG_PROC, "proargtypes"},
        {INFO_PG_STATISTIC_EXT, "stxkeys"}
    };
    size_t i;
    for (i = 0; i < sizeof(vectors) / sizeof(*vectors); i++)
        if (vectors[i].kind == kind && !strcmp(vectors[i].name, field)) return 1;
    return 0;
}

int db_pg_catalog_fields(db_info_kind_t kind, const db_info_field_t **fields, size_t *count)
{
    size_t i;
    for (i = 0; i < RELATION_COUNT; i++)
        if (relations[i].kind == kind) {
            *fields = relations[i].fields;
            *count = relations[i].count;
            return 1;
        }
    return 0;
}

#undef I
#undef T
#undef B
#undef L
#undef D
#undef IA
#undef TA

/* ---- values ---------------------------------------------------------------- */

static db_value_t integer(long n)
{
    db_value_t v;
    db_value_clear(&v);
    v.type = DB_INTEGER;
    v.u.basic.integer = n;
    return v;
}

static db_value_t boolean(int b)
{
    db_value_t v;
    db_value_clear(&v);
    v.type = DB_BOOLEAN;
    v.u.basic.integer = b != 0;
    return v;
}

static db_value_t text(const char *s)
{
    db_value_t v;
    db_value_clear(&v);
    if (!s) return v;
    v.type = DB_TEXT;
    v.u.basic.text.data = s;
    v.u.basic.text.size = strlen(s);
    return v;
}

static db_value_t real(double d)
{
    db_value_t v;
    db_value_clear(&v);
    v.type = DB_DOUBLE;
    v.u.real = d;
    return v;
}

static db_value_t bigint(long n)
{
    db_value_t v;
    v = integer(n);
    db_widen(&v, DB_BIGINT);
    return v;
}

static db_value_t schema_text(const char *key, char *buffer)
{
    size_t n;
    n = db_schema_length(key);
    if (!n || n > 63) return text("public");
    memcpy(buffer, key, n);
    buffer[n] = '\0';
    return text(buffer);
}

static void nulls(db_value_t *v, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++) db_value_clear(&v[i]);
}

/* An int2[] value of the columns' attnums (conkey, confkey). */
/* An EXCLUDE constraint's operators as pg_operator's OIDs (conexclop):
 * = and <> by the column's type, && and -|- of ranges (&& of inet). */
static long exclusion_operator(const db_table_t *t, size_t column, int op)
{
    static const long pairs[][3] = {
        {16, 91, 85}, {17, 1955, 1956}, {20, 410, 411}, {21, 94, 519}, {23, 96, 518}, {25, 98, 531},
        {700, 620, 621}, {701, 670, 671}, {829, 1220, 1221}, {869, 1201, 1202}, {650, 1201, 1202},
        {1042, 1054, 1057}, {1043, 98, 531}, {1082, 1093, 1094}, {1083, 1108, 1109}, {1114, 2060, 2061},
        {1184, 1320, 1321}, {1186, 1330, 1331}, {1700, 1752, 1753}, {2950, 2972, 2973}, {3802, 3240, 3241}};
    const db_column_t *c;
    long oid, typmod;
    size_t i;
    c = (const db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, column);
    if (op == DB_EXCLUDE_ADJACENT) return 3897;
    if (op == DB_EXCLUDE_OVERLAP) return c->pg_type == DB_PG_INET || c->pg_type == DB_PG_CIDR ? 3552 : 3888;
    if (db_pg_range(c->pg_type)) return op == DB_EXCLUDE_EQ ? 3882 : 3883;
    oid = db_pg_type_oid(c, &typmod);
    for (i = 0; i < sizeof(pairs) / sizeof(pairs[0]); i++)
        if (pairs[i][0] == oid) return pairs[i][op == DB_EXCLUDE_EQ ? 1 : 2];
    return 0;
}

static db_status_t exclusion_operators(db_t *db, const db_table_t *t, const db_unique_t *u, db_value_t *out)
{
    db_value_t elements[DB_MAX_COLUMNS];
    size_t i;
    for (i = 0; i < u->count && i < DB_MAX_COLUMNS; i++)
        elements[i] = integer(exclusion_operator(t, u->columns[i], u->exclude[i]));
    return db_collection_pack(db, NULL, DB_ARRAY + DB_INTEGER, elements, u->count, out);
}

static db_status_t attnum_array(db_t *db, const db_table_t *t, const size_t *columns, size_t count, db_value_t *out)
{
    db_value_t elements[DB_MAX_COLUMNS];
    size_t i;
    for (i = 0; i < count && i < DB_MAX_COLUMNS; i++) elements[i] = integer(attnum(t, columns[i]));
    return db_collection_pack(db, NULL, DB_ARRAY + DB_INTEGER, elements, count, out);
}

/* ---- rows ------------------------------------------------------------------ */

static long rows_of(const db_table_t *t)
{
    return (long)(ds_vec_size((ds_vec_t *)&t->rows) - t->holes);
}

/* Whether foreign keys involve t: PostgreSQL's carry triggers, and psql
 * lists a table's foreign keys and references only when it has some. */
static int referential(db_t *db, const db_table_t *t)
{
    size_t cursor, i;
    const void *key;
    void *entry;
    if (ds_vec_size((ds_vec_t *)&t->foreign_keys)) return 1;
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &entry)) {
        db_table_t *other;
        other = *(db_table_t **)entry;
        for (i = 0; i < ds_vec_size(&other->foreign_keys); i++)
            if ((*(db_foreign_key_t **)ds_vec_at(&other->foreign_keys, i))->parent == t) return 1;
    }
    return 0;
}

static db_status_t class_rows(db_t *db, db_table_t *view)
{
    db_value_t v[33];
    walk_t w;
    relation_t r;
    db_status_t status;
    memset(&w, 0, sizeof(w));
    status = DB_OK;
    while (status == DB_OK && relation_next(db, &w, &r)) {
        db_table_t *t;
        t = r.table;
        nulls(v, 33);
        v[0] = integer(r.oid);
        v[1] = text(r.kind == 'i' ? r.index_name : db_bare_name(relation_key(&r)));
        v[2] = integer(namespace_oid(r.identity ? r.sequence : t->name));
        v[3] = v[4] = integer(0);
        v[5] = integer(db_pg_role_oid(db_schema_owner(db, t->name)));
        v[6] = integer(r.kind == 'i' ? method_oid(&r) : r.kind == 'r' || r.kind == 'm' ? 2 : 0);
        v[7] = integer(r.oid);
        v[8] = integer(0);
        v[9] = integer(r.kind == 'v' || r.kind == 'S' || r.kind == 'c' ? 0 : rows_of(t) / 100 + 1);
        v[10] = real(r.kind == 'v' || r.kind == 'c' ? -1.0 : r.kind == 'S' ? 1.0 : (double)rows_of(t));
        v[11] = integer(0);
        v[12] = integer(0);
        v[13] = boolean(r.kind != 'i' && index_count(t) > 0 && r.kind != 'v' && r.kind != 'S' && r.kind != 'c');
        v[14] = boolean(0);
        v[15] = text(t->temporary ? "t" : "p");
        v[16] = text(r.kind == 'r' ? "r" : r.kind == 'v' ? "v" : r.kind == 'm' ? "m" : r.kind == 'f' ? "f" :
                     r.kind == 'S' ? "S" : r.kind == 'c' ? "c" : "i");
        v[17] = integer(r.kind == 'i' ? (long)r.count : (long)visible_count(t));
        v[18] = integer(r.kind == 'i' ? 0 : (long)ds_vec_size(&t->checks));
        v[19] = v[20] = v[21] = v[22] = v[23] = boolean(0);
        if (r.kind == 'r') v[20] = boolean(referential(db, t));
        v[24] = boolean(1);
        /* relreplident: a table's replica identity, a materialized view's
         * DEFAULT, the rest's NOTHING, as PostgreSQL has them. */
        if (r.kind == 'r' || r.kind == 'p') {
            size_t key[DB_MAX_COLUMNS], keys;
            static const char *const modes[] = {"d", "f", "n", "i"};
            int mode;
            mode = db_replica_identity(db, t, key, &keys, NULL);
            v[25] = text(modes[mode == 'f' ? 1 : mode == 'n' ? 2 : mode == 'i' ? 3 : 0]);
        } else v[25] = text(r.kind == 'm' ? "d" : "n");
        v[26] = boolean(0);
        v[27] = v[28] = v[29] = integer(0);
        status = db_info_append(db, view, v);
    }
    return status;
}

static db_status_t attribute_row(db_t *db, db_table_t *view, long relid, const db_table_t *t, size_t i, long num,
                                 int with_default)
{
    db_value_t v[26];
    const db_column_t *c;
    const pg_type_t *type;
    long oid, typmod;
    size_t g;
    c = (const db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, i);
    oid = db_pg_type_oid(c, &typmod);
    type = type_of(oid);
    nulls(v, 26);
    v[0] = integer(relid);
    v[1] = text(db_hidden_column(c) ? "expr" : c->name);
    v[2] = integer(oid);
    v[3] = integer(-1);
    v[4] = integer(type ? type->length : -1);
    v[5] = integer(num);
    v[6] = integer(db_is_collection(c->type) ? 1 : 0);
    v[7] = integer(-1);
    v[8] = integer(typmod);
    v[9] = boolean(type && type->length > 0 && type->length <= 8);
    v[10] = text("i");
    v[11] = text(type && type->length > 0 ? "p" : "x");
    v[12] = text("");
    v[13] = boolean(c->not_null || c->primary);
    v[14] = boolean(with_default && c->has_default);
    v[15] = boolean(0);
    v[16] = text(t->identity && t->identity_column == i ? (t->identity_always ? "a" : "d") : "");
    v[17] = text("");
    for (g = 0; with_default && g < ds_vec_size((ds_vec_t *)&t->generated); g++) {
        const db_generated_t *gen;
        gen = (const db_generated_t *)ds_vec_at((ds_vec_t *)&t->generated, g);
        if (gen->column == i && strcmp(gen->text, "ROW START") && strcmp(gen->text, "ROW END")) {
            v[17] = text("s");
            v[14] = boolean(with_default);
        }
    }
    v[18] = boolean(0);
    v[19] = boolean(1);
    v[20] = integer(0);
    v[21] = integer(oid == 25 || oid == 1043 || oid == 1042 ? 100 : 0);
    return db_info_append(db, view, v);
}

static db_status_t attribute_rows(db_t *db, db_table_t *view)
{
    walk_t w;
    relation_t r;
    db_status_t status;
    size_t i;
    memset(&w, 0, sizeof(w));
    status = DB_OK;
    while (status == DB_OK && relation_next(db, &w, &r)) {
        if (r.kind == 'S') continue;
        if (r.kind == 'i') {
            for (i = 0; status == DB_OK && i < r.count; i++)
                status = attribute_row(db, view, r.oid, r.table, r.columns[i], (long)i + 1, 0);
            continue;
        }
        for (i = 0; status == DB_OK && i < ds_vec_size(&r.table->columns); i++) {
            if (db_hidden_column((db_column_t *)ds_vec_at(&r.table->columns, i))) continue;
            status = attribute_row(db, view, r.oid, r.table, i, attnum(r.table, i), 1);
        }
    }
    return status;
}

static db_status_t type_rows(db_t *db, db_table_t *view)
{
    char input[80], output[80];
    db_value_t v[32];
    db_status_t status;
    size_t i, cursor;
    const void *key;
    void *entry;
    status = DB_OK;
    for (i = 0; i < TYPE_COUNT && status == DB_OK; i++) {
        const pg_type_t *t;
        t = &types[i];
        nulls(v, 32);
        v[0] = integer(t->oid);
        v[1] = text(t->name);
        v[2] = integer(11);
        v[3] = integer(10);
        v[4] = integer(t->length);
        v[5] = boolean(t->length > 0 && t->length <= 8);
        v[6] = text(t->category == 'P' ? "p" : MULTIRANGE_TYPE(t) ? "m" : t->category == 'R' ? "r" : "b");
        v[7] = text(t->category == 'Z' ? "Z" : t->category == 'A' ? "A" : t->category == 'B' ? "B" :
                    t->category == 'N' ? "N" : t->category == 'S' ? "S" : t->category == 'D' ? "D" :
                    t->category == 'T' ? "T" : t->category == 'P' ? "P" : t->category == 'X' ? "X" :
                    t->category == 'R' ? "R" : t->category == 'I' ? "I" : "U");
        v[8] = boolean(t->oid == 25 || t->oid == 701 || t->oid == 1184 || t->oid == 16 || t->oid == 1186);
        v[9] = boolean(1);
        v[10] = text(",");
        v[11] = integer(0);
        v[12] = text(t->category == 'A' ? "array_subscript_handler" : "-");
        v[13] = integer(t->category == 'A' ? t->element : 0);
        v[14] = integer(t->array);
        /* Their input and output functions by name, as regproc reads them
         * (drivers tell arrays by typinput = 'array_in'::regproc). */
        type_io(t, input, output);
        v[15] = text(input);
        v[16] = text(output);
        v[22] = text(t->length == 8 ? "d" : t->length == 2 ? "s" : t->length == 1 ? "c" : "i");
        v[23] = text(t->length > 0 ? "p" : "x");
        v[24] = boolean(0);
        v[25] = integer(0);
        v[26] = integer(-1);
        v[27] = integer(t->category == 'A' ? 1 : 0);
        v[28] = integer(t->oid == 25 || t->oid == 1043 || t->oid == 1042 ? 100 : 0);
        status = db_info_append(db, view, v);
    }
    cursor = 0;
    while (status == DB_OK && ds_rh_map_next(&db->catalog, &cursor, &key, &entry)) {
        db_table_t *d;
        d = *(db_table_t **)entry;
        if (!db_is_domain(d)) continue;
        nulls(v, 32);
        v[0] = integer(db_pg_name_oid(d->name));
        v[1] = text(db_bare_name(d->name));
        v[2] = integer(namespace_oid(d->name));
        v[3] = integer(db_pg_role_oid(db_schema_owner(db, d->name)));
        v[4] = integer(-1);
        v[5] = boolean(0);
        if (db_is_composite(d)) {
            /* A composite type: its relation (relkind c) holds its fields. */
            v[6] = text("c");
            v[7] = text("C");
            v[8] = boolean(0);
            v[9] = boolean(1);
            v[10] = text(",");
            v[11] = integer(db_pg_name_oid(d->name));
            v[12] = text("-");
            v[13] = v[14] = v[25] = integer(0);
            v[15] = text("record_in");
            v[16] = text("record_out");
            v[22] = text("d");
            v[23] = text("x");
            v[24] = boolean(0);
            v[26] = integer(-1);
            v[27] = v[28] = integer(0);
            status = db_info_append(db, view, v);
            continue;
        }
        v[6] = text(db_enum_labels(db, d->name) ? "e" : "d");
        v[7] = text(db_enum_labels(db, d->name) ? "E" : "U");
        v[8] = boolean(0);
        v[9] = boolean(1);
        v[10] = text(",");
        v[11] = v[13] = v[14] = integer(0);
        v[12] = text("-");
        v[22] = text("i");
        v[23] = text("x");
        v[24] = boolean(0);
        v[25] = integer(0);
        /* An enum's functions, or a domain's: domain_in, its base type's
         * output. */
        v[15] = text(db_enum_labels(db, d->name) ? "enum_in" : "domain_in");
        v[16] = text("enum_out");
        if (ds_vec_size(&d->columns)) {
            long typmod;
            const pg_type_t *base;
            v[25] = integer(db_pg_type_oid((db_column_t *)ds_vec_at(&d->columns, 0), &typmod));
            base = type_of((long)v[25].u.basic.integer);
            if (!db_enum_labels(db, d->name) && base) {
                type_io(base, input, output);
                v[16] = text(output);
            }
            if (db_enum_labels(db, d->name)) v[25] = integer(0);
            v[26] = integer(typmod);
        } else v[26] = integer(-1);
        v[27] = integer(0);
        v[28] = integer(0);
        status = db_info_append(db, view, v);
    }
    return status;
}

static db_status_t index_rows(db_t *db, db_table_t *view)
{
    db_value_t v[21];
    walk_t w;
    relation_t r;
    db_status_t status;
    char key[DB_MAX_COLUMNS * 6 + 2], zeros[DB_MAX_COLUMNS * 2 + 2];
    size_t i;
    memset(&w, 0, sizeof(w));
    status = DB_OK;
    while (status == DB_OK && relation_next(db, &w, &r)) {
        if (r.kind != 'i') continue;
        nulls(v, 21);
        v[0] = integer(r.oid);
        v[1] = integer(r.table_oid);
        v[2] = integer((long)(r.count + r.include_count));
        v[3] = integer((long)r.count);
        v[4] = boolean(r.unique);
        v[5] = boolean(r.nulls_not_distinct);
        v[6] = boolean(r.primary);
        v[7] = boolean(r.u && r.u->exclusion);
        v[8] = boolean(!(r.u && r.u->deferrable));
        v[9] = boolean(0);
        v[10] = v[12] = v[13] = boolean(1);
        v[11] = boolean(0);
        v[14] = boolean(identity_index(db, &r));
        key[0] = '\0';
        for (i = 0; i < r.count; i++)
            sprintf(key + strlen(key), i ? " %ld" : "%ld", i == r.expression_at ? 0L : attnum(r.table, r.columns[i]));
        for (i = 0; i < r.include_count && r.count + i < DB_MAX_COLUMNS; i++)
            sprintf(key + strlen(key), " %ld", attnum(r.table, r.include[i]));
        v[15] = text(key);
        /* indcollation, indclass and indoption: a 0 for each key column
         * (no collation or operator class of PostgreSQL's; ascending, as
         * an index here keeps its keys whatever ASC or DESC said). */
        zeros[0] = '\0';
        for (i = 0; i < r.count; i++) strcat(zeros, i ? " 0" : "0");
        v[16] = v[17] = v[18] = text(zeros);
        if (r.expression.data) { v[19].type = DB_TEXT; v[19].u.basic.text = r.expression; }
        if (r.predicate.data) { v[20].type = DB_TEXT; v[20].u.basic.text = r.predicate; }
        status = db_info_append(db, view, v);
    }
    return status;
}

static db_status_t constraint_rows(db_t *db, db_table_t *view)
{
    db_value_t v[26];
    walk_t w;
    relation_t r;
    constraint_t c;
    db_status_t status;
    size_t k;
    memset(&w, 0, sizeof(w));
    status = DB_OK;
    while (status == DB_OK && relation_next(db, &w, &r)) {
        if (r.kind != 'r' && r.kind != 'f' && r.kind != 'm') continue;
        for (k = 0; status == DB_OK && constraint_at(r.table, k, &c); k++) {
            db_value_t keys, parent_keys;
            char codes[3][2] = {{0}}, kind[2] = {0};
            nulls(v, 26);
            db_value_clear(&keys);
            db_value_clear(&parent_keys);
            v[0] = integer(c.oid);
            v[1] = text(c.name);
            v[2] = integer(namespace_oid(r.table->name));
            kind[0] = c.type;
            v[3] = text(kind);
            v[4] = boolean(c.fk ? c.fk->deferrable : c.index.u && c.index.u->deferrable);
            v[5] = boolean(c.fk ? c.fk->initially_deferred : c.index.u && c.index.u->initially_deferred);
            v[6] = boolean(!c.check || db_check_enforced(c.check->text));
            v[7] = integer(r.oid);
            v[8] = integer(0);
            v[9] = integer(c.type == 'p' || c.type == 'u' || c.type == 'x' ? c.index.oid : 0);
            v[10] = integer(0);
            v[11] = integer(c.fk && c.fk->parent ? db_pg_name_oid(c.fk->parent->name) : 0);
            v[12] = text(" ");
            v[13] = text(" ");
            v[14] = text(" ");
            if (c.fk) {
                /* conindid names the referenced index. Use the same key
                 * as enforcement, including a permuted composite key. */
                if (c.fk->parent) {
                    char primary[72];
                    const char *target;
                    target = db_foreign_key_target(c.fk);
                    if (!target) {
                        db_primary_name(c.fk->parent, primary);
                        target = primary;
                    }
                    v[9] = integer(tagged_oid(c.fk->parent->name, 1, target));
                }
                codes[0][0] = rule_code(c.fk->on_update);
                codes[1][0] = rule_code(c.fk->on_delete);
                codes[2][0] = c.fk->match_full ? 'f' : 's';
                v[12] = text(codes[0]);
                v[13] = text(codes[1]);
                v[14] = text(codes[2]);
            }
            v[15] = boolean(1);
            v[16] = integer(0);
            v[17] = boolean(0);
            if (c.type == 'p' || c.type == 'u' || c.type == 'x')
                status = attnum_array(db, r.table, c.index.columns, c.index.count, &keys);
            if (status == DB_OK && c.type == 'x') status = exclusion_operators(db, r.table, c.index.u, &v[24]);
            else if (c.fk) {
                status = attnum_array(db, r.table, c.fk->columns, c.fk->count, &keys);
                if (status == DB_OK && c.fk->parent)
                    status = attnum_array(db, c.fk->parent, c.fk->parent_columns, c.fk->count, &parent_keys);
            }
            if (status == DB_OK) {
                v[18] = keys;
                v[19] = parent_keys;
                if (c.check) v[25] = text(db_check_condition(c.check->text));
                status = db_info_append(db, view, v);
            }
            if (keys.type != DB_NULL) db_free(db, (void *)keys.u.basic.text.data);
            if (parent_keys.type != DB_NULL) db_free(db, (void *)parent_keys.u.basic.text.data);
            if (v[24].type != DB_NULL) db_free(db, (void *)v[24].u.basic.text.data);
        }
    }
    return status;
}

static db_status_t attrdef_rows(db_t *db, db_table_t *view)
{
    db_value_t v[4];
    walk_t w;
    relation_t r;
    db_status_t status;
    size_t i, g;
    memset(&w, 0, sizeof(w));
    status = DB_OK;
    while (status == DB_OK && relation_next(db, &w, &r)) {
        if (r.kind != 'r' && r.kind != 'f' && r.kind != 'm') continue;
        for (i = 0; status == DB_OK && i < ds_vec_size(&r.table->columns); i++) {
            const db_column_t *c;
            char buffer[64], *owned;
            c = (const db_column_t *)ds_vec_at(&r.table->columns, i);
            if (db_hidden_column(c)) continue;
            owned = NULL;
            nulls(v, 4);
            v[1] = integer(r.oid);
            v[2] = integer(attnum(r.table, i));
            for (g = 0; g < ds_vec_size(&r.table->generated); g++) {
                const db_generated_t *gen;
                gen = (const db_generated_t *)ds_vec_at(&r.table->generated, g);
                if (gen->column == i && strcmp(gen->text, "ROW START") && strcmp(gen->text, "ROW END"))
                    v[3] = text(gen->text);
            }
            if (v[3].type == DB_NULL && c->has_default) {
                status = db_info_default(db, c, &v[3], buffer, &owned);
                if (status != DB_OK) break;
            }
            if (v[3].type != DB_NULL) {
                v[0] = integer(tagged_oid(r.table->name, 4, c->name));
                status = db_info_append(db, view, v);
            }
            db_free(db, owned);
        }
    }
    return status;
}

/* Access methods, all built in: oids below 16384, so pg_dump leaves them. */
static const struct { long oid; const char *name, *handler, *type; } methods[] = {
    {2, "heap", "heap_tableam_handler", "t"}, {403, "btree", "bthandler", "i"}, {405, "hash", "hashhandler", "i"},
    {783, "gist", "gisthandler", "i"}, {2742, "gin", "ginhandler", "i"}, {4000, "spgist", "spghandler", "i"},
    {3580, "brin", "brinhandler", "i"}, {16380, "hnsw", "hnswhandler", "i"}, {16381, "ivfflat", "ivfflathandler", "i"}
};

static db_status_t role_row(db_t *db, db_table_t *view, const char *name, int shadow)
{
    db_value_t v[13];
    char *verifier, *valid_until;
    int can_login, found;
    db_status_t status;
    verifier = valid_until = NULL;
    can_login = 0;
    found = db_login_row(db, name, &verifier, &can_login, &valid_until);
    if (found < 0) return db->error.code != DB_OK ? db->error.code : DB_ERROR;
    nulls(v, 13);
    if (view->info == INFO_PG_USER || view->info == INFO_PG_SHADOW) {
        if (!can_login && strcmp(name, "dsadb")) {
            db_free(db, verifier);
            db_free(db, valid_until);
            return DB_OK;
        }
        v[0] = text(name);
        v[1] = integer(db_pg_role_oid(name));
        v[2] = v[3] = boolean(!strcmp(name, "dsadb"));
        v[4] = v[5] = boolean(!strcmp(name, "dsadb"));
        v[6] = text(shadow ? verifier : "********");
        v[7] = text(valid_until);
    } else {
        int owner;
        owner = !strcmp(name, "dsadb");
        v[0] = text(name);
        v[1] = boolean(owner);
        v[2] = boolean(1);
        v[3] = v[4] = boolean(owner);
        v[5] = boolean(owner || (found && can_login));
        v[6] = boolean(owner);
        v[7] = integer(-1);
        v[8] = text(shadow ? verifier : "********");
        v[9] = text(valid_until);
        v[10] = boolean(owner);
        v[12] = integer(db_pg_role_oid(name));
    }
    status = db_info_append(db, view, v);
    db_free(db, verifier);
    db_free(db, valid_until);
    return status;
}

static db_status_t member_row(db_t *db, const char *role, const char *member, const char *grantor, int admin,
                              void *user)
{
    db_value_t v[7];
    char tag[140];
    if (strlen(role) > 63 || strlen(member) > 63) return DB_OK;
    sprintf(tag, "%s %s", role, member);
    v[0] = integer(tagged_oid("member", 6, tag));
    v[1] = integer(db_pg_role_oid(role));
    v[2] = integer(db_pg_role_oid(member));
    v[3] = integer(db_pg_role_oid(grantor && strcmp(grantor, "_SYSTEM") ? grantor : "dsadb"));
    v[4] = boolean(admin);
    v[5] = v[6] = boolean(1);
    return db_info_append(db, (db_table_t *)user, v);
}

typedef struct comment_walk {
    db_table_t *view;
    long oid;
    long sub;
    char *found;
    int public_comment;            /* The public schema has a comment of its own. */
} comment_walk_t;

/* A comment's pg_description row: tables', views', columns' (classoid
 * 1259), functions' (1255), schemas' (2615). */
static int comment_target(db_t *db, const char *kind, const char *object, const char *column, long *oid,
                          long *classoid, long *sub)
{
    db_table_t **found;
    *sub = 0;
    if (!strcmp(kind, "SCHEMA")) {
        char schema[70];
        if (strlen(object) > 63) return 0;
        sprintf(schema, "%s.", object);
        *oid = !strcmp(object, "public") ? 2200 : db_pg_name_oid(schema);
        *classoid = 2615;
        return 1;
    }
    *oid = db_pg_name_oid(object);
    *classoid = !strcmp(kind, "FUNCTION") || !strcmp(kind, "PROCEDURE") || !strcmp(kind, "ROUTINE") ? 1255 : 1259;
    if (column && *column) {
        size_t i;
        found = (db_table_t **)ds_rh_map_get(&db->catalog, &object);
        if (!found) return 0;
        for (i = 0; i < ds_vec_size(&(*found)->columns); i++)
            if (!strcmp(column_name(*found, i), column)) {
                *sub = attnum(*found, i);
                return 1;
            }
        return 0;
    }
    return 1;
}

static db_status_t description_row(db_t *db, const char *kind, const char *object, const char *column,
                                   const char *comment, void *user)
{
    comment_walk_t *walk;
    db_value_t v[4];
    long oid, classoid, sub;
    walk = (comment_walk_t *)user;
    if (!comment_target(db, kind, object, column, &oid, &classoid, &sub)) return DB_OK;
    if (oid == 2200 && classoid == 2615) walk->public_comment = 1;
    if (walk->view) {
        v[0] = integer(oid);
        v[1] = integer(classoid);
        v[2] = integer(sub);
        v[3] = text(comment);
        return db_info_append(db, walk->view, v);
    }
    if (oid == walk->oid && sub == walk->sub && !walk->found) {
        walk->found = db_copy(db, comment, strlen(comment));
        if (!walk->found) return db_alloc_error(db);
    }
    return DB_OK;
}

typedef struct owned_walk {
    db_table_t *view;
    db_status_t status;
} owned_walk_t;

/* A sequence OWNED BY a column: pg_depend's 'a' row. */
static db_status_t owned_row(db_t *db, const db_batch_t *b, size_t row, void *user)
{
    owned_walk_t *o;
    char sequence[160], owner[160], column[64];
    const char *key;
    db_table_t **found;
    db_value_t v[7];
    size_t i, n;
    o = (owned_walk_t *)user;
    for (i = 0; i < 3; i++)
        if (!b->columns[i].valid[row] || b->columns[i].texts[row].size >= (i == 2 ? 64 : 160)) return DB_OK;
    memcpy(sequence, b->columns[0].texts[row].data, b->columns[0].texts[row].size);
    sequence[b->columns[0].texts[row].size] = '\0';
    memcpy(owner, b->columns[1].texts[row].data, b->columns[1].texts[row].size);
    owner[b->columns[1].texts[row].size] = '\0';
    memcpy(column, b->columns[2].texts[row].data, b->columns[2].texts[row].size);
    column[b->columns[2].texts[row].size] = '\0';
    key = owner;
    found = (db_table_t **)ds_rh_map_get(&db->catalog, &key);
    if (!found) return DB_OK;
    n = ds_vec_size(&(*found)->columns);
    for (i = 0; i < n && strcmp(column_name(*found, i), column); i++) {}
    if (i == n) return DB_OK;
    v[0] = integer(1259);
    v[1] = integer(db_pg_name_oid(sequence));
    v[2] = integer(0);
    v[3] = integer(1259);
    v[4] = integer(db_pg_name_oid(owner));
    v[5] = integer(attnum(*found, i));
    v[6] = text("a");
    return db_info_append(db, o->view, v);
}

/* pg_depend: identity columns' sequences ('i') and the sequences columns
 * own ('a'), as pg_dump reads them. */
static db_status_t depend_rows(db_t *db, db_table_t *view)
{
    walk_t w;
    relation_t r;
    db_value_t v[7];
    db_status_t status;
    const char *key;
    status = DB_OK;
    memset(&w, 0, sizeof(w));
    while (status == DB_OK && relation_next(db, &w, &r)) {
        if (!r.identity) continue;
        v[0] = integer(1259);
        v[1] = integer(r.oid);
        v[2] = integer(0);
        v[3] = integer(1259);
        v[4] = integer(r.table_oid);
        v[5] = integer(attnum(r.table, r.table->identity_column));
        v[6] = text("i");
        status = db_info_append(db, view, v);
    }
    key = ".owned";
    if (status == DB_OK && ds_rh_map_contains(&db->catalog, &key)) {
        owned_walk_t o;
        o.view = view;
        o.status = DB_OK;
        status = db_sql_run(db, "SELECT sequence, owner, col FROM \".owned\" WHERE kind = 'S'", 1, owned_row, &o);
    }
    return status;
}

/* A trigger's EXECUTE FUNCTION arguments, as PostgreSQL's tgargs holds
 * them: each one's bytes then a zero, written as bytea's hex text; and
 * their number. A quoted one loses its quotes. */
static size_t trigger_args(const char *text, size_t start, size_t end, char *out, size_t room)
{
    static const char hex[] = "0123456789abcdef";
    size_t i, n, count;
    int quoted, any;
    n = 0;
    count = 0;
    if (room < 3) return 0;
    out[n++] = '\\';
    out[n++] = 'x';
    quoted = any = 0;
    for (i = start; i <= end && n + 4 < room; i++) {
        char c;
        c = i < end ? text[i] : ',';
        if (quoted) {
            if (c == '\'' && i + 1 < end && text[i + 1] == '\'') i++;
            else if (c == '\'') {
                quoted = 0;
                continue;
            }
        } else if (c == '\'') {
            quoted = any = 1;
            continue;
        } else if (c == ',') {
            if (any) {
                out[n++] = '0';
                out[n++] = '0';
                count++;
            }
            any = 0;
            continue;
        } else if (c == ' ' || c == '\t' || c == '\n' || c == '\r') continue;
        any = 1;
        out[n++] = hex[((unsigned char)c) >> 4];
        out[n++] = hex[((unsigned char)c) & 15];
    }
    out[n] = '\0';
    return count;
}

/* pg_trigger: each trigger with its state (tgenabled, trigger.c) and its
 * type's bits as PostgreSQL keeps them: row 1, before 2, insert 4,
 * delete 8, update 16, instead of 64. */
static db_status_t trigger_rows(db_t *db, db_table_t *view)
{
    db_value_t v[19];
    db_trigger_def_t *def;
    db_table_t *t, **subject, **routine;
    const char *subject_name, *routine_name;
    size_t cursor, n, k;
    const void *key;
    void *entry;
    char name[72], state[2], attr[DB_MAX_COLUMNS * 4 + 1], *args, *when;
    db_status_t status;
    long type;
    def = (db_trigger_def_t *)db_alloc(db, sizeof(*def));
    args = (char *)db_alloc(db, 4096);
    if (!def || !args) {
        db_free(db, def);
        db_free(db, args);
        return db_alloc_error(db);
    }
    status = DB_OK;
    cursor = 0;
    while (status == DB_OK && ds_rh_map_next(&db->catalog, &cursor, &key, &entry)) {
        t = *(db_table_t **)entry;
        if (!db_is_trigger(t)) continue;
        if (db_trigger_parse(db, t->view_text, def) != DB_OK) {
            db_clear_error(db);
            continue;
        }
        nulls(v, 19);
        subject_name = ((db_column_t *)ds_vec_at(&t->columns, 0))->name;
        subject = (db_table_t **)ds_rh_map_get(&db->catalog, &subject_name);
        n = db_trigger_name_length(t->name);
        if (n >= sizeof(name)) n = sizeof(name) - 1;
        memcpy(name, db_bare_name(t->name), n);
        name[n] = '\0';
        v[0] = integer(db_pg_name_oid(t->name));
        v[1] = integer(db_pg_name_oid(subject_name));
        v[2] = integer(0);
        v[3] = text(name);
        routine_name = def->routine;
        routine = def->routine[0] ? (db_table_t **)ds_rh_map_get(&db->catalog, &routine_name) : NULL;
        v[4] = integer(routine ? db_pg_name_oid((*routine)->name) : 0);
        type = (def->row ? 1 : 0) | (def->before ? 2 : 0) | (def->instead ? 64 : 0) |
               (def->events & DB_EVENT_INSERT ? 4 : 0) | (def->events & DB_EVENT_DELETE ? 8 : 0) |
               (def->events & DB_EVENT_UPDATE ? 16 : 0);
        v[5] = integer(type);
        state[0] = (char)db_trigger_state(t->view_text);
        state[1] = '\0';
        v[6] = text(state);
        v[7] = boolean(0);
        v[8] = v[9] = v[10] = integer(0);
        v[11] = v[12] = boolean(0);
        /* UPDATE OF's columns: their attnums, as int2vector text. */
        attr[0] = '\0';
        for (k = 0; subject && k < def->column_count; k++) {
            size_t c;
            for (c = 0; c < ds_vec_size(&(*subject)->columns); c++)
                if (!strcmp(((db_column_t *)ds_vec_at(&(*subject)->columns, c))->name, def->columns[k])) break;
            if (c < ds_vec_size(&(*subject)->columns))
                sprintf(attr + strlen(attr), "%s%ld", attr[0] ? " " : "", attnum(*subject, c));
        }
        v[14] = text(attr);
        v[13] = integer((long)trigger_args(t->view_text, def->args_start, def->args_end, args, 4096));
        v[15] = text(args);
        when = NULL;
        if (def->when_end > def->when_start) {
            when = (char *)db_alloc(db, def->when_end - def->when_start + 1);
            if (!when) {
                status = db_alloc_error(db);
                break;
            }
            memcpy(when, t->view_text + def->when_start, def->when_end - def->when_start);
            when[def->when_end - def->when_start] = '\0';
            v[16] = text(when);
        }
        if (def->old_table[0]) v[17] = text(def->old_table);
        if (def->new_table[0]) v[18] = text(def->new_table);
        status = db_info_append(db, view, v);
        db_free(db, when);
    }
    db_free(db, def);
    db_free(db, args);
    return status;
}

static db_status_t text_result(db_stmt_t *s, const char *t, db_value_t *out);

/* pg_get_triggerdef(oid): CREATE TRIGGER, its name and its definition as
 * it was written. */
static db_status_t trigger_definition(db_stmt_t *s, long oid, db_value_t *out)
{
    db_t *db;
    db_table_t *t;
    size_t cursor, n;
    const void *key;
    void *entry;
    const char *rest;
    char *text;
    db_status_t status;
    db = s->db;
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &entry)) {
        t = *(db_table_t **)entry;
        if (!db_is_trigger(t) || db_pg_name_oid(t->name) != oid) continue;
        rest = t->view_text + 8;
        if (!strncmp(rest, "/*", 2) && strstr(rest, "*/")) rest = strstr(rest, "*/") + 2;
        while (*rest == ' ') rest++;
        n = db_trigger_name_length(t->name);
        text = (char *)db_alloc(db, 16 + n + strlen(rest) + 1);
        if (!text) return db_alloc_error(db);
        memcpy(text, "CREATE TRIGGER ", 15);
        memcpy(text + 15, db_bare_name(t->name), n);
        text[15 + n] = ' ';
        strcpy(text + 16 + n, rest);
        status = text_result(s, text, out);
        db_free(db, text);
        return status;
    }
    return DB_OK;
}

static db_status_t proc_rows(db_t *db, db_table_t *view)
{
    db_value_t v[30];
    db_status_t status;
    size_t cursor, i;
    const void *key;
    void *entry;
    db_signature_t *sig;
    char *args, *defaults;
    sig = (db_signature_t *)db_alloc(db, sizeof(*sig));
    args = (char *)db_alloc(db, DB_MAX_COLUMNS * 8 + 8);
    if (!sig || !args) {
        db_free(db, sig);
        db_free(db, args);
        return db_alloc_error(db);
    }
    status = DB_OK;
    cursor = 0;
    while (status == DB_OK && ds_rh_map_next(&db->catalog, &cursor, &key, &entry)) {
        db_table_t *f;
        db_scope_t scope;
        long typmod;
        int trigger_function;
        f = *(db_table_t **)entry;
        if (!db_is_function(f) || !db_auth_visible(db, f)) continue;
        db_scope_enter(db, &scope, f->name);
        status = db_function_signature(db, f->view_text, sig);
        db_scope_leave(db, &scope);
        if (status != DB_OK) {
            db_clear_error(db);
            status = DB_OK;
            continue;
        }
        nulls(v, 30);
        v[0] = integer(db_pg_name_oid(f->name));
        v[1] = text(db_bare_name(f->name));
        v[1].u.basic.text.size = db_routine_name_length(db_bare_name(f->name));
        v[2] = integer(namespace_oid(f->name));
        v[3] = integer(db_pg_role_oid(db_schema_owner(db, f->name)));
        /* A trigger function's own text is in a comment (plpgsql.c). */
        trigger_function = strstr(f->view_text, DB_PLPGSQL_MARK) != NULL;
        v[4] = integer(sig->plpgsql || trigger_function ? DB_PG_PLPGSQL_OID : 14);
        v[5] = real(100.0);
        v[6] = real(sig->table ? 1000.0 : 0.0);
        v[7] = integer(0);
        if (sig->variadic) {
            /* provariadic: the VARIADIC array's element type. */
            db_column_t element;
            element = sig->types[sig->variadic - 1];
            element.type = db_element_type(element.type);
            v[7] = integer(db_pg_type_oid(&element, &typmod));
        }
        v[8] = text("-");
        v[9] = text(sig->procedure ? "p" : "f");
        v[10] = v[11] = boolean(0);
        v[12] = boolean(sig->null_input);
        v[13] = boolean(sig->table);
        v[14] = text(sig->volatility == DB_STABLE ? "s" : sig->deterministic ? "i" : "v");
        v[15] = text("u");
        v[16] = integer((long)sig->count);
        v[17] = integer((long)sig->defaults);
        v[18] = integer(sig->procedure ? 2278 : sig->table ? 2249 : trigger_function ? 2279 :
                        db_pg_type_oid(&sig->returns, &typmod));
        args[0] = '\0';
        for (i = 0; i < sig->count; i++)
            sprintf(args + strlen(args), i ? " %ld" : "%ld", db_pg_type_oid(&sig->types[i], &typmod));
        v[19] = text(args);
        defaults = NULL;
        if (sig->defaults) {
            /* The defaults' text, as pg_get_expr shows PostgreSQL's trees. */
            size_t at, size;
            for (i = size = 0; i < sig->count; i++) size += sig->default_size[i] + 2;
            defaults = (char *)db_alloc(db, size + 1);
            if (!defaults) { status = db_alloc_error(db); break; }
            for (i = at = 0; i < sig->count; i++) {
                if (!sig->default_text[i]) continue;
                if (at) { memcpy(defaults + at, ", ", 2); at += 2; }
                memcpy(defaults + at, sig->default_text[i], sig->default_size[i]);
                at += sig->default_size[i];
            }
            defaults[at] = '\0';
            v[23] = text(defaults);
        }
        v[25] = text(sig->body);
        status = db_info_append(db, view, v);
        db_free(db, defaults);
    }
    db_free(db, sig);
    db_free(db, args);
    return status;
}

/* pg_get_function_sqlbody: a routine's body as the SQL standard writes
 * it after its header, RETURN expression or a compound statement. */
static db_status_t function_body(db_stmt_t *s, long oid, db_value_t *out)
{
    db_t *db;
    size_t cursor;
    const void *key;
    void *entry;
    db_signature_t *sig;
    db_status_t status;
    db = s->db;
    sig = (db_signature_t *)db_alloc(db, sizeof(*sig));
    if (!sig) return db_alloc_error(db);
    status = DB_OK;
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &entry)) {
        db_table_t *f;
        db_scope_t scope;
        const char *body;
        char *text;
        size_t n;
        int compound;
        f = *(db_table_t **)entry;
        if (!db_is_function(f) || db_pg_name_oid(f->name) != oid) continue;
        db_scope_enter(db, &scope, f->name);
        status = db_function_signature(db, f->view_text, sig);
        db_scope_leave(db, &scope);
        if (status != DB_OK || !sig->body) break;
        body = sig->body;
        while (*body == ' ' || *body == '\n' || *body == '\t' || *body == '\r') body++;
        compound = sig->procedure || ((body[0] | 32) == 'b' && (body[1] | 32) == 'e' && (body[2] | 32) == 'g' &&
                                      (body[3] | 32) == 'i' && (body[4] | 32) == 'n');
        n = strlen(body);
        text = (char *)db_text_alloc(s, n + 8);
        if (!text) {
            status = db_alloc_error(db);
            break;
        }
        sprintf(text, "%s%s", compound ? "" : "RETURN ", body);
        out->type = DB_TEXT;
        out->u.basic.text.data = text;
        out->u.basic.text.size = strlen(text);
        break;
    }
    db_free(db, sig);
    return status;
}

/* pg_get_function_result (result 1), pg_get_function_arguments (0), with
 * the parameters' defaults, and pg_get_function_identity_arguments (2). */
static db_status_t function_text(db_t *db, long oid, int result, char *out, size_t capacity, int *found)
{
    size_t cursor, i;
    const void *key;
    void *entry;
    db_signature_t *sig;
    db_status_t status;
    *found = 0;
    sig = (db_signature_t *)db_alloc(db, sizeof(*sig));
    if (!sig) return db_alloc_error(db);
    status = DB_OK;
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &entry)) {
        db_table_t *f;
        db_scope_t scope;
        char type[96];
        long typmod, t;
        f = *(db_table_t **)entry;
        if (!db_is_function(f) || db_pg_name_oid(f->name) != oid) continue;
        db_scope_enter(db, &scope, f->name);
        status = db_function_signature(db, f->view_text, sig);
        db_scope_leave(db, &scope);
        if (status != DB_OK) break;
        *found = 1;
        out[0] = '\0';
        if (result == 1) {
            if (sig->procedure) break;
            if (strstr(f->view_text, DB_PLPGSQL_MARK)) {
                strcpy(out, "trigger");
                break;
            }
            if (sig->table) {
                strcpy(out, "TABLE(");
                for (i = 0; i < sig->table_count && strlen(out) + 200 < capacity; i++) {
                    if (i) strcat(out, ", ");
                    put_ident(out, sig->table_names[i]);
                    strcat(out, " ");
                    t = db_pg_type_oid(&sig->table_types[i], &typmod);
                    format_type(db, t, -1, type);
                    strcat(out, type);
                }
                strcat(out, ")");
                break;
            }
            t = db_pg_type_oid(&sig->returns, &typmod);
            format_type(db, t, -1, out);
            break;
        }
        for (i = 0; i < sig->count && strlen(out) + 200 < capacity; i++) {
            if (i) strcat(out, ", ");
            if (sig->procedure && sig->modes[i] == 2) strcat(out, "OUT ");
            if (sig->procedure && sig->modes[i] == 3) strcat(out, "INOUT ");
            if (sig->variadic == i + 1) strcat(out, "VARIADIC ");
            if (sig->names[i][0] && !db_unnamed_parameter(sig->names[i], i)) {
                put_ident(out, sig->names[i]);
                strcat(out, " ");
            }
            t = db_pg_type_oid(&sig->types[i], &typmod);
            format_type(db, t, -1, type);
            strcat(out, type);
            if (!result && sig->default_text[i] && strlen(out) + sig->default_size[i] + 200 < capacity) {
                strcat(out, " DEFAULT ");
                strncat(out, sig->default_text[i], sig->default_size[i]);
            }
        }
        break;
    }
    db_free(db, sig);
    return status;
}

static db_status_t sequence_value(db_t *db, const db_value_t *n, db_value_t *out)
{
    char digits[64];
    digits[db_format_number(n, digits)] = '\0';
    (void)db;
    *out = bigint(strtol(digits, NULL, 10));
    return DB_OK;
}

static db_value_t stamp(double seconds)
{
    db_value_t v;
    db_value_clear(&v);
    if (seconds > 0 && db_temporal_from_seconds(seconds, &v.u.temporal)) v.type = DB_TIMESTAMP_TZ;
    return v;
}

static db_value_t counter(double n)
{
    return bigint(n < 0 ? 0 : n > 9.0e18 ? 0 : (long)n);
}

typedef struct wal_walk {
    db_t *db;
    db_table_t *view;
} wal_walk_t;

static db_status_t wal_file_row(void *user, const char *name, double size, double time)
{
    wal_walk_t *w;
    db_value_t v[3];
    w = (wal_walk_t *)user;
    v[0] = text(name);
    v[1] = bigint((long)size);
    v[2] = stamp(time);
    return db_info_append(w->db, w->view, v);
}

/* The statistics views (monitor.c's counters). */
typedef struct logical_walk {
    db_t *db;
    db_table_t *view;
    long oid;
    db_status_t status;
} logical_walk_t;

static void publication_seen(void *user, const char *name, int all_tables, const char *tables)
{
    logical_walk_t *w;
    db_value_t v[9];
    size_t i;
    w = (logical_walk_t *)user;
    if (w->status != DB_OK) return;
    if (w->view->info == INFO_PG_PUBLICATION) {
        for (i = 0; i < 9; i++) db_value_clear(&v[i]);
        v[0] = integer(++w->oid + 90000);
        v[1] = text(name);
        v[2] = integer(10);
        v[3] = boolean(all_tables);
        v[4] = v[5] = v[6] = v[7] = boolean(1);
        v[8] = boolean(0);
        w->status = db_info_append(w->db, w->view, v);
        return;
    }
    if (all_tables) {
        size_t cursor;
        const void *key;
        void *value;
        cursor = 0;
        while (w->status == DB_OK && ds_rh_map_next(&w->db->catalog, &cursor, &key, &value)) {
            const db_table_t *t;
            t = *(const db_table_t **)value;
            if (t->temporary || t->info || !t->name || t->name[0] == '.') continue;
            v[0] = text(name);
            v[1] = text("public");
            v[2] = text(t->name);
            w->status = db_info_append(w->db, w->view, v);
        }
        return;
    }
    while (tables && *tables && w->status == DB_OK) {
        const char *comma;
        char table[256];
        size_t n;
        comma = strchr(tables, ',');
        n = comma ? (size_t)(comma - tables) : strlen(tables);
        sprintf(table, "%.*s", (int)(n < 255 ? n : 255), tables);
        v[0] = text(name);
        v[1] = text("public");
        v[2] = text(table);
        w->status = db_info_append(w->db, w->view, v);
        tables = comma ? comma + 1 : "";
    }
}

static void subscription_seen_row(void *user, const db_subscription_t *sub)
{
    logical_walk_t *w;
    db_value_t v[17];
    char publications[300];
    size_t i;
    w = (logical_walk_t *)user;
    if (w->status != DB_OK) return;
    for (i = 0; i < 17; i++) db_value_clear(&v[i]);
    sprintf(publications, "{%.255s}", sub->publication);
    v[0] = integer(++w->oid + 95000);
    v[1] = integer(16384);
    v[2] = text(sub->name);
    v[3] = integer(10);
    v[4] = boolean(sub->enabled);
    v[5] = text(sub->conninfo);
    v[6] = text(sub->name);
    v[7] = text("off");
    v[8] = text(publications);
    v[9] = text("0/0");
    v[10] = boolean(0);
    v[11] = text("f");
    v[12] = text("d");
    v[13] = boolean(0);
    v[14] = boolean(1);
    v[15] = boolean(0);
    v[16] = text("any");
    w->status = db_info_append(w->db, w->view, v);
}

/* Logical replication's catalog (logical.c): the owner's alone reads the
 * subscriptions' connections, as PostgreSQL keeps subconninfo. */
typedef struct slot_seen {
    db_t *db;
    db_table_t *view;
    db_status_t status;
} slot_seen_t;

/* The server's walsender streaming the slot: its pid and the serial its
 * consumer has flushed (fresher than the slot's row, kept lazily). */
static long slot_streamer(db_t *db, const char *name, unsigned long *flushed)
{
    db_replication_t r;
    size_t i;
    if (!db->replication) return 0;
    for (i = 0; db->replication(db->replication_user, i, &r); i++)
        if (!r.receiver && r.slot && !strcmp(r.slot, name)) {
            if (r.flushed > *flushed) *flushed = r.flushed;
            return r.pid;
        }
    return 0;
}

static void slot_seen(void *user, const char *name, const char *plugin, unsigned long confirmed)
{
    slot_seen_t *w;
    db_value_t v[16];
    char lsn[40];
    unsigned long first;
    long pid;
    w = (slot_seen_t *)user;
    if (w->status != DB_OK) return;
    nulls(v, 16);
    pid = slot_streamer(w->db, name, &confirmed);
    sprintf(lsn, "%lX/%lX", (DB_LSN_END(confirmed) >> 16) >> 16, DB_LSN_END(confirmed) & 0xFFFFFFFFUL);
    v[0] = text(name);
    v[1] = text(plugin);
    v[2] = text("logical");
    v[3] = integer(16384);
    v[4] = text("dsadb");
    v[5] = v[14] = v[15] = boolean(0);
    v[6] = boolean(pid != 0);
    if (pid) v[7] = integer(pid);
    v[10] = v[11] = text(lsn);
    /* lost: the history the store keeps begins after what it needs. */
    v[12] = text(db_slot_history_first(w->db, &first) && confirmed + 1 < first ? "lost" : "reserved");
    w->status = db_info_append(w->db, w->view, v);
}

/* pg_replication_slots: PostgreSQL's logical slots (logical.c). */
static db_status_t slot_rows(db_t *db, db_table_t *view)
{
    slot_seen_t w;
    db_status_t status;
    w.db = db;
    w.view = view;
    w.status = DB_OK;
    status = db_slots(db, slot_seen, &w);
    return status != DB_OK ? status : w.status;
}

static db_status_t logical_rows(db_t *db, db_table_t *view)
{
    logical_walk_t w;
    db_status_t status;
    w.db = db;
    w.view = view;
    w.oid = 0;
    w.status = DB_OK;
    if (view->info == INFO_PG_SUBSCRIPTION) {
        if (!db_is_owner_user(db_current_user(db)))
            return db_fail_state(db, "42501", DB_DENIED, 0, "permission denied for table pg_subscription");
        status = db_subscriptions(db, subscription_seen_row, &w);
    } else status = db_publications(db, publication_seen, &w);
    return status != DB_OK ? status : w.status;
}

/* A name as SQL reads it back: in double quotes unless it is a plain
 * lower-case identifier. */
static size_t put_name(char *out, const char *name)
{
    size_t i, n;
    int plain;
    plain = name[0] >= 'a' && name[0] <= 'z';
    for (i = 0; name[i]; i++)
        if (!((name[i] >= 'a' && name[i] <= 'z') || (name[i] >= '0' && name[i] <= '9') || name[i] == '_')) plain = 0;
    if (plain) {
        strcpy(out, name);
        return i;
    }
    n = 0;
    out[n++] = '"';
    for (i = 0; name[i]; i++) {
        if (name[i] == '"') out[n++] = '"';
        out[n++] = name[i];
    }
    out[n++] = '"';
    out[n] = '\0';
    return n;
}

/* dsadb_index_advice: each noted column of a table that still exists,
 * whose column still does and that no key or index leads with yet; the
 * saving is the scans' cost against probing an index for the rows kept,
 * in the engines' units (dsadb_engines). */
static db_status_t advice_rows(db_t *db, db_table_t *view)
{
    static const char *const kinds[] = {"equality", "in list", "range", "prefix"};
    db_status_t status;
    size_t i;
    status = DB_OK;
    for (i = 0; i < db->advice_count && status == DB_OK; i++) {
        const db_advice_t *a;
        db_table_t **found;
        const db_table_t *t;
        db_value_t v[10];
        char schema[64], *suggestion;
        const char *bare;
        size_t c, n;
        a = &db->advice[i];
        found = (db_table_t **)ds_rh_map_get(&db->catalog, &a->table);
        if (!found) continue;
        t = *found;
        for (c = 0; c < ds_vec_size((ds_vec_t *)&t->columns); c++)
            if (!strcmp(((const db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, c))->name, a->column)) break;
        if (c == ds_vec_size((ds_vec_t *)&t->columns) || db_advice_indexed(t, c)) continue;
        nulls(v, 10);
        v[0] = schema_text(t->name, schema);
        bare = db_bare_name(t->name);
        v[1] = text(bare);
        v[2] = text(a->column);
        v[3] = text(kinds[a->kind == 'e' ? 0 : a->kind == 'i' ? 1 : a->kind == 'r' ? 2 : 3]);
        v[4] = counter((double)a->scans);
        v[5] = counter(a->read);
        v[6] = counter(a->kept);
        v[7] = counter(a->read * (double)db_cost_row(db) -
                       (a->probes * (double)db_cost_probe(db) + a->kept * db_cost_index_row(db)));
        v[8] = stamp(a->last);
        n = 2 * (v[0].u.basic.text.size + strlen(bare) + strlen(a->column)) + 48;
        suggestion = (char *)db_alloc(db, n);
        if (!suggestion) return db_alloc_error(db);
        strcpy(suggestion, "CREATE INDEX ON ");
        n = strlen(suggestion);
        n += put_name(suggestion + n, v[0].u.basic.text.data);
        suggestion[n++] = '.';
        n += put_name(suggestion + n, bare);
        suggestion[n++] = ' ';
        suggestion[n++] = '(';
        n += put_name(suggestion + n, a->column);
        suggestion[n++] = ')';
        suggestion[n] = '\0';
        v[9] = text(suggestion);
        status = db_info_append(db, view, v);
        db_free(db, suggestion);
    }
    return status;
}

static db_status_t monitor_rows(db_t *db, db_table_t *view)
{
    db_value_t v[28];
    db_status_t status;
    walk_t w;
    relation_t r;
    char schema[64];
    double returned, fetched, inserted, updated, deleted;
    size_t cursor;
    const void *key;
    void *value;
    status = DB_OK;
    returned = fetched = inserted = updated = deleted = 0;
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        const db_table_t *t;
        t = *(db_table_t **)value;
        if (t->info) continue;
        returned += (double)t->stat_scanned;
        fetched += (double)t->stat_index_fetched;
        inserted += (double)t->stat_inserted;
        updated += (double)t->stat_updated;
        deleted += (double)t->stat_deleted;
    }
    switch (view->info) {
    case INFO_PG_STAT_DATABASE: {
        long backends;
        nulls(v, 28);
        backends = 1;
        if (db->activity) {
            db_activity_t a;
            for (backends = 0; ; backends++) {
                memset(&a, 0, sizeof(a));
                if (!db->activity(db->activity_user, (size_t)backends, &a)) break;
            }
        }
        v[0] = integer(16384);
        v[1] = text("dsadb");
        v[2] = integer(backends);
        v[3] = counter((double)db->stat_commits);
        v[4] = counter((double)db->stat_rollbacks);
        /* Resident rows are hits; evicted ones are the heap's pages. */
        {
            db_heap_stats_t heap;
            memset(&heap, 0, sizeof(heap));
            if (db->heap) db_heap_stats(db->heap, &heap);
            v[5] = counter((double)heap.reads);
            v[6] = counter(returned + fetched + (double)heap.hits);
        }
        v[7] = counter(returned);
        v[8] = counter(fetched);
        v[9] = counter(inserted);
        v[10] = counter(updated);
        v[11] = counter(deleted);
        v[12] = counter((double)db->stat_conflicts);
        v[13] = counter((double)db->stat_temp_files);
        v[14] = counter(db->stat_temp_bytes);
        v[15] = counter((double)db->stat_deadlocks);
        /* An encrypted store's pages that failed their tag. */
        v[16] = counter((double)db_store_seal_failures(db));
        v[18] = v[19] = v[20] = v[21] = v[22] = real(0);
        v[23] = counter((double)db->stat_sessions);
        v[24] = counter((double)db->stat_sessions_abandoned);
        v[25] = counter((double)db->stat_sessions_fatal);
        v[26] = counter((double)db->stat_sessions_killed);
        v[27] = stamp(db->stat_reset_time);
        return db_info_append(db, view, v);
    }
    case INFO_PG_STAT_DATABASE_CONFLICTS:
        nulls(v, 8);
        v[0] = integer(16384);
        v[1] = text("dsadb");
        v[2] = v[3] = v[5] = v[6] = v[7] = counter(0);
        v[4] = counter((double)db->stat_conflicts);
        return db_info_append(db, view, v);
    case INFO_PG_STAT_BGWRITER:
        nulls(v, 11);
        v[0] = counter(0);
        v[1] = counter((double)db->stat_checkpoints);
        v[2] = real(db->stat_checkpoint_ms);
        v[3] = real(0);
        v[4] = counter((double)db->stat_checkpoint_pages);
        v[5] = v[6] = v[8] = v[9] = counter(0);
        v[7] = counter((double)db->stat_wal_writes);
        v[10] = stamp(db->stat_shared_reset_time);
        return db_info_append(db, view, v);
    case INFO_PG_STAT_WAL:
        nulls(v, 9);
        v[0] = counter((double)db->stat_wal_records);
        v[1] = counter(0);
        v[2] = counter(db->stat_wal_bytes);
        v[3] = counter(0);
        v[4] = counter((double)db->stat_wal_writes);
        v[5] = counter((double)db->stat_wal_syncs);
        v[6] = real(0);
        v[7] = real(db->stat_wal_sync_ms);
        v[8] = stamp(db->stat_shared_reset_time);
        return db_info_append(db, view, v);
    case INFO_PG_STATIO_TABLES:
        memset(&w, 0, sizeof(w));
        while (status == DB_OK && relation_next(db, &w, &r)) {
            if (r.kind != 'r' && r.kind != 'm') continue;
            nulls(v, 11);
            v[0] = integer(r.oid);
            v[1] = schema_text(r.table->name, schema);
            v[2] = text(db_bare_name(r.table->name));
            v[3] = counter((double)r.table->stat_heap_read);
            v[4] = counter((double)r.table->stat_scanned + (double)r.table->stat_index_fetched +
                           (double)r.table->stat_heap_hit);
            v[5] = counter(0);
            v[6] = counter((double)r.table->stat_index_scans);
            status = db_info_append(db, view, v);
        }
        return status;
    case INFO_DSADB_ENGINES: {
        const db_engine_t *e;
        size_t count, k;
        e = db_engines(&count);
        for (k = 0; k < count && status == DB_OK; k++) {
            nulls(v, 5);
            v[0] = text(e[k].name);
            v[1] = text(e[k].model);
            v[2] = text(e[k].answers);
            v[3] = text(e[k].cost);
            v[4] = boolean(e[k].in_build);
            status = db_info_append(db, view, v);
        }
        return status;
    }
    case INFO_DSADB_STORAGE:
        memset(&w, 0, sizeof(w));
        while (status == DB_OK && relation_next(db, &w, &r)) {
            db_mirror_info_t mi;
            if (r.kind != 'r' && r.kind != 'm') continue;
            db_mirror_describe(r.table, &mi);
            nulls(v, 9);
            v[0] = schema_text(r.table->name, schema);
            v[1] = text(db_bare_name(r.table->name));
            v[2] = text(db_storage_name(db_table_storage(db, r.table)));
            v[3] = boolean(mi.ready);
            v[4] = counter((double)mi.rows);
            v[5] = integer((long)mi.columns);
            v[6] = counter((double)mi.bytes);
            v[7] = counter((double)mi.builds);
            v[8] = counter((double)mi.catch_ups);
            status = db_info_append(db, view, v);
        }
        return status;
    case INFO_PG_STAT_INDEXES: case INFO_PG_STATIO_INDEXES:
        memset(&w, 0, sizeof(w));
        while (status == DB_OK && relation_next(db, &w, &r)) {
            unsigned long scans;
            double last;
            if (r.kind != 'i') continue;
            if (r.ix) {
                scans = r.ix->stat_scans;
                last = r.ix->stat_last_scan;
            } else if (r.u) {
                scans = r.u->stat_scans;
                last = r.u->stat_last_scan;
            } else {
                scans = r.table->stat_pk_scans;
                last = r.table->stat_last_pk_scan;
            }
            nulls(v, 9);
            v[0] = integer(r.table_oid);
            v[1] = integer(r.oid);
            v[2] = schema_text(r.table->name, schema);
            v[3] = text(db_bare_name(r.table->name));
            v[4] = text(r.index_name);
            if (view->info == INFO_PG_STAT_INDEXES) {
                v[5] = counter((double)scans);
                v[6] = stamp(last);
                v[7] = v[8] = counter((double)scans);
            } else {
                v[5] = counter(0);
                v[6] = counter((double)scans);
            }
            status = db_info_append(db, view, v);
        }
        return status;
    case INFO_PG_LS_WALDIR: {
        wal_walk_t walk;
        if (!db_is_owner_user(db_current_user(db)) && !db_session_holds(db, "pg_monitor"))
            return db_fail_state(db, "42501", DB_DENIED, 0, "permission denied for function pg_ls_waldir");
        walk.db = db;
        walk.view = view;
        return db_wal_files(db, wal_file_row, &walk);
    }
    case INFO_PG_PREPARED_XACTS: {
        /* Two-phase commit's prepared transactions (twophase.c). */
        const char *gid, *owner;
        double at;
        unsigned long xid;
        size_t i;
        for (i = 0; db_prepared_row(db, i, &gid, &owner, &at, &xid); i++) {
            nulls(v, 5);
            v[0] = counter((double)xid);
            v[1] = text(gid);
            v[2] = stamp(at);
            v[3] = text(owner);
            v[4] = text("dsadb");
            status = db_info_append(db, view, v);
            if (status != DB_OK) return status;
        }
        return DB_OK;
    }
    default:
        /* Replication slots and functions' timings (track_functions is
         * none): no rows. */
        return DB_OK;
    }
}

/* pg_default_acl: the defaults ALTER DEFAULT PRIVILEGES set, a row for
 * each creator, schema (0: everywhere) and kind of object, its aclitems
 * as PostgreSQL writes them: grantee=privileges/creator, * after one
 * granted WITH GRANT OPTION, an empty grantee for PUBLIC. */
typedef struct default_acl {
    char creator[64], schema[66], grantee[64];
    char kind;
    int privileges, grantable;
} default_acl_t;

typedef struct default_acls {
    db_t *db;
    default_acl_t *list;
    size_t count, capacity;
} default_acls_t;

static db_status_t default_acl_add(db_t *db, void *user, const char *creator, const char *schema, char kind,
                                   const char *grantee, const char *privilege, int grantable)
{
    static const char *const names[] = { "INSERT", "SELECT", "UPDATE", "DELETE", "REFERENCES", "TRIGGER",
                                         "EXECUTE", "USAGE", "CREATE" };
    default_acls_t *a;
    default_acl_t *e;
    size_t i;
    int bit;
    a = (default_acls_t *)user;
    for (bit = 0; bit < 9 && strcmp(names[bit], privilege); bit++) continue;
    if (bit == 9 || strlen(creator) > 63 || strlen(grantee) > 63 || (schema && strlen(schema) > 65)) return DB_OK;
    for (i = 0; i < a->count; i++) {
        e = &a->list[i];
        if (e->kind == kind && !strcmp(e->creator, creator) && !strcmp(e->grantee, grantee) &&
            !strcmp(e->schema, schema ? schema : "")) break;
    }
    if (i == a->count) {
        if (a->count == a->capacity) {
            default_acl_t *grown;
            size_t capacity;
            capacity = a->capacity ? a->capacity * 2 : 8;
            grown = (default_acl_t *)db_alloc(db, capacity * sizeof(*grown));
            if (!grown) return db_alloc_error(db);
            if (a->count) memcpy(grown, a->list, a->count * sizeof(*grown));
            db_free(db, a->list);
            a->list = grown;
            a->capacity = capacity;
        }
        e = &a->list[a->count++];
        memset(e, 0, sizeof(*e));
        strcpy(e->creator, creator);
        strcpy(e->grantee, grantee);
        if (schema) strcpy(e->schema, schema);
        e->kind = kind;
    } else e = &a->list[i];
    e->privileges |= 1 << bit;
    if (grantable) e->grantable |= 1 << bit;
    return DB_OK;
}

static int default_acl_order(const void *x, const void *y)
{
    const default_acl_t *a, *b;
    int c;
    a = (const default_acl_t *)x;
    b = (const default_acl_t *)y;
    c = strcmp(a->creator, b->creator);
    if (!c) c = strcmp(a->schema, b->schema);
    if (!c) c = a->kind - b->kind;
    if (!c) c = strcmp(a->grantee, b->grantee);
    return c;
}

static db_status_t default_acl_rows(db_t *db, db_table_t *view)
{
    static const char letters[] = "arwdxtXUC";
    default_acls_t a;
    db_value_t v[5], *items;
    char *texts;
    size_t i, j, k;
    db_status_t status;
    memset(&a, 0, sizeof(a));
    status = db_auth_each_default(db, default_acl_add, &a);
    if (status == DB_OK && a.count) qsort(a.list, a.count, sizeof(*a.list), default_acl_order);
    items = a.count ? (db_value_t *)db_alloc(db, a.count * sizeof(*items)) : NULL;
    texts = a.count ? (char *)db_alloc(db, a.count * 160) : NULL;
    if (status == DB_OK && a.count && (!items || !texts)) status = db_alloc_error(db);
    for (i = 0; status == DB_OK && i < a.count; i = j) {
        const default_acl_t *first;
        first = &a.list[i];
        for (j = i; j < a.count && a.list[j].kind == first->kind && !strcmp(a.list[j].creator, first->creator) &&
             !strcmp(a.list[j].schema, first->schema); j++) {
            char *t;
            int bit;
            t = texts + (j - i) * 160;
            strcpy(t, strcmp(a.list[j].grantee, "PUBLIC") ? a.list[j].grantee : "");
            strcat(t, "=");
            for (bit = 0; bit < 9; bit++) {
                if (!(a.list[j].privileges & (1 << bit))) continue;
                k = strlen(t);
                t[k++] = letters[bit];
                if (a.list[j].grantable & (1 << bit)) t[k++] = '*';
                t[k] = '\0';
            }
            strcat(t, "/");
            strcat(t, first->creator);
            items[j - i] = text(t);
        }
        nulls(v, 5);
        {
            char key[160];
            sprintf(key, "default acl %.63s %.65s %c", first->creator, first->schema, first->kind);
            v[0] = integer(db_pg_name_oid(key));
        }
        v[1] = integer(db_pg_role_oid(first->creator));
        v[2] = integer(!first->schema[0] ? 0 : !strcmp(first->schema, "public.") ? 2200 : namespace_oid(first->schema));
        v[3] = text(first->kind == 'S' ? "S" : first->kind == 'F' ? "f" : first->kind == 'D' ? "T" :
                    first->kind == 'N' ? "n" : "r");
        status = db_collection_pack(db, NULL, DB_ARRAY + DB_TEXT, items, j - i, &v[4]);
        if (status == DB_OK) status = db_info_append(db, view, v);
        db_value_clear(&v[4]);
    }
    db_free(db, items);
    db_free(db, texts);
    db_free(db, a.list);
    return status;
}

/* The type names of oids as a text[] (format_type's), owned: the caller
 * frees it. */
static db_status_t type_names(db_t *db, const unsigned long *oids, size_t count, db_value_t *out)
{
    db_value_t *elements;
    char *names;
    size_t i;
    db_status_t status;
    elements = (db_value_t *)db_alloc(db, (count + 1) * sizeof(*elements));
    names = (char *)db_alloc(db, (count + 1) * 128);
    if (!elements || !names) {
        db_free(db, elements);
        db_free(db, names);
        return db_alloc_error(db);
    }
    for (i = 0; i < count; i++) {
        format_type(db, (long)oids[i], -1, names + i * 128);
        elements[i] = text(names + i * 128);
    }
    status = db_collection_pack(db, NULL, DB_ARRAY + DB_TEXT, elements, count, out);
    db_free(db, elements);
    db_free(db, names);
    return status;
}

/* pg_prepared_statements: the session's PREPAREd statements (from_sql),
 * then a server connection's own from the protocol's Parse, named ones
 * (db_set_statement_source). A PREPARE's types are left NULL: its text
 * is prepared when EXECUTE runs it. A statement without columns has NULL
 * result_types. */
static db_status_t prepared_statement_rows(db_t *db, db_table_t *view)
{
    db_value_t v[8];
    db_statement_info_t s;
    db_status_t status;
    size_t i;
    for (i = 0; i < ds_vec_size(&db->prepared); i++) {
        const db_prepared_t *p;
        char *statement;
        size_t n;
        p = (const db_prepared_t *)ds_vec_at(&db->prepared, i);
        n = strlen(p->name) + strlen(p->text) + 16;
        statement = (char *)db_alloc(db, n);
        if (!statement) return db_alloc_error(db);
        sprintf(statement, "PREPARE %s AS %s", p->name, p->text);
        nulls(v, 8);
        v[0] = text(p->name);
        v[1] = text(statement);
        v[2] = stamp(p->prepared_at);
        v[5] = boolean(1);
        v[6] = counter(0);
        v[7] = counter(0);
        status = db_info_append(db, view, v);
        db_free(db, statement);
        if (status != DB_OK) return status;
    }
    for (i = 0; db->statement_source && db->statement_source(db->statement_user, i, &s); i++) {
        db_value_t params, results;
        nulls(v, 8);
        db_value_clear(&params);
        db_value_clear(&results);
        status = type_names(db, s.param_oids, s.params, &params);
        /* No columns (no RowDescription): NULL, as PostgreSQL's. */
        if (status == DB_OK && s.results) status = type_names(db, s.result_oids, s.results, &results);
        if (status == DB_OK) {
            v[0] = text(s.name);
            v[1] = text(s.text);
            v[2] = stamp(s.prepared_at);
            v[3] = params;
            v[4] = results;
            v[5] = boolean(0);
            /* One plan, kept: every run uses it. */
            v[6] = counter((double)s.executions);
            v[7] = counter(0);
            status = db_info_append(db, view, v);
        }
        if (params.type != DB_NULL) db_free(db, (void *)params.u.basic.text.data);
        if (results.type != DB_NULL) db_free(db, (void *)results.u.basic.text.data);
        if (status != DB_OK) return status;
    }
    return DB_OK;
}

db_status_t db_pg_catalog_rows(db_t *db, db_table_t *view)
{
    db_value_t v[33];
    db_status_t status;
    size_t i;
    walk_t w;
    relation_t r;
    char schema[64];
    status = DB_OK;
    switch (view->info) {
    case INFO_DSADB_CUBES:
        return db_cube_rows(db, view);
    case INFO_DSADB_INDEX_ADVICE:
        return advice_rows(db, view);
    case INFO_DSADB_LEDGER:
        return db_ledger_rows(db, view);
    case INFO_DSADB_STORE: {
        db_pack_stats_t pack;
        db_compaction_stats_t bg;
        int packed;
        packed = db_store_pack_stats(db, &pack);
        nulls(v, 19);
        v[0] = boolean(db_live_directory(db) >= 0);
        v[1] = text(db_encrypted(db) ? "chacha20-poly1305" : "off");
        v[2] = text(packed ? "lz4" : "off");
        if (packed) {
            v[3] = counter((double)pack.pages);
            v[4] = counter((double)pack.stored);
            v[5] = counter((double)pack.raw);
            v[6] = counter((double)pack.blocks);
            v[7] = counter((double)pack.free);
            v[8] = counter(pack.bytes);
        }
        v[9] = counter((double)db_store_seal_failures(db));
        if (db_compaction_stats(db, &bg)) {
            v[10] = counter((double)db_live_generation(db));
            v[11] = counter((double)bg.started);
            v[12] = counter((double)bg.finished);
            v[13] = counter((double)bg.abandoned);
            v[14] = integer(bg.running);
            v[15] = real(bg.start_ms);
            v[16] = real(bg.last_ms);
            v[17] = real(bg.stall_ms);
            v[18] = text(bg.abandoned_why);
        }
        return db_info_append(db, view, v);
    }
    case INFO_DSADB_BUFFER_POOL: {
        db_heap_stats_t heap;
        db_value_t cells[18];
        memset(&heap, 0, sizeof(heap));
        if (db->heap) db_heap_stats(db->heap, &heap);
        else {
            heap.page_bytes = (unsigned long)db_heap_page_bytes();
            heap.frames = db->buffer_pool_size ? (unsigned long)(db->buffer_pool_size / heap.page_bytes) : 0;
            heap.policy = db_setting_choice_name(DB_SETTING_BUFFER_REPLACEMENT,
                                                 db_setting_global(db, DB_SETTING_BUFFER_REPLACEMENT));
        }
        nulls(cells, 18);
        cells[0] = counter((double)db->buffer_pool_size);
        cells[1] = integer((long)heap.page_bytes);
        cells[2] = counter((double)heap.frames);
        cells[3] = text(heap.policy ? heap.policy : "");
        cells[4] = counter((double)heap.pages);
        cells[5] = counter((double)heap.records);
        cells[6] = counter((double)heap.record_bytes);
        cells[7] = counter((double)heap.hits);
        cells[8] = counter((double)heap.reads);
        cells[9] = counter((double)heap.writes);
        cells[10] = counter((double)db->rows_evicted);
        cells[11] = counter((double)db->rows_faulted);
        cells[12] = counter((double)db->rows_peeked);
        cells[13] = counter((double)db->evict_passes);
        cells[14] = counter((double)db->used);
        cells[15] = counter((double)db->config.memory_limit);
        cells[16] = integer(db_setting_global(db, DB_SETTING_EVICTION_THRESHOLD));
        cells[17] = integer(db_setting_global(db, DB_SETTING_EVICTION_TARGET));
        return db_info_append(db, view, cells);
    }
    case INFO_PG_REPLICATION_SLOTS: return slot_rows(db, view);
    case INFO_PG_PREPARED_STATEMENTS: return prepared_statement_rows(db, view);
    case INFO_PG_STAT_DATABASE: case INFO_PG_STAT_DATABASE_CONFLICTS: case INFO_PG_STAT_BGWRITER:
    case INFO_PG_STAT_WAL: case INFO_PG_STAT_INDEXES: case INFO_PG_STATIO_TABLES: case INFO_PG_STATIO_INDEXES:
    case INFO_PG_PREPARED_XACTS: case INFO_PG_STAT_USER_FUNCTIONS:
    case INFO_PG_STAT_SYS_TABLES: case INFO_PG_LS_WALDIR: case INFO_DSADB_STORAGE: case INFO_DSADB_ENGINES:
        return monitor_rows(db, view);
    case INFO_PG_PUBLICATION: case INFO_PG_PUBLICATION_TABLES: case INFO_PG_SUBSCRIPTION:
        return logical_rows(db, view);
    case INFO_PG_CLASS: return class_rows(db, view);
    case INFO_PG_ATTRIBUTE: return attribute_rows(db, view);
    case INFO_PG_TYPE: return type_rows(db, view);
    case INFO_PG_RANGE: {
        /* The built-in ranges: each one's subtype and multirange. */
        static const long ranges[][3] = {{3904, 23, 4451}, {3906, 1700, 4532}, {3908, 1114, 4533},
                                         {3910, 1184, 4534}, {3912, 1082, 4535}, {3926, 20, 4536}};
        for (i = 0; status == DB_OK && i < sizeof(ranges) / sizeof(ranges[0]); i++) {
            nulls(v, 7);
            v[0] = integer(ranges[i][0]);
            v[1] = integer(ranges[i][1]);
            v[2] = integer(ranges[i][2]);
            v[3] = integer(0);
            v[4] = integer(0);
            v[5] = integer(0);
            v[6] = integer(0);
            status = db_info_append(db, view, v);
        }
        return status;
    }
    case INFO_PG_DEFAULT_ACL: return default_acl_rows(db, view);
    case INFO_PG_INDEX: return index_rows(db, view);
    case INFO_PG_CONSTRAINT: return constraint_rows(db, view);
    case INFO_PG_ATTRDEF: return attrdef_rows(db, view);
    case INFO_PG_PROC: return proc_rows(db, view);
    case INFO_PG_TRIGGER: return trigger_rows(db, view);
    case INFO_PG_DEPEND: return depend_rows(db, view);
    case INFO_PG_STATS: return db_stats_rows(db, view);
    case INFO_PG_AM:
        for (i = 0; status == DB_OK && i < sizeof(methods) / sizeof(methods[0]); i++) {
            v[0] = integer(methods[i].oid);
            v[1] = text(methods[i].name);
            v[2] = text(methods[i].handler);
            v[3] = text(methods[i].type);
            status = db_info_append(db, view, v);
        }
        return status;
    case INFO_PG_ROLES: case INFO_PG_AUTHID: case INFO_PG_USER: case INFO_PG_SHADOW: {
        int shadow;
        size_t count;
        shadow = view->info == INFO_PG_AUTHID || view->info == INFO_PG_SHADOW;
        if (shadow && !db_is_owner_user(db_current_user(db)))
            return db_fail_state(db, "42501", DB_DENIED, 0, "permission denied for the password verifiers");
        status = role_row(db, view, "dsadb", shadow);
        count = db_role_count(db);
        for (i = 0; status == DB_OK && i < count; i++) status = role_row(db, view, db_role_name(db, i), shadow);
        return status;
    }
    case INFO_PG_AUTH_MEMBERS:
        return db_role_members_each(db, member_row, view);
    case INFO_PG_DESCRIPTION: {
        comment_walk_t walk;
        memset(&walk, 0, sizeof(walk));
        walk.view = view;
        status = db_comment_each(db, description_row, &walk);
        if (status == DB_OK && !walk.public_comment) {
            /* PostgreSQL's own comment of the public schema, as pg_dump
             * expects of a schema left as it was made. */
            v[0] = integer(2200);
            v[1] = integer(2615);
            v[2] = integer(0);
            v[3] = text("standard public schema");
            status = db_info_append(db, view, v);
        }
        return status;
    }
    case INFO_PG_COLLATION: {
        static const struct { long oid; const char *name, *provider; } fixed[] = {
            {100, "default", "d"}, {950, "C", "c"}, {951, "POSIX", "c"}, {963, "unicode", "i"}
        };
        for (i = 0; status == DB_OK && i < sizeof(fixed) / sizeof(fixed[0]); i++) {
            nulls(v, 12);
            v[0] = integer(fixed[i].oid);
            v[1] = text(fixed[i].name);
            v[2] = integer(11);
            v[3] = integer(10);
            v[4] = text(fixed[i].provider);
            v[5] = boolean(1);
            v[6] = integer(-1);
            if (fixed[i].oid != 100) v[7] = v[8] = text(fixed[i].name);
            status = db_info_append(db, view, v);
        }
        return status;
    }
    case INFO_PG_SEQUENCE: case INFO_PG_SEQUENCES:
        /* A copy's last values run ahead of those handed out (logged
         * reservations): the primary answers. */
        if (view->info == INFO_PG_SEQUENCES && db->reader_copy) return db_reader_refuses(db, "a sequence's last value");
        memset(&w, 0, sizeof(w));
        while (status == DB_OK && relation_next(db, &w, &r)) {
            const db_sequence_t *seq;
            if (r.kind != 'S') continue;
            seq = r.identity ? r.table->identity : r.table->sequence;
            if (!seq) continue;
            nulls(v, 11);
            if (view->info == INFO_PG_SEQUENCE) {
                v[0] = integer(r.oid);
                v[1] = integer(seq->type == DB_BIGINT ? 20 : seq->smallint ? 21 : 23);
                sequence_value(db, &seq->start, &v[2]);
                sequence_value(db, &seq->increment, &v[3]);
                sequence_value(db, &seq->maximum, &v[4]);
                sequence_value(db, &seq->minimum, &v[5]);
                v[6] = bigint(1);
                v[7] = boolean(seq->cycle);
            } else {
                v[0] = schema_text(relation_key(&r), schema);
                v[1] = text(db_bare_name(relation_key(&r)));
                v[2] = text(db_schema_owner(db, r.table->name));
                v[3] = text(seq->type == DB_BIGINT ? "bigint" : seq->smallint ? "smallint" : "integer");
                sequence_value(db, &seq->start, &v[4]);
                sequence_value(db, &seq->minimum, &v[5]);
                sequence_value(db, &seq->maximum, &v[6]);
                sequence_value(db, &seq->increment, &v[7]);
                v[8] = boolean(seq->cycle);
                v[9] = bigint(1);
                {
                    db_value_t last;
                    if (db_sequence_shown(db, r.table, seq, &last)) sequence_value(db, &last, &v[10]);
                }
            }
            status = db_info_append(db, view, v);
        }
        return status;
    case INFO_DSADB_INDEXES:
        memset(&w, 0, sizeof(w));
        while (status == DB_OK && relation_next(db, &w, &r)) {
            char spec[96], order[96];
            if (r.kind != 'i') continue;
            nulls(v, 23);
            v[16] = boolean(r.ix && r.ix->space);
            if (r.ix) {
                size_t nodes, live, dead, pending;
                int levels;
                if (db_hnsw_state(r.ix, &nodes, &live, &dead, &pending, &levels)) {
                    v[17] = bigint((long)nodes);
                    v[18] = bigint((long)live);
                    v[19] = bigint((long)dead);
                    v[20] = bigint((long)pending);
                    v[21] = integer(levels);
                    v[22] = text(db_hnsw_quantization(r.ix));
                }
            }
            v[13] = text(r.ix ? db_index_method_name(r.ix->options.method) : method_name(&r));
            v[14] = text(r.ix ? "secondary chains" : r.u ? "unique map" : "primary key map");
            v[15] = boolean(r.ix && (db_text_index_built(r.ix) || db_json_index_built(r.ix)));
            v[0] = schema_text(r.table->name, schema);
            v[1] = text(db_bare_name(r.table->name));
            v[2] = text(r.index_name);
            v[3] = text(r.primary ? "primary key" : r.unique ? "unique" : "index");
            v[4] = text(method_name(&r));
            if (r.u) {
                db_map_spec_text(r.u->map.spec, spec, sizeof(spec));
                v[5] = text(spec);
                v[6] = bigint((long)db_map_size(&r.u->map));
            } else if (r.ix) {
                size_t pairs, pending, height;
                int kind;
                db_map_spec_text(r.ix->options.map, spec, sizeof(spec));
                v[5] = text(spec);
                v[6] = bigint((long)db_map_size(&r.ix->chains.heads));
                db_order_spec_text(r.ix->options.order, order, sizeof(order));
                v[7] = text(order);
                v[8] = boolean(db_index_order_state(r.ix, &pairs, &pending, &height, &kind));
                if (r.ix->order) {
                    /* What holds the view now: auto's array or tree. */
                    if (DB_MAP_KIND(r.ix->options.order) == DB_ORDER_AUTO)
                        v[9] = text(kind == DB_ORDER_AB ? "ab(a=16,b=64)" : "array");
                    else v[9] = text(order);
                    v[10] = bigint((long)pairs);
                    v[11] = bigint((long)pending);
                    if (height) v[12] = bigint((long)height);
                }
            } else v[5] = text("row id");
            status = db_info_append(db, view, v);
        }
        return status;
    case INFO_DSADB_STRUCTURES: {
        static const char *const map_notes[DB_MAP_KINDS] = {
            "Swiss table: open addressing that matches a word of control bytes at a time (Abseil, hashbrown)",
            "Robin Hood hashing: linear probing whose entries yield to ones further from home; deletion shifts "
            "back, so probe lengths stay short and even",
            "cuckoo hashing (Pagh and Rodler), d-ary and bucketized, with a stash: a lookup probes at most "
            "ways x slots places",
            "open addressing with a chosen probe sequence and collision discipline",
            "coalesced hashing (Williams; Vitter): chains through the table's own slots, overflow to a cellar",
            "linear hashing (Litwin): grows and shrinks one bucket at a time, splits in round-robin order",
            "extendible hashing (Fagin et al.): a directory of buckets that split one at a time"
        };
        static const char *const order_notes[DB_ORDER_KINDS] = {
            "the sorted array while reads dominate; once writes keep coming between reads of a view of 4096 "
            "pairs or more, an (a,b)-tree (a=16, b=64) that takes each write in O(log n)",
            "a sorted array: the cheapest reads; writes are noted and merged in one pass by the next reader",
            "(a,b)-tree (Huddleston and Mehlhorn) with subtree counts and linked levels: O(log n) rank and "
            "select, O(1) steps, each write taken in O(log n)",
            "weight-balanced tree, BB[alpha] (Nievergelt and Reingold), rotations chosen by delta and gamma",
            "randomized binary search tree (Martinez and Roura): balanced in expectation for any input order",
            "treap with subtree sizes (Aragon and Seidel)",
            "AVL tree with subtree sizes",
            "chromatic tree (Nurmi and Soisalon-Soininen): a red-black tree with relaxed balance, its "
            "rebalancing deferred to readers when asked",
            "no ordered view: ranges, ORDER BY and MIN/MAX read the table; equality still uses the map"
        };
        static const char *const scheduler_notes[DB_CC_KINDS] = {
            "a transaction locks every row it wrote while others run: they wait for it (strict two-phase "
            "locking of writes, the default)",
            "no locks: whoever commits a row first wins, the others that wrote it fail with 40001 (Kung and "
            "Robinson's validation, done forward at commit)",
            "locks on the rows that met `hot` conflicts within the last `window` x 256 commits, optimistic on "
            "the others (Wang and Kimura's mostly optimistic concurrency control)"
        };
        static const char *const deadlock_notes[DB_DEADLOCK_KINDS] = {
            "a statement waits for the holder; one whose waits form a cycle fails with 40P01 (the default)",
            "a statement never waits: a locked row fails it with 55P03",
            "an older transaction waits for a younger, a younger fails with 40P01 (Rosenkrantz, Stearns and "
            "Lewis)",
            "an older transaction dooms the younger holder (40001) and goes on, a younger waits (Rosenkrantz, "
            "Stearns and Lewis)"
        };
        static const char *const families[4] = {"map", "order", "scheduler", "deadlock"};
        int family, k;
        for (family = 0; family < 4 && status == DB_OK; family++)
            for (k = 0; status == DB_OK; k++) {
                const char *name;
                char parameters[200];
                if (!db_spec_choice(family, k, &name, parameters, sizeof(parameters))) break;
                nulls(v, 5);
                v[0] = text(families[family]);
                v[1] = text(name);
                if (parameters[0]) v[2] = text(parameters);
                v[3] = text(family == 3 ? "deadlock_policy" : family == 2 ? "concurrency_control" :
                            family ? "index_order; CREATE INDEX ... WITH (order = ...)" :
                            db_map_spec_reserves(DB_MAP_SPEC(k, 0, 0, 0)) ?
                            "unique_map, index_map, join_map, group_map, distinct_map; CREATE INDEX ... WITH "
                            "(map = ...)" : "join_map, group_map, distinct_map");
                v[4] = text(family == 3 ? deadlock_notes[k] : family == 2 ? scheduler_notes[k] :
                            family ? order_notes[k] : map_notes[k]);
                status = db_info_append(db, view, v);
            }
        return status;
    }
    case INFO_PG_STAT_STATEMENTS:
        for (i = 0; status == DB_OK && i < db->query_stats_count; i++) {
            const db_query_stats_t *e;
            double mean, variance;
            e = &db->query_stats[i];
            if (!e->calls) continue;
            mean = e->total / (double)e->calls;
            variance = e->squares / (double)e->calls - mean * mean;
            nulls(v, 12);
            v[0] = integer(e->userid);
            v[1] = integer(16384);
            v[2] = boolean(1);
            v[3] = bigint((long)(e->hash & 0x7FFFFFFFUL));
            v[4] = text(e->query);
            v[4].u.basic.text.size = e->size;
            v[5] = bigint((long)e->calls);
            v[6] = real(e->total);
            v[7] = real(e->minimum);
            v[8] = real(e->maximum);
            v[9] = real(mean);
            v[10] = real(variance > 0 ? sqrt(variance) : 0.0);
            v[11] = bigint((long)e->rows);
            status = db_info_append(db, view, v);
        }
        return status;
    case INFO_PG_TABLESPACE:
        nulls(v, 5);
        v[0] = integer(1663);
        v[1] = text("pg_default");
        v[2] = integer(10);
        status = db_info_append(db, view, v);
        if (status == DB_OK) {
            v[0] = integer(1664);
            v[1] = text("pg_global");
            status = db_info_append(db, view, v);
        }
        return status;
    case INFO_PG_LANGUAGE: {
        static const struct { long oid; const char *name; int pl; } languages[] = {
            {12, "internal", 0}, {13, "c", 0}, {14, "sql", 1}, {DB_PG_PLPGSQL_OID, "plpgsql", 1}
        };
        for (i = 0; status == DB_OK && i < 4; i++) {
            nulls(v, 9);
            v[0] = integer(languages[i].oid);
            v[1] = text(languages[i].name);
            v[2] = integer(10);
            v[3] = boolean(languages[i].pl);
            v[4] = boolean(languages[i].pl);
            v[5] = v[6] = v[7] = integer(0);
            status = db_info_append(db, view, v);
        }
        return status;
    }
    case INFO_PG_ENUM: {
        size_t cursor;
        const void *key;
        void *entry;
        cursor = 0;
        while (status == DB_OK && ds_rh_map_next(&db->catalog, &cursor, &key, &entry)) {
            db_table_t *d;
            const char *label;
            long k;
            d = *(db_table_t **)entry;
            if (!db_is_domain(d)) continue;
            label = db_enum_labels(db, d->name);
            for (k = 1; status == DB_OK && label && *label; k++, label += strlen(label) + 1) {
                char tag[32];
                sprintf(tag, "%ld", k);
                v[0] = integer(tagged_oid(d->name, 5, tag));
                v[1] = integer(db_pg_name_oid(d->name));
                v[2] = real((double)k);
                v[3] = text(label);
                status = db_info_append(db, view, v);
            }
        }
        return status;
    }
    case INFO_PG_INDEXES:
        memset(&w, 0, sizeof(w));
        while (status == DB_OK && relation_next(db, &w, &r)) {
            char *definition;
            if (r.kind != 'i') continue;
            status = index_definition(db, &r, &definition);
            if (status != DB_OK) return status;
            nulls(v, 5);
            v[0] = schema_text(r.table->name, schema);
            v[1] = text(db_bare_name(r.table->name));
            v[2] = text(r.index_name);
            v[4] = text(definition);
            status = db_info_append(db, view, v);
            db_free(db, definition);
        }
        return status;
    case INFO_PG_MATVIEWS:
        memset(&w, 0, sizeof(w));
        while (status == DB_OK && relation_next(db, &w, &r)) {
            if (r.kind != 'm') continue;
            nulls(v, 7);
            v[0] = schema_text(r.table->name, schema);
            v[1] = text(db_bare_name(r.table->name));
            v[2] = text(db_schema_owner(db, r.table->name));
            v[4] = boolean(index_count(r.table) > 0);
            v[5] = boolean(1);
            {
                char *query;
                query = db_matview_text(db, r.table->name);
                v[6] = text(query);
                status = db_info_append(db, view, v);
                db_free(db, query);
            }
        }
        return status;
    default:
        /* Inheritance, policies, triggers, statistics objects,
         * publications, dependencies, rules, extensions: none here. */
        return DB_OK;
    }
}

/* ---- functions ------------------------------------------------------------- */

/* PostgreSQL's hash_bytes (Bob Jenkins' lookup3, src/common/hashfn.c),
 * byte by byte as its little-endian path reads; 32-bit arithmetic kept
 * in unsigned long. */
#define HASH_ROT(x, k) ((((x) << (k)) | ((x) >> (32 - (k)))) & 0xFFFFFFFFUL)
#define HASH_MIX(a, b, c) \
    { \
        a = (a - c) & 0xFFFFFFFFUL; a ^= HASH_ROT(c, 4); c = (c + b) & 0xFFFFFFFFUL; \
        b = (b - a) & 0xFFFFFFFFUL; b ^= HASH_ROT(a, 6); a = (a + c) & 0xFFFFFFFFUL; \
        c = (c - b) & 0xFFFFFFFFUL; c ^= HASH_ROT(b, 8); b = (b + a) & 0xFFFFFFFFUL; \
        a = (a - c) & 0xFFFFFFFFUL; a ^= HASH_ROT(c, 16); c = (c + b) & 0xFFFFFFFFUL; \
        b = (b - a) & 0xFFFFFFFFUL; b ^= HASH_ROT(a, 19); a = (a + c) & 0xFFFFFFFFUL; \
        c = (c - b) & 0xFFFFFFFFUL; c ^= HASH_ROT(b, 4); b = (b + a) & 0xFFFFFFFFUL; \
    }
#define HASH_FINAL(a, b, c) \
    { \
        c ^= b; c = (c - HASH_ROT(b, 14)) & 0xFFFFFFFFUL; \
        a ^= c; a = (a - HASH_ROT(c, 11)) & 0xFFFFFFFFUL; \
        b ^= a; b = (b - HASH_ROT(a, 25)) & 0xFFFFFFFFUL; \
        c ^= b; c = (c - HASH_ROT(b, 16)) & 0xFFFFFFFFUL; \
        a ^= c; a = (a - HASH_ROT(c, 4)) & 0xFFFFFFFFUL; \
        b ^= a; b = (b - HASH_ROT(a, 14)) & 0xFFFFFFFFUL; \
        c ^= b; c = (c - HASH_ROT(b, 24)) & 0xFFFFFFFFUL; \
    }

static long pg_hash_bytes(const unsigned char *k, size_t keylen)
{
    unsigned long a, b, c, len;
    len = (unsigned long)keylen;
    a = b = c = (0x9e3779b9UL + len + 3923095UL) & 0xFFFFFFFFUL;
    while (len >= 12) {
        a = (a + (k[0] | (unsigned long)k[1] << 8 | (unsigned long)k[2] << 16 | (unsigned long)k[3] << 24)) &
            0xFFFFFFFFUL;
        b = (b + (k[4] | (unsigned long)k[5] << 8 | (unsigned long)k[6] << 16 | (unsigned long)k[7] << 24)) &
            0xFFFFFFFFUL;
        c = (c + (k[8] | (unsigned long)k[9] << 8 | (unsigned long)k[10] << 16 | (unsigned long)k[11] << 24)) &
            0xFFFFFFFFUL;
        HASH_MIX(a, b, c);
        k += 12;
        len -= 12;
    }
    /* The last 11 bytes; c's lowest byte is the length's. */
    switch (len) {
    case 11: c += (unsigned long)k[10] << 24; /* fall through */
    case 10: c += (unsigned long)k[9] << 16; /* fall through */
    case 9: c += (unsigned long)k[8] << 8; /* fall through */
    case 8: b += (unsigned long)k[7] << 24; /* fall through */
    case 7: b += (unsigned long)k[6] << 16; /* fall through */
    case 6: b += (unsigned long)k[5] << 8; /* fall through */
    case 5: b += k[4]; /* fall through */
    case 4: a += (unsigned long)k[3] << 24; /* fall through */
    case 3: a += (unsigned long)k[2] << 16; /* fall through */
    case 2: a += (unsigned long)k[1] << 8; /* fall through */
    case 1: a += k[0]; /* fall through */
    default: break;
    }
    a &= 0xFFFFFFFFUL;
    b &= 0xFFFFFFFFUL;
    c &= 0xFFFFFFFFUL;
    HASH_FINAL(a, b, c);
    return c >= 0x80000000UL ? -(long)(0xFFFFFFFFUL - c) - 1 : (long)c;
}

static const struct { const char *name; int code; size_t lo, hi; int type; } functions[] = {
    {"format_type", PGF_FORMAT_TYPE, 2, 2, DB_TEXT}, {"pg_get_expr", PGF_GET_EXPR, 2, 3, DB_TEXT},
    {"pg_get_indexdef", PGF_GET_INDEXDEF, 1, 3, DB_TEXT},
    {"pg_get_replica_identity_index", PGF_REPLICA_IDENTITY_INDEX, 1, 1, DB_INTEGER},
    {"pg_get_constraintdef", PGF_GET_CONSTRAINTDEF, 1, 2, DB_TEXT},
    {"pg_get_viewdef", PGF_GET_VIEWDEF, 1, 2, DB_TEXT},
    {"pg_get_function_result", PGF_FUNCTION_RESULT, 1, 1, DB_TEXT},
    {"pg_get_function_arguments", PGF_FUNCTION_ARGUMENTS, 1, 1, DB_TEXT},
    {"pg_get_function_identity_arguments", PGF_FUNCTION_IDENTITY, 1, 1, DB_TEXT},
    {"pg_encoding_to_char", PGF_ENCODING_TO_CHAR, 1, 1, DB_TEXT},
    {"obj_description", PGF_OBJ_DESCRIPTION, 1, 2, DB_TEXT},
    {"col_description", PGF_COL_DESCRIPTION, 2, 2, DB_TEXT},
    {"shobj_description", PGF_OBJ_DESCRIPTION, 2, 2, DB_TEXT},
    {"pg_get_userbyid", PGF_GET_USERBYID, 1, 1, DB_TEXT},
    {"pg_table_is_visible", PGF_TABLE_IS_VISIBLE, 1, 1, DB_BOOLEAN},
    {"pg_type_is_visible", PGF_IS_VISIBLE, 1, 1, DB_BOOLEAN},
    {"pg_function_is_visible", PGF_IS_VISIBLE, 1, 1, DB_BOOLEAN},
    {"pg_collation_is_visible", PGF_IS_VISIBLE, 1, 1, DB_BOOLEAN},
    {"pg_relation_is_publishable", PGF_FALSE, 1, 1, DB_BOOLEAN},
    {"pg_partition_ancestors", PGF_SAME, 1, 1, DB_INTEGER},
    {"pg_table_size", PGF_TABLE_SIZE, 1, 1, DB_BIGINT},
    {"pg_relation_size", PGF_RELATION_SIZE, 1, 2, DB_BIGINT},
    {"pg_total_relation_size", PGF_TOTAL_SIZE, 1, 1, DB_BIGINT},
    {"pg_indexes_size", PGF_INDEXES_SIZE, 1, 1, DB_BIGINT},
    {"pg_size_pretty", PGF_SIZE_PRETTY, 1, 1, DB_TEXT},
    {"pg_get_statisticsobjdef_columns", PGF_NULL_TEXT, 1, 1, DB_TEXT},
    {"pg_get_triggerdef", PGF_TRIGGERDEF, 1, 2, DB_TEXT},
    {"pg_get_serial_sequence", PGF_SERIAL_SEQUENCE, 2, 2, DB_TEXT},
    {"quote_ident", PGF_QUOTE_IDENT, 1, 1, DB_TEXT},
    {"pg_stat_statements_reset", PGF_STAT_STATEMENTS_RESET, 0, 3, DB_TEXT},
    {"pg_backend_pid", PGF_BACKEND_PID, 0, 0, DB_INTEGER},
    {"pg_trigger_depth", PGF_TRIGGER_DEPTH, 0, 0, DB_INTEGER},
    {"has_table_privilege", PGF_HAS_TABLE, 2, 3, DB_BOOLEAN},
    {"has_sequence_privilege", PGF_HAS_TABLE, 2, 3, DB_BOOLEAN},
    {"has_schema_privilege", PGF_HAS_SCHEMA, 2, 3, DB_BOOLEAN},
    {"has_database_privilege", PGF_HAS_DATABASE, 2, 3, DB_BOOLEAN},
    {"pg_has_role", PGF_HAS_ROLE, 2, 3, DB_BOOLEAN},
    {"pg_cancel_backend", PGF_CANCEL_BACKEND, 1, 1, DB_BOOLEAN},
    {"pg_notify", PGF_NOTIFY, 2, 2, DB_TEXT},
    {"hashtext", PGF_HASHTEXT, 1, 1, DB_INTEGER},
    {"pg_is_in_recovery", PGF_IS_IN_RECOVERY, 0, 0, DB_BOOLEAN},
    {"pg_current_wal_lsn", PGF_CURRENT_WAL_LSN, 0, 0, DB_TEXT},
    {"pg_current_wal_flush_lsn", PGF_CURRENT_WAL_LSN, 0, 0, DB_TEXT},
    {"pg_current_wal_insert_lsn", PGF_CURRENT_WAL_LSN, 0, 0, DB_TEXT},
    {"pg_last_wal_replay_lsn", PGF_LAST_WAL_REPLAY_LSN, 0, 0, DB_TEXT},
    {"pg_last_wal_receive_lsn", PGF_LAST_WAL_REPLAY_LSN, 0, 0, DB_TEXT},
    {"pg_last_xact_replay_timestamp", PGF_LAST_XACT_REPLAY_TIMESTAMP, 0, 0, DB_TIMESTAMP_TZ},
    {"pg_switch_wal", PGF_SWITCH_WAL, 0, 0, DB_TEXT},
    {"pg_promote", PGF_PROMOTE, 0, 2, DB_BOOLEAN},
    {"pg_wal_lsn_diff", PGF_WAL_LSN_DIFF, 2, 2, DB_INTEGER},
    {"pg_wal_replay_pause", PGF_REPLAY_PAUSE, 0, 0, DB_TEXT},
    {"pg_wal_replay_resume", PGF_REPLAY_RESUME, 0, 0, DB_TEXT},
    {"pg_is_wal_replay_paused", PGF_REPLAY_PAUSED, 0, 0, DB_BOOLEAN},
    {"pg_get_wal_replay_pause_state", PGF_REPLAY_PAUSE_STATE, 0, 0, DB_TEXT},
    {"pg_reload_conf", PGF_RELOAD_CONF, 0, 0, DB_BOOLEAN},
    {"pg_database_size", PGF_DATABASE_SIZE, 1, 1, DB_BIGINT},
    {"pg_postmaster_start_time", PGF_START_TIME, 0, 0, DB_TIMESTAMP_TZ},
    {"pg_conf_load_time", PGF_START_TIME, 0, 0, DB_TIMESTAMP_TZ},
    {"txid_current", PGF_TXID_CURRENT, 0, 0, DB_BIGINT},
    {"pg_current_xact_id", PGF_TXID_CURRENT, 0, 0, DB_BIGINT},
    {"txid_current_if_assigned", PGF_TXID_IF_ASSIGNED, 0, 0, DB_BIGINT},
    {"pg_current_xact_id_if_assigned", PGF_TXID_IF_ASSIGNED, 0, 0, DB_BIGINT},
    {"pg_stat_reset", PGF_STAT_RESET, 0, 0, DB_TEXT},
    {"pg_stat_reset_shared", PGF_STAT_RESET_SHARED, 1, 1, DB_TEXT},
    {"pg_stat_reset_single_table_counters", PGF_STAT_RESET_TABLE, 1, 1, DB_TEXT},
    {"pg_terminate_backend", PGF_TERMINATE_BACKEND, 1, 2, DB_BOOLEAN},
    {"dsadb_regclass", PGF_REGCLASS, 1, 1, DB_TEXT}, {"dsadb_regtype", PGF_REGTYPE, 1, 1, DB_TEXT},
    {"dsadb_regnamespace", PGF_REGNAMESPACE, 1, 1, DB_TEXT}, {"dsadb_regrole", PGF_REGROLE, 1, 1, DB_TEXT},
    {"dsadb_regproc", PGF_REGPROC, 1, 1, DB_TEXT},
    {"dsadb_ledger_digest", PGF_LEDGER_DIGEST, 0, 0, DB_TEXT},
    {"dsadb_ledger_verify", PGF_LEDGER_VERIFY, 1, 1, DB_BIGINT},
    {"acldefault", PGF_ACLDEFAULT, 2, 2, DB_ARRAY + DB_TEXT},
    {"pg_get_function_sqlbody", PGF_FUNCTION_SQLBODY, 1, 1, DB_TEXT}
};
#define FUNCTION_COUNT (sizeof(functions) / sizeof(functions[0]))

/* Whether regproc names a function: a type's input or output, one of
 * these catalogs' functions, or a routine of the database's. */
int db_pg_regproc_known(db_t *db, const char *name)
{
    static const char *const more[] = { "array_in", "array_out", "record_in", "record_out", "enum_in",
                                         "enum_out", "domain_in", "range_in", "range_out", "multirange_in",
                                         "multirange_out" };
    char in[80], out[80];
    size_t i, cursor;
    const void *key;
    void *entry;
    for (i = 0; i < TYPE_COUNT; i++) {
        type_io(&types[i], in, out);
        if (!strcmp(in, name) || !strcmp(out, name)) return 1;
    }
    for (i = 0; i < sizeof(more) / sizeof(more[0]); i++)
        if (!strcmp(more[i], name)) return 1;
    for (i = 0; i < FUNCTION_COUNT; i++)
        if (!strcmp(functions[i].name, name)) return 1;
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &entry)) {
        db_table_t *f;
        f = *(db_table_t **)entry;
        if (db_is_function(f) && strlen(name) == db_routine_name_length(db_bare_name(f->name)) &&
            !strncmp(db_bare_name(f->name), name, strlen(name)))
            return 1;
    }
    return 0;
}

int db_pg_function(const char *name, size_t args)
{
    size_t i;
    for (i = 0; i < FUNCTION_COUNT; i++)
        if (!strcmp(functions[i].name, name) && args >= functions[i].lo && args <= functions[i].hi)
            return functions[i].code;
    return -1;
}

int db_pg_function_type(int code)
{
    size_t i;
    for (i = 0; i < FUNCTION_COUNT; i++)
        if (functions[i].code == code) return functions[i].type;
    return DB_TEXT;
}

static db_status_t text_result_n(db_stmt_t *s, const char *t, size_t size, db_value_t *out)
{
    char *copy;
    db_value_clear(out);
    if (!t) return DB_OK;
    copy = (char *)db_text_alloc(s, size + 1);
    if (!copy) return db_alloc_error(s->db);
    memcpy(copy, t, size);
    copy[size] = '\0';
    out->type = DB_TEXT;
    out->u.basic.text.data = copy;
    out->u.basic.text.size = size;
    return DB_OK;
}

static db_status_t text_result(db_stmt_t *s, const char *t, db_value_t *out)
{
    return text_result_n(s, t, t ? strlen(t) : 0, out);
}

/* A view's query as pg_get_viewdef gives it: ending in ';'. */
static db_status_t view_definition(db_stmt_t *s, const char *query, db_value_t *out)
{
    size_t n;
    char *copy;
    n = strlen(query);
    while (n && (query[n - 1] == ' ' || query[n - 1] == '\n' || query[n - 1] == '\t')) n--;
    copy = (char *)db_text_alloc(s, n + 2);
    if (!copy) return db_alloc_error(s->db);
    memcpy(copy, query, n);
    if (!n || query[n - 1] != ';') copy[n++] = ';';
    copy[n] = '\0';
    db_value_clear(out);
    out->type = DB_TEXT;
    out->u.basic.text.data = copy;
    out->u.basic.text.size = n;
    return DB_OK;
}

static long oid_argument(const db_value_t *v)
{
    if (v->type == DB_TEXT) return strtol(v->u.basic.text.data, NULL, 10);
    if (v->type == DB_BIGINT || v->type == DB_DECIMAL || v->type == DB_DOUBLE) {
        char digits[64];
        digits[db_format_number(v, digits)] = '\0';
        return strtol(digits, NULL, 10);
    }
    return v->u.basic.integer;
}

/* A relation's pages as PostgreSQL's would be (sizes.c): a table's heap
 * (its TOAST relation's too in *toast), an index's B-tree, a sequence's
 * page, a view's none. */
static long size_estimate(db_t *db, const relation_t *r, long *toast)
{
    if (toast) *toast = 0;
    if (r->kind == 'i') {
        return db_pg_index_bytes(db, r->table, r->columns, r->count, r->include, r->include_count);
    }
    if (r->kind == 'S') return 8192L;
    if (r->kind == 'v' || r->kind == 'f') return 0;
    return db_pg_heap_bytes(db, r->table, toast);
}

/* A text argument as a C string (cut at size - 1 bytes). */
static void text_copy(const db_value_t *v, char *out, size_t size)
{
    size_t n;
    n = v->u.basic.text.size < size - 1 ? v->u.basic.text.size : size - 1;
    memcpy(out, v->u.basic.text.data, n);
    out[n] = '\0';
}

/* 1 when each privilege of list (comma-separated, maybe WITH GRANT
 * OPTION) is one of allowed's; -1 otherwise. */
static int privileges_known(const char *list, const char *allowed)
{
    char word[24];
    const char *p, *a;
    size_t n, m;
    for (p = list; *p;) {
        while (*p == ' ' || *p == ',') p++;
        if (!*p) break;
        for (n = 0; p[n] && p[n] != ' ' && p[n] != ','; n++)
            if (n < 23) word[n] = (char)(p[n] >= 'a' && p[n] <= 'z' ? p[n] - 32 : p[n]);
        word[n < 23 ? n : 23] = '\0';
        for (a = allowed; *a; a += m + (a[m] == ',')) {
            for (m = 0; a[m] && a[m] != ','; m++) continue;
            if (m == strlen(word) && !strncmp(a, word, m)) break;
        }
        if (!*a) return -1;
        p += n;
        while (*p == ' ') p++;
        if ((p[0] | 32) == 'w') while (*p && *p != ',') p++;
    }
    return 1;
}

/* Whether list names privilege (any case, any place in it). */
static int any_word(const char *list, const char *privilege)
{
    const char *p;
    size_t n, i;
    n = strlen(privilege);
    for (p = list; *p; p++) {
        if (p != list && p[-1] != ' ' && p[-1] != ',') continue;
        for (i = 0; i < n && p[i] && (p[i] | 32) == (privilege[i] | 32); i++) continue;
        if (i == n && (!p[n] || p[n] == ' ' || p[n] == ',')) return 1;
    }
    return 0;
}

static long catalog_oid(const char *name);

/* A table, view or sequence of the catalog, whatever the session may see
 * of it (a privilege function asks about any). */
static int relation_entry(const db_table_t *t)
{
    return !(db_history_name(t->name) || t->name[0] == '.' || db_is_schema(t) || db_is_function(t) ||
             db_is_trigger(t) || db_is_assertion(t) || db_is_domain(t) || db_is_module(t) || t->info);
}

/* The key of the relation with oid. */
static int relation_key_of(db_t *db, long oid, char *out, size_t size)
{
    size_t cursor;
    const void *key;
    void *entry;
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &entry)) {
        const db_table_t *t;
        t = *(db_table_t **)entry;
        if (!relation_entry(t) || db_pg_name_oid(t->name) != oid || strlen(t->name) >= size) continue;
        strcpy(out, t->name);
        return 1;
    }
    return 0;
}

/* The key of the relation a name names ([schema.]name, quoted or not). */
static int relation_key_named(db_t *db, const char *name, char *out, size_t size)
{
    char plain[200];
    const char *k;
    db_table_t **found;
    size_t i, n;
    int pass;
    for (pass = 0; pass < 2; pass++) {
        for (i = n = 0; name[i] && n + 1 < sizeof(plain); i++)
            if (name[i] != '"') plain[n++] = (char)(pass && name[i] >= 'A' && name[i] <= 'Z' ? name[i] + 32 : name[i]);
        plain[n] = '\0';
        k = !strncmp(plain, "public.", 7) ? plain + 7 : plain;
        found = (db_table_t **)ds_rh_map_get(&db->catalog, &k);
        if (found && relation_entry(*found) && strlen((*found)->name) < size) {
            strcpy(out, (*found)->name);
            return 1;
        }
    }
    return 0;
}

/* The relation a text names, as the regclass of it: a table, view,
 * sequence or index of the name (quoted, or folded to lower case; under
 * public. or not); 42P01 for none. */
static db_status_t relation_named(db_t *db, const db_value_t *v, relation_t *r)
{
    char name[200], key[200], folded[200], message[260];
    const char *bare;
    walk_t w;
    size_t i, n;
    int quoted;
    text_copy(v, name, sizeof(name));
    if (relation_key_named(db, name, key, sizeof(key))) {
        memset(&w, 0, sizeof(w));
        while (relation_next(db, &w, r))
            if (r->kind != 'i' && r->table && !strcmp(r->table->name, key)) return DB_OK;
    }
    bare = !strncmp(name, "public.", 7) ? name + 7 : name;
    quoted = bare[0] == '"';
    for (i = n = 0; bare[i] && n + 1 < sizeof(folded); i++)
        if (bare[i] != '"') folded[n++] = (char)(!quoted && bare[i] >= 'A' && bare[i] <= 'Z' ? bare[i] + 32 : bare[i]);
    folded[n] = '\0';
    memset(&w, 0, sizeof(w));
    while (relation_next(db, &w, r))
        if (r->kind == 'i' && r->index_name && !strcmp(r->index_name, folded)) return DB_OK;
    sprintf(message, "relation \"%.200s\" does not exist", name);
    return db_fail_state(db, "42P01", DB_NOT_FOUND, 0, message);
}

/* A schema's name by its oid (namespace_oid). */
static int schema_name_of(db_t *db, long oid, char *out, size_t size)
{
    size_t cursor;
    const void *key;
    void *entry;
    if (oid == 2200) { strcpy(out, "public"); return 1; }
    if (oid == 11) { strcpy(out, "pg_catalog"); return 1; }
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &entry)) {
        db_table_t *t;
        size_t n;
        t = *(db_table_t **)entry;
        if (!db_is_schema(t) || db_pg_name_oid(t->name) != oid) continue;
        n = strlen(t->name);
        if (!n || n > size) return 0;
        memcpy(out, t->name, n - 1);
        out[n - 1] = '\0';
        return 1;
    }
    return 0;
}

db_status_t db_pg_function_call(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    db_t *db;
    char buffer[2400];
    relation_t r;
    constraint_t c;
    long oid;
    int code;
    db = s->db;
    code = (int)ins->value.u.basic.integer;
    db_value_clear(out);
    oid = ins->index ? oid_argument(&args[0]) : 0;
    if (code != PGF_FORMAT_TYPE && code != PGF_NOTIFY) {
        size_t k;
        for (k = 1; k < ins->index; k++)
            if (args[k].type == DB_NULL) return DB_OK;
    }
    switch (code) {
    case PGF_ACLDEFAULT:
        /* An object's default privileges: none listed, as grants are
         * dsadb's own (pg_dump then writes no GRANT or REVOKE). */
        return DB_OK;
    case PGF_FUNCTION_SQLBODY:
        return function_body(s, oid, out);
    case PGF_TRIGGERDEF:
        return trigger_definition(s, oid, out);
    case PGF_LEDGER_DIGEST:
        return db_ledger_digest(s, out);
    case PGF_LEDGER_VERIFY:
        return db_ledger_verify(s, &args[0], out);
    case PGF_FORMAT_TYPE:
        format_type(db, oid, args[1].type == DB_NULL ? -1 : oid_argument(&args[1]), buffer);
        return text_result(s, buffer, out);
    case PGF_GET_EXPR:
        if (args[0].type != DB_TEXT) return DB_OK;
        *out = args[0];
        return DB_OK;
    case PGF_GET_INDEXDEF: {
        char *definition;
        db_status_t status;
        if (!relation_by_oid(db, oid, &r) || r.kind != 'i') return DB_OK;
        if (ins->index >= 2 && oid_argument(&args[1]) > 0) {
            long k;
            k = oid_argument(&args[1]);
            if (k > (long)r.count) return DB_OK;
            if ((size_t)k - 1 == r.expression_at)
                return text_result_n(s, r.expression.data, r.expression.size, out);
            buffer[0] = '\0';
            put_ident(buffer, column_name(r.table, r.columns[k - 1]));
            return text_result(s, buffer, out);
        }
        status = index_definition(db, &r, &definition);
        if (status == DB_OK) status = text_result(s, definition, out);
        db_free(db, definition);
        return status;
    }
    case PGF_REPLICA_IDENTITY_INDEX: {
        /* What identifies a replicated row: the index REPLICA IDENTITY
         * USING INDEX names, or with DEFAULT the primary key's. */
        walk_t w;
        size_t key[DB_MAX_COLUMNS], keys;
        int mode;
        memset(&w, 0, sizeof(w));
        while (relation_next(db, &w, &r)) {
            if (r.kind != 'i' || r.table_oid != oid) continue;
            mode = db_replica_identity(db, r.table, key, &keys, NULL);
            if ((mode == 'd' && r.primary) || (mode == 'i' && identity_index(db, &r))) {
                *out = integer(r.oid);
                return DB_OK;
            }
        }
        return DB_OK;
    }
    case PGF_GET_CONSTRAINTDEF:
        if (!constraint_by_oid(db, oid, &c)) return DB_OK;
        constraint_definition(&c, buffer, sizeof(buffer));
        return text_result(s, buffer, out);
    case PGF_GET_VIEWDEF:
        /* The query, ending in ';' as PostgreSQL's does (pg_dump takes
         * the last character off). */
        if (args[0].type == DB_TEXT && !strtol(args[0].u.basic.text.data, NULL, 10)) {
            /* By name. */
            const char *name;
            db_table_t **found;
            name = args[0].u.basic.text.data;
            found = (db_table_t **)ds_rh_map_get(&db->catalog, &name);
            if (!found || !(*found)->view_text) return DB_OK;
            return view_definition(s, (*found)->view_text, out);
        }
        if (!relation_by_oid(db, oid, &r)) return DB_OK;
        if (r.kind == 'm') {
            char *query;
            db_status_t status;
            query = db_matview_text(db, r.table->name);
            status = query ? view_definition(s, query, out) : DB_OK;
            db_free(db, query);
            return status;
        }
        return r.table->view_text ? view_definition(s, r.table->view_text, out) : DB_OK;
    case PGF_FUNCTION_RESULT: case PGF_FUNCTION_ARGUMENTS: case PGF_FUNCTION_IDENTITY: {
        int found;
        db_status_t status;
        status = function_text(db, oid, code == PGF_FUNCTION_RESULT ? 1 : code == PGF_FUNCTION_IDENTITY ? 2 : 0,
                               buffer, sizeof(buffer), &found);
        if (status != DB_OK) return status;
        return found ? text_result(s, buffer, out) : DB_OK;
    }
    case PGF_ENCODING_TO_CHAR:
        return text_result(s, oid == 6 ? "UTF8" : oid == 0 ? "SQL_ASCII" : "", out);
    case PGF_OBJ_DESCRIPTION: case PGF_COL_DESCRIPTION: {
        comment_walk_t walk;
        db_status_t status;
        memset(&walk, 0, sizeof(walk));
        walk.oid = oid;
        walk.sub = code == PGF_COL_DESCRIPTION ? oid_argument(&args[1]) : 0;
        status = db_comment_each(db, description_row, &walk);
        if (status == DB_OK && walk.found) status = text_result(s, walk.found, out);
        db_free(db, walk.found);
        return status;
    }
    case PGF_GET_USERBYID: {
        size_t i, count;
        if (oid == 10) return text_result(s, "dsadb", out);
        count = db_role_count(db);
        for (i = 0; i < count; i++)
            if (db_pg_role_oid(db_role_name(db, i)) == oid) return text_result(s, db_role_name(db, i), out);
        sprintf(buffer, "unknown (OID=%ld)", oid);
        return text_result(s, buffer, out);
    }
    case PGF_TABLE_IS_VISIBLE: {
        const char *schema;
        if (!relation_by_oid(db, oid, &r)) return DB_OK;   /* NULL, as PostgreSQL's for no such oid. */
        out->type = DB_BOOLEAN;
        schema = db->session_schema;
        out->u.basic.integer = !db_schema_length(r.table->name) ||
                               (schema && db_schema_length(r.table->name) == strlen(schema) &&
                                !strncmp(r.table->name, schema, strlen(schema)));
        return DB_OK;
    }
    case PGF_IS_VISIBLE:
        out->type = DB_BOOLEAN;
        out->u.basic.integer = 1;
        return DB_OK;
    case PGF_FALSE:
        out->type = DB_BOOLEAN;
        out->u.basic.integer = 0;
        return DB_OK;
    case PGF_SAME:
        *out = integer(oid);
        return DB_OK;
    case PGF_RELATION_SIZE: case PGF_INDEXES_SIZE: case PGF_TABLE_SIZE: case PGF_TOTAL_SIZE: {
        /* pg_relation_size(r [, fork]): a fork's pages (a heap's free
         * space map, as its pages make it; the visibility map, made by
         * PostgreSQL's VACUUM, and the init fork, 0); pg_table_size, with
         * its free space map and its TOAST relation's; pg_indexes_size,
         * its indexes'; pg_total_relation_size, all of them. */
        long total, toast, fsm;
        walk_t w;
        toast = fsm = 0;
        if (args[0].type == DB_TEXT) {
            db_status_t status;
            status = relation_named(db, &args[0], &r);
            if (status != DB_OK) return status;
        } else if (!relation_by_oid(db, oid, &r)) return DB_OK;
        if (code == PGF_RELATION_SIZE && ins->index > 1) {
            char fork[16];
            text_copy(&args[1], fork, sizeof(fork));
            if (strcmp(fork, "main") && strcmp(fork, "fsm") && strcmp(fork, "vm") && strcmp(fork, "init"))
                return db_fail_state(db, "22023", DB_ERROR, 0, "invalid fork name");
            if (strcmp(fork, "main")) {
                total = !strcmp(fork, "fsm") && r.kind != 'i' && r.kind != 'S' ?
                        db_pg_fsm_bytes(size_estimate(db, &r, NULL)) : 0;
                *out = bigint(total);
                return DB_OK;
            }
        }
        total = code == PGF_INDEXES_SIZE ? 0 : size_estimate(db, &r, &toast);
        if (r.kind != 'i' && r.kind != 'S') fsm = db_pg_fsm_bytes(total);
        if (code != PGF_RELATION_SIZE && code != PGF_INDEXES_SIZE) total += toast + fsm;
        if ((code == PGF_INDEXES_SIZE || code == PGF_TOTAL_SIZE) && r.kind != 'i') {
            relation_t k;
            memset(&w, 0, sizeof(w));
            while (relation_next(db, &w, &k))
                if (k.kind == 'i' && k.table == r.table) total += size_estimate(db, &k, NULL);
        }
        *out = bigint(total);
        return DB_OK;
    }
    case PGF_SIZE_PRETTY:
        /* PostgreSQL's units and rounding, a NUMERIC's too (sizes.c). */
        return db_pg_size_pretty(s, &args[0], out);
    case PGF_SERIAL_SEQUENCE: {
        /* pg_get_serial_sequence(table, column): an identity's or a
         * nextval default's sequence. */
        const char *name;
        db_table_t **found;
        char text[200], key[200];
        size_t i;
        if (args[0].type != DB_TEXT || args[1].type != DB_TEXT) return DB_OK;
        /* The table as regclass reads it (quoted, or folded); the column
         * as written. */
        text_copy(&args[0], text, sizeof(text));
        name = relation_key_named(db, text, key, sizeof(key)) ? key : args[0].u.basic.text.data;
        if (!strncmp(name, "public.", 7)) name += 7;
        found = (db_table_t **)ds_rh_map_get(&db->catalog, &name);
        if (!found) return DB_OK;
        for (i = 0; i < ds_vec_size(&(*found)->columns); i++) {
            const db_column_t *col;
            col = (const db_column_t *)ds_vec_at(&(*found)->columns, i);
            if (strcmp(col->name, args[1].u.basic.text.data)) continue;
            if ((*found)->identity && (*found)->identity_column == i) {
                char key[160];
                db_identity_sequence_name(db, *found, key, sizeof(key));
                buffer[0] = '\0';
                if (!db_schema_length(key)) strcpy(buffer, "public.");
                qualified(key, buffer + strlen(buffer));
                return text_result(s, buffer, out);
            }
            if (db_sequence_default(col)) {
                buffer[0] = '\0';
                qualified(col->sequence, buffer);
                if (!db_schema_length(col->sequence)) {
                    memmove(buffer + 7, buffer, strlen(buffer) + 1);
                    memcpy(buffer, "public.", 7);
                }
                return text_result(s, buffer, out);
            }
        }
        return DB_OK;
    }
    case PGF_REGCLASS:
        if (!relation_by_oid(db, oid, &r)) {
            sprintf(buffer, "%ld", oid);
            return text_result(s, buffer, out);
        }
        buffer[0] = '\0';
        if (r.kind == 'i') {
            put_ident(buffer, r.index_name);
            return text_result(s, buffer, out);
        }
        qualified(relation_key(&r), buffer);
        return text_result(s, buffer, out);
    case PGF_REGTYPE:
        format_type(db, oid, -1, buffer);
        return text_result(s, buffer, out);
    case PGF_NOTIFY:
        /* NOTIFY's function (notify.c): a NULL channel is an empty one,
         * as a NULL payload is, as PostgreSQL's. */
        db_value_clear(out);
        if (args[0].type == DB_NULL) return db_notify(db, "", 0, "", 0);
        if (args[0].type != DB_TEXT || (args[1].type != DB_TEXT && args[1].type != DB_NULL))
            return db_fail_state(db, "42883", DB_TYPE, 0, "pg_notify takes a channel and a payload of text");
        return db_notify(db, args[0].u.basic.text.data, args[0].u.basic.text.size,
                         args[1].type == DB_TEXT ? args[1].u.basic.text.data : "",
                         args[1].type == DB_TEXT ? args[1].u.basic.text.size : 0);
    case PGF_CANCEL_BACKEND: case PGF_TERMINATE_BACKEND: {
        /* A request the server carries out after this statement: true when
         * a connection has that pid. */
        long pid;
        int found;
        size_t k;
        db_activity_t a;
        db_value_clear(out);
        if (args[0].type == DB_NULL) return DB_OK;
        pid = args[0].type == DB_INTEGER ? args[0].u.basic.integer : (long)db_to_double(&args[0]);
        found = 0;
        for (k = 0; db->activity && db->activity(db->activity_user, k, &a); k++)
            if (a.pid == pid) {
                found = 1;
                break;
            }
        out->type = DB_BOOLEAN;
        out->u.basic.integer = found;
        if (!found) return DB_OK;
        /* As PostgreSQL: the database owner signals anyone; another role
         * only a connection of a role it holds (or with pg_signal_backend),
         * never the owner's. */
        if (!db_is_owner_user(db_current_user(db)) &&
            (!a.user || db_is_owner_user(a.user) ||
             (!db_session_holds(db, a.user) && !db_session_holds(db, "pg_signal_backend")))) {
            db_value_clear(out);
            return db_fail_state(db, "42501", DB_DENIED, 0, code == PGF_CANCEL_BACKEND ?
                                 "permission denied to cancel query" : "permission denied to terminate process");
        }
        if (!db->signals_ready) {
            ds_vec_init(&db->signals, sizeof(long) * 2, &db->context);
            db->signals_ready = 1;
        }
        {
            long request[2];
            request[0] = pid;
            request[1] = (long)(code == PGF_TERMINATE_BACKEND);
            if (ds_vec_push(&db->signals, request) != DS_OK) return db_alloc_error(db);
        }
        return DB_OK;
    }
    case PGF_IS_IN_RECOVERY:
        db_value_clear(out);
        out->type = DB_BOOLEAN;
        out->u.basic.integer = db->standby;
        return DB_OK;
    case PGF_CURRENT_WAL_LSN: case PGF_SWITCH_WAL: {
        /* Positions are the change stream's serials, shown as LSNs. */
        char text[40];
        if (db->standby)
            return db_fail_state(db, "55000", DB_STATE, 0, "recovery is in progress");
        if (code == PGF_SWITCH_WAL) (void)db_archive_switch(db);
        sprintf(text, "%lX/%lX", (DB_LSN_END(db->stream_serial) >> 16) >> 16,
                DB_LSN_END(db->stream_serial) & 0xFFFFFFFFUL);
        return text_result(s, text, out);
    }
    case PGF_LAST_WAL_REPLAY_LSN: {
        char text[40];
        db_value_clear(out);
        if (!db->standby) return DB_OK;
        sprintf(text, "%lX/%lX", (DB_LSN_END(db->stream_serial) >> 16) >> 16,
                DB_LSN_END(db->stream_serial) & 0xFFFFFFFFUL);
        return text_result(s, text, out);
    }
    case PGF_LAST_XACT_REPLAY_TIMESTAMP:
        db_value_clear(out);
        if (!db->standby || !db->applied_seconds) return DB_OK;
        if (db_temporal_from_seconds((double)db->applied_seconds + (double)db->applied_micros / 1e6,
                                     &out->u.temporal))
            out->type = DB_TIMESTAMP_TZ;
        return DB_OK;
    case PGF_REPLAY_PAUSE: case PGF_REPLAY_RESUME:
        /* A replica's server applies nothing while paused (server.c). */
        if (!db_is_owner_user(db_current_user(db)))
            return db_fail_state(db, "42501", DB_DENIED, 0, code == PGF_REPLAY_PAUSE ?
                                 "permission denied for function pg_wal_replay_pause" :
                                 "permission denied for function pg_wal_replay_resume");
        if (!db->standby) return db_fail_state(db, "55000", DB_STATE, 0, "recovery is not in progress");
        db->replay_paused = code == PGF_REPLAY_PAUSE;
        db_value_clear(out);
        return DB_OK;
    case PGF_REPLAY_PAUSED: case PGF_REPLAY_PAUSE_STATE:
        if (!db->standby) return db_fail_state(db, "55000", DB_STATE, 0, "recovery is not in progress");
        if (code == PGF_REPLAY_PAUSE_STATE) return text_result(s, db->replay_paused ? "paused" : "not paused", out);
        db_value_clear(out);
        out->type = DB_BOOLEAN;
        out->u.basic.integer = db->replay_paused;
        return DB_OK;
    case PGF_DATABASE_SIZE: {
        double bytes;
        db_status_t status;
        status = db_database_size(db, &bytes);
        if (status != DB_OK) return status;
        *out = bigint((long)bytes);
        return DB_OK;
    }
    case PGF_START_TIME:
        *out = stamp(db->open_time);
        return DB_OK;
    case PGF_TXID_CURRENT: case PGF_TXID_IF_ASSIGNED: {
        unsigned long xid;
        xid = db_stat_xid(db, code == PGF_TXID_CURRENT);
        if (!xid) return DB_OK;
        *out = bigint((long)xid);
        return DB_OK;
    }
    case PGF_STAT_RESET: case PGF_STAT_RESET_SHARED: case PGF_STAT_RESET_TABLE: {
        int target;
        if (!db_is_owner_user(db_current_user(db)))
            return db_fail_state(db, "42501", DB_DENIED, 0, "permission denied to reset statistics");
        target = 0;
        if (code == PGF_STAT_RESET_TABLE) {
            if (relation_by_oid(db, oid, &r) && r.kind != 'i') db_stat_reset(db, 0, r.table);
            return DB_OK;
        }
        if (code == PGF_STAT_RESET_SHARED) {
            const char *t;
            if (args[0].type != DB_TEXT) return DB_OK;
            t = args[0].u.basic.text.data;
            if (!strcmp(t, "bgwriter") || !strcmp(t, "checkpointer")) target = 1;
            else if (!strcmp(t, "wal")) target = 2;
            else if (!strcmp(t, "archiver")) target = 3;
            else if (strcmp(t, "io") && strcmp(t, "recovery_prefetch") && strcmp(t, "slru"))
                return db_fail_state(db, "22023", DB_RANGE, 0, "unrecognized reset target");
            else return DB_OK;
        }
        db_stat_reset(db, target, NULL);
        return DB_OK;
    }
    case PGF_RELOAD_CONF:
        /* ALTER SYSTEM's values apply at once: nothing to reload. */
        db_value_clear(out);
        out->type = DB_BOOLEAN;
        out->u.basic.integer = 1;
        return DB_OK;
    case PGF_PROMOTE:
        /* The server promotes after the statement (server.c). */
        if (!db_is_owner_user(db_current_user(db)))
            return db_fail_state(db, "42501", DB_DENIED, 0, "permission denied for function pg_promote");
        if (!db->standby) return db_fail_state(db, "55000", DB_STATE, 0, "recovery is not in progress");
        db->promote_requested = 1;
        db_value_clear(out);
        out->type = DB_BOOLEAN;
        out->u.basic.integer = 1;
        return DB_OK;
    case PGF_WAL_LSN_DIFF: {
        unsigned long part[4];
        size_t k;
        db_value_clear(out);
        for (k = 0; k < 2; k++) {
            char text[40];
            char *slash, *end;
            size_t n;
            if (args[k].type == DB_NULL) return DB_OK;
            n = args[k].u.basic.text.size < sizeof(text) - 1 ? args[k].u.basic.text.size : sizeof(text) - 1;
            memcpy(text, args[k].u.basic.text.data, n);
            text[n] = '\0';
            slash = strchr(text, '/');
            if (!slash) return db_fail_state(db, "22P02", DB_RANGE, 0, "invalid input syntax for type pg_lsn");
            *slash = '\0';
            part[2 * k] = strtoul(text, &end, 16);
            if (*end) return db_fail_state(db, "22P02", DB_RANGE, 0, "invalid input syntax for type pg_lsn");
            part[2 * k + 1] = strtoul(slash + 1, &end, 16);
            if (*end || !slash[1]) return db_fail_state(db, "22P02", DB_RANGE, 0, "invalid input syntax for type pg_lsn");
        }
        out->type = DB_INTEGER;
        out->u.basic.integer = (long)(((part[0] << 16) << 16) | part[1]) - (long)(((part[2] << 16) << 16) | part[3]);
        return DB_OK;
    }
    case PGF_HASHTEXT:
        /* PostgreSQL's hashtext: the same 32 bits (its hash_bytes, as on
         * little-endian machines), for pg_advisory_lock(hashtext(name)). */
        db_value_clear(out);
        if (args[0].type == DB_NULL) return DB_OK;
        out->type = DB_INTEGER;
        out->u.basic.integer = pg_hash_bytes((const unsigned char *)args[0].u.basic.text.data,
                                             args[0].u.basic.text.size);
        return DB_OK;
    case PGF_BACKEND_PID:
        db_value_clear(out);
        out->type = DB_INTEGER;
        out->u.basic.integer = db_session_pid(db, db->current_session);
        return DB_OK;
    case PGF_TRIGGER_DEPTH:
        db_value_clear(out);
        out->type = DB_INTEGER;
        out->u.basic.integer = db_trigger_depth(db);
        return DB_OK;
    case PGF_STAT_STATEMENTS_RESET:
        db_query_stats_reset(db);
        return DB_OK;
    case PGF_HAS_TABLE: case PGF_HAS_SCHEMA: case PGF_HAS_DATABASE: case PGF_HAS_ROLE: {
        /* PostgreSQL's has_*_privilege and pg_has_role, by the grants and
         * the roles (authorization.c): [user,] object, privileges. */
        const db_value_t *user, *object, *privileges;
        char who[80], name[200], list[200];
        const char *u, *target;
        int held;
        user = ins->index == 3 ? &args[0] : NULL;
        object = &args[ins->index == 3 ? 1 : 0];
        privileges = &args[ins->index == 3 ? 2 : 1];
        if ((user && user->type == DB_NULL) || object->type == DB_NULL || privileges->type != DB_TEXT) return DB_OK;
        u = NULL;
        if (user && user->type == DB_TEXT) {
            /* A user needs no CREATE ROLE here (SET SESSION AUTHORIZATION
             * names any): any name is one. */
            text_copy(user, who, sizeof(who));
            u = !strcmp(who, "public") ? "PUBLIC" : who;
        } else if (user) {
            u = db_auth_role_by_oid(db, oid_argument(user));
            if (!u) return db_fail_state(db, "42704", DB_NOT_FOUND, 0, "role does not exist");
        }
        text_copy(privileges, list, sizeof(list));
        target = NULL;
        if (code == PGF_HAS_ROLE) {
            if (object->type == DB_TEXT) {
                text_copy(object, name, sizeof(name));
                if (strcmp(name, "dsadb") && !db_role_exists(db, name))
                    return db_fail_state(db, "42704", DB_NOT_FOUND, 0, "role does not exist");
                target = name;
            } else target = db_auth_role_by_oid(db, oid_argument(object));
            if (!target) return db_fail_state(db, "42704", DB_NOT_FOUND, 0, "role does not exist");
            held = db_auth_user_role(db, u, target, list);
        } else if (code == PGF_HAS_DATABASE) {
            /* One database: CONNECT and TEMPORARY for every role, CREATE
             * for its owner. */
            held = privileges_known(list, "CONNECT,TEMPORARY,TEMP,CREATE");
            if (held > 0)
                held = any_word(list, "CONNECT") || any_word(list, "TEMPORARY") || any_word(list, "TEMP") ||
                       db_is_owner_user(u ? u : db_current_user(db));
        } else if (code == PGF_HAS_SCHEMA) {
            if (object->type == DB_TEXT) text_copy(object, name, sizeof(name));
            else if (!schema_name_of(db, oid_argument(object), name, sizeof(name)))
                return db_fail_state(db, "3F000", DB_NOT_FOUND, 0, "schema does not exist");
            if (strcmp(name, "public") && strcmp(name, "pg_catalog") && strcmp(name, "information_schema") &&
                !db_schema_exists(db, name, strlen(name)))
                return db_fail_state(db, "3F000", DB_NOT_FOUND, 0, "schema does not exist");
            strcat(name, ".");
            if (!strcmp(name, "pg_catalog.") || !strcmp(name, "information_schema.")) {
                held = privileges_known(list, "USAGE,CREATE");
                if (held > 0) held = any_word(list, "USAGE") || db_is_owner_user(u ? u : db_current_user(db));
            } else held = db_auth_user_holds(db, u, name, 1, list);
        } else {
            char key[200];
            int known;
            if (object->type == DB_TEXT) {
                text_copy(object, name, sizeof(name));
                known = relation_key_named(db, name, key, sizeof(key));
                oid = known ? 0 : !strncmp(name, "pg_catalog.", 11) || catalog_oid(name) ? 1 : 16384;
            } else {
                oid = oid_argument(object);
                known = relation_key_of(db, oid, key, sizeof(key));
            }
            if (!known) {
                /* PostgreSQL's own catalogs: readable by all. */
                if (oid < 16384) {
                    held = privileges_known(list, "SELECT,INSERT,UPDATE,DELETE,TRUNCATE,REFERENCES,TRIGGER,"
                                            "MAINTAIN,USAGE");
                    if (held > 0) held = any_word(list, "SELECT") || db_is_owner_user(u ? u : db_current_user(db));
                } else {
                    char message[260];
                    sprintf(message, "relation \"%.200s\" does not exist", object->type == DB_TEXT ? name : "?");
                    return db_fail_state(db, "42P01", DB_NOT_FOUND, 0, message);
                }
            } else held = db_auth_user_holds(db, u, key, 0, list);
        }
        if (held < 0) return db_fail_state(db, "22023", DB_ERROR, 0, "unrecognized privilege type");
        db_value_clear(out);
        out->type = DB_BOOLEAN;
        out->u.basic.integer = held != 0;
        return DB_OK;
    }
    case PGF_QUOTE_IDENT: {
        /* As PostgreSQL quotes: keywords too (string.c). */
        char *quoted;
        size_t n;
        if (args[0].type != DB_TEXT) return DB_OK;
        n = db_quote_ident(args[0].u.basic.text.data, args[0].u.basic.text.size, NULL);
        quoted = (char *)db_text_alloc(s, n + 1);
        if (!quoted) return db_alloc_error(db);
        (void)db_quote_ident(args[0].u.basic.text.data, args[0].u.basic.text.size, quoted);
        out->type = DB_TEXT;
        out->u.basic.text.data = quoted;
        out->u.basic.text.size = n;
        return DB_OK;
    }
    case PGF_REGNAMESPACE: {
        size_t cursor;
        const void *key;
        void *entry;
        if (oid == 2200) return text_result(s, "public", out);
        if (oid == 11) return text_result(s, "pg_catalog", out);
        if (oid == 13183) return text_result(s, "information_schema", out);
        cursor = 0;
        while (ds_rh_map_next(&db->catalog, &cursor, &key, &entry)) {
            db_table_t *t;
            t = *(db_table_t **)entry;
            if (db_is_schema(t) && db_pg_name_oid(t->name) == oid) {
                size_t n;
                n = strlen(t->name) - 1;
                if (n > 63) n = 63;
                memcpy(buffer, t->name, n);
                buffer[n] = '\0';
                return text_result(s, buffer, out);
            }
        }
        sprintf(buffer, "%ld", oid);
        return text_result(s, buffer, out);
    }
    case PGF_REGROLE: {
        size_t i, count;
        if (oid == 10) return text_result(s, "dsadb", out);
        count = db_role_count(db);
        for (i = 0; i < count; i++)
            if (db_pg_role_oid(db_role_name(db, i)) == oid) return text_result(s, db_role_name(db, i), out);
        sprintf(buffer, "%ld", oid);
        return text_result(s, buffer, out);
    }
    case PGF_REGPROC: {
        size_t cursor;
        const void *key;
        void *entry;
        cursor = 0;
        while (ds_rh_map_next(&db->catalog, &cursor, &key, &entry)) {
            db_table_t *f;
            f = *(db_table_t **)entry;
            if (db_is_function(f) && db_pg_name_oid(f->name) == oid) {
                size_t n;
                n = db_routine_name_length(db_bare_name(f->name));
                if (n > 200) n = 200;
                memcpy(buffer, db_bare_name(f->name), n);
                buffer[n] = '\0';
                return text_result(s, buffer, out);
            }
        }
        sprintf(buffer, "%ld", oid);
        return text_result(s, buffer, out);
    }
    default:
        return DB_OK;
    }
}

/* PostgreSQL's catalogs' own oids, as its pg_class has them. */
static const struct { const char *name; long oid; } catalog_oids[] = {
    {"pg_class", 1259}, {"pg_proc", 1255}, {"pg_type", 1247}, {"pg_attribute", 1249},
    {"pg_constraint", 2606}, {"pg_trigger", 2620}, {"pg_namespace", 2615}, {"pg_index", 2610},
    {"pg_rewrite", 2618}, {"pg_description", 2609}, {"pg_database", 1262}, {"pg_authid", 1260},
    {"pg_collation", 3456}, {"pg_policy", 3256}, {"pg_am", 2601}, {"pg_extension", 3079},
    {"pg_depend", 2608}, {"pg_attrdef", 2604}, {"pg_inherits", 2611}, {"pg_language", 2612},
    {"pg_enum", 3501}, {"pg_sequence", 2224}, {"pg_tablespace", 1213}, {"pg_publication", 6104},
    {"pg_publication_rel", 6106}, {"pg_publication_namespace", 6237}, {"pg_subscription", 6100},
    {"pg_statistic_ext", 3381}, {"pg_auth_members", 1261}, {"pg_cast", 2605}, {"pg_operator", 2617},
    {"pg_opclass", 2616}, {"pg_opfamily", 2753}, {"pg_conversion", 2607}, {"pg_aggregate", 2600},
    {"pg_event_trigger", 3466}, {"pg_foreign_data_wrapper", 2328}, {"pg_foreign_server", 1417},
    {"pg_foreign_table", 3118}, {"pg_user_mapping", 1418}, {"pg_default_acl", 826}, {"pg_init_privs", 3394},
    {"pg_seclabel", 3596}, {"pg_shdescription", 2396}, {"pg_transform", 3576}, {"pg_ts_config", 3602},
    {"pg_ts_dict", 3600}, {"pg_ts_parser", 3601}, {"pg_ts_template", 3764}, {"pg_largeobject_metadata", 2995},
    {"pg_partitioned_table", 3350}, {"pg_range", 3541}, {"pg_roles", 1260}, {"pg_user", 1260},
    {"pg_amop", 2602}, {"pg_amproc", 2603}, {"pg_statistic", 2619}, {"pg_largeobject", 2613},
    {"pg_db_role_setting", 2964}, {"pg_parameter_acl", 6243}, {"pg_subscription_rel", 6102},
    {"pg_replication_origin", 6000}, {"pg_statistic_ext_data", 3429}, {"pg_shdepend", 1214},
    {"pg_ts_config_map", 3603}
};

static long catalog_oid(const char *name)
{
    size_t i;
    for (i = 0; i < sizeof(catalog_oids) / sizeof(catalog_oids[0]); i++)
        if (!strcmp(catalog_oids[i].name, name)) return catalog_oids[i].oid;
    return 0;
}

/* PostgreSQL's tableoid: the oid of the relation a row is in. */
long db_pg_table_oid(db_t *db, const db_table_t *t)
{
    long oid;
    if (!t || !t->name) return 0;
    if (t->info) return catalog_oid(db_bare_name(t->name));
    oid = 0;
    if (db_pg_lookup_oid(db, PGF_REGCLASS, t->name, &oid) != DB_OK) {
        db_clear_error(db);
        return 0;
    }
    return oid;
}

/* A domain or an enum type by its [schema.]name, as written (an unquoted
 * name folded too): its oid in pg_type. */
static int user_type_oid(db_t *db, const char *name, long *out)
{
    char plain[200];
    const char *k;
    db_table_t **found;
    size_t i, n;
    int pass;
    for (pass = 0; pass < 2; pass++) {
        for (i = n = 0; name[i] && n + 1 < sizeof(plain); i++)
            if (name[i] != '"') plain[n++] = (char)(pass && name[i] >= 'A' && name[i] <= 'Z' ? name[i] + 32 : name[i]);
        plain[n] = '\0';
        k = !strncmp(plain, "public.", 7) ? plain + 7 : plain;
        found = (db_table_t **)ds_rh_map_get(&db->catalog, &k);
        if (found && db_is_domain(*found)) {
            *out = db_pg_name_oid((*found)->name);
            return 1;
        }
    }
    return 0;
}

/* 'name'::regclass and its kind: the oid a name has (a number is one). */
db_status_t db_pg_lookup_oid(db_t *db, int kind, const char *name, long *out)
{
    const char *c;
    walk_t w;
    relation_t r;
    const char *bare, *dot;
    size_t i;
    for (c = name; *c >= '0' && *c <= '9'; c++) continue;
    if (*name && !*c) {
        *out = strtol(name, NULL, 10);
        return DB_OK;
    }
    if (kind == PGF_REGTYPE) {
        const char *plain;
        plain = !strncmp(name, "pg_catalog.", 11) ? name + 11 : name;
        for (i = 0; i < TYPE_COUNT; i++)
            if (!strcmp(types[i].name, plain) || (types[i].display && !strcmp(types[i].display, plain))) {
                *out = types[i].oid;
                return DB_OK;
            }
        if (user_type_oid(db, name, out)) return DB_OK;
        return db_fail_state(db, "42704", DB_NOT_FOUND, 0, "type does not exist");
    }
    if (kind == PGF_REGNAMESPACE) {
        char schema[70];
        if (!strcmp(name, "public")) *out = 2200;
        else if (!strcmp(name, "pg_catalog")) *out = 11;
        else if (strlen(name) < 64 && db_schema_exists(db, name, strlen(name))) {
            sprintf(schema, "%s.", name);
            *out = db_pg_name_oid(schema);
        } else return db_fail_state(db, "3F000", DB_NOT_FOUND, 0, "schema does not exist");
        return DB_OK;
    }
    if (kind == PGF_REGROLE) {
        if (!strcmp(name, "dsadb") || db_role_exists(db, name)) {
            *out = db_pg_role_oid(name);
            return DB_OK;
        }
        return db_fail_state(db, "42704", DB_NOT_FOUND, 0, "role does not exist");
    }
    /* A relation: [schema.]name, quotes and pg_catalog's own (a fixed oid). */
    if (!strncmp(name, "pg_catalog.", 11)) {
        *out = catalog_oid(name + 11);
        return DB_OK;
    }
    if (!strncmp(name, "public.", 7)) name += 7;
    dot = strchr(name, '.');
    bare = dot ? dot + 1 : name;
    memset(&w, 0, sizeof(w));
    while (relation_next(db, &w, &r)) {
        const char *rname, *owner;
        rname = r.kind == 'i' ? r.index_name : db_bare_name(relation_key(&r));
        owner = r.identity ? r.sequence : r.table->name;
        if (strcmp(rname, bare)) continue;
        if (dot) {
            size_t n;
            n = db_schema_length(owner);
            if (n != (size_t)(dot - name) || strncmp(owner, name, n)) continue;
        } else if (db_schema_length(owner)) continue;
        *out = r.oid;
        return DB_OK;
    }
    /* pg_catalog is searched first, whatever search_path says. */
    if (!dot && catalog_oid(name)) {
        *out = catalog_oid(name);
        return DB_OK;
    }
    {
        char message[120];
        sprintf(message, "relation \"%.80s\" does not exist", name);
        return db_fail_state(db, "42P01", DB_NOT_FOUND, 0, message);
    }
}

void db_set_statement_source(db_t *db, db_statement_fn source, void *user)
{
    if (!db) return;
    db->statement_source = source;
    db->statement_user = user;
}

void db_set_activity_source(db_t *db, db_activity_fn source, void *user)
{
    if (!db) return;
    db->activity = source;
    db->activity_user = user;
}

int db_next_signal(db_t *db, long *pid, int *terminate)
{
    long request[2];
    if (!db || !db->signals_ready || !ds_vec_size(&db->signals)) return 0;
    memcpy(request, ds_vec_at(&db->signals, 0), sizeof(request));
    ds_vec_erase(&db->signals, 0, NULL);
    *pid = request[0];
    *terminate = (int)request[1];
    return 1;
}
