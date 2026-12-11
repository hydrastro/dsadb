#include "internal.h"
#include <stdio.h>

/* A private table per bound source lets ordinary joins and sorters borrow
 * cells under their existing cursor lifetime rules. Refresh it on execute. */
typedef struct info_field {
    const char *name;
    db_type_t type;
} info_field_t;

static const info_field_t tables[] = {
    {"table_catalog", DB_TEXT}, {"table_schema", DB_TEXT}, {"table_name", DB_TEXT},
    {"table_type", DB_TEXT}, {"is_insertable_into", DB_TEXT}
};
static const info_field_t columns[] = {
    {"table_catalog", DB_TEXT}, {"table_schema", DB_TEXT}, {"table_name", DB_TEXT},
    {"column_name", DB_TEXT}, {"ordinal_position", DB_INTEGER}, {"column_default", DB_TEXT},
    {"is_nullable", DB_TEXT}, {"data_type", DB_TEXT}, {"character_maximum_length", DB_INTEGER},
    {"numeric_precision", DB_INTEGER}, {"numeric_precision_radix", DB_INTEGER},
    {"numeric_scale", DB_INTEGER}, {"datetime_precision", DB_INTEGER}, {"domain_catalog", DB_TEXT},
    {"domain_schema", DB_TEXT}, {"domain_name", DB_TEXT}, {"is_identity", DB_TEXT},
    {"identity_generation", DB_TEXT}, {"is_generated", DB_TEXT}, {"generation_expression", DB_TEXT},
    {"maximum_cardinality", DB_INTEGER}, {"dtd_identifier", DB_TEXT}
};
static const info_field_t table_privileges[] = {
    {"grantor", DB_TEXT}, {"grantee", DB_TEXT}, {"table_catalog", DB_TEXT}, {"table_schema", DB_TEXT},
    {"table_name", DB_TEXT}, {"privilege_type", DB_TEXT}, {"is_grantable", DB_TEXT}, {"with_hierarchy", DB_TEXT}
};
static const info_field_t column_privileges[] = {
    {"grantor", DB_TEXT}, {"grantee", DB_TEXT}, {"table_catalog", DB_TEXT}, {"table_schema", DB_TEXT},
    {"table_name", DB_TEXT}, {"column_name", DB_TEXT}, {"privilege_type", DB_TEXT}, {"is_grantable", DB_TEXT}
};
static const info_field_t usage_privileges[] = {
    {"grantor", DB_TEXT}, {"grantee", DB_TEXT}, {"object_catalog", DB_TEXT}, {"object_schema", DB_TEXT},
    {"object_name", DB_TEXT}, {"object_type", DB_TEXT}, {"privilege_type", DB_TEXT}, {"is_grantable", DB_TEXT}
};
static const info_field_t routine_privileges[] = {
    {"grantor", DB_TEXT}, {"grantee", DB_TEXT}, {"specific_catalog", DB_TEXT}, {"specific_schema", DB_TEXT},
    {"specific_name", DB_TEXT}, {"routine_catalog", DB_TEXT}, {"routine_schema", DB_TEXT},
    {"routine_name", DB_TEXT}, {"privilege_type", DB_TEXT}, {"is_grantable", DB_TEXT}
};
static const info_field_t role_names[] = {
    {"grantee", DB_TEXT}, {"role_name", DB_TEXT}, {"is_grantable", DB_TEXT}
};
static const info_field_t enabled_roles[] = {
    {"role_name", DB_TEXT}
};
static const info_field_t element_types[] = {
    {"object_catalog", DB_TEXT}, {"object_schema", DB_TEXT}, {"object_name", DB_TEXT},
    {"object_type", DB_TEXT}, {"collection_type_identifier", DB_TEXT}, {"data_type", DB_TEXT},
    {"character_maximum_length", DB_INTEGER}, {"numeric_precision", DB_INTEGER},
    {"numeric_precision_radix", DB_INTEGER}, {"numeric_scale", DB_INTEGER},
    {"datetime_precision", DB_INTEGER}, {"maximum_cardinality", DB_INTEGER}
};
static const info_field_t domains[] = {
    {"domain_catalog", DB_TEXT}, {"domain_schema", DB_TEXT}, {"domain_name", DB_TEXT},
    {"data_type", DB_TEXT}, {"character_maximum_length", DB_INTEGER}, {"numeric_precision", DB_INTEGER},
    {"numeric_precision_radix", DB_INTEGER}, {"numeric_scale", DB_INTEGER}, {"datetime_precision", DB_INTEGER},
    {"domain_default", DB_TEXT}, {"is_nullable", DB_TEXT}
};
static const info_field_t domain_constraints[] = {
    {"constraint_catalog", DB_TEXT}, {"constraint_schema", DB_TEXT}, {"constraint_name", DB_TEXT},
    {"domain_catalog", DB_TEXT}, {"domain_schema", DB_TEXT}, {"domain_name", DB_TEXT},
    {"is_deferrable", DB_TEXT}, {"initially_deferred", DB_TEXT}
};
static const info_field_t assertions[] = {
    {"constraint_catalog", DB_TEXT}, {"constraint_schema", DB_TEXT}, {"constraint_name", DB_TEXT},
    {"is_deferrable", DB_TEXT}, {"initially_deferred", DB_TEXT}
};
static const info_field_t periods[] = {
    {"table_catalog", DB_TEXT}, {"table_schema", DB_TEXT}, {"table_name", DB_TEXT},
    {"period_name", DB_TEXT}, {"start_column_name", DB_TEXT}, {"end_column_name", DB_TEXT}
};
static const info_field_t constraints[] = {
    {"constraint_catalog", DB_TEXT}, {"constraint_schema", DB_TEXT}, {"constraint_name", DB_TEXT},
    {"table_catalog", DB_TEXT}, {"table_schema", DB_TEXT}, {"table_name", DB_TEXT},
    {"constraint_type", DB_TEXT}, {"is_deferrable", DB_TEXT}, {"initially_deferred", DB_TEXT},
    {"enforced", DB_TEXT}
};
static const info_field_t views[] = {
    {"table_catalog", DB_TEXT}, {"table_schema", DB_TEXT}, {"table_name", DB_TEXT},
    {"view_definition", DB_TEXT}, {"check_option", DB_TEXT}, {"is_updatable", DB_TEXT},
    {"is_insertable_into", DB_TEXT}, {"is_trigger_updatable", DB_TEXT}, {"is_trigger_deletable", DB_TEXT},
    {"is_trigger_insertable_into", DB_TEXT}
};
static const info_field_t checks[] = {
    {"constraint_catalog", DB_TEXT}, {"constraint_schema", DB_TEXT}, {"constraint_name", DB_TEXT},
    {"check_clause", DB_TEXT}
};
static const info_field_t sequences[] = {
    {"sequence_catalog", DB_TEXT}, {"sequence_schema", DB_TEXT}, {"sequence_name", DB_TEXT},
    {"data_type", DB_TEXT}, {"start_value", DB_TEXT}, {"minimum_value", DB_TEXT},
    {"maximum_value", DB_TEXT}, {"increment", DB_TEXT}, {"cycle_option", DB_TEXT}
};
static const info_field_t keys[] = {
    {"constraint_catalog", DB_TEXT}, {"constraint_schema", DB_TEXT}, {"constraint_name", DB_TEXT},
    {"table_catalog", DB_TEXT}, {"table_schema", DB_TEXT}, {"table_name", DB_TEXT},
    {"column_name", DB_TEXT}, {"ordinal_position", DB_INTEGER},
    {"position_in_unique_constraint", DB_INTEGER}
};
static const info_field_t indexes[] = {
    {"table_catalog", DB_TEXT}, {"table_schema", DB_TEXT}, {"table_name", DB_TEXT},
    {"index_name", DB_TEXT}, {"is_unique", DB_TEXT}, {"column_name", DB_TEXT}, {"ordinal_position", DB_INTEGER}
};
static const info_field_t routines[] = {
    {"specific_catalog", DB_TEXT}, {"specific_schema", DB_TEXT}, {"specific_name", DB_TEXT},
    {"routine_catalog", DB_TEXT}, {"routine_schema", DB_TEXT}, {"routine_name", DB_TEXT},
    {"routine_type", DB_TEXT}, {"data_type", DB_TEXT}, {"character_maximum_length", DB_INTEGER},
    {"numeric_precision", DB_INTEGER}, {"numeric_scale", DB_INTEGER}, {"routine_body", DB_TEXT},
    {"routine_definition", DB_TEXT}, {"is_deterministic", DB_TEXT}, {"sql_data_access", DB_TEXT},
    {"is_null_call", DB_TEXT}
};
static const info_field_t parameters[] = {
    {"specific_catalog", DB_TEXT}, {"specific_schema", DB_TEXT}, {"specific_name", DB_TEXT},
    {"ordinal_position", DB_INTEGER}, {"parameter_mode", DB_TEXT}, {"parameter_name", DB_TEXT},
    {"data_type", DB_TEXT}, {"character_maximum_length", DB_INTEGER}, {"numeric_precision", DB_INTEGER},
    {"numeric_scale", DB_INTEGER}
};
static const info_field_t triggers[] = {
    {"trigger_catalog", DB_TEXT}, {"trigger_schema", DB_TEXT}, {"trigger_name", DB_TEXT},
    {"event_manipulation", DB_TEXT}, {"event_object_catalog", DB_TEXT}, {"event_object_schema", DB_TEXT},
    {"event_object_table", DB_TEXT}, {"action_order", DB_INTEGER}, {"action_condition", DB_TEXT},
    {"action_statement", DB_TEXT}, {"action_orientation", DB_TEXT}, {"action_timing", DB_TEXT},
    {"action_reference_old_table", DB_TEXT}, {"action_reference_new_table", DB_TEXT},
    {"action_reference_old_row", DB_TEXT}, {"action_reference_new_row", DB_TEXT}
};
static const info_field_t schemata[] = {
    {"catalog_name", DB_TEXT}, {"schema_name", DB_TEXT}, {"schema_owner", DB_TEXT},
    {"default_character_set_catalog", DB_TEXT}, {"default_character_set_schema", DB_TEXT},
    {"default_character_set_name", DB_TEXT}, {"sql_path", DB_TEXT}
};
static const info_field_t referential[] = {
    {"constraint_catalog", DB_TEXT}, {"constraint_schema", DB_TEXT}, {"constraint_name", DB_TEXT},
    {"unique_constraint_catalog", DB_TEXT}, {"unique_constraint_schema", DB_TEXT},
    {"unique_constraint_name", DB_TEXT}, {"match_option", DB_TEXT}, {"update_rule", DB_TEXT},
    {"delete_rule", DB_TEXT}
};

db_status_t db_info_table(db_t *db, db_info_kind_t info, const char *name, db_table_t **out)
{
    db_column_t defs[DB_MAX_COLUMNS];
    const info_field_t *fields;
    size_t i, n;
    db_status_t status;
    switch (info) {
    case INFO_TABLES: fields = tables; n = sizeof(tables)/sizeof(*tables); break;
    case INFO_COLUMNS: fields = columns; n = sizeof(columns)/sizeof(*columns); break;
    case INFO_CONSTRAINTS: fields = constraints; n = sizeof(constraints)/sizeof(*constraints); break;
    case INFO_KEYS: fields = keys; n = sizeof(keys)/sizeof(*keys); break;
    case INFO_CHECKS: fields = checks; n = sizeof(checks)/sizeof(*checks); break;
    case INFO_VIEWS: fields = views; n = sizeof(views)/sizeof(*views); break;
    case INFO_SEQUENCES: fields = sequences; n = sizeof(sequences)/sizeof(*sequences); break;
    case INFO_REFERENTIAL: fields = referential; n = sizeof(referential)/sizeof(*referential); break;
    case INFO_INDEXES: fields = indexes; n = sizeof(indexes)/sizeof(*indexes); break;
    case INFO_ROUTINES: fields = routines; n = sizeof(routines)/sizeof(*routines); break;
    case INFO_PARAMETERS: fields = parameters; n = sizeof(parameters)/sizeof(*parameters); break;
    case INFO_TRIGGERS: fields = triggers; n = sizeof(triggers)/sizeof(*triggers); break;
    case INFO_DOMAINS: fields = domains; n = sizeof(domains)/sizeof(*domains); break;
    case INFO_ASSERTIONS: fields = assertions; n = sizeof(assertions)/sizeof(*assertions); break;
    case INFO_PERIODS: fields = periods; n = sizeof(periods)/sizeof(*periods); break;
    case INFO_SCHEMATA: fields = schemata; n = sizeof(schemata)/sizeof(*schemata); break;
    case INFO_DOMAIN_CONSTRAINTS:
        fields = domain_constraints; n = sizeof(domain_constraints)/sizeof(*domain_constraints); break;
    case INFO_ELEMENT_TYPES: fields = element_types; n = sizeof(element_types)/sizeof(*element_types); break;
    case INFO_TABLE_PRIVILEGES: case INFO_ROLE_TABLE_GRANTS:
        fields = table_privileges; n = sizeof(table_privileges)/sizeof(*table_privileges); break;
    case INFO_COLUMN_PRIVILEGES:
        fields = column_privileges; n = sizeof(column_privileges)/sizeof(*column_privileges); break;
    case INFO_USAGE_PRIVILEGES:
        fields = usage_privileges; n = sizeof(usage_privileges)/sizeof(*usage_privileges); break;
    case INFO_ROUTINE_PRIVILEGES:
        fields = routine_privileges; n = sizeof(routine_privileges)/sizeof(*routine_privileges); break;
    case INFO_APPLICABLE_ROLES: case INFO_ADMINISTRABLE_ROLES:
        fields = role_names; n = sizeof(role_names)/sizeof(*role_names); break;
    case INFO_ENABLED_ROLES: fields = enabled_roles; n = sizeof(enabled_roles)/sizeof(*enabled_roles); break;
    default: return db_fail(db, DB_ERROR, 0, "invalid catalog view");
    }
    memset(defs, 0, sizeof(defs));
    for (i = 0; i < n; i++) {
        defs[i].name = (char *)fields[i].name;
        defs[i].type = fields[i].type;
    }
    status = db_make_table(db, name, defs, n, out);
    if (status == DB_OK) (*out)->info = info;
    return status;
}

static db_value_t text_value(const char *text)
{
    db_value_t v;
    db_value_clear(&v);
    v.type = DB_TEXT;
    v.u.basic.text.data = text;
    v.u.basic.text.size = strlen(text);
    return v;
}

static db_value_t integer_value(long n)
{
    db_value_t v;
    db_value_clear(&v);
    v.type = DB_INTEGER;
    v.u.basic.integer = n;
    return v;
}

/* The schema of a catalog key, as text kept in buffer (64 bytes). */
static db_value_t schema_value(const char *key, char *buffer)
{
    size_t n;
    n = db_schema_length(key);
    if (!n || n > 63) return text_value("public");
    memcpy(buffer, key, n);
    buffer[n] = '\0';
    return text_value(buffer);
}

/* A stored view keeps its CHECK OPTION after the query. */
static size_t view_query(const char *text, db_value_t *option)
{
    static const char *const suffix[] = {" WITH CASCADED CHECK OPTION", " WITH LOCAL CHECK OPTION"};
    size_t i, n, k;
    n = strlen(text);
    for (i = 0; i < 2; i++) {
        k = strlen(suffix[i]);
        if (n > k && !strcmp(text + n - k, suffix[i])) {
            *option = text_value(i ? "LOCAL" : "CASCADED");
            return n - k;
        }
    }
    *option = text_value("NONE");
    return n;
}

static const char *rule_name(int action)
{
    switch (action) {
    case REF_CASCADE: return "CASCADE";
    case REF_SET_NULL: return "SET NULL";
    case REF_SET_DEFAULT: return "SET DEFAULT";
    case REF_RESTRICT: return "RESTRICT";
    default: return "NO ACTION";
    }
}

static db_status_t append(db_t *db, db_table_t *view, const db_value_t *values)
{
    db_row_slot_t slot;
    size_t i, width;
    db_status_t status;
    width = ds_vec_size(&view->columns);
    slot.id = 0;
    slot.row = (db_value_t *)db_calloc(db, width, sizeof(*slot.row));
    if (!slot.row) return db_alloc_error(db);
    for (i = 0; i < width; i++) {
        status = db_copy_cell(db, (db_column_t *)ds_vec_at(&view->columns, i), &values[i], slot.row+i);
        if (status != DB_OK) { db_row_destroy(db, slot.row, width); return status; }
    }
    if (ds_vec_push(&view->rows, &slot) == DS_OK) return DB_OK;
    db_row_destroy(db, slot.row, width);
    return db_alloc_error(db);
}

static const char *data_type(const db_column_t *col)
{
    if (db_is_array(col->type)) return "ARRAY";
    if (db_is_multiset(col->type)) return "MULTISET";
    switch (col->type) {
    case DB_INTEGER: return col->smallint ? "smallint" : "integer";
    case DB_BOOLEAN: return "boolean";
    case DB_TEXT: return col->fixed_char ? "character" : col->char_limit ? "character varying" : "text";
    case DB_DECIMAL: return "decimal";
    case DB_BIGINT: return "bigint";
    case DB_DOUBLE: return "double precision";
    case DB_DATE: return "date";
    case DB_TIME: return "time without time zone";
    case DB_TIMESTAMP: return "timestamp without time zone";
    case DB_TIME_TZ: return "time with time zone";
    case DB_TIMESTAMP_TZ: return "timestamp with time zone";
    case DB_INTERVAL_YM: case DB_INTERVAL_DT: return "interval";
    case DB_BINARY: return col->fixed_char ? "binary" : col->char_limit > 0 ? "binary varying" : "binary large object";
    default: return "unknown";
    }
}

/* Format defaults as SQL expressions. A quoted TEXT default can contain NUL. */
static db_status_t default_value(db_t *db, const db_column_t *col, db_value_t *out,
                                 char *buffer, char **owned)
{
    const db_value_t *value;
    const db_text_t *text;
    const char *prefix;
    char *next;
    size_t i, bytes;
    if (!col->has_default) return DB_OK;
    if (col->clock_default) {
        *out = text_value(col->type == DB_DATE ? "CURRENT_DATE" :
                          col->type == DB_TIME ? "CURRENT_TIME" : "CURRENT_TIMESTAMP");
        return DB_OK;
    }
    value = &col->default_value;
    if (value->type == DB_BINARY) {
        static const char digits[] = "0123456789ABCDEF";
        text = &value->u.basic.text;
        if (text->size > (DB_NONE - 4)/2)
            return db_fail(db, DB_LIMIT, 0, "default expression too long");
        bytes = 2 * text->size + 4;
        *owned = (char *)db_alloc(db, bytes);
        if (!*owned) return db_alloc_error(db);
        next = *owned;
        *next++ = 'X';
        *next++ = 39;
        for (i = 0; i < text->size; i++) {
            *next++ = digits[(unsigned char)text->data[i] >> 4];
            *next++ = digits[(unsigned char)text->data[i] & 15];
        }
        *next++ = 39;
        *next = 0;
        out->type = DB_TEXT;
        out->u.basic.text.data = *owned;
        out->u.basic.text.size = bytes - 1;
    } else if (value->type == DB_TEXT) {
        text = &value->u.basic.text;
        if (text->size > (DB_NONE - 3)/2)
            return db_fail(db, DB_LIMIT, 0, "default expression too long");
        bytes = text->size + 3;
        for (i = 0; i < text->size; i++) if (text->data[i] == 39) bytes++;
        *owned = (char *)db_alloc(db, bytes);
        if (!*owned) return db_alloc_error(db);
        next = *owned;
        *next++ = 39;
        for (i = 0; i < text->size; i++) {
            *next++ = text->data[i];
            if (text->data[i] == 39) *next++ = 39;
        }
        *next++ = 39;
        *next = 0;
        out->type = DB_TEXT;
        out->u.basic.text.data = *owned;
        out->u.basic.text.size = bytes - 1;
    } else if (value->type == DB_NULL) *out = text_value("NULL");
    else if (value->type == DB_BOOLEAN) *out = text_value(value->u.basic.integer ? "TRUE" : "FALSE");
    else {
        if (db_is_temporal(value->type)) {
            prefix = value->type == DB_DATE ? "DATE '" : db_zoneless(value->type) == DB_TIME ? "TIME '" : "TIMESTAMP '";
            strcpy(buffer, prefix);
            db_format_temporal(value, buffer + strlen(prefix));
            strcat(buffer, "'");
        } else if (db_is_interval(value->type)) {
            strcpy(buffer, "INTERVAL '");
            db_format_interval(value, buffer + 10);
            strcat(buffer, value->type == DB_INTERVAL_YM ? "' YEAR TO MONTH" : "' DAY TO SECOND");
        } else if (value->type == DB_INTEGER) sprintf(buffer, "%ld", value->u.basic.integer);
        else if (value->type == DB_DOUBLE) {
            db_format_double(value->u.real, buffer);
            if (!strchr(buffer, 'e')) strcat(buffer, "e0");
        } else db_format_number(value, buffer);
        *out = text_value(buffer);
    }
    return DB_OK;
}

static db_status_t describe_column(db_t *db, db_table_t *view, db_value_t *values,
                                   const db_table_t *table, const db_column_t *col, size_t index)
{
    char buf[64], *owned, domain_schema[64], number[24];
    db_status_t status;
    size_t g;
    owned = NULL;
    memset(values+3, 0, 19*sizeof(*values));
    values[16] = text_value(table->identity && table->identity_column == index ? "YES" : "NO");
    if (table->identity && table->identity_column == index)
        values[17] = text_value(table->identity_always ? "ALWAYS" : "BY DEFAULT");
    values[18] = text_value("NEVER");
    for (g = 0; g < ds_vec_size(&table->generated); g++) {
        const db_generated_t *gen;
        gen = (const db_generated_t *)ds_vec_at((ds_vec_t *)&table->generated, g);
        if (gen->column != index) continue;
        values[18] = text_value("ALWAYS");
        if (strcmp(gen->text, "ROW START") && strcmp(gen->text, "ROW END")) values[19] = text_value(gen->text);
    }
    if (col->domain) {
        values[13] = values[0];
        values[14] = schema_value(col->domain, domain_schema);
        values[15] = text_value(db_bare_name(col->domain));
    }
    values[3] = text_value(col->name);
    values[4] = integer_value((long)index+1);
    values[6] = text_value(col->not_null ? "NO" : "YES");
    values[7] = text_value(data_type(col));
    if (col->char_limit > 0 && !db_is_collection(col->type)) values[8] = integer_value(col->char_limit);
    if (db_is_numeric(col->type)) {
        values[9] = integer_value(col->type == DB_DECIMAL ? col->precision :
                                  col->type == DB_DOUBLE ? 53 :
                                  col->type == DB_BIGINT ? 64 : col->smallint ? 16 : 32);
        values[10] = integer_value(col->type == DB_DECIMAL ? 10 : 2);
        values[11] = integer_value(col->scale);
    }
    if (db_is_temporal(col->type)) values[12] = integer_value(col->precision);
    if (col->type == DB_INTERVAL_DT) values[12] = integer_value(col->scale);
    if (db_is_collection(col->type))
        values[20] = integer_value(col->cardinality ? (long)col->cardinality : DB_MAX_CARDINALITY);
    sprintf(number, "%lu", (unsigned long)index + 1);
    values[21] = text_value(number);
    status = col->domain_default ? DB_OK : default_value(db, col, &values[5], buf, &owned);
    if (status == DB_OK) status = append(db, view, values);
    db_free(db, owned);
    return status;
}

/* An element_types row: the element type of a column's or a domain's
 * collection type, which collection_type_identifier names as
 * dtd_identifier does (the column's position; a domain's is 1). */
static db_status_t describe_element(db_t *db, db_table_t *view, db_value_t *v, const db_column_t *col,
                                    const char *object_type, size_t index)
{
    db_column_t element;
    char number[24];
    if (!db_is_collection(col->type)) return DB_OK;
    element = *col;
    element.type = (db_type_t)db_element_type(col->type);
    memset(v + 3, 0, 9 * sizeof(*v));
    v[3] = text_value(object_type);
    sprintf(number, "%lu", (unsigned long)index + 1);
    v[4] = text_value(number);
    v[5] = text_value(data_type(&element));
    if (element.char_limit > 0) v[6] = integer_value(element.char_limit);
    if (db_is_numeric(element.type)) {
        v[7] = integer_value(element.type == DB_DECIMAL ? element.precision : element.type == DB_DOUBLE ? 53 :
                             element.type == DB_BIGINT ? 64 : element.smallint ? 16 : 32);
        v[8] = integer_value(element.type == DB_DECIMAL ? 10 : 2);
        v[9] = integer_value(element.scale);
    }
    if (db_is_temporal(element.type)) v[10] = integer_value(element.precision);
    if (element.type == DB_INTERVAL_DT) v[10] = integer_value(element.scale);
    v[11] = integer_value(col->cardinality ? (long)col->cardinality : DB_MAX_CARDINALITY);
    return append(db, view, v);
}

/* A domain: its type, default and nullability, or its CHECK constraints
 * (domain_constraints, or check_constraints with their conditions). */
static db_status_t describe_domain(db_t *db, db_table_t *view, db_value_t *v, const db_table_t *d)
{
    db_stmt_t *stmt;
    db_domain_def_t *def;
    db_column_t *col;
    char buf[64], *owned;
    size_t i;
    db_status_t status;
    owned = NULL;
    status = db_statement_new(db, &stmt);
    if (status != DB_OK) return status;
    def = (db_domain_def_t *)db_arena_alloc(stmt, sizeof(*def));
    status = def ? db_domain_parse(stmt, d->name, d->view_text, def) : db_alloc_error(db);
    if (status == DB_OK && view->info == INFO_ELEMENT_TYPES) {
        status = describe_element(db, view, v, &def->type, "DOMAIN", 0);
        db_finalize(stmt);
        return status;
    }
    if (status == DB_OK && view->info == INFO_DOMAINS) {
        col = (db_column_t *)ds_vec_at((ds_vec_t *)&d->columns, 0);
        memset(v + 3, 0, 8 * sizeof(*v));
        v[3] = text_value(data_type(col));
        if (col->char_limit > 0 && !db_is_collection(col->type)) v[4] = integer_value(col->char_limit);
        if (db_is_numeric(col->type)) {
            v[5] = integer_value(col->type == DB_DECIMAL ? col->precision : col->type == DB_DOUBLE ? 53 :
                                 col->type == DB_BIGINT ? 64 : col->smallint ? 16 : 32);
            v[6] = integer_value(col->type == DB_DECIMAL ? 10 : 2);
            v[7] = integer_value(col->scale);
        }
        if (db_is_temporal(col->type)) v[8] = integer_value(col->precision);
        if (col->type == DB_INTERVAL_DT) v[8] = integer_value(col->scale);
        status = default_value(db, col, &v[9], buf, &owned);
        v[10] = text_value(def->not_null ? "NO" : "YES");
        if (status == DB_OK) status = append(db, view, v);
    }
    for (i = 0; status == DB_OK && view->info != INFO_DOMAINS && i < def->check_count; i++) {
        if (view->info == INFO_CHECKS) {
            v[2] = text_value(def->check_names[i]);
            v[3] = text_value(def->check_texts[i]);
        } else {
            v[3] = v[0]; v[4] = v[1];
            v[5] = text_value(d->name);
            v[2] = text_value(def->check_names[i]);
            v[6] = v[7] = text_value("NO");
        }
        status = append(db, view, v);
    }
    db_free(db, owned);
    db_finalize(stmt);
    return status;
}

/* Type columns shared by routines and parameters: data_type, then the
 * character length, numeric precision and scale. */
static void type_values(const db_column_t *col, db_value_t *v)
{
    v[0] = text_value(data_type(col));
    db_value_clear(&v[1]); db_value_clear(&v[2]); db_value_clear(&v[3]);
    if (col->char_limit > 0 && !db_is_collection(col->type)) v[1] = integer_value(col->char_limit);
    if (db_is_numeric(col->type)) {
        v[2] = integer_value(col->type == DB_DECIMAL ? col->precision : col->type == DB_DOUBLE ? 53 :
                             col->type == DB_BIGINT ? 64 : col->smallint ? 16 : 32);
        v[3] = integer_value(col->scale);
    }
}

static db_status_t describe_function(db_t *db, db_table_t *view, db_value_t *v, const db_table_t *f)
{
    db_signature_t *sig;
    db_scope_t scope;
    db_status_t status;
    size_t i;
    sig = (db_signature_t *)db_alloc(db, sizeof(*sig));
    if (!sig) return db_alloc_error(db);
    db_scope_enter(db, &scope, f->name);
    status = db_function_signature(db, f->view_text, sig);
    db_scope_leave(db, &scope);
    if (status != DB_OK) { db_free(db, sig); return status; }
    if (view->info == INFO_ROUTINES) {
        v[3] = v[0]; v[4] = v[1]; v[5] = v[2];
        v[6] = text_value(sig->procedure ? "PROCEDURE" : "FUNCTION");
        type_values(&sig->returns, v + 7);
        if (sig->procedure) for (i = 7; i < 11; i++) db_value_clear(&v[i]);
        v[11] = text_value("SQL");
        v[12] = text_value(sig->body);
        v[13] = text_value(sig->deterministic ? "YES" : "NO");
        v[14] = text_value(sig->access);
        v[15] = text_value(sig->null_input ? "YES" : "NO");
        status = append(db, view, v);
    }
    for (i = 0; view->info == INFO_PARAMETERS && status == DB_OK && i < sig->count; i++) {
        v[3] = integer_value((long)i + 1);
        v[4] = text_value(sig->modes[i] == 3 ? "INOUT" : sig->modes[i] == 2 ? "OUT" : "IN");
        v[5] = text_value(sig->names[i]);
        type_values(&sig->types[i], v + 6);
        status = append(db, view, v);
    }
    db_free(db, sig);
    return status;
}

/* One row per event. The action is the text after the condition. */
static db_status_t describe_trigger(db_t *db, db_table_t *view, db_value_t *v, const db_table_t *t)
{
    static const char *const events[] = {"INSERT", "DELETE", "UPDATE"};
    db_trigger_def_t *def;
    db_scope_t scope;
    char *when, *action, subject_schema[64];
    size_t i, start;
    db_status_t status;
    def = (db_trigger_def_t *)db_alloc(db, sizeof(*def));
    if (!def) return db_alloc_error(db);
    db_scope_enter(db, &scope, t->name);
    status = db_trigger_parse(db, t->view_text, def);
    db_scope_leave(db, &scope);
    when = action = NULL;
    if (status == DB_OK && def->when_end > def->when_start) {
        when = db_copy(db, t->view_text + def->when_start, def->when_end - def->when_start);
        if (!when) status = db_alloc_error(db);
    }
    if (status == DB_OK) {
        action = db_copy(db, t->view_text + def->action_start, strlen(t->view_text + def->action_start));
        if (!action) status = db_alloc_error(db);
    }
    for (i = 0; status == DB_OK && i < 3; i++) {
        if (!(def->events & (1 << i))) continue;
        v[3] = text_value(events[i]);
        v[4] = v[0];
        v[5] = schema_value(((db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, 0))->name, subject_schema);
        v[6] = text_value(db_bare_name(((db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, 0))->name));
        v[7] = integer_value(1);
        db_value_clear(&v[8]);
        if (when) v[8] = text_value(when);
        v[9] = text_value(action);
        v[10] = text_value(def->row ? "ROW" : "STATEMENT");
        v[11] = text_value(def->before ? "BEFORE" : def->instead ? "INSTEAD OF" : "AFTER");
        for (start = 0; start < 4; start++) {
            const char *name;
            name = start == 0 ? def->old_table : start == 1 ? def->new_table : start == 2 ? def->old_row : def->new_row;
            db_value_clear(&v[12 + start]);
            if (*name) v[12 + start] = text_value(name);
        }
        status = append(db, view, v);
    }
    db_free(db, when);
    db_free(db, action);
    db_free(db, def);
    return status;
}

/* The privilege views: one row per grant the session may see. */
typedef struct grant_rows {
    db_table_t *view;
    const char *roles[64];         /* ROLE_TABLE_GRANTS: the enabled roles. */
    size_t role_count;
} grant_rows_t;

static int listed(const grant_rows_t *r, const char *name)
{
    size_t i;
    for (i = 0; i < r->role_count; i++) if (!strcmp(r->roles[i], name)) return 1;
    return 0;
}

static db_status_t grant_row(db_t *db, void *user, const char *grantor, const char *grantee, char kind,
                             const char *object, const char *column, const char *privilege, int grantable)
{
    grant_rows_t *r;
    db_value_t v[10];
    char schema[64];
    db_info_kind_t info;
    r = (grant_rows_t *)user;
    info = r->view->info;
    memset(v, 0, sizeof(v));
    v[0] = text_value(grantor);
    v[1] = text_value(grantee);
    v[2] = text_value("dsadb");
    v[3] = schema_value(object, schema);
    v[4] = text_value(db_bare_name(object));
    if (info == INFO_TABLE_PRIVILEGES || info == INFO_ROLE_TABLE_GRANTS) {
        if (kind != 'T' || column) return DB_OK;
        if (info == INFO_ROLE_TABLE_GRANTS && !listed(r, grantee) && !listed(r, grantor)) return DB_OK;
        v[5] = text_value(privilege);
        v[6] = text_value(grantable ? "YES" : "NO");
        v[7] = text_value(!strcmp(privilege, "SELECT") ? "YES" : "NO");
    } else if (info == INFO_COLUMN_PRIVILEGES) {
        if (kind != 'T' || !column) return DB_OK;
        v[5] = text_value(column);
        v[6] = text_value(privilege);
        v[7] = text_value(grantable ? "YES" : "NO");
    } else if (info == INFO_USAGE_PRIVILEGES) {
        if (kind != 'S' && kind != 'D') return DB_OK;
        v[5] = text_value(kind == 'S' ? "SEQUENCE" : "DOMAIN");
        v[6] = text_value(privilege);
        v[7] = text_value(grantable ? "YES" : "NO");
    } else {
        if (kind != 'F') return DB_OK;
        v[5] = v[2];
        v[6] = v[3];
        v[7] = v[4];
        v[8] = text_value(privilege);
        v[9] = text_value(grantable ? "YES" : "NO");
    }
    return append(db, r->view, v);
}

static db_status_t enabled_role(db_t *db, void *user, const char *grantee, const char *role, int admin)
{
    grant_rows_t *r;
    db_value_t v[3];
    (void)grantee;
    (void)admin;
    r = (grant_rows_t *)user;
    if (r->view->info == INFO_ROLE_TABLE_GRANTS) {
        if (r->role_count < 64) r->roles[r->role_count++] = role;
        return DB_OK;
    }
    memset(v, 0, sizeof(v));
    v[0] = text_value(role);
    return append(db, r->view, v);
}

static db_status_t role_row(db_t *db, void *user, const char *grantee, const char *role, int admin)
{
    grant_rows_t *r;
    db_value_t v[3];
    r = (grant_rows_t *)user;
    v[0] = text_value(grantee);
    v[1] = text_value(role);
    v[2] = text_value(admin ? "YES" : "NO");
    return append(db, r->view, v);
}

static db_status_t privilege_view(db_t *db, db_table_t *view)
{
    grant_rows_t rows;
    db_status_t status;
    rows.view = view;
    rows.role_count = 0;
    switch (view->info) {
    case INFO_APPLICABLE_ROLES: return db_auth_each_role(db, 0, role_row, &rows);
    case INFO_ADMINISTRABLE_ROLES: return db_auth_each_role(db, 2, role_row, &rows);
    case INFO_ENABLED_ROLES: return db_auth_each_role(db, 1, enabled_role, &rows);
    case INFO_ROLE_TABLE_GRANTS:
        status = db_auth_each_role(db, 1, enabled_role, &rows);
        return status == DB_OK ? db_auth_each_grant(db, grant_row, &rows) : status;
    default: return db_auth_each_grant(db, grant_row, &rows);
    }
}

db_status_t db_info_refresh(db_t *db, db_table_t *view)
{
    db_value_t v[24];
    db_table_t *table;
    const void *key;
    void *entry;
    char pk[70], schema[64], parent_schema[64];
    db_status_t status;
    size_t i, cursor;
    for (i = 0; i < ds_vec_size(&view->rows); i++)
        db_row_destroy(db, db_slot(view, i)->row, ds_vec_size(&view->columns));
    ds_vec_clear(&view->rows);
    cursor = 0;
    if (view->info >= INFO_TABLE_PRIVILEGES && view->info <= INFO_ADMINISTRABLE_ROLES)
        return privilege_view(db, view);
    v[0] = text_value("dsadb");
    v[1] = text_value("public");
    if (view->info == INFO_SCHEMATA) {
        /* The schemas the database always has, then those CREATE SCHEMA made. */
        static const char *const fixed[] = {"information_schema", "public"};
        for (i = 0; i < 2; i++) {
            v[1] = text_value(fixed[i]);
            v[2] = text_value("dsadb");
            v[3] = v[0];
            v[4] = text_value("information_schema");
            v[5] = text_value("UTF8");
            db_value_clear(&v[6]);
            status = append(db, view, v);
            if (status != DB_OK) return status;
        }
    }
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &entry)) {
        table = *(db_table_t **)entry;
        /* A system-versioned table's history belongs to the table, and an
         * open cursor's rows to the cursor. */
        if (db_history_name(table->name)) continue;
        /* The hidden tables of roles and privileges, and what the session
         * may not see. */
        if (table->name[0] == '.') continue;
        if (!db_is_schema(table) && !db_auth_visible(db, table)) continue;
        if (table->temporary && !strncmp(table->name, "dsadb cursor ", 13)) continue;
        if (db_is_schema(table)) {
            if (view->info != INFO_SCHEMATA) continue;
            v[1] = text_value(table->name);
            v[1].u.basic.text.size = strlen(table->name) - 1;
            v[2] = text_value(table->view_text + 7);
            v[3] = v[0];
            v[4] = text_value("information_schema");
            v[5] = text_value("UTF8");
            db_value_clear(&v[6]);
            status = append(db, view, v);
            if (status != DB_OK) return status;
            continue;
        }
        if (view->info == INFO_SCHEMATA) continue;
        v[1] = schema_value(table->name, schema);
        v[2] = text_value(db_bare_name(table->name));
        if (db_is_function(table)) {
            if (view->info != INFO_ROUTINES && view->info != INFO_PARAMETERS) continue;
            status = describe_function(db, view, v, table);
        } else if (db_is_trigger(table)) {
            if (view->info != INFO_TRIGGERS) continue;
            status = describe_trigger(db, view, v, table);
        } else if (db_is_assertion(table)) {
            const char *condition;
            size_t length;
            int deferrable, deferred;
            if (view->info != INFO_ASSERTIONS && view->info != INFO_CHECKS) continue;
            status = db_assertion_parse(table->view_text, &deferrable, &deferred, &condition, &length);
            if (status != DB_OK) return db_fail(db, DB_CORRUPT, 0, "invalid stored assertion");
            if (view->info == INFO_CHECKS) {
                v[3] = text_value(condition);
                v[3].u.basic.text.size = length;
            } else {
                v[3] = text_value(deferrable ? "YES" : "NO");
                v[4] = text_value(deferred ? "YES" : "NO");
            }
            status = append(db, view, v);
        } else if (db_is_domain(table)) {
            if (view->info != INFO_DOMAINS && view->info != INFO_DOMAIN_CONSTRAINTS && view->info != INFO_CHECKS &&
                view->info != INFO_ELEMENT_TYPES)
                continue;
            status = describe_domain(db, view, v, table);
        } else if (view->info == INFO_ROUTINES || view->info == INFO_PARAMETERS || view->info == INFO_TRIGGERS ||
                   view->info == INFO_DOMAINS || view->info == INFO_DOMAIN_CONSTRAINTS ||
                   view->info == INFO_ASSERTIONS) {
            continue;
        } else if (table->sequence) {
            /* Sequences appear only in their own view, with bounds as text. */
            char numbers[4][48];
            const db_sequence_t *seq;
            if (view->info != INFO_SEQUENCES) continue;
            seq = table->sequence;
            v[3] = text_value(seq->type == DB_BIGINT ? "bigint" : seq->smallint ? "smallint" : "integer");
            numbers[0][db_format_number(&seq->start, numbers[0])] = '\0';
            numbers[1][db_format_number(&seq->minimum, numbers[1])] = '\0';
            numbers[2][db_format_number(&seq->maximum, numbers[2])] = '\0';
            numbers[3][db_format_number(&seq->increment, numbers[3])] = '\0';
            for (i = 0; i < 4; i++) v[4 + i] = text_value(numbers[i]);
            v[8] = text_value(seq->cycle ? "YES" : "NO");
            status = append(db, view, v);
        } else if (view->info == INFO_SEQUENCES) {
            continue;
        } else if (view->info == INFO_TABLES) {
            int updatable;
            updatable = 1;
            v[3] = text_value(table->view_text ? "VIEW" : table->temporary == 1 ? "GLOBAL TEMPORARY" :
                              table->temporary ? "LOCAL TEMPORARY" : "BASE TABLE");
            status = table->view_text ? db_view_updatable(db, table, &updatable) : DB_OK;
            v[4] = text_value(updatable ? "YES" : "NO");
            if (status == DB_OK) status = append(db, view, v);
        } else if (view->info == INFO_VIEWS) {
            int updatable;
            if (!table->view_text) continue;
            v[3] = text_value(table->view_text);
            v[3].u.basic.text.size = view_query(table->view_text, &v[4]);
            status = db_view_updatable(db, table, &updatable);
            v[5] = v[6] = text_value(updatable ? "YES" : "NO");
            for (i = 0; status == DB_OK && i < 3; i++) {
                static const int events[3] = {DB_EVENT_UPDATE, DB_EVENT_DELETE, DB_EVENT_INSERT};
                v[7 + i] = text_value(db_view_instead(db, table->name, events[i], &status) ? "YES" : "NO");
            }
            if (status == DB_OK) status = append(db, view, v);
        } else if (view->info == INFO_COLUMNS) {
            status = DB_OK;
            for (i = 0; status == DB_OK && i < ds_vec_size(&table->columns); i++)
                status = describe_column(db, view, v, table, (db_column_t *)ds_vec_at(&table->columns,i), i);
        } else if (view->info == INFO_ELEMENT_TYPES) {
            status = DB_OK;
            for (i = 0; status == DB_OK && i < ds_vec_size(&table->columns); i++)
                status = describe_element(db, view, v, (db_column_t *)ds_vec_at(&table->columns, i), "TABLE", i);
        } else if (view->info == INFO_INDEXES) {
            size_t j;
            status = DB_OK;
            for (i = 0; status == DB_OK && i < ds_vec_size(&table->uniques); i++) {
                db_unique_t *u;
                u = *(db_unique_t **)ds_vec_at(&table->uniques, i);
                v[3] = text_value(u->name);
                v[4] = text_value("YES");
                for (j = 0; status == DB_OK && j < u->count; j++) {
                    v[5] = text_value(((db_column_t *)ds_vec_at(&table->columns, u->columns[j]))->name);
                    v[6] = integer_value((long)j + 1);
                    status = append(db, view, v);
                }
            }
            for (i = 0; status == DB_OK && i < ds_vec_size(&table->indexes); i++) {
                db_index_t *ix;
                ix = *(db_index_t **)ds_vec_at(&table->indexes, i);
                v[3] = text_value(ix->name);
                v[4] = text_value("NO");
                for (j = 0; status == DB_OK && j < ix->count; j++) {
                    v[5] = text_value(((db_column_t *)ds_vec_at(&table->columns, ix->columns[j]))->name);
                    v[6] = integer_value((long)j + 1);
                    status = append(db, view, v);
                }
            }
        } else if (view->info == INFO_PERIODS) {
            size_t start, end;
            status = DB_OK;
            if (table->period_name) {
                v[3] = text_value(table->period_name);
                v[4] = text_value(((db_column_t *)ds_vec_at(&table->columns, table->period_start))->name);
                v[5] = text_value(((db_column_t *)ds_vec_at(&table->columns, table->period_end))->name);
                status = append(db, view, v);
            }
            if (status == DB_OK && db_versioned(table, &start, &end)) {
                v[3] = text_value("SYSTEM_TIME");
                v[4] = text_value(((db_column_t *)ds_vec_at(&table->columns, start))->name);
                v[5] = text_value(((db_column_t *)ds_vec_at(&table->columns, end))->name);
                status = append(db, view, v);
            }
        } else if (view->info == INFO_REFERENTIAL) {
            db_foreign_key_t *fk;
            const char *target;
            status = DB_OK;
            for (i = 0; status == DB_OK && i < ds_vec_size(&table->foreign_keys); i++) {
                fk = *(db_foreign_key_t **)ds_vec_at(&table->foreign_keys, i);
                if (!fk->parent) continue;
                target = db_foreign_key_target(fk);
                if (!target) {
                    db_primary_name(fk->parent, pk);
                    target = pk;
                }
                v[2] = text_value(fk->name);
                v[3] = v[0];
                v[4] = schema_value(fk->parent->name, parent_schema);
                v[5] = text_value(target);
                v[6] = text_value(fk->match_full ? "FULL" : "NONE");
                v[7] = text_value(rule_name(fk->on_update));
                v[8] = text_value(rule_name(fk->on_delete));
                status = append(db, view, v);
            }
        } else if (view->info == INFO_CHECKS) {
            db_check_t *check;
            status = DB_OK;
            for (i = 0; status == DB_OK && i < ds_vec_size(&table->checks); i++) {
                check = (db_check_t *)ds_vec_at(&table->checks, i);
                v[2] = text_value(check->name);
                v[3] = text_value(check->text + (db_check_enforced(check->text) ? 0 : DB_NOT_ENFORCED_SIZE));
                status = append(db, view, v);
            }
        } else {
            db_column_t *col;
            status = DB_OK;
            v[3] = v[0]; v[4] = v[1]; v[5] = v[2];
            db_value_clear(&v[8]);
            if (view->info == INFO_CONSTRAINTS) {
                v[7] = v[8] = text_value("NO");
                v[9] = text_value("YES");
            }
            if (table->primary != DB_NONE) {
                col = (db_column_t *)ds_vec_at(&table->columns, table->primary);
                db_primary_name(table, pk);
                v[2] = text_value(pk);
                v[6] = text_value(view->info == INFO_KEYS ? col->name : "PRIMARY KEY");
                if (view->info == INFO_KEYS) v[7] = integer_value(1);
                status = append(db, view, v);
            }
            for (i = 0; status == DB_OK && view->info == INFO_CONSTRAINTS &&
                        i < ds_vec_size(&table->checks); i++) {
                v[2] = text_value(((db_check_t *)ds_vec_at(&table->checks, i))->name);
                v[6] = text_value("CHECK");
                if (!db_check_enforced(((db_check_t *)ds_vec_at(&table->checks, i))->text)) v[9] = text_value("NO");
                status = append(db, view, v);
                v[9] = text_value("YES");
            }
            for (i = 0; status == DB_OK && i < ds_vec_size(&table->uniques); i++) {
                db_unique_t *u;
                size_t j;
                u = *(db_unique_t **)ds_vec_at(&table->uniques, i);
                if (u->index) continue;
                v[2] = text_value(u->name);
                if (view->info == INFO_CONSTRAINTS) {
                    v[6] = text_value(u->primary ? "PRIMARY KEY" : "UNIQUE");
                    status = append(db, view, v);
                    continue;
                }
                for (j = 0; status == DB_OK && j < u->count; j++) {
                    v[6] = text_value(((db_column_t *)ds_vec_at(&table->columns, u->columns[j]))->name);
                    v[7] = integer_value((long)j + 1);
                    status = append(db, view, v);
                }
            }
            for (i = 0; status == DB_OK && i < ds_vec_size(&table->foreign_keys); i++) {
                db_foreign_key_t *fk;
                size_t j;
                fk = *(db_foreign_key_t **)ds_vec_at(&table->foreign_keys, i);
                v[2] = text_value(fk->name);
                if (view->info == INFO_CONSTRAINTS) {
                    v[6] = text_value("FOREIGN KEY");
                    v[7] = text_value(fk->deferrable ? "YES" : "NO");
                    v[8] = text_value(fk->initially_deferred ? "YES" : "NO");
                    status = append(db, view, v);
                    v[7] = v[8] = text_value("NO");
                    continue;
                }
                for (j = 0; status == DB_OK && j < fk->count; j++) {
                    v[6] = text_value(((db_column_t *)ds_vec_at(&table->columns, fk->columns[j]))->name);
                    v[7] = integer_value((long)j + 1);
                    v[8] = integer_value((long)db_foreign_key_position(fk, j));
                    status = append(db, view, v);
                }
            }
        }
        if (status != DB_OK) return status;
    }
    return DB_OK;
}
