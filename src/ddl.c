/* A table's definition as SQL (SHOW CREATE TABLE): CREATE TABLE with its
 * columns (types, collations, defaults, generated and identity columns,
 * NOT NULL), its constraints (PRIMARY KEY, UNIQUE, CHECK, FOREIGN KEY),
 * its period and system versioning, then CREATE INDEX for its indexes.
 * The text is this engine's SQL and reads back as the same table. */
#include "internal.h"
#include "jsonb.h"

#include <stdio.h>
#include <string.h>

static void put_name(db_sql_text_t *b, const char *name)
{
    db_sql_quoted(b, name, '"');
}

/* A catalog key as a name: "schema"."name" for another schema's. */
static void put_key(db_sql_text_t *b, const char *key)
{
    size_t n;
    n = db_schema_length(key);
    if (n) {
        char schema[64];
        memcpy(schema, key, n < 63 ? n : 63);
        schema[n < 63 ? n : 63] = '\0';
        put_name(b, schema);
        db_sql_put(b, ".");
    }
    put_name(b, db_bare_name(key));
}

static void put_scalar_type(db_sql_text_t *b, const db_column_t *c, int type)
{
    static const char *const fields[] = {"", "YEAR", "MONTH", "DAY", "HOUR", "MINUTE", "SECOND"};
    char out[96];
    switch (type) {
    case DB_INTEGER: strcpy(out, c->smallint ? "SMALLINT" : "INTEGER"); break;
    case DB_BIGINT: strcpy(out, "BIGINT"); break;
    case DB_BOOLEAN: strcpy(out, "BOOLEAN"); break;
    case DB_DOUBLE: strcpy(out, "DOUBLE PRECISION"); break;
    case DB_DECIMAL:
        if (c->precision) sprintf(out, "DECIMAL(%u, %u)", (unsigned)c->precision, (unsigned)c->scale);
        else strcpy(out, "DECIMAL");
        break;
    case DB_DATE: strcpy(out, "DATE"); break;
    case DB_TIME: sprintf(out, "TIME(%u)", (unsigned)c->precision); break;
    case DB_TIMESTAMP: sprintf(out, "TIMESTAMP(%u)", (unsigned)c->precision); break;
    case DB_TIME_TZ: sprintf(out, "TIME(%u) WITH TIME ZONE", (unsigned)c->precision); break;
    case DB_TIMESTAMP_TZ: sprintf(out, "TIMESTAMP(%u) WITH TIME ZONE", (unsigned)c->precision); break;
    case DB_INTERVAL:
        /* PostgreSQL's interval: INTERVAL under interval_model postgresql,
         * pg_catalog.interval whatever it says (as a dump restores it). */
        if (!c->precision || c->precision == DB_PGI_FULL) {
            strcpy(out, b->db && b->db->settings[DB_SETTING_INTERVAL_MODEL] ? "INTERVAL" : "pg_catalog.interval");
            if (c->precision && c->scale < 6) sprintf(out + strlen(out), "(%u)", (unsigned)c->scale);
        } else {
            strcpy(out, b->db && b->db->settings[DB_SETTING_INTERVAL_MODEL] ? "INTERVAL " : "pg_catalog.interval ");
            if (c->precision / 16 == c->precision % 16) strcat(out, fields[c->precision / 16 % 7]);
            else sprintf(out + strlen(out), "%s TO %s", fields[c->precision / 16 % 7], fields[c->precision % 16 % 7]);
        }
        if (c->precision && c->precision % 16 == 6 && c->scale < 6)
            sprintf(out + strlen(out), "(%u)", (unsigned)c->scale);
        break;
    case DB_INTERVAL_YM: case DB_INTERVAL_DT:
        if (!c->precision) strcpy(out, "INTERVAL");
        else if (c->precision / 16 == c->precision % 16) sprintf(out, "INTERVAL %s", fields[c->precision / 16 % 7]);
        else sprintf(out, "INTERVAL %s TO %s", fields[c->precision / 16 % 7], fields[c->precision % 16 % 7]);
        if (c->precision && c->precision % 16 == 6) sprintf(out + strlen(out), "(%u)", (unsigned)c->scale);
        break;
    case DB_BINARY:
        if (c->fixed_char && c->char_limit > 0) sprintf(out, "BINARY(%ld)", c->char_limit);
        else if (c->char_limit > 0) sprintf(out, "VARBINARY(%ld)", c->char_limit);
        else strcpy(out, "BLOB");
        break;
    case DB_JSONB: strcpy(out, "JSONB"); break;
    default:
        if (c->pg_type) {
            static const char *const names[DB_PG_TYPES] = {"TEXT", "UUID", "JSON", "INET", "CIDR", "MACADDR",
                                                           "MACADDR8", "INT4RANGE", "INT8RANGE", "NUMRANGE",
                                                           "DATERANGE", "TSRANGE", "TSTZRANGE", "INT4MULTIRANGE",
                                                           "INT8MULTIRANGE", "NUMMULTIRANGE", "DATEMULTIRANGE",
                                                           "TSMULTIRANGE", "TSTZMULTIRANGE"};
            strcpy(out, names[c->pg_type < DB_PG_TYPES ? c->pg_type : 0]);
        } else if (c->fixed_char && c->char_limit > 0) sprintf(out, "CHAR(%ld)", c->char_limit);
        else if (c->char_limit > 0) sprintf(out, "VARCHAR(%ld)", c->char_limit);
        else if (c->char_limit < 0) strcpy(out, "VARCHAR");
        else strcpy(out, "TEXT");
        break;
    }
    db_sql_put(b, out);
}

static void put_type(db_sql_text_t *b, const db_column_t *c)
{
    char out[48];
    if (c->domain) {
        put_key(b, c->domain);
        return;
    }
    put_scalar_type(b, c, db_base_type(c->type));
    if (db_is_multiset(c->type)) db_sql_put(b, " MULTISET");
    else if (db_is_array(c->type)) {
        if (c->cardinality) {
            sprintf(out, " ARRAY[%ld]", c->cardinality);
            db_sql_put(b, out);
        } else db_sql_put(b, " ARRAY");
    }
}

/* A stored value as a literal of its type. */
static db_status_t put_literal(db_t *db, db_sql_text_t *b, const db_column_t *c, const db_value_t *v)
{
    db_stmt_t *scratch;
    db_column_t text;
    db_value_t out;
    db_status_t status;
    char number[64];
    if (v->type == DB_NULL) {
        db_sql_put(b, "NULL");
        return DB_OK;
    }
    if (v->type == DB_BOOLEAN) {
        db_sql_put(b, v->u.basic.integer ? "TRUE" : "FALSE");
        return DB_OK;
    }
    if (v->type == DB_INTEGER) {
        sprintf(number, "%ld", v->u.basic.integer);
        db_sql_put(b, number);
        return DB_OK;
    }
    if (v->type == DB_TEXT) {
        db_sql_text_literal(b, v->u.basic.text.data, v->u.basic.text.size);
        return DB_OK;
    }
    if (v->type == DB_RECORD) {
        /* CAST('(a,b)' AS type): the record's text, as record_in reads it. */
        char *data;
        size_t n;
        n = db_record_pg_text(&v->u.basic.text, NULL, 0);
        data = (char *)db_alloc(db, n + 1);
        if (!data) return db_alloc_error(db);
        (void)db_record_pg_text(&v->u.basic.text, data, n);
        data[n] = '\0';
        if (c->domain) db_sql_put(b, "CAST(");
        db_sql_text_literal(b, data, n);
        if (c->domain) {
            db_sql_put(b, " AS ");
            put_type(b, c);
            db_sql_put(b, ")");
        }
        db_free(db, data);
        return DB_OK;
    }
    if (v->type == DB_BINARY) {
        static const char digits[] = "0123456789ABCDEF";
        char pair[2];
        size_t i;
        db_sql_put(b, "X'");
        for (i = 0; i < v->u.basic.text.size; i++) {
            pair[0] = digits[(unsigned char)v->u.basic.text.data[i] >> 4];
            pair[1] = digits[(unsigned char)v->u.basic.text.data[i] & 15];
            db_sql_add(b, pair, 2);
        }
        db_sql_put(b, "'");
        return DB_OK;
    }
    if (v->type == DB_JSONB) {
        /* CAST('the document' AS JSONB). */
        char *json;
        size_t n;
        n = db_jsonb_value_text(v, DB_JSONB_TEXT_SQL, NULL, 0);
        json = (char *)db_alloc(db, n + 1);
        if (!json) return db_alloc_error(db);
        (void)db_jsonb_value_text(v, DB_JSONB_TEXT_SQL, json, n);
        db_sql_put(b, "CAST(");
        db_sql_text_literal(b, json, n);
        db_sql_put(b, " AS JSONB)");
        db_free(db, json);
        return DB_OK;
    }
    if (db_is_collection(v->type)) {
        /* CAST(ARRAY[e, ...] AS type), each element a literal itself. */
        db_value_t *elements;
        db_column_t element;
        size_t count, i;
        status = db_collection_unpack(db, v, &elements, &count);
        if (status != DB_OK) return status;
        element = *c;
        element.type = (db_type_t)db_element_type(c->type);
        element.cardinality = 0;
        element.domain = NULL;
        db_sql_put(b, db_is_array(v->type) ? "CAST(ARRAY[" : "CAST(MULTISET[");
        for (i = 0; i < count && status == DB_OK; i++) {
            if (i) db_sql_put(b, ", ");
            status = put_literal(db, b, &element, &elements[i]);
        }
        db_free(db, elements);
        if (status != DB_OK) return status;
        db_sql_put(b, "] AS ");
        put_type(b, c);
        db_sql_put(b, ")");
        return DB_OK;
    }
    /* Others through their text: DECIMAL and DOUBLE as numbers, datetimes
     * and intervals as typed literals. */
    memset(&text, 0, sizeof(text));
    text.type = DB_TEXT;
    text.char_limit = -1;
    status = db_statement_new(db, &scratch);
    if (status != DB_OK) return status;
    db_value_clear(&out);
    status = db_convert_value(scratch, &text, v, &out);
    db_finalize(scratch);
    if (status != DB_OK) return status;
    if (v->type == DB_INTERVAL) {
        /* PostgreSQL's way, whatever INTERVAL means where it is read. */
        db_sql_put(b, "CAST('");
        db_sql_add(b, out.u.basic.text.data, out.u.basic.text.size);
        db_sql_put(b, "' AS pg_catalog.interval)");
    } else if (db_is_temporal(v->type) || db_is_interval(v->type) || db_is_collection(v->type)) {
        if (v->type == DB_DATE) db_sql_put(b, "DATE ");
        else if (db_zoneless(v->type) == DB_TIME) db_sql_put(b, db_has_zone(v->type) ? "TIME WITH TIME ZONE " : "TIME ");
        else if (db_zoneless(v->type) == DB_TIMESTAMP)
            db_sql_put(b, db_has_zone(v->type) ? "TIMESTAMP WITH TIME ZONE " : "TIMESTAMP ");
        if (db_is_interval(v->type) || db_is_collection(v->type)) {
            db_sql_put(b, "CAST(");
            db_sql_quoted(b, out.u.basic.text.data, '\'');
            db_sql_put(b, " AS ");
            put_type(b, c);
            db_sql_put(b, ")");
        } else db_sql_quoted(b, out.u.basic.text.data, '\'');
    } else db_sql_add(b, out.u.basic.text.data, out.u.basic.text.size);
    db_value_release(db, &out);
    return DB_OK;
}

static void put_columns(db_sql_text_t *b, const db_table_t *t, const size_t *columns, size_t count)
{
    size_t j;
    db_sql_put(b, "(");
    for (j = 0; j < count; j++) {
        if (j) db_sql_put(b, ", ");
        put_name(b, ((const db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, columns[j]))->name);
    }
    db_sql_put(b, ")");
}

/* A key's " INCLUDE (columns)", when it has any. */
static void put_include(db_sql_text_t *b, const db_table_t *t, const db_unique_t *u)
{
    if (!u->include_count) return;
    db_sql_put(b, " INCLUDE ");
    put_columns(b, t, u->include, u->include_count);
}

void db_exclusion_text(db_sql_text_t *b, const db_table_t *t, const db_unique_t *u, int quoted)
{
    static const char *const ops[] = {"", "=", "<>", "&&", "-|-"};
    const char *name;
    size_t j;
    db_sql_put(b, "EXCLUDE USING ");
    db_sql_put(b, db_index_method_name(u->exclusion - 1));
    db_sql_put(b, " (");
    for (j = 0; j < u->count; j++) {
        if (j) db_sql_put(b, ", ");
        name = ((const db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, u->columns[j]))->name;
        if (quoted) put_name(b, name);
        else db_sql_put(b, name);
        db_sql_put(b, " WITH ");
        db_sql_put(b, ops[u->exclude[j] <= DB_EXCLUDE_ADJACENT ? u->exclude[j] : 0]);
    }
    db_sql_put(b, ")");
    if (u->include_count) put_include(b, t, u);
}

static int expression_index(const db_table_t *t, const size_t *columns, size_t count)
{
    size_t i;
    for (i = 0; i < count; ++i)
        if (db_hidden_column((const db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, columns[i]))) return 1;
    return 0;
}

static int include_index(const db_table_t *t, const size_t *columns, size_t count, int parts)
{
    return parts & (expression_index(t, columns, count) ? DB_DDL_EXPRESSION_INDEXES : DB_DDL_INDEXES);
}

/* An incremental view's own index (incremental.c): its CREATE makes it. */
static int own_index(const char *name)
{
    return !strncmp(name, ".ivm ", 5);
}

/* CREATE INDEX rejects a CHECK's name but ALTER ADD CHECK allows an
 * existing index name. Emit a colliding CHECK after that ordinary
 * index, without changing either object's identity or namespace. */
int db_check_has_plain_index(const db_table_t *t, const char *name)
{
    const db_unique_t *u;
    const db_index_t *x;
    size_t i;
    for (i = 0; i < ds_vec_size((ds_vec_t *)&t->uniques); i++) {
        u = *(const db_unique_t **)ds_vec_at((ds_vec_t *)&t->uniques, i);
        if (u->index && !strcmp(u->name, name) && !expression_index(t, u->columns, u->count)) return 1;
    }
    for (i = 0; i < ds_vec_size((ds_vec_t *)&t->indexes); i++) {
        x = *(const db_index_t **)ds_vec_at((ds_vec_t *)&t->indexes, i);
        if (x->count && !strcmp(x->name, name) && !expression_index(t, x->columns, x->count)) return 1;
    }
    return 0;
}

static void put_check(db_sql_text_t *b, const db_check_t *check)
{
    db_sql_put(b, "CONSTRAINT ");
    put_name(b, check->name);
    db_sql_put(b, " CHECK (");
    db_sql_put(b, db_check_condition(check->text));
    db_sql_put(b, db_check_enforced(check->text) ? ")" : ") NOT ENFORCED");
}

static void put_late_checks(db_sql_text_t *b, const char *key, const db_table_t *t, int after_create)
{
    const db_check_t *check;
    size_t i;
    for (i = 0; i < ds_vec_size((ds_vec_t *)&t->checks); i++) {
        check = (const db_check_t *)ds_vec_at((ds_vec_t *)&t->checks, i);
        if (!db_check_has_plain_index(t, check->name)) continue;
        db_sql_put(b, after_create ? ";\nALTER TABLE " : "ALTER TABLE ");
        put_key(b, key);
        db_sql_put(b, " ADD ");
        put_check(b, check);
        if (!after_create) db_sql_put(b, ";\n");
    }
}

db_status_t db_table_late_checks(db_t *db, const char *key, const db_table_t *t, db_sql_text_t *b)
{
    put_late_checks(b, key, t, 0);
    return b->failed ? db_alloc_error(db) : DB_OK;
}

/* An index's parts: its columns, or for an expression index the parts
 * and condition it was made with. */
static db_status_t put_index_parts(db_t *db, db_sql_text_t *b, const db_table_t *t, const char *name,
                                   const size_t *columns, size_t count, int metric)
{
    char *text;
    db_status_t status;
    if (!expression_index(t, columns, count)) {
        put_columns(b, t, columns, count);
        if (metric && db_vector_metric_name(metric) && b->size && !b->failed) {
            /* A vector index's operator class after its column. */
            b->size--;
            db_sql_put(b, " ");
            db_sql_put(b, db_vector_metric_name(metric));
            db_sql_put(b, ")");
        }
        return DB_OK;
    }
    status = db_index_expression_text(db, name, &text);
    if (status != DB_OK) return status;
    if (!text) return db_fail(db, DB_CORRUPT, 0, "an expression index lost its definition");
    db_sql_put(b, text);
    db_free(db, text);
    return DB_OK;
}

static const char *action(int a)
{
    switch (a) {
    case REF_RESTRICT: return "RESTRICT";
    case REF_CASCADE: return "CASCADE";
    case REF_SET_NULL: return "SET NULL";
    case REF_SET_DEFAULT: return "SET DEFAULT";
    default: return "NO ACTION";
    }
}

static int in_primary_key(const db_table_t *t, size_t column)
{
    const db_unique_t *u;
    size_t i, j;
    for (i = 0; i < ds_vec_size((ds_vec_t *)&t->uniques); i++) {
        u = *(const db_unique_t **)ds_vec_at((ds_vec_t *)&t->uniques, i);
        if (!u->primary) continue;
        for (j = 0; j < u->count; j++) if (u->columns[j] == column) return 1;
    }
    return 0;
}

static const db_generated_t *generated_of(const db_table_t *t, size_t column)
{
    const db_generated_t *g;
    size_t i;
    for (i = 0; i < ds_vec_size(&t->generated); i++) {
        g = (const db_generated_t *)ds_vec_at((ds_vec_t *)&t->generated, i);
        if (g->column == column) return g;
    }
    return NULL;
}

/* A key's columns, then a temporal key's PERIOD. */
static void put_key_columns(db_sql_text_t *b, const db_table_t *t, const size_t *columns, size_t count, int temporal)
{
    put_columns(b, t, columns, count);
    if (!temporal || !t->period_name || !b->size) return;
    b->size--;
    db_sql_put(b, ", PERIOD ");
    put_name(b, t->period_name);
    db_sql_put(b, ")");
}

/* A foreign key's clause: FOREIGN KEY (...) REFERENCES parent (...) .... */
static void put_foreign_key(db_sql_text_t *b, const db_table_t *t, const db_foreign_key_t *f)
{
    db_sql_put(b, "CONSTRAINT ");
    put_name(b, f->name);
    db_sql_put(b, " FOREIGN KEY ");
    put_key_columns(b, t, f->columns, f->count, f->temporal);
    db_sql_put(b, " REFERENCES ");
    if (f->parent) {
        put_key(b, f->parent->name);
        db_sql_put(b, " ");
        put_key_columns(b, f->parent, f->parent_columns, f->count, f->temporal);
    } else if (f->parent_name) put_key(b, f->parent_name);
    if (f->match_full) db_sql_put(b, " MATCH FULL");
    if (f->on_delete != REF_NO_ACTION) {
        db_sql_put(b, " ON DELETE ");
        db_sql_put(b, action(f->on_delete));
    }
    if (f->on_update != REF_NO_ACTION) {
        db_sql_put(b, " ON UPDATE ");
        db_sql_put(b, action(f->on_update));
    }
    if (f->deferrable) db_sql_put(b, f->initially_deferred ? " DEFERRABLE INITIALLY DEFERRED" : " DEFERRABLE");
}

db_status_t db_foreign_key_redefine(db_t *db, const char *key, const db_table_t *t, const db_foreign_key_t *f,
                                    int deferral, db_sql_text_t *drop, db_sql_text_t *add)
{
    db_foreign_key_t copy;
    copy = *f;
    copy.deferrable = deferral & 1;
    copy.initially_deferred = (deferral >> 1) & 1;
    db_sql_put(drop, "ALTER TABLE ");
    put_key(drop, key);
    db_sql_put(drop, " DROP CONSTRAINT ");
    put_name(drop, f->name);
    db_sql_put(add, "ALTER TABLE ");
    put_key(add, key);
    db_sql_put(add, " ADD ");
    put_foreign_key(add, t, &copy);
    return drop->failed || add->failed ? db_alloc_error(db) : DB_OK;
}

void db_sql_column_type(db_sql_text_t *b, const db_column_t *c)
{
    put_type(b, c);
}

db_status_t db_sql_literal(db_t *db, db_sql_text_t *b, const db_column_t *c, const db_value_t *v)
{
    return put_literal(db, b, c, v);
}

/* ALTER TABLE t ADD CONSTRAINT ... FOREIGN KEY ..., one per key (a dump's,
 * after the rows). */
db_status_t db_table_foreign_keys(db_t *db, const char *key, const db_table_t *t, db_sql_text_t *b)
{
    const db_foreign_key_t *f;
    size_t i;
    for (i = 0; i < ds_vec_size(&t->foreign_keys); i++) {
        f = *(const db_foreign_key_t **)ds_vec_at((ds_vec_t *)&t->foreign_keys, i);
        db_sql_put(b, "ALTER TABLE ");
        put_key(b, key);
        db_sql_put(b, " ADD ");
        put_foreign_key(b, t, f);
        db_sql_put(b, ";\n");
    }
    return b->failed ? db_alloc_error(db) : DB_OK;
}

static db_status_t table_ddl(db_t *db, const char *key, const db_table_t *t, db_sql_text_t *b, int parts);

db_status_t db_table_ddl(db_t *db, const char *key, const db_table_t *t, db_sql_text_t *b)
{
    return table_ddl(db, key, t, b, DB_DDL_ALL);
}

db_status_t db_table_ddl_parts(db_t *db, const char *key, const db_table_t *t, db_sql_text_t *b, int parts)
{
    return table_ddl(db, key, t, b, parts);
}

static db_status_t table_ddl(db_t *db, const char *key, const db_table_t *t, db_sql_text_t *b, int parts)
{
    const db_column_t *c;
    const db_generated_t *g;
    const db_unique_t *u;
    const db_check_t *check;
    const db_foreign_key_t *f;
    const db_index_t *x;
    char pk[72], number[96];
    size_t i, width, start, end;
    int versioned;
    db_status_t status;
    width = ds_vec_size(&t->columns);
    versioned = db_versioned(t, &start, &end);
    if (!(parts & DB_DDL_TABLE)) goto indexes;
    db_sql_put(b, t->temporary == 1 ? "CREATE GLOBAL TEMPORARY TABLE " : t->temporary == 2 ?
               "CREATE LOCAL TEMPORARY TABLE " : t->temporary ? "CREATE TEMPORARY TABLE " :
               db_is_foreign_table(db, key) ? "CREATE FOREIGN TABLE " : "CREATE TABLE ");
    put_key(b, key);
    db_sql_put(b, " (");
    for (i = 0; i < width; i++) {
        c = (const db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, i);
        /* An expression index's column: its CREATE INDEX makes it. */
        if (db_hidden_column(c)) continue;
        db_sql_put(b, i ? ",\n  " : "\n  ");
        put_name(b, c->name);
        db_sql_put(b, " ");
        put_type(b, c);
        if (db_collation_visible(c->collation) && !c->domain) {
            db_sql_put(b, " COLLATE ");
            db_sql_put(b, db_collation_name(c->collation));
        }
        g = generated_of(t, i);
        if (g && g->text && !strcmp(g->text, "ROW START")) db_sql_put(b, " GENERATED ALWAYS AS ROW START");
        else if (g && g->text && !strcmp(g->text, "ROW END")) db_sql_put(b, " GENERATED ALWAYS AS ROW END");
        else if (g && g->text) {
            db_sql_put(b, " GENERATED ALWAYS AS (");
            db_sql_put(b, g->text);
            db_sql_put(b, ")");
        }
        if (t->identity && t->identity_column == i) {
            db_sql_put(b, t->identity_always ? " GENERATED ALWAYS AS IDENTITY" : " GENERATED BY DEFAULT AS IDENTITY");
            /* Sequence values are exact BIGINTs. */
            db_sql_put(b, " (START WITH ");
            number[db_format_number(&t->identity->start, number)] = '\0';
            db_sql_put(b, number);
            db_sql_put(b, " INCREMENT BY ");
            number[db_format_number(&t->identity->increment, number)] = '\0';
            db_sql_put(b, number);
            db_sql_put(b, ")");
        } else if (c->has_default && !c->domain_default) {
            db_sql_put(b, " DEFAULT ");
            if (db_sequence_default(c)) {
                db_sql_put(b, "NEXT VALUE FOR ");
                put_key(b, c->sequence);
            } else if (db_expression_default(c)) {
                db_sql_put(b, "(");
                db_sql_put(b, c->sequence);
                db_sql_put(b, ")");
            } else if (db_uuid_time_default(c)) db_sql_put(b, "UUID_GENERATE_V1MC()");
            else if (c->clock_default) {
                db_sql_put(b, c->type == DB_DATE ? "CURRENT_DATE" : c->type == DB_TIME ? "LOCALTIME" :
                           c->type == DB_TIME_TZ ? "CURRENT_TIME" : c->type == DB_TIMESTAMP ? "LOCALTIMESTAMP" :
                           c->type == DB_TIMESTAMP_TZ ? "CURRENT_TIMESTAMP" : "GEN_RANDOM_UUID()");
            } else {
                status = put_literal(db, b, c, &c->default_value);
                if (status != DB_OK) return status;
            }
        }
        /* A primary key's columns are NOT NULL by being its columns. */
        if (c->not_null && !c->primary && !in_primary_key(t, i)) db_sql_put(b, " NOT NULL");
    }
    if (t->primary != DB_NONE) {
        db_primary_name(t, pk);
        db_sql_put(b, ",\n  CONSTRAINT ");
        put_name(b, pk);
        db_sql_put(b, " PRIMARY KEY ");
        put_columns(b, t, &t->primary, 1);
    }
    /* The primary key first, wherever ALTER TABLE added it, so a table
     * made again from its text prints the same text. */
    for (i = 0; i < 2 * ds_vec_size(&t->uniques); i++) {
        u = *(const db_unique_t **)ds_vec_at((ds_vec_t *)&t->uniques, i % ds_vec_size(&t->uniques));
        if (u->index || (i < ds_vec_size(&t->uniques)) != (u->primary != 0)) continue;
        db_sql_put(b, ",\n  CONSTRAINT ");
        put_name(b, u->name);
        if (u->exclusion) {
            db_sql_put(b, " ");
            db_exclusion_text(b, t, u, 1);
            continue;
        }
        db_sql_put(b, u->primary ? " PRIMARY KEY " : u->nulls_not_distinct ? " UNIQUE NULLS NOT DISTINCT " : " UNIQUE ");
        if (u->overlaps && t->period_name) {
            size_t j;
            db_sql_put(b, "(");
            for (j = 0; j < u->count; j++) {
                put_name(b, ((const db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, u->columns[j]))->name);
                db_sql_put(b, ", ");
            }
            put_name(b, t->period_name);
            db_sql_put(b, " WITHOUT OVERLAPS)");
        } else put_columns(b, t, u->columns, u->count);
        put_include(b, t, u);
        if (u->deferrable) db_sql_put(b, u->initially_deferred ? " DEFERRABLE INITIALLY DEFERRED" : " DEFERRABLE");
    }
    for (i = 0; i < ds_vec_size(&t->checks); i++) {
        check = (const db_check_t *)ds_vec_at((ds_vec_t *)&t->checks, i);
        if (db_check_has_plain_index(t, check->name)) continue;
        db_sql_put(b, ",\n  ");
        put_check(b, check);
    }
    for (i = 0; (parts & DB_DDL_FOREIGN_KEYS) && i < ds_vec_size(&t->foreign_keys); i++) {
        f = *(const db_foreign_key_t **)ds_vec_at((ds_vec_t *)&t->foreign_keys, i);
        db_sql_put(b, ",\n  ");
        put_foreign_key(b, t, f);
    }
    if (t->period_name) {
        db_sql_put(b, ",\n  PERIOD FOR ");
        put_name(b, t->period_name);
        db_sql_put(b, " ");
        {
            size_t pair[2];
            pair[0] = t->period_start;
            pair[1] = t->period_end;
            put_columns(b, t, pair, 2);
        }
    }
    if (versioned) {
        size_t pair[2];
        pair[0] = start;
        pair[1] = end;
        db_sql_put(b, ",\n  PERIOD FOR SYSTEM_TIME ");
        put_columns(b, t, pair, 2);
    }
    db_sql_put(b, "\n)");
    {
        /* WITH (storage = ..., partition_key = ..., clustering_order = ...). */
        int storage;
        size_t mark;
        storage = db_table_storage(db, (db_table_t *)t);
        mark = b->size;
        db_sql_put(b, " WITH (");
        if (storage != DB_STORAGE_AUTO) {
            db_sql_put(b, ", storage = ");
            db_sql_put(b, db_storage_name(storage));
        }
        status = db_key_layout_ddl(db, t, b);
        if (status == DB_OK) status = db_ledger_ddl(db, (db_table_t *)t, b);
        if (status == DB_OK) status = db_write_times_ddl(db, t, b);
        if (status != DB_OK) return status;
        if (b->size == mark + 7) {
            b->size = mark;
            b->data[mark] = '\0';
        } else if (!b->failed) {
            memmove(b->data + mark + 7, b->data + mark + 9, b->size - mark - 9);
            b->size -= 2;
            db_sql_put(b, ")");
        }
    }
    if (versioned) db_sql_put(b, " WITH SYSTEM VERSIONING");
    status = db_partition_clause(db, key, b);
    if (status == DB_OK && db_foreign_present(db)) status = db_foreign_ddl(db, key, b);
    if (status != DB_OK) return status;
indexes:
    /* After the table: ";\nCREATE INDEX ..." each; alone: "CREATE INDEX ...;\n". */
    for (i = 0; (parts & (DB_DDL_INDEXES | DB_DDL_EXPRESSION_INDEXES)) && i < ds_vec_size(&t->uniques); i++) {
        u = *(const db_unique_t **)ds_vec_at((ds_vec_t *)&t->uniques, i);
        if (!u->index || own_index(u->name) || !include_index(t, u->columns, u->count, parts)) continue;
        db_sql_put(b, parts & DB_DDL_TABLE ? ";\nCREATE UNIQUE INDEX " : "CREATE UNIQUE INDEX ");
        put_name(b, u->name);
        db_sql_put(b, " ON ");
        put_key(b, key);
        db_sql_put(b, " ");
        status = put_index_parts(db, b, t, u->name, u->columns, u->count, 0);
        if (status != DB_OK) return status;
        put_include(b, t, u);
        if (u->nulls_not_distinct) db_sql_put(b, " NULLS NOT DISTINCT");
        if (!(parts & DB_DDL_TABLE)) db_sql_put(b, ";\n");
    }
    for (i = 0; (parts & (DB_DDL_INDEXES | DB_DDL_EXPRESSION_INDEXES)) && i < ds_vec_size(&t->indexes); i++) {
        x = *(const db_index_t **)ds_vec_at((ds_vec_t *)&t->indexes, i);
        if (!x->count || own_index(x->name) || !include_index(t, x->columns, x->count, parts)) continue;
        db_sql_put(b, parts & DB_DDL_TABLE ? ";\nCREATE INDEX " : "CREATE INDEX ");
        put_name(b, x->name);
        db_sql_put(b, " ON ");
        put_key(b, key);
        db_sql_put(b, " ");
        if (x->options.method != DB_METHOD_BTREE) {
            /* Its method and structures, to make the same index again. */
            db_sql_put(b, "USING ");
            db_sql_put(b, db_index_method_name(x->options.method));
            db_sql_put(b, " ");
        }
        status = put_index_parts(db, b, t, x->name, x->columns, x->count, x->options.metric);
        if (status != DB_OK) return status;
        {
            char with[200];
            db_index_with_text(&x->options, with, sizeof(with));
            if (with[0]) {
                db_sql_put(b, " ");
                db_sql_put(b, with);
            }
        }
        if (!(parts & DB_DDL_TABLE)) db_sql_put(b, ";\n");
    }
    if ((parts & DB_DDL_TABLE) && (parts & DB_DDL_INDEXES)) put_late_checks(b, key, t, 1);
    return b->failed ? db_alloc_error(db) : DB_OK;
}

void db_sql_key(db_sql_text_t *b, const char *key)
{
    put_key(b, key);
}

/* The index `name` of t as CREATE INDEX writes it after ON t: its method
 * and structures, its parts and WITH options. DB_NOT_FOUND when t has no
 * such index. */
db_status_t db_index_definition(db_t *db, const db_table_t *t, const char *name, db_sql_text_t *b)
{
    size_t i;
    for (i = 0; i < ds_vec_size(&t->indexes); i++) {
        const db_index_t *x;
        char with[200];
        db_status_t status;
        x = *(const db_index_t **)ds_vec_at((ds_vec_t *)&t->indexes, i);
        if (!x->count || !x->name || strcmp(x->name, name)) continue;
        if (x->options.method != DB_METHOD_BTREE) {
            db_sql_put(b, "USING ");
            db_sql_put(b, db_index_method_name(x->options.method));
            db_sql_put(b, " ");
        }
        status = put_index_parts(db, b, t, x->name, x->columns, x->count, x->options.metric);
        if (status != DB_OK) return status;
        db_index_with_text(&x->options, with, sizeof(with));
        if (with[0]) {
            db_sql_put(b, " ");
            db_sql_put(b, with);
        }
        return DB_OK;
    }
    for (i = 0; i < ds_vec_size(&t->uniques); i++) {
        const db_unique_t *u;
        u = *(const db_unique_t **)ds_vec_at((ds_vec_t *)&t->uniques, i);
        if (!u->index || !u->name || strcmp(u->name, name)) continue;
        return put_index_parts(db, b, t, u->name, u->columns, u->count, 0);
    }
    return DB_NOT_FOUND;
}
