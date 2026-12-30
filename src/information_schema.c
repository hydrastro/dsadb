#include "internal.h"
#include "jsonb.h"
#include <stdio.h>

/* A private table per bound source lets ordinary joins and sorters borrow
 * cells under their existing cursor lifetime rules. Refresh it on execute. */
typedef db_info_field_t info_field_t;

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
    {"maximum_cardinality", DB_INTEGER}, {"dtd_identifier", DB_TEXT},
    {"collation_catalog", DB_TEXT}, {"collation_schema", DB_TEXT}, {"collation_name", DB_TEXT},
    {"interval_type", DB_TEXT}, {"interval_precision", DB_INTEGER}, {"udt_catalog", DB_TEXT},
    {"udt_schema", DB_TEXT}, {"udt_name", DB_TEXT}
};
static const info_field_t collations[] = {
    {"collation_catalog", DB_TEXT}, {"collation_schema", DB_TEXT}, {"collation_name", DB_TEXT},
    {"pad_attribute", DB_TEXT}
};
static const info_field_t character_sets[] = {
    {"character_set_catalog", DB_TEXT}, {"character_set_schema", DB_TEXT}, {"character_set_name", DB_TEXT},
    {"character_repertoire", DB_TEXT}, {"form_of_use", DB_TEXT}, {"default_collate_catalog", DB_TEXT},
    {"default_collate_schema", DB_TEXT}, {"default_collate_name", DB_TEXT}
};
static const info_field_t applicability[] = {
    {"collation_catalog", DB_TEXT}, {"collation_schema", DB_TEXT}, {"collation_name", DB_TEXT},
    {"character_set_catalog", DB_TEXT}, {"character_set_schema", DB_TEXT}, {"character_set_name", DB_TEXT}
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
    {"is_null_call", DB_TEXT}, {"max_dynamic_result_sets", DB_INTEGER},
    {"module_catalog", DB_TEXT}, {"module_schema", DB_TEXT}, {"module_name", DB_TEXT}
};
static const info_field_t parameters[] = {
    {"specific_catalog", DB_TEXT}, {"specific_schema", DB_TEXT}, {"specific_name", DB_TEXT},
    {"ordinal_position", DB_INTEGER}, {"parameter_mode", DB_TEXT}, {"parameter_name", DB_TEXT},
    {"data_type", DB_TEXT}, {"character_maximum_length", DB_INTEGER}, {"numeric_precision", DB_INTEGER},
    {"numeric_scale", DB_INTEGER}, {"parameter_default", DB_TEXT}
};
static const info_field_t triggers[] = {
    {"trigger_catalog", DB_TEXT}, {"trigger_schema", DB_TEXT}, {"trigger_name", DB_TEXT},
    {"event_manipulation", DB_TEXT}, {"event_object_catalog", DB_TEXT}, {"event_object_schema", DB_TEXT},
    {"event_object_table", DB_TEXT}, {"action_order", DB_INTEGER}, {"action_condition", DB_TEXT},
    {"action_statement", DB_TEXT}, {"action_orientation", DB_TEXT}, {"action_timing", DB_TEXT},
    {"action_reference_old_table", DB_TEXT}, {"action_reference_new_table", DB_TEXT},
    {"action_reference_old_row", DB_TEXT}, {"action_reference_new_row", DB_TEXT}
};
static const info_field_t sql_features[] = {
    {"feature_id", DB_TEXT}, {"feature_name", DB_TEXT}, {"sub_feature_id", DB_TEXT}, {"sub_feature_name", DB_TEXT},
    {"is_supported", DB_TEXT}, {"is_verified_by", DB_TEXT}, {"comments", DB_TEXT}
};
static const info_field_t sql_parts[] = {
    {"feature_id", DB_TEXT}, {"feature_name", DB_TEXT}, {"is_supported", DB_TEXT}, {"is_verified_by", DB_TEXT},
    {"comments", DB_TEXT}
};
static const info_field_t sql_implementation_info[] = {
    {"implementation_info_id", DB_TEXT}, {"implementation_info_name", DB_TEXT}, {"integer_value", DB_INTEGER},
    {"character_value", DB_TEXT}, {"comments", DB_TEXT}
};
static const info_field_t sql_sizing[] = {
    {"sizing_id", DB_INTEGER}, {"sizing_name", DB_TEXT}, {"supported_value", DB_INTEGER}, {"comments", DB_TEXT}
};
static const info_field_t modules[] = {
    {"module_catalog", DB_TEXT}, {"module_schema", DB_TEXT}, {"module_name", DB_TEXT},
    {"module_definition", DB_TEXT}
};
static const info_field_t comment_fields[] = {
    {"object_catalog", DB_TEXT}, {"object_schema", DB_TEXT}, {"object_name", DB_TEXT},
    {"object_type", DB_TEXT}, {"column_name", DB_TEXT}, {"comment", DB_TEXT}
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

static const info_field_t pg_cursors[] = {
    {"name", DB_TEXT}, {"statement", DB_TEXT}, {"is_holdable", DB_BOOLEAN}, {"is_binary", DB_BOOLEAN},
    {"is_scrollable", DB_BOOLEAN}, {"creation_time", DB_TIMESTAMP_TZ}
};
static const info_field_t pg_settings[] = {
    {"name", DB_TEXT}, {"setting", DB_TEXT}, {"unit", DB_TEXT}, {"category", DB_TEXT}, {"short_desc", DB_TEXT},
    {"context", DB_TEXT}, {"vartype", DB_TEXT}, {"source", DB_TEXT}, {"min_val", DB_TEXT}, {"max_val", DB_TEXT},
    {"boot_val", DB_TEXT}, {"reset_val", DB_TEXT}
};
static const info_field_t pg_database[] = {
    {"oid", DB_INTEGER}, {"datname", DB_TEXT}, {"datdba", DB_INTEGER}, {"encoding", DB_INTEGER},
    {"datcollate", DB_TEXT}, {"datctype", DB_TEXT}, {"datistemplate", DB_BOOLEAN}, {"datallowconn", DB_BOOLEAN},
    {"datlocprovider", DB_TEXT}, {"datconnlimit", DB_INTEGER}, {"datfrozenxid", DB_INTEGER},
    {"datminmxid", DB_INTEGER}, {"dattablespace", DB_INTEGER}, {"daticulocale", DB_TEXT},
    {"daticurules", DB_TEXT}, {"datcollversion", DB_TEXT}, {"datacl", DB_ARRAY + DB_TEXT}
};
static const info_field_t pg_namespace[] = {
    {"oid", DB_INTEGER}, {"nspname", DB_TEXT}, {"nspowner", DB_INTEGER}, {"nspacl", DB_ARRAY + DB_TEXT}
};
static const info_field_t pg_tables[] = {
    {"schemaname", DB_TEXT}, {"tablename", DB_TEXT}, {"tableowner", DB_TEXT}, {"tablespace", DB_TEXT},
    {"hasindexes", DB_BOOLEAN}, {"hasrules", DB_BOOLEAN}, {"hastriggers", DB_BOOLEAN}, {"rowsecurity", DB_BOOLEAN}
};
/* PostgreSQL 16's columns. */
static const info_field_t pg_stat_tables[] = {
    {"relid", DB_INTEGER}, {"schemaname", DB_TEXT}, {"relname", DB_TEXT}, {"seq_scan", DB_BIGINT},
    {"last_seq_scan", DB_TIMESTAMP_TZ}, {"seq_tup_read", DB_BIGINT}, {"idx_scan", DB_BIGINT},
    {"last_idx_scan", DB_TIMESTAMP_TZ}, {"idx_tup_fetch", DB_BIGINT}, {"n_tup_ins", DB_BIGINT},
    {"n_tup_upd", DB_BIGINT}, {"n_tup_del", DB_BIGINT}, {"n_tup_hot_upd", DB_BIGINT},
    {"n_tup_newpage_upd", DB_BIGINT}, {"n_live_tup", DB_BIGINT}, {"n_dead_tup", DB_BIGINT},
    {"n_mod_since_analyze", DB_BIGINT}, {"n_ins_since_vacuum", DB_BIGINT}, {"last_vacuum", DB_TIMESTAMP_TZ},
    {"last_autovacuum", DB_TIMESTAMP_TZ}, {"last_analyze", DB_TIMESTAMP_TZ}, {"last_autoanalyze", DB_TIMESTAMP_TZ},
    {"vacuum_count", DB_BIGINT}, {"autovacuum_count", DB_BIGINT}, {"analyze_count", DB_BIGINT},
    {"autoanalyze_count", DB_BIGINT}
};
static const info_field_t pg_locks[] = {
    {"locktype", DB_TEXT}, {"database", DB_INTEGER}, {"relation", DB_INTEGER}, {"page", DB_INTEGER},
    {"tuple", DB_INTEGER}, {"virtualxid", DB_TEXT}, {"transactionid", DB_INTEGER}, {"classid", DB_BIGINT},
    {"objid", DB_BIGINT}, {"objsubid", DB_INTEGER}, {"virtualtransaction", DB_TEXT}, {"pid", DB_INTEGER},
    {"mode", DB_TEXT}, {"granted", DB_BOOLEAN}, {"fastpath", DB_BOOLEAN}, {"waitstart", DB_TIMESTAMP}
};
static const info_field_t pg_stat_activity[] = {
    {"datid", DB_INTEGER}, {"datname", DB_TEXT}, {"pid", DB_INTEGER}, {"leader_pid", DB_INTEGER},
    {"usesysid", DB_INTEGER}, {"usename", DB_TEXT}, {"application_name", DB_TEXT}, {"client_addr", DB_TEXT},
    {"client_hostname", DB_TEXT}, {"client_port", DB_INTEGER}, {"backend_start", DB_TIMESTAMP},
    {"xact_start", DB_TIMESTAMP}, {"query_start", DB_TIMESTAMP}, {"state_change", DB_TIMESTAMP},
    {"wait_event_type", DB_TEXT}, {"wait_event", DB_TEXT}, {"state", DB_TEXT}, {"backend_xid", DB_INTEGER},
    {"backend_xmin", DB_INTEGER}, {"query_id", DB_BIGINT}, {"query", DB_TEXT}, {"backend_type", DB_TEXT}
};
static const info_field_t pg_stat_archiver[] = {
    {"archived_count", DB_INTEGER}, {"last_archived_wal", DB_TEXT}, {"last_archived_time", DB_TIMESTAMP_TZ},
    {"failed_count", DB_INTEGER}, {"last_failed_wal", DB_TEXT}, {"last_failed_time", DB_TIMESTAMP_TZ},
    {"stats_reset", DB_TIMESTAMP_TZ}
};
static const info_field_t pg_stat_replication[] = {
    {"pid", DB_INTEGER}, {"usesysid", DB_INTEGER}, {"usename", DB_TEXT}, {"application_name", DB_TEXT},
    {"client_addr", DB_TEXT}, {"client_hostname", DB_TEXT}, {"client_port", DB_INTEGER},
    {"backend_start", DB_TIMESTAMP_TZ}, {"backend_xmin", DB_INTEGER}, {"state", DB_TEXT}, {"sent_lsn", DB_TEXT},
    {"write_lsn", DB_TEXT}, {"flush_lsn", DB_TEXT}, {"replay_lsn", DB_TEXT}, {"write_lag", DB_INTERVAL_DT},
    {"flush_lag", DB_INTERVAL_DT}, {"replay_lag", DB_INTERVAL_DT}, {"sync_priority", DB_INTEGER},
    {"sync_state", DB_TEXT}, {"reply_time", DB_TIMESTAMP_TZ}
};
static const info_field_t pg_stat_wal_receiver[] = {
    {"pid", DB_INTEGER}, {"status", DB_TEXT}, {"receive_start_lsn", DB_TEXT}, {"receive_start_tli", DB_INTEGER},
    {"written_lsn", DB_TEXT}, {"flushed_lsn", DB_TEXT}, {"received_tli", DB_INTEGER},
    {"last_msg_send_time", DB_TIMESTAMP_TZ}, {"last_msg_receipt_time", DB_TIMESTAMP_TZ},
    {"latest_end_lsn", DB_TEXT}, {"latest_end_time", DB_TIMESTAMP_TZ}, {"slot_name", DB_TEXT},
    {"sender_host", DB_TEXT}, {"sender_port", DB_INTEGER}, {"conninfo", DB_TEXT}
};
static const info_field_t pg_views[] = {
    {"schemaname", DB_TEXT}, {"viewname", DB_TEXT}, {"viewowner", DB_TEXT}, {"definition", DB_TEXT}
};

/* pg_catalog's view of that name, or INFO_NONE. */
db_info_kind_t db_pg_catalog_view(const char *name)
{
    if (!strcmp(name, "pg_cursors")) return INFO_PG_CURSORS;
    if (!strcmp(name, "pg_settings")) return INFO_PG_SETTINGS;
    if (!strcmp(name, "pg_locks")) return INFO_PG_LOCKS;
    if (!strcmp(name, "pg_stat_activity")) return INFO_PG_STAT_ACTIVITY;
    if (!strcmp(name, "pg_stat_archiver")) return INFO_PG_STAT_ARCHIVER;
    if (!strcmp(name, "pg_stat_replication")) return INFO_PG_STAT_REPLICATION;
    if (!strcmp(name, "pg_stat_wal_receiver")) return INFO_PG_STAT_WAL_RECEIVER;
    if (!strcmp(name, "pg_database")) return INFO_PG_DATABASE;
    if (!strcmp(name, "pg_namespace")) return INFO_PG_NAMESPACE;
    if (!strcmp(name, "pg_tables")) return INFO_PG_TABLES;
    if (!strcmp(name, "pg_views")) return INFO_PG_VIEWS;
    if (!strcmp(name, "pg_stat_user_tables") || !strcmp(name, "pg_stat_all_tables")) return INFO_PG_STAT_TABLES;
    if (!strcmp(name, "pg_stat_sys_tables")) return INFO_PG_STAT_SYS_TABLES;
    return db_pg_catalog_kind(name);
}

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
    case INFO_MODULES: fields = modules; n = sizeof(modules)/sizeof(*modules); break;
    case INFO_COMMENTS: fields = comment_fields; n = sizeof(comment_fields)/sizeof(*comment_fields); break;
    case INFO_COLLATIONS: fields = collations; n = sizeof(collations)/sizeof(*collations); break;
    case INFO_CHARACTER_SETS: fields = character_sets; n = sizeof(character_sets)/sizeof(*character_sets); break;
    case INFO_COLLATION_APPLICABILITY: fields = applicability; n = sizeof(applicability)/sizeof(*applicability); break;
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
    case INFO_SQL_FEATURES: fields = sql_features; n = sizeof(sql_features)/sizeof(*sql_features); break;
    case INFO_SQL_PARTS: fields = sql_parts; n = sizeof(sql_parts)/sizeof(*sql_parts); break;
    case INFO_SQL_IMPLEMENTATION_INFO:
        fields = sql_implementation_info; n = sizeof(sql_implementation_info)/sizeof(*sql_implementation_info); break;
    case INFO_SQL_SIZING: fields = sql_sizing; n = sizeof(sql_sizing)/sizeof(*sql_sizing); break;
    case INFO_PG_CURSORS: fields = pg_cursors; n = sizeof(pg_cursors)/sizeof(*pg_cursors); break;
    case INFO_PG_SETTINGS: fields = pg_settings; n = sizeof(pg_settings)/sizeof(*pg_settings); break;
    case INFO_PG_LOCKS: fields = pg_locks; n = sizeof(pg_locks)/sizeof(*pg_locks); break;
    case INFO_PG_STAT_ACTIVITY:
        fields = pg_stat_activity; n = sizeof(pg_stat_activity)/sizeof(*pg_stat_activity); break;
    case INFO_PG_STAT_ARCHIVER:
        fields = pg_stat_archiver; n = sizeof(pg_stat_archiver)/sizeof(*pg_stat_archiver); break;
    case INFO_PG_STAT_REPLICATION:
        fields = pg_stat_replication; n = sizeof(pg_stat_replication)/sizeof(*pg_stat_replication); break;
    case INFO_PG_STAT_WAL_RECEIVER:
        fields = pg_stat_wal_receiver; n = sizeof(pg_stat_wal_receiver)/sizeof(*pg_stat_wal_receiver); break;
    case INFO_PG_DATABASE: fields = pg_database; n = sizeof(pg_database)/sizeof(*pg_database); break;
    case INFO_PG_NAMESPACE: fields = pg_namespace; n = sizeof(pg_namespace)/sizeof(*pg_namespace); break;
    case INFO_PG_TABLES: fields = pg_tables; n = sizeof(pg_tables)/sizeof(*pg_tables); break;
    case INFO_PG_VIEWS: fields = pg_views; n = sizeof(pg_views)/sizeof(*pg_views); break;
    case INFO_PG_STAT_TABLES: case INFO_PG_STAT_SYS_TABLES:
        fields = pg_stat_tables; n = sizeof(pg_stat_tables)/sizeof(*pg_stat_tables); break;
    default:
        if (db_pg_catalog_fields(info, &fields, &n)) break;
        return db_fail(db, DB_ERROR, 0, "invalid catalog view");
    }
    memset(defs, 0, sizeof(defs));
    for (i = 0; i < n; i++) {
        defs[i].name = (char *)fields[i].name;
        defs[i].type = fields[i].type;
        defs[i].pg_subscript = db_is_array(fields[i].type) ||
                              (fields[i].type == DB_TEXT && db_pg_catalog_vector(info, fields[i].name));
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
    slot.stored = (db_value_t *)db_calloc(db, width, sizeof(*slot.stored));
    if (!slot.stored) return db_alloc_error(db);
    for (i = 0; i < width; i++) {
        status = db_copy_cell(db, (db_column_t *)ds_vec_at(&view->columns, i), &values[i], slot.stored+i);
        if (status != DB_OK) { db_row_destroy(db, slot.stored, width); return status; }
    }
    if (ds_vec_push(&view->rows, &slot) == DS_OK) return DB_OK;
    db_row_destroy(db, slot.stored, width);
    return db_alloc_error(db);
}

static const char *data_type(const db_column_t *col)
{
    if (db_is_array(col->type)) return "ARRAY";
    if (db_is_multiset(col->type)) return "MULTISET";
    switch (col->type) {
    case DB_INTEGER: return col->smallint ? "smallint" : "integer";
    case DB_BOOLEAN: return "boolean";
    case DB_TEXT:
        if (col->pg_type) return db_pg_type_name(col->pg_type);
        return col->fixed_char ? "character" : col->char_limit ? "character varying" : "text";
    case DB_DECIMAL: return "decimal";
    case DB_BIGINT: return "bigint";
    case DB_DOUBLE: return "double precision";
    case DB_DATE: return "date";
    case DB_TIME: return "time without time zone";
    case DB_TIMESTAMP: return "timestamp without time zone";
    case DB_TIME_TZ: return "time with time zone";
    case DB_TIMESTAMP_TZ: return "timestamp with time zone";
    case DB_INTERVAL_YM: case DB_INTERVAL_DT: case DB_INTERVAL: return "interval";
    case DB_BINARY: return col->fixed_char ? "binary" : col->char_limit > 0 ? "binary varying" : "binary large object";
    case DB_JSONB: return "jsonb";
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
    if (db_expression_default(col)) {
        /* The expression as written: now() + interval '1 day'. */
        *out = text_value(col->sequence);
        return DB_OK;
    }
    if (db_sequence_default(col)) {
        /* PostgreSQL's nextval('name'::regclass): the name as regclass
         * writes it (quoted where it must be, its schema but public's),
         * its single quotes doubled. Django and other tools look for it. */
        const char *c, *name;
        size_t n, schema, i, at;
        char *quoted;
        n = strlen(col->sequence);
        schema = db_schema_length(col->sequence);
        name = schema ? col->sequence + schema + 1 : col->sequence;
        quoted = (char *)db_alloc(db, 2 * n + 8);
        *owned = (char *)db_alloc(db, 4 * n + 32);
        if (!quoted || !*owned) {
            db_free(db, quoted);
            db_free(db, *owned);
            *owned = NULL;
            return db_alloc_error(db);
        }
        at = 0;
        if (schema && (schema != 6 || memcmp(col->sequence, "public", 6))) {
            at = db_quote_ident(col->sequence, schema, quoted);
            quoted[at++] = '.';
        }
        at += db_quote_ident(name, strlen(name), quoted + at);
        next = *owned;
        memcpy(next, "nextval('", 9);
        next += 9;
        for (i = 0, c = quoted; i < at; i++, c++) {
            if (*c == '\'') *next++ = '\'';
            *next++ = *c;
        }
        memcpy(next, "'::regclass)", 12);
        next += 12;
        *next = '\0';
        db_free(db, quoted);
        out->type = DB_TEXT;
        out->u.basic.text.data = *owned;
        out->u.basic.text.size = (size_t)(next - *owned);
        return DB_OK;
    }
    if (col->clock_default) {
        *out = text_value(db_uuid_time_default(col) ? "UUID_GENERATE_V1MC()" :
                          col->type == DB_TEXT ? "GEN_RANDOM_UUID()" : col->type == DB_DATE ? "CURRENT_DATE" :
                          col->type == DB_TIME ? "CURRENT_TIME" : "CURRENT_TIMESTAMP");
        return DB_OK;
    }
    value = &col->default_value;
    if (value->type == DB_JSONB) {
        /* '...'::jsonb, as PostgreSQL shows it. */
        char *json;
        size_t n;
        n = db_jsonb_value_text(value, DB_JSONB_TEXT_SQL, NULL, 0);
        json = (char *)db_alloc(db, n + 1);
        *owned = (char *)db_alloc(db, 2 * n + 10);
        if (!json || !*owned) {
            db_free(db, json);
            db_free(db, *owned);
            *owned = NULL;
            return db_alloc_error(db);
        }
        (void)db_jsonb_value_text(value, DB_JSONB_TEXT_SQL, json, n);
        next = *owned;
        *next++ = 39;
        for (i = 0; i < n; i++) {
            *next++ = json[i];
            if (json[i] == 39) *next++ = 39;
        }
        db_free(db, json);
        *next++ = 39;
        memcpy(next, "::jsonb", 8);
        next += 7;
        out->type = DB_TEXT;
        out->u.basic.text.data = *owned;
        out->u.basic.text.size = (size_t)(next - *owned);
        return DB_OK;
    }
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
    else if (db_is_collection(value->type)) {
        /* CAST(ARRAY[...] AS type), as SHOW CREATE TABLE writes it. */
        db_sql_text_t b;
        db_status_t status;
        memset(&b, 0, sizeof(b));
        b.db = db;
        status = db_sql_literal(db, &b, col, value);
        if (status == DB_OK && b.failed) status = db_alloc_error(db);
        if (status != DB_OK) { db_free(db, b.data); return status; }
        *owned = b.data;
        out->type = DB_TEXT;
        out->u.basic.text.data = b.data;
        out->u.basic.text.size = b.size;
    } else {
        if (db_is_temporal(value->type)) {
            prefix = value->type == DB_DATE ? "DATE '" : db_zoneless(value->type) == DB_TIME ? "TIME '" : "TIMESTAMP '";
            strcpy(buffer, prefix);
            db_format_temporal(value, buffer + strlen(prefix));
            strcat(buffer, "'");
        } else if (value->type == DB_INTERVAL) {
            /* PostgreSQL's way. */
            buffer[0] = '\'';
            db_pgi_text(value, buffer + 1);
            strcat(buffer, "'::interval");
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

/* An index's key part as information_schema.indexes lists it: a column's
 * name, NULL for an expression (as MySQL's SHOW INDEX has it), and 0 for
 * the hidden part that keeps a UNIQUE ... WHERE's condition. */
static int index_part(const db_table_t *t, size_t column, db_value_t *out)
{
    const db_column_t *col;
    db_text_t expr, predicate;
    col = (const db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, column);
    db_value_clear(out);
    if (!db_hidden_column(col)) {
        *out = text_value(col->name);
        return 1;
    }
    return db_index_hidden_part(t, column, &expr, &predicate);
}

/* A column's position among the columns statements see. */
static size_t visible_ordinal(const db_table_t *t, size_t index)
{
    size_t i, n;
    for (i = n = 0; i < index; i++) n += !db_hidden_column((db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, i));
    return n;
}

static db_status_t describe_column(db_t *db, db_table_t *view, db_value_t *values,
                                   const db_table_t *table, const db_column_t *col, size_t index)
{
    char buf[64], *owned, domain_schema[64], number[24], interval_fields[24];
    db_status_t status;
    size_t g;
    owned = NULL;
    memset(values+3, 0, 27*sizeof(*values));
    if (db_collation_visible(col->collation)) {
        /* The column's collation, when not the default (F690). */
        values[22] = values[0];
        values[23] = text_value("information_schema");
        values[24] = text_value(db_collation_name(col->collation));
    }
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
    /* The type PostgreSQL's catalog names (udt_name): a domain's base
     * type's, an enumerated or composite type's own, which is no domain
     * there. */
    values[27] = values[0];
    values[28] = text_value("pg_catalog");
    values[29] = text_value(db_pg_udt_name(col));
    values[7] = text_value(data_type(col));
    if (col->domain && (col->type == DB_RECORD || db_enum_labels(db, col->domain))) {
        values[7] = text_value("USER-DEFINED");
        values[28] = schema_value(col->domain, domain_schema);
        values[29] = text_value(db_bare_name(col->domain));
    } else if (col->domain) {
        values[13] = values[0];
        values[14] = schema_value(col->domain, domain_schema);
        values[15] = text_value(db_bare_name(col->domain));
    }
    values[3] = text_value(col->name);
    values[4] = integer_value((long)visible_ordinal(table, index) + 1);
    values[6] = text_value(col->not_null ? "NO" : "YES");
    if (col->char_limit > 0 && !db_is_collection(col->type)) values[8] = integer_value(col->char_limit);
    if (db_is_numeric(col->type)) {
        /* Unconstrained NUMERIC: no precision or scale, as PostgreSQL. */
        if (col->type != DB_DECIMAL || col->precision)
            values[9] = integer_value(col->type == DB_DECIMAL ? col->precision :
                                      col->type == DB_DOUBLE ? 53 :
                                      col->type == DB_BIGINT ? 64 : col->smallint ? 16 : 32);
        values[10] = integer_value(col->type == DB_DECIMAL ? 10 : 2);
        if (col->type != DB_DECIMAL || col->precision) values[11] = integer_value(col->scale);
    }
    if (db_is_temporal(col->type)) values[12] = integer_value(col->precision);
    if (col->type == DB_INTERVAL_DT || col->type == DB_INTERVAL) values[12] = integer_value(col->scale);
    if (db_is_any_interval(col->type) && col->precision && col->precision != DB_PGI_FULL) {
        /* The fields, as YEAR TO MONTH or DAY TO SECOND name them. */
        static const char *const names[] = {"", "YEAR", "MONTH", "DAY", "HOUR", "MINUTE", "SECOND"};
        int start, end;
        start = DB_QUALIFIER_START(col->precision);
        end = DB_QUALIFIER_END(col->precision);
        if (start >= 1 && start <= 6 && end >= 1 && end <= 6) {
            if (start == end) sprintf(interval_fields, "%s", names[start]);
            else sprintf(interval_fields, "%s TO %s", names[start], names[end]);
            values[25] = text_value(interval_fields);
        }
    }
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
    char module[64], module_schema[64];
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
        /* An overload's specific name is its key, name#n (T341). */
        v[5].u.basic.text.size = db_routine_name_length(db_bare_name(f->name));
        v[6] = text_value(sig->procedure ? "PROCEDURE" : "FUNCTION");
        type_values(&sig->returns, v + 7);
        if (sig->procedure || sig->table) for (i = 7; i < 11; i++) db_value_clear(&v[i]);
        if (sig->table) v[7] = text_value("TABLE");
        v[11] = text_value("SQL");
        v[12] = text_value(sig->body);
        v[13] = text_value(sig->deterministic ? "YES" : "NO");
        v[14] = text_value(sig->access);
        v[15] = text_value(sig->null_input ? "YES" : "NO");
        v[16] = integer_value((long)sig->result_sets);
        db_value_clear(&v[17]);
        db_value_clear(&v[18]);
        db_value_clear(&v[19]);
        if (db_routine_module(f, module)) {
            v[17] = v[0];
            v[18] = schema_value(module, module_schema);
            v[19] = text_value(db_bare_name(module));
        }
        status = append(db, view, v);
    }
    for (i = 0; view->info == INFO_PARAMETERS && status == DB_OK && i < sig->count; i++) {
        v[3] = integer_value((long)i + 1);
        v[4] = text_value(sig->modes[i] == 3 ? "INOUT" : sig->modes[i] == 2 ? "OUT" : "IN");
        v[5] = text_value(sig->names[i]);
        if (db_unnamed_parameter(sig->names[i], i)) db_value_clear(&v[5]);
        type_values(&sig->types[i], v + 6);
        db_value_clear(&v[10]);
        if (sig->default_text[i]) {
            v[10] = text_value("");
            v[10].u.basic.text.data = sig->default_text[i];
            v[10].u.basic.text.size = sig->default_size[i];
        }
        status = append(db, view, v);
    }
    /* A table function's columns follow, as OUT (as PostgreSQL lists them). */
    for (i = 0; view->info == INFO_PARAMETERS && status == DB_OK && i < sig->table_count; i++) {
        v[3] = integer_value((long)(sig->count + i) + 1);
        v[4] = text_value("OUT");
        v[5] = text_value(sig->table_names[i]);
        type_values(&sig->table_types[i], v + 6);
        db_value_clear(&v[10]);
        status = append(db, view, v);
    }
    db_free(db, sig);
    return status;
}

/* One row per event. The action is the text after the condition. */
/* The trigger's place among its table's triggers of the same event,
 * timing and orientation, in the order they fire (T218). */
static db_status_t action_order(db_t *db, const db_table_t *t, const db_trigger_def_t *def, int event, long *out)
{
    db_trigger_def_t *other;
    db_scope_t scope;
    size_t cursor;
    const void *key;
    void *entry;
    unsigned long mine, theirs;
    db_status_t status;
    other = (db_trigger_def_t *)db_alloc(db, sizeof(*other));
    if (!other) return db_alloc_error(db);
    mine = db_trigger_order(t->view_text);
    *out = 1;
    status = DB_OK;
    cursor = 0;
    while (status == DB_OK && ds_rh_map_next(&db->catalog, &cursor, &key, &entry)) {
        const db_table_t *u;
        u = *(db_table_t **)entry;
        if (u == t || !db_is_trigger(u) ||
            strcmp(((db_column_t *)ds_vec_at((ds_vec_t *)&u->columns, 0))->name,
                   ((db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, 0))->name)) continue;
        theirs = db_trigger_order(u->view_text);
        if (theirs > mine || (theirs == mine && strcmp(u->name, t->name) > 0)) continue;
        db_scope_enter(db, &scope, u->name);
        status = db_trigger_parse(db, u->view_text, other);
        db_scope_leave(db, &scope);
        if (status == DB_OK && (other->events & event) && other->before == def->before &&
            other->instead == def->instead && other->row == def->row)
            (*out)++;
    }
    db_free(db, other);
    return status;
}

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
        {
            long order;
            order = 1;
            status = action_order(db, t, def, 1 << i, &order);
            if (status != DB_OK) break;
            v[7] = integer_value(order);
        }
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


/* ---- conformance (SQL:2023 Part 11: SQL_FEATURES, SQL_PARTS, SQL_SIZING,
 * SQL_IMPLEMENTATION_INFO) ----------------------------------------------- */

typedef struct feature {
    const char *id, *sub, *name;
    int supported;
    const char *comment;
} feature_t;

/* What this version supports: a feature only when all of it is. */
static const feature_t features[] = {
    {"B011", "", "Embedded Ada", 0, NULL},
    {"B012", "", "Embedded C", 0, "the C API is a call-level interface, not embedded SQL"},
    {"B021", "", "Direct SQL", 1, "the CLI and db_prepare run SQL statements directly"},
    {"E011", "", "Numeric data types", 1, NULL},
    {"E011", "01", "INTEGER and SMALLINT data types", 1, NULL},
    {"E011", "02", "REAL, DOUBLE PRECISION, and FLOAT data types", 1, NULL},
    {"E011", "03", "DECIMAL and NUMERIC data types", 1, NULL},
    {"E011", "04", "Arithmetic operators", 1, NULL},
    {"E011", "05", "Numeric comparison", 1, NULL},
    {"E011", "06", "Implicit casting among the numeric data types", 1, NULL},
    {"E021", "", "Character string types", 1, NULL},
    {"E021", "01", "CHARACTER data type", 1, NULL},
    {"E021", "02", "CHARACTER VARYING data type", 1, NULL},
    {"E021", "03", "Character literals", 1, NULL},
    {"E021", "04", "CHARACTER_LENGTH function", 1, NULL},
    {"E021", "05", "OCTET_LENGTH function", 1, NULL},
    {"E021", "06", "SUBSTRING function", 1, NULL},
    {"E021", "07", "Character concatenation", 1, NULL},
    {"E021", "08", "UPPER and LOWER functions", 1, NULL},
    {"E021", "09", "TRIM function", 1, NULL},
    {"E021", "10", "Implicit casting among the fixed-length and variable-length character string types", 1, NULL},
    {"E021", "11", "POSITION function", 1, NULL},
    {"E021", "12", "Character comparison", 1, NULL},
    {"E031", "", "Identifiers", 1, NULL},
    {"E031", "01", "Delimited identifiers", 1, NULL},
    {"E031", "02", "Lower case identifiers", 1, NULL},
    {"E031", "03", "Trailing underscore", 1, NULL},
    {"E051", "", "Basic query specification", 1, NULL},
    {"E051", "01", "SELECT DISTINCT", 1, NULL},
    {"E051", "02", "GROUP BY clause", 1, NULL},
    {"E051", "04", "GROUP BY can contain columns not in select list", 1, NULL},
    {"E051", "05", "Select list items can be renamed", 1, NULL},
    {"E051", "06", "HAVING clause", 1, NULL},
    {"E051", "07", "Qualified * in select list", 1, NULL},
    {"E051", "08", "Correlation names in the FROM clause", 1, NULL},
    {"E051", "09", "Rename columns in the FROM clause", 1, NULL},
    {"E061", "", "Basic predicates and search conditions", 1, NULL},
    {"E061", "01", "Comparison predicate", 1, NULL},
    {"E061", "02", "BETWEEN predicate", 1, NULL},
    {"E061", "03", "IN predicate with list of values", 1, NULL},
    {"E061", "04", "LIKE predicate", 1, NULL},
    {"E061", "05", "LIKE predicate: ESCAPE clause", 1, NULL},
    {"E061", "06", "NULL predicate", 1, NULL},
    {"E061", "07", "Quantified comparison predicate", 1, NULL},
    {"E061", "08", "EXISTS predicate", 1, NULL},
    {"E061", "09", "Subqueries in comparison predicate", 1, NULL},
    {"E061", "11", "Subqueries in IN predicate", 1, NULL},
    {"E061", "12", "Subqueries in quantified comparison predicate", 1, NULL},
    {"E061", "13", "Correlated subqueries", 1, NULL},
    {"E061", "14", "Search condition", 1, NULL},
    {"E071", "", "Basic query expressions", 1, NULL},
    {"E071", "01", "UNION DISTINCT table operator", 1, NULL},
    {"E071", "02", "UNION ALL table operator", 1, NULL},
    {"E071", "03", "EXCEPT DISTINCT table operator", 1, NULL},
    {"E071", "05", "Columns combined via table operators need not have exactly the same data type", 1, NULL},
    {"E071", "06", "Table operators in subqueries", 1, NULL},
    {"E081", "", "Basic Privileges", 1, NULL},
    {"E081", "01", "SELECT privilege", 1, NULL},
    {"E081", "02", "DELETE privilege", 1, NULL},
    {"E081", "03", "INSERT privilege at the table level", 1, NULL},
    {"E081", "04", "UPDATE privilege at the table level", 1, NULL},
    {"E081", "05", "UPDATE privilege at the column level", 1, NULL},
    {"E081", "06", "REFERENCES privilege at the table level", 1, NULL},
    {"E081", "07", "REFERENCES privilege at the column level", 1, NULL},
    {"E081", "08", "WITH GRANT OPTION", 1, NULL},
    {"E081", "09", "USAGE privilege", 1, NULL},
    {"E081", "10", "EXECUTE privilege", 1, NULL},
    {"E091", "", "Set functions", 1, NULL},
    {"E091", "01", "AVG", 1, NULL},
    {"E091", "02", "COUNT", 1, NULL},
    {"E091", "03", "MAX", 1, NULL},
    {"E091", "04", "MIN", 1, NULL},
    {"E091", "05", "SUM", 1, NULL},
    {"E091", "06", "ALL quantifier", 1, NULL},
    {"E091", "07", "DISTINCT quantifier", 1, NULL},
    {"E101", "", "Basic data manipulation", 1, NULL},
    {"E101", "01", "INSERT statement", 1, NULL},
    {"E101", "03", "Searched UPDATE statement", 1, NULL},
    {"E101", "04", "Searched DELETE statement", 1, NULL},
    {"E111", "", "Single row SELECT statement", 1, "in SQL routines"},
    {"E121", "", "Basic cursor support", 1, NULL},
    {"E121", "01", "DECLARE CURSOR", 1, NULL},
    {"E121", "02", "ORDER BY columns need not be in select list", 1, NULL},
    {"E121", "03", "Value expressions in ORDER BY clause", 1, NULL},
    {"E121", "04", "OPEN statement", 1, NULL},
    {"E121", "06", "Positioned UPDATE statement", 1, NULL},
    {"E121", "07", "Positioned DELETE statement", 1, NULL},
    {"E121", "08", "CLOSE statement", 1, NULL},
    {"E121", "10", "FETCH statement: implicit NEXT", 1, NULL},
    {"E121", "17", "WITH HOLD cursors", 1, NULL},
    {"E131", "", "Null value support (nulls in lieu of values)", 1, NULL},
    {"E141", "", "Basic integrity constraints", 1, NULL},
    {"E141", "01", "NOT NULL constraints", 1, NULL},
    {"E141", "02", "UNIQUE constraint of NOT NULL columns", 1, NULL},
    {"E141", "03", "PRIMARY KEY constraints", 1, NULL},
    {"E141", "04", "Basic FOREIGN KEY constraint with the NO ACTION default for both referential delete action and referential update action", 1, NULL},
    {"E141", "06", "CHECK constraint", 1, NULL},
    {"E141", "07", "Column defaults", 1, NULL},
    {"E141", "08", "NOT NULL inferred on PRIMARY KEY", 1, NULL},
    {"E141", "10", "Names in a foreign key can be specified in any order", 1, NULL},
    {"E151", "", "Transaction support", 1, NULL},
    {"E151", "01", "COMMIT statement", 1, NULL},
    {"E151", "02", "ROLLBACK statement", 1, NULL},
    {"E152", "", "Basic SET TRANSACTION statement", 1, NULL},
    {"E152", "01", "SET TRANSACTION statement: ISOLATION LEVEL SERIALIZABLE clause", 1, NULL},
    {"E152", "02", "SET TRANSACTION statement: READ ONLY and READ WRITE clauses", 1, NULL},
    {"E153", "", "Updatable queries with subqueries", 1, "in the WHERE of a view over a table"},
    {"E161", "", "SQL comments using leading double minus", 1, NULL},
    {"E171", "", "SQLSTATE support", 1, NULL},
    {"F031", "", "Basic schema manipulation", 1, NULL},
    {"F031", "01", "CREATE TABLE statement to create persistent base tables", 1, NULL},
    {"F031", "02", "CREATE VIEW statement", 1, NULL},
    {"F031", "03", "GRANT statement", 1, NULL},
    {"F031", "04", "ALTER TABLE statement: ADD COLUMN clause", 1, NULL},
    {"F031", "13", "DROP TABLE statement: RESTRICT clause", 1, NULL},
    {"F031", "16", "DROP VIEW statement: RESTRICT clause", 1, NULL},
    {"F031", "19", "REVOKE statement: RESTRICT clause", 1, NULL},
    {"F032", "", "CASCADE drop behavior", 1, NULL},
    {"F033", "", "ALTER TABLE statement: DROP COLUMN clause", 1, NULL},
    {"F034", "", "Extended REVOKE statement", 1, NULL},
    {"F041", "", "Basic joined table", 1, NULL},
    {"F041", "01", "Inner join (but not necessarily the INNER keyword)", 1, NULL},
    {"F041", "02", "INNER keyword", 1, NULL},
    {"F041", "03", "LEFT OUTER JOIN", 1, NULL},
    {"F041", "04", "RIGHT OUTER JOIN", 1, NULL},
    {"F041", "05", "Outer joins can be nested", 1, NULL},
    {"F041", "07", "The inner table in a left or right outer join can also be used in an inner join", 1, NULL},
    {"F041", "08", "All comparison operators are supported (rather than just =)", 1, NULL},
    {"F051", "", "Basic date and time", 1, NULL},
    {"F051", "01", "DATE data type (including support of DATE literal)", 1, NULL},
    {"F051", "02", "TIME data type (including support of TIME literal) with fractional seconds precision of at least 0", 1, NULL},
    {"F051", "03", "TIMESTAMP data type (including support of TIMESTAMP literal) with fractional seconds precision of at least 0 and 6", 1, NULL},
    {"F051", "04", "Comparison predicate on DATE, TIME, and TIMESTAMP data types", 1, NULL},
    {"F051", "05", "Explicit CAST between datetime types and character string types", 1, NULL},
    {"F051", "06", "CURRENT_DATE", 1, NULL},
    {"F051", "07", "LOCALTIME", 1, NULL},
    {"F051", "08", "LOCALTIMESTAMP", 1, NULL},
    {"F052", "", "Intervals and datetime arithmetic", 1, NULL},
    {"F053", "", "OVERLAPS predicate", 1, NULL},
    {"F081", "", "UNION and EXCEPT in views", 1, NULL},
    {"F131", "", "Grouped operations", 1, NULL},
    {"F171", "", "Multiple schemas per user", 1, NULL},
    {"F191", "", "Referential delete actions", 1, NULL},
    {"F200", "", "TRUNCATE TABLE statement", 1, NULL},
    {"F201", "", "CAST function", 1, NULL},
    {"F202", "", "TRUNCATE TABLE: identity column restart option", 1, NULL},
    {"F221", "", "Explicit defaults", 1, NULL},
    {"F222", "", "INSERT statement: DEFAULT VALUES clause", 1, NULL},
    {"F251", "", "Domain support", 1, NULL},
    {"F261", "", "CASE expression", 1, NULL},
    {"F261", "01", "Simple CASE", 1, NULL},
    {"F261", "02", "Searched CASE", 1, NULL},
    {"F261", "03", "NULLIF", 1, NULL},
    {"F261", "04", "COALESCE", 1, NULL},
    {"F262", "", "Extended CASE expression", 1, NULL},
    {"F271", "", "Compound character literals", 1, NULL},
    {"F281", "", "LIKE enhancements", 1, NULL},
    {"F291", "", "UNIQUE predicate", 1, NULL},
    {"F292", "", "UNIQUE null treatment", 1, NULL},
    {"F301", "", "CORRESPONDING in query expressions", 1, NULL},
    {"F302", "", "INTERSECT table operator", 1, NULL},
    {"F304", "", "EXCEPT ALL table operator", 1, NULL},
    {"F311", "", "Schema definition statement", 1, NULL},
    {"F311", "01", "CREATE SCHEMA", 1, NULL},
    {"F311", "02", "CREATE TABLE for persistent base tables", 1, NULL},
    {"F311", "03", "CREATE VIEW", 1, NULL},
    {"F311", "04", "CREATE VIEW: WITH CHECK OPTION", 1, NULL},
    {"F311", "05", "GRANT statement", 1, NULL},
    {"F312", "", "MERGE statement", 1, NULL},
    {"F313", "", "Enhanced MERGE statement", 1, NULL},
    {"F314", "", "MERGE statement with DELETE branch", 1, NULL},
    {"F321", "", "User authorization", 1, NULL},
    {"F381", "", "Extended schema manipulation", 1, NULL},
    {"F382", "", "Alter column data type", 1, NULL},
    {"F383", "", "Set column not null clause", 1, NULL},
    {"F391", "", "Long identifiers", 1, "up to 63 bytes, as in PostgreSQL"},
    {"F392", "", "Unicode escapes in identifiers", 1, NULL},
    {"F393", "", "Unicode escapes in literals", 1, NULL},
    {"F401", "", "Extended joined table", 1, NULL},
    {"F401", "01", "NATURAL JOIN", 1, NULL},
    {"F401", "02", "FULL OUTER JOIN", 1, NULL},
    {"F401", "04", "CROSS JOIN", 1, NULL},
    {"F411", "", "Time zone specification", 1, NULL},
    {"F421", "", "National character", 1, NULL},
    {"F431", "", "Read-only scrollable cursors", 1, NULL},
    {"F441", "", "Extended set function support", 1, NULL},
    {"F442", "", "Mixed column references in set functions", 1, NULL},
    {"F471", "", "Scalar subquery values", 1, NULL},
    {"F481", "", "Expanded NULL predicate", 1, NULL},
    {"F491", "", "Constraint management", 1, NULL},
    {"F531", "", "Temporary tables", 1, NULL},
    {"F555", "", "Enhanced seconds precision", 1, "TIME(p) and TIMESTAMP(p) to 6; longer literal fractions round"},
    {"F561", "", "Full value expressions", 1, NULL},
    {"F571", "", "Truth value tests", 1, NULL},
    {"F591", "", "Derived tables", 1, NULL},
    {"F641", "", "Row and table constructors", 1, NULL},
    {"F651", "", "Catalog name qualifiers", 1, NULL},
    {"F661", "", "Simple tables", 1, NULL},
    {"F671", "", "Subqueries in CHECK", 1, "checked as statements end, over the rows they could affect"},
    {"F690", "", "Collation support", 1,
     "COLLATE on columns, domains and expressions; CREATE and DROP COLLATION; UCS_BASIC, NOCASE, NOACCENT, "
     "RTRIM and UNICODE"},
    {"F701", "", "Referential update actions", 1, NULL},
    {"F711", "", "ALTER domain", 1, NULL},
    {"F721", "", "Deferrable constraints", 1, NULL},
    {"F741", "", "Referential MATCH types", 1, NULL},
    {"F751", "", "View CHECK enhancements", 1, NULL},
    {"F761", "", "Session management", 1, NULL},
    {"F791", "", "Insensitive cursors", 1, NULL},
    {"F850", "", "Top-level ORDER BY in query expression", 1, NULL},
    {"F851", "", "ORDER BY in subqueries", 1, NULL},
    {"F855", "", "Nested ORDER BY in query expression", 1, NULL},
    {"F856", "", "Nested FETCH FIRST in query expression", 1, NULL},
    {"F857", "", "Top-level FETCH FIRST in query expression", 1, NULL},
    {"F858", "", "FETCH FIRST in subqueries", 1, NULL},
    {"F861", "", "Top-level OFFSET in query expression", 1, NULL},
    {"F862", "", "OFFSET in subqueries", 1, NULL},
    {"F863", "", "Nested OFFSET in query expression", 1, NULL},
    {"F866", "", "FETCH FIRST clause: PERCENT option", 1, NULL},
    {"F867", "", "FETCH FIRST clause: WITH TIES option", 1, NULL},
    {"P001", "", "Stored modules", 1, NULL},
    {"P002", "", "Computational completeness", 1, NULL},
    {"P003", "", "Information Schema views", 1, NULL},
    {"P005", "", "Qualified SQL variable references", 1, NULL},
    {"R010", "", "Row pattern recognition: FROM clause", 1, NULL},
    {"S011", "", "Distinct data types", 0, NULL},
    {"S023", "", "Basic structured types", 0, NULL},
    {"S051", "", "Create table of type", 0, NULL},
    {"S091", "", "Basic array support", 1, NULL},
    {"S095", "", "Array constructors by query", 1, NULL},
    {"S096", "", "Optional array bounds", 1, NULL},
    {"S097", "", "Array element assignment", 1, NULL},
    {"S098", "", "ARRAY_AGG", 1, NULL},
    {"S271", "", "Basic multiset support", 1, NULL},
    {"S275", "", "Advanced multiset support", 1, NULL},
    {"S301", "", "Enhanced UNNEST", 1, NULL},
    {"S403", "", "ARRAY_MAX_CARDINALITY", 1, NULL},
    {"S404", "", "TRIM_ARRAY", 1, NULL},
    {"T031", "", "BOOLEAN data type", 1, NULL},
    {"T041", "", "Basic LOB data type support", 0, NULL},
    {"T041", "01", "BLOB data type", 1, NULL},
    {"T041", "02", "CLOB data type", 1, NULL},
    {"T041", "05", "LOB locator: non-holdable", 0, NULL},
    {"T051", "", "Row types", 0, NULL},
    {"T071", "", "BIGINT data type", 1, NULL},
    {"T121", "", "WITH (excluding RECURSIVE) in query expression", 1, NULL},
    {"T122", "", "WITH (excluding RECURSIVE) in subquery", 1, NULL},
    {"T131", "", "Recursive query", 1, NULL},
    {"T132", "", "Recursive query in subquery", 1, NULL},
    {"T141", "", "SIMILAR predicate", 1, NULL},
    {"T151", "", "DISTINCT predicate", 1, NULL},
    {"T152", "", "DISTINCT predicate with negation", 1, NULL},
    {"T171", "", "LIKE clause in table definition", 1, NULL},
    {"T172", "", "AS subquery clause in table definition", 1, NULL},
    {"T174", "", "Identity columns", 1, NULL},
    {"T175", "", "Generated columns", 1, NULL},
    {"T176", "", "Sequence generator support", 1, NULL},
    {"T177", "", "Sequence generator support: simple restart option", 1, NULL},
    {"T178", "", "Identity columns: simple restart option", 1, NULL},
    {"T180", "", "System-versioned tables", 1, NULL},
    {"T181", "", "Application-time period tables", 1, NULL},
    {"T200", "", "Trigger DDL", 1, NULL},
    {"T211", "", "Basic trigger capability", 1, NULL},
    {"T212", "", "Enhanced trigger capability", 1, NULL},
    {"T213", "", "INSTEAD OF triggers", 1, NULL},
    {"T217", "", "TRIGGER privilege", 1, NULL},
    {"T218", "", "Multiple triggers for the same event executed in the order created", 1, NULL},
    {"T241", "", "START TRANSACTION statement", 1, NULL},
    {"T261", "", "Chained transactions", 1, NULL},
    {"T271", "", "Savepoints", 1, NULL},
    {"T272", "", "Enhanced savepoint management", 1, NULL},
    {"T281", "", "SELECT privilege with column granularity", 1, NULL},
    {"T312", "", "OVERLAY function", 1, NULL},
    {"T321", "", "Basic SQL-invoked routines", 1, NULL},
    {"T321", "01", "User-defined functions with no overloading", 1, NULL},
    {"T321", "02", "User-defined stored procedures with no overloading", 1, NULL},
    {"T321", "03", "Function invocation", 1, NULL},
    {"T321", "04", "CALL statement", 1, NULL},
    {"T321", "05", "RETURN statement", 1, NULL},
    {"T321", "06", "ROUTINES view", 1, NULL},
    {"T321", "07", "PARAMETERS view", 1, NULL},
    {"T325", "", "Qualified SQL parameter references", 1, NULL},
    {"T326", "", "Table functions", 1, NULL},
    {"T331", "", "Basic roles", 1, NULL},
    {"T332", "", "Extended roles", 1, NULL},
    {"T341", "", "Overloading of SQL-invoked functions and procedures", 1,
     "functions by parameter types, procedures by parameter count; overloads' specific names are name#n"},
    {"T351", "", "Bracketed comments", 1, NULL},
    {"T431", "", "Extended grouping capabilities", 1, NULL},
    {"T432", "", "Nested and concatenated GROUPING SETS", 1, NULL},
    {"T433", "", "Multiargument GROUPING function", 1, NULL},
    {"T434", "", "GROUP BY DISTINCT", 1, NULL},
    {"T441", "", "ABS and MOD functions", 1, NULL},
    {"T461", "", "Symmetric BETWEEN predicate", 1, NULL},
    {"T471", "", "Result sets return value", 1, NULL},
    {"T491", "", "LATERAL derived table", 1, NULL},
    {"T495", "", "Combined data change and retrieval", 1, NULL},
    {"T501", "", "Enhanced EXISTS predicate", 1, NULL},
    {"T521", "", "Named arguments in CALL statement", 1, NULL},
    {"T522", "", "Default values for IN parameters of SQL-invoked procedures", 1, NULL},
    {"T523", "", "Default values for INOUT parameters of SQL-invoked procedures", 1, NULL},
    {"T524", "", "Named arguments in routine invocations other than a CALL statement", 1, NULL},
    {"T525", "", "Default values for parameters of SQL-invoked functions", 1, NULL},
    {"T551", "", "Optional key words for default syntax", 1, NULL},
    {"T581", "", "Regular expression substring function", 1, NULL},
    {"T591", "", "UNIQUE constraints of possibly null columns", 1, NULL},
    {"T611", "", "Elementary OLAP operations", 1, NULL},
    {"T612", "", "Advanced OLAP operations", 1, NULL},
    {"T613", "", "Sampling", 1, NULL},
    {"T614", "", "NTILE function", 1, NULL},
    {"T615", "", "LEAD and LAG functions", 1, NULL},
    {"T616", "", "Null treatment option for LEAD and LAG functions", 1, NULL},
    {"T617", "", "FIRST_VALUE and LAST_VALUE functions", 1, NULL},
    {"T618", "", "NTH_VALUE function", 1, NULL},
    {"T620", "", "WINDOW clause: GROUPS option", 1, NULL},
    {"T621", "", "Enhanced numeric functions", 1, NULL},
    {"T622", "", "Trigonometric functions", 1, NULL},
    {"T623", "", "General logarithm functions", 1, NULL},
    {"T624", "", "Common logarithm functions", 1, NULL},
    {"T625", "", "LISTAGG", 1, NULL},
    {"T631", "", "IN predicate with one list element", 1, NULL},
    {"T641", "", "Multiple column assignment", 1, NULL},
    {"T651", "", "SQL-schema statements in SQL routines", 1, "in procedures; a function changes nothing"},
    {"T652", "", "SQL-dynamic statements in SQL routines", 1, "EXECUTE IMMEDIATE"},
    {"T655", "", "Cyclically dependent routines", 1, "routines with compound bodies: a call of a routine "
     "that does not exist yet resolves when it runs"},
    {"T661", "", "Non-decimal integer literals", 1, NULL},
    {"T662", "", "Underscores in numeric literals", 1, NULL},
    {"T811", "", "Basic SQL/JSON constructor functions", 0, NULL},
    {"T821", "", "Basic SQL/JSON query operators", 0, NULL},
    {"X010", "", "XML type", 0, NULL},
};

static const struct { const char *id, *name; int supported; const char *comment; } parts[] = {
    {"1", "Framework (SQL/Framework)", 0, NULL},
    {"2", "Foundation (SQL/Foundation)", 0, "most of it; see sql_features"},
    {"3", "Call-Level Interface (SQL/CLI)", 0, "libdsadb-cli: handles, parameters, columns, fetch, "
     "diagnostics, transactions, Tables/Columns/PrimaryKeys; no descriptors or data at execution"},
    {"4", "Persistent Stored Modules (SQL/PSM)", 0, "routines, procedural statements and SQL modules; full part not verified"},
    {"9", "Management of External Data (SQL/MED)", 0, "file-backed foreign tables; full part not verified"},
    {"10", "Object Language Bindings (SQL/OLB)", 0, NULL},
    {"11", "Information and Definition Schema (SQL/Schemata)", 0, "most views; see sql_features"},
    {"13", "Routines and Types Using the Java Programming Language (SQL/JRT)", 0, NULL},
    {"14", "XML-Related Specifications (SQL/XML)", 0, NULL},
    {"15", "Multi-Dimensional Arrays (SQL/MDA)", 0, NULL},
    {"16", "Property Graph Queries (SQL/PGQ)", 0, NULL}
};

static db_value_t yes_no(int yes)
{
    return text_value(yes ? "YES" : "NO");
}

static db_status_t conformance_view(db_t *db, db_table_t *view)
{
    db_value_t v[7];
    char version[64];
    size_t i;
    db_status_t status;
    status = DB_OK;
    memset(v, 0, sizeof(v));
    switch (view->info) {
    case INFO_SQL_FEATURES:
        for (i = 0; status == DB_OK && i < sizeof(features) / sizeof(*features); i++) {
            const feature_t *f;
            f = &features[i];
            v[0] = text_value(f->id);
            /* A sub-feature's row repeats its feature's name. */
            if (f->sub[0]) {
                size_t j;
                for (j = i; j > 0 && !strcmp(features[j - 1].id, f->id); j--) {}
                v[1] = text_value(!features[j].sub[0] ? features[j].name : "");
                v[3] = text_value(f->name);
            } else {
                v[1] = text_value(f->name);
                v[3] = text_value("");
            }
            v[2] = text_value(f->sub);
            v[4] = yes_no(f->supported);
            db_value_clear(&v[5]);
            db_value_clear(&v[6]);
            if (f->comment) v[6] = text_value(f->comment);
            status = append(db, view, v);
        }
        return status;
    case INFO_SQL_PARTS:
        for (i = 0; status == DB_OK && i < sizeof(parts) / sizeof(*parts); i++) {
            v[0] = text_value(parts[i].id);
            v[1] = text_value(parts[i].name);
            v[2] = yes_no(parts[i].supported);
            db_value_clear(&v[3]);
            db_value_clear(&v[4]);
            if (parts[i].comment) v[4] = text_value(parts[i].comment);
            status = append(db, view, v);
        }
        return status;
    case INFO_SQL_IMPLEMENTATION_INFO: {
        static const struct { const char *id, *name; long integer; const char *text, *comment; } info[] = {
            {"10003", "CATALOG NAME", -1, "Y", "the one catalog is dsadb"},
            {"17", "DBMS NAME", -1, "DSA DB", NULL},
            {"18", "DBMS VERSION", -1, NULL, NULL},
            {"26", "DEFAULT TRANSACTION ISOLATION", -1, NULL, NULL},
            {"28", "IDENTIFIER CASE", 2, NULL, "unquoted identifiers are folded to lower case"},
            {"46", "TRANSACTION CAPABLE", 2, NULL, "data changes and schema changes alike"},
            {"85", "NULL COLLATION", 1, NULL, "nulls sort before other values"}
        };
        long isolation;
        isolation = db_setting_default(DB_SETTING_DEFAULT_ISOLATION);
        /* ODBC's ##.##.#### form, then the product's own: its commit. */
        sprintf(version, "00.00.0000 %.40s", db_version());
        for (i = 0; status == DB_OK && i < sizeof(info) / sizeof(*info); i++) {
            v[0] = text_value(info[i].id);
            v[1] = text_value(info[i].name);
            db_value_clear(&v[2]);
            db_value_clear(&v[3]);
            db_value_clear(&v[4]);
            if (info[i].integer >= 0) v[2] = integer_value(info[i].integer);
            if (info[i].text) v[3] = text_value(info[i].text);
            if (!strcmp(info[i].id, "18")) v[3] = text_value(version);
            if (!strcmp(info[i].id, "26")) {
                v[2] = integer_value(1L << isolation);
                v[4] = text_value(db_setting_choice_name(DB_SETTING_DEFAULT_ISOLATION, isolation));
            }
            if (info[i].comment) v[4] = text_value(info[i].comment);
            status = append(db, view, v);
        }
        return status;
    }
    default: {
        /* SQL_SIZING: 0 means no fixed limit. */
        struct { long id; const char *name; long value; const char *comment; } sizing[] = {
            {34, "MAXIMUM CATALOG NAME LENGTH", 63, NULL},
            {30, "MAXIMUM COLUMN NAME LENGTH", 63, NULL},
            {97, "MAXIMUM COLUMNS IN GROUP BY", 0, NULL},
            {99, "MAXIMUM COLUMNS IN ORDER BY", 0, NULL},
            {100, "MAXIMUM COLUMNS IN SELECT", DB_MAX_COLUMNS, NULL},
            {101, "MAXIMUM COLUMNS IN TABLE", DB_MAX_COLUMNS, NULL},
            {1, "MAXIMUM CONCURRENT ACTIVITIES", 0, NULL},
            {31, "MAXIMUM CURSOR NAME LENGTH", 63, NULL},
            {0, "MAXIMUM DRIVER CONNECTIONS", -1, "an embedded library; no driver"},
            {10005, "MAXIMUM IDENTIFIER LENGTH", 63, NULL},
            {32, "MAXIMUM SCHEMA NAME LENGTH", 63, "a schema and an object name together hold at most 63 bytes"},
            {20000, "MAXIMUM STATEMENT OCTETS", 0, "db_config_t.max_sql_bytes"},
            {35, "MAXIMUM TABLE NAME LENGTH", 63, NULL},
            {106, "MAXIMUM TABLES IN SELECT", 0, NULL},
            {107, "MAXIMUM USER NAME LENGTH", 63, NULL},
            {25003, "MAXIMUM CURRENT ROLE LENGTH", 63, NULL},
            {25004, "MAXIMUM SESSION USER LENGTH", 63, NULL}
        };
        sizing[11].value = (long)db->config.max_sql_bytes;
        for (i = 0; status == DB_OK && i < sizeof(sizing) / sizeof(*sizing); i++) {
            v[0] = integer_value(sizing[i].id);
            v[1] = text_value(sizing[i].name);
            db_value_clear(&v[2]);
            db_value_clear(&v[3]);
            if (sizing[i].value >= 0) v[2] = integer_value(sizing[i].value);
            if (sizing[i].comment) v[3] = text_value(sizing[i].comment);
            status = append(db, view, v);
        }
        return status;
    }
    }
}

/* information_schema.comments (not the standard's): COMMENT ON's text for
 * each object the session may see, the column's for a column. */
static db_status_t comment_row(db_t *db, const char *kind, const char *object, const char *column,
                               const char *text, void *user)
{
    db_table_t *view, **found, *t, *owner;
    db_unique_t *unique;
    db_value_t v[6];
    char schema[64], name[64];
    const char *type, *key;
    size_t n;
    view = (db_table_t *)user;
    v[0] = text_value("dsadb");
    if (!strcmp(kind, "INDEX")) {
        owner = NULL;
        unique = NULL;
        if (!(db_index_named(db, object, &owner, &unique) || unique) || !owner || !db_auth_visible(db, owner))
            return DB_OK;
        v[1] = schema_value(owner->name, schema);
        v[2] = text_value(object);
        type = "INDEX";
    } else {
        key = object;
        found = (db_table_t **)ds_rh_map_get(&db->catalog, &key);
        t = found ? *found : NULL;
        n = strlen(object);
        if ((t && db_is_schema(t)) || !strcmp(object, "public.")) {
            if (n > 64) return DB_OK;
            memcpy(name, object, n - 1);
            name[n - 1] = '\0';
            v[1] = text_value(name);
            v[2] = v[1];
            type = "SCHEMA";
        } else {
            if (!t || !db_auth_visible(db, t)) return DB_OK;
            v[1] = schema_value(t->name, schema);
            v[2] = text_value(db_bare_name(t->name));
            if (db_is_function(t) && strchr(db_bare_name(t->name), '#'))
                v[2].u.basic.text.size = (size_t)(strchr(db_bare_name(t->name), '#') - db_bare_name(t->name));
            type = column[0] ? "COLUMN" : t->sequence ? "SEQUENCE" : db_is_function(t) ? "ROUTINE" :
                   db_is_trigger(t) ? "TRIGGER" : db_is_domain(t) ? "DOMAIN" : t->view_text ? "VIEW" :
                   db_is_matview(db, t->name) ? "MATERIALIZED VIEW" : "TABLE";
        }
    }
    v[3] = text_value(type);
    db_value_clear(&v[4]);
    if (column[0]) v[4] = text_value(column);
    v[5] = text_value(text);
    return append(db, view, v);
}

/* COLLATIONS and COLLATION_CHARACTER_SET_APPLICABILITY: the built-in
 * collations, then those CREATE COLLATION made; CHARACTER_SETS: UTF8. */
static db_status_t collation_view(db_t *db, db_table_t *view)
{
    db_value_t v[8];
    const char *name;
    size_t i, size;
    int collation;
    db_status_t status;
    memset(v, 0, sizeof(v));
    v[0] = text_value("dsadb");
    v[1] = text_value("information_schema");
    if (view->info == INFO_CHARACTER_SETS) {
        v[2] = text_value("UTF8");
        v[3] = text_value("UCS");
        v[4] = text_value("UTF8");
        v[5] = v[0];
        v[6] = v[1];
        v[7] = text_value("UCS_BASIC");
        return append(db, view, v);
    }
    for (i = 0; i < db_collation_count(db); i++) {
        if (!db_collation_entry(db, i, &name, &size, &collation)) continue;
        v[1] = text_value(i < DB_COLLATIONS ? "information_schema" : "public");
        db_value_clear(&v[2]);
        v[2].type = DB_TEXT;
        v[2].u.basic.text.data = name;
        v[2].u.basic.text.size = size;
        if (view->info == INFO_COLLATIONS) v[3] = text_value(collation == DB_COLLATE_RTRIM ? "PAD SPACE" : "NO PAD");
        else {
            v[3] = v[0];
            v[4] = text_value("information_schema");
            v[5] = text_value("UTF8");
        }
        status = append(db, view, v);
        if (status != DB_OK) return status;
    }
    return DB_OK;
}

/* A count as BIGINT (its digits in the wide form). */
static db_value_t bigint_value(db_t *db, unsigned long n)
{
    db_value_t v;
    (void)db;
    db_value_clear(&v);
    v.type = DB_INTEGER;
    v.u.basic.integer = (long)(n & 0x7FFFFFFFUL);
    if (n > 0x7FFFFFFFUL) v.u.basic.integer = (long)n;
    db_widen(&v, DB_BIGINT);
    return v;
}

static db_value_t boolean_value(int b)
{
    db_value_t v;
    db_value_clear(&v);
    v.type = DB_BOOLEAN;
    v.u.basic.integer = b != 0;
    return v;
}

/* A stable number for a name, as PostgreSQL's oids: FNV-1a, above the
 * system's. */
static long name_oid(const char *name)
{
    unsigned long h;
    h = 2166136261UL;
    while (*name) {
        h ^= (unsigned char)*name++;
        h = (h * 16777619UL) & 0xFFFFFFFFUL;
    }
    return (long)(16384 + h % 2000000000UL);
}

static db_status_t pg_catalog_view(db_t *db, db_table_t *view)
{
    db_value_t v[28];
    db_status_t status;
    size_t i, cursor;
    const void *key;
    void *entry;
    char schema[64];
    status = DB_OK;
    if (view->info == INFO_PG_CURSORS) {
        for (i = 0; i < ds_vec_size(&db->cursors) && status == DB_OK; i++) {
            db_cursor_t *c;
            c = *(db_cursor_t **)ds_vec_at(&db->cursors, i);
            if (!c->open) continue;
            v[0] = text_value(c->name);
            if (c->query) v[1] = text_value(c->query);
            else db_value_clear(&v[1]);
            v[2] = boolean_value(c->hold);
            v[3] = boolean_value(0);
            v[4] = boolean_value(c->scroll);
            db_value_clear(&v[5]);
            status = append(db, view, v);
        }
        return status;
    }
    if (view->info == INFO_PG_STAT_ARCHIVER) {
        /* One row, as PostgreSQL's: counts stay 0 while nothing archives. */
        db_archive_stats_t a;
        size_t j;
        for (j = 0; j < 7; j++) db_value_clear(&v[j]);
        (void)db_archive_stats(db, &a);
        v[0] = integer_value((long)a.archived);
        if (a.last_name) v[1] = text_value(a.last_name);
        if (a.last_time > 0 && db_temporal_from_seconds(a.last_time, &v[2].u.temporal)) v[2].type = DB_TIMESTAMP_TZ;
        v[3] = integer_value((long)a.failed);
        if (a.failed_name) v[4] = text_value(a.failed_name);
        if (a.failed_time > 0 && db_temporal_from_seconds(a.failed_time, &v[5].u.temporal))
            v[5].type = DB_TIMESTAMP_TZ;
        if (a.reset_time > 0 && db_temporal_from_seconds(a.reset_time, &v[6].u.temporal)) v[6].type = DB_TIMESTAMP_TZ;
        return append(db, view, v);
    }
    if (view->info == INFO_PG_STAT_REPLICATION || view->info == INFO_PG_STAT_WAL_RECEIVER) {
        /* A server's replicas (a primary), or its receiver (a replica). */
        db_replication_t r;
        char lsn[4][40];
        size_t k, j;
        int receiver;
        receiver = view->info == INFO_PG_STAT_WAL_RECEIVER;
        for (k = 0; status == DB_OK && db->replication && db->replication(db->replication_user, k, &r); k++) {
            unsigned long serials[4];
            if (r.receiver != receiver) continue;
            serials[0] = r.sent;
            serials[1] = r.written;
            serials[2] = r.flushed;
            serials[3] = r.replayed;
            for (j = 0; j < 4; j++)
                sprintf(lsn[j], "%lX/%lX", (DB_LSN_END(serials[j]) >> 16) >> 16,
                        DB_LSN_END(serials[j]) & 0xFFFFFFFFUL);
            for (j = 0; j < 24; j++) db_value_clear(&v[j]);
            if (!receiver) {
                double lags[3];
                v[0] = integer_value(r.pid);
                v[1] = integer_value(10);
                if (r.user) v[2] = text_value(r.user);
                v[3] = text_value(r.application ? r.application : "");
                if (r.client_addr) {
                    v[4] = text_value(r.client_addr);
                    v[6] = integer_value(r.client_port);
                } else v[6] = integer_value(-1);
                if (r.backend_start > 0 && db_temporal_from_seconds(r.backend_start, &v[7].u.temporal))
                    v[7].type = DB_TIMESTAMP_TZ;
                v[9] = text_value(r.state ? r.state : "streaming");
                for (j = 0; j < 4; j++) v[10 + j] = text_value(lsn[j]);
                lags[0] = r.write_lag;
                lags[1] = r.flush_lag;
                lags[2] = r.replay_lag;
                for (j = 0; j < 3; j++)
                    if (lags[j] >= 0) {
                        db_value_t seconds;
                        db_value_clear(&seconds);
                        seconds.type = DB_DOUBLE;
                        seconds.u.real = lags[j];
                        if (db_interval_from_number(db, DB_QUALIFIER(DB_FIELD_SECOND, DB_FIELD_SECOND), &seconds, 0,
                                                    &v[14 + j]) != DB_OK) {
                            db_clear_error(db);
                            db_value_clear(&v[14 + j]);
                        }
                    }
                v[17] = integer_value(r.sync_priority);
                v[18] = text_value(r.sync_state ? r.sync_state : "async");
                if (r.reply_time > 0 && db_temporal_from_seconds(r.reply_time, &v[19].u.temporal))
                    v[19].type = DB_TIMESTAMP_TZ;
            } else {
                /* The timeline: one more than the history's ancestors. */
                const char *h;
                long timeline;
                for (timeline = 1, h = db_identity_history(db); *h; h++) timeline += *h == ':';
                v[0] = integer_value(r.pid);
                v[1] = text_value(r.state ? r.state : "streaming");
                v[2] = text_value(lsn[0]);
                v[3] = integer_value(timeline);
                v[4] = text_value(lsn[1]);
                v[5] = text_value(lsn[2]);
                v[6] = integer_value(timeline);
                if (r.reply_time > 0 && db_temporal_from_seconds(r.reply_time, &v[7].u.temporal))
                    v[7].type = DB_TIMESTAMP_TZ;
                if (r.backend_start > 0 && db_temporal_from_seconds(r.backend_start, &v[8].u.temporal))
                    v[8].type = DB_TIMESTAMP_TZ;
                v[9] = text_value(lsn[3]);
                if (r.reply_time > 0 && db_temporal_from_seconds(r.reply_time, &v[10].u.temporal))
                    v[10].type = DB_TIMESTAMP_TZ;
                if (r.sender_host) v[12] = text_value(r.sender_host);
                v[13] = integer_value(r.sender_port);
                if (r.conninfo) v[14] = text_value(r.conninfo);
            }
            status = append(db, view, v);
        }
        return status;
    }
    if (view->info == INFO_PG_STAT_ACTIVITY) {
        /* A server's connections (db_set_activity_source); embedded, the
         * running session. */
        db_activity_t a;
        size_t k;
        for (k = 0; status == DB_OK; k++) {
            size_t j;
            double times[4];
            memset(&a, 0, sizeof(a));
            if (db->activity) {
                if (!db->activity(db->activity_user, k, &a)) break;
            } else {
                if (k) break;
                a.pid = db_session_pid(db, db->current_session);
                a.user = db_current_user(db);
                a.state = "active";
            }
            for (j = 0; j < 22; j++) db_value_clear(&v[j]);
            v[0] = integer_value(16384);
            v[1] = text_value("dsadb");
            v[2] = integer_value(a.pid);
            if (a.user) v[5] = text_value(a.user);
            v[6] = text_value(a.application ? a.application : "");
            v[21] = text_value(a.backend_type ? a.backend_type : "client backend");
            /* As PostgreSQL's: another role's connection shows its query
             * and times only to the owner, its members, or holders of
             * pg_read_all_stats (pg_monitor). */
            if (a.user && strcmp(a.user, db_current_user(db)) && !db_is_owner_user(db_current_user(db)) &&
                !db_session_holds(db, a.user) && !db_session_holds(db, "pg_read_all_stats")) {
                v[20] = text_value("<insufficient privilege>");
                status = append(db, view, v);
                continue;
            }
            if (a.client_addr) {
                v[7] = text_value(a.client_addr);
                v[9] = integer_value(a.client_port);
            } else v[9] = integer_value(-1);
            times[0] = a.backend_start;
            times[1] = a.xact_start;
            times[2] = a.query_start;
            times[3] = a.state_change;
            for (j = 0; j < 4; j++)
                if (times[j] > 0 && db_temporal_from_seconds(times[j], &v[10 + j].u.temporal))
                    v[10 + j].type = DB_TIMESTAMP;
            if (a.wait_event_type) v[14] = text_value(a.wait_event_type);
            if (a.wait_event) v[15] = text_value(a.wait_event);
            if (a.state) v[16] = text_value(a.state);
            if (a.query) v[20] = text_value(a.query);
            status = append(db, view, v);
        }
        return status;
    }
    if (view->info == INFO_PG_LOCKS) {
        /* Advisory locks (advisory.c): granted, as PostgreSQL lists them. */
        long pid, classid, objid;
        int objsubid, shared;
        for (i = 0; status == DB_OK && db_advisory_lock_row(db, i, &pid, &classid, &objid, &objsubid, &shared); i++) {
            size_t k;
            for (k = 0; k < 16; k++) db_value_clear(&v[k]);
            v[0] = text_value("advisory");
            v[1] = integer_value(16384);
            v[7] = integer_value(classid);
            v[7].type = DB_BIGINT;
            v[8] = integer_value(objid);
            v[8].type = DB_BIGINT;
            v[9] = integer_value(objsubid);
            v[11] = integer_value(pid);
            v[12] = text_value(shared ? "ShareLock" : "ExclusiveLock");
            v[13] = boolean_value(1);
            v[14] = boolean_value(0);
            status = append(db, view, v);
        }
        return status;
    }
    if (view->info == INFO_PG_SETTINGS) {
        /* pgJDBC bounds its expansion of foreign key column pairs by
         * this build-time limit. It is not a session setting. */
        static const char name[] = "max_index_keys";
        char limit[32];
        v[0] = text_value(name);
        v[1] = v[10] = v[11] = text_value(db_setting_report(db, name, sizeof(name) - 1, limit));
        db_value_clear(&v[2]);
        v[3] = text_value("Preset Options");
        v[4] = text_value("Maximum number of columns in an index.");
        v[5] = text_value("internal");
        v[6] = text_value("integer");
        v[7] = text_value("default");
        db_value_clear(&v[8]);
        db_value_clear(&v[9]);
        status = append(db, view, v);
        for (i = 0; i < DB_SETTING_COUNT && status == DB_OK; i++) {
            char text[64], boot[64];
            long saved;
            const char *unit;
            /* A time: its number of milliseconds, the unit beside it. */
            unit = db_setting_unit((int)i);
            if (unit) sprintf(text, "%ld", db->settings[i]);
            else db_setting_text(db, (int)i, text, sizeof(text));
            saved = db->settings[i];
            db->settings[i] = db_setting_default((int)i);
            if (unit) sprintf(boot, "%ld", db->settings[i]);
            else db_setting_text(db, (int)i, boot, sizeof(boot));
            db->settings[i] = saved;
            v[0] = text_value(db_setting_name((int)i));
            v[1] = text_value(text);
            if (unit) v[2] = text_value(unit);
            else db_value_clear(&v[2]);
            v[3] = text_value(db_setting_category((int)i));
            v[4] = text_value(db_setting_description((int)i));
            v[5] = text_value("user");
            v[6] = text_value(db_setting_type((int)i));
            v[7] = text_value(!strcmp(text, boot) ? "default" : "session");
            db_value_clear(&v[8]);
            db_value_clear(&v[9]);
            v[10] = text_value(boot);
            v[11] = text_value(boot);
            status = append(db, view, v);
        }
        return status;
    }
    if (view->info == INFO_PG_DATABASE) {
        v[0] = integer_value(16384);
        v[1] = text_value("dsadb");
        v[2] = integer_value(10);
        v[3] = integer_value(6);
        v[4] = text_value("C");
        v[5] = text_value("C");
        v[6] = boolean_value(0);
        v[7] = boolean_value(1);
        v[8] = text_value("c");
        v[9] = integer_value(-1);
        v[10] = v[11] = integer_value(0);
        v[12] = integer_value(1663);
        db_value_clear(&v[13]);
        db_value_clear(&v[14]);
        db_value_clear(&v[15]);
        db_value_clear(&v[16]);
        return append(db, view, v);
    }
    if (view->info == INFO_PG_NAMESPACE) {
        static const char *const fixed[] = {"pg_catalog", "information_schema", "public"};
        static const long numbers[] = {11, 13183, 2200};
        for (i = 0; i < 3 && status == DB_OK; i++) {
            v[0] = integer_value(numbers[i]);
            v[1] = text_value(fixed[i]);
            v[2] = integer_value(10);
            db_value_clear(&v[3]);
            status = append(db, view, v);
        }
    }
    cursor = 0;
    while (status == DB_OK && ds_rh_map_next(&db->catalog, &cursor, &key, &entry)) {
        db_table_t *table;
        table = *(db_table_t **)entry;
        if (db_history_name(table->name) || table->name[0] == '.') continue;
        if (!db_is_schema(table) && !db_auth_visible(db, table)) continue;
        if (table->temporary && !strncmp(table->name, "dsadb cursor ", 13)) continue;
        if (view->info == INFO_PG_NAMESPACE) {
            if (!db_is_schema(table)) continue;
            v[0] = integer_value(name_oid(table->name));
            v[1] = text_value(table->name);
            v[1].u.basic.text.size = strlen(table->name) - 1;
            v[2] = integer_value(db_pg_role_oid(table->view_text + 7));
            db_value_clear(&v[3]);
            status = append(db, view, v);
            continue;
        }
        if (db_is_schema(table) || db_is_function(table) || db_is_trigger(table) || db_is_assertion(table) ||
            db_is_domain(table) || db_is_module(table) || table->sequence || table->info)
            continue;
        if ((view->info == INFO_PG_VIEWS) != (table->view_text != NULL)) continue;
        if (view->info == INFO_PG_STAT_TABLES) {
            double times[6];
            size_t k;
            if (table->temporary) continue;
            v[0] = integer_value(name_oid(table->name));
            v[1] = schema_value(table->name, schema);
            v[2] = text_value(db_bare_name(table->name));
            v[3] = bigint_value(db, table->stat_scans);
            v[5] = bigint_value(db, table->stat_scanned);
            v[6] = bigint_value(db, table->stat_index_scans);
            v[8] = bigint_value(db, table->stat_index_fetched);
            v[9] = bigint_value(db, table->stat_inserted);
            v[10] = bigint_value(db, table->stat_updated);
            v[11] = bigint_value(db, table->stat_deleted);
            v[12] = v[13] = bigint_value(db, 0);
            v[14] = bigint_value(db, (unsigned long)(ds_vec_size(&table->rows) - table->holes));
            v[15] = bigint_value(db, (unsigned long)table->holes);
            v[16] = bigint_value(db, table->stat_inserted + table->stat_updated + table->stat_deleted -
                                     table->stat_mods_at_analyze);
            v[17] = bigint_value(db, table->stat_inserted - table->stat_ins_at_vacuum);
            v[22] = bigint_value(db, table->stat_vacuums);
            v[23] = bigint_value(db, table->stat_autovacuums);
            v[24] = bigint_value(db, table->stat_analyzes);
            v[25] = bigint_value(db, table->stat_autoanalyzes);
            times[0] = table->stat_last_scan;
            times[1] = table->stat_last_index_scan;
            times[2] = table->stat_last_vacuum;
            times[3] = table->stat_last_autovacuum;
            times[4] = table->stat_last_analyze;
            times[5] = table->stat_last_autoanalyze;
            for (k = 0; k < 6; k++) {
                size_t at;
                at = k == 0 ? 4 : k == 1 ? 7 : 16 + k;
                db_value_clear(&v[at]);
                if (times[k] > 0 && db_temporal_from_seconds(times[k], &v[at].u.temporal)) v[at].type = DB_TIMESTAMP_TZ;
            }
            status = append(db, view, v);
            continue;
        }
        v[0] = schema_value(table->name, schema);
        v[1] = text_value(db_bare_name(table->name));
        v[2] = text_value(db_current_user(db));
        if (view->info == INFO_PG_VIEWS) v[3] = text_value(table->view_text);
        else {
            db_value_clear(&v[3]);
            v[4] = boolean_value(db_has_primary(table) || ds_vec_size(&table->indexes) || ds_vec_size(&table->uniques));
            v[5] = boolean_value(0);
            v[6] = boolean_value(0);
            v[7] = boolean_value(0);
        }
        status = append(db, view, v);
    }
    return status;
}

db_status_t db_info_refresh(db_t *db, db_table_t *view)
{
    db_value_t v[32];
    db_table_t *table;
    const void *key;
    void *entry;
    char pk[70], schema[64], parent_schema[64];
    db_status_t status;
    size_t i, cursor;
    if (db->reader_copy && db_reader_refuses_view(view->info)) return db_reader_refuses(db, "this view");
    for (i = 0; i < ds_vec_size(&view->rows); i++)
        db_row_destroy(db, db_slot(view, i)->stored, ds_vec_size(&view->columns));
    ds_vec_clear(&view->rows);
    cursor = 0;
    if (view->info >= INFO_TABLE_PRIVILEGES && view->info <= INFO_ADMINISTRABLE_ROLES)
        return privilege_view(db, view);
    if (view->info >= INFO_SQL_FEATURES && view->info <= INFO_SQL_SIZING) return conformance_view(db, view);
    if (view->info == INFO_COMMENTS) return db_comment_each(db, comment_row, view);
    if (view->info >= INFO_COLLATIONS && view->info <= INFO_COLLATION_APPLICABILITY) return collation_view(db, view);
    if (view->info >= INFO_PG_CLASS) return db_pg_catalog_rows(db, view);
    if (view->info >= INFO_PG_CURSORS) return pg_catalog_view(db, view);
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
            /* name@table, a name another object has, is name. */
            v[2].u.basic.text.size = db_trigger_name_length(table->name);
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
            /* A composite type is no domain. */
            if ((view->info != INFO_DOMAINS && view->info != INFO_DOMAIN_CONSTRAINTS && view->info != INFO_CHECKS &&
                 view->info != INFO_ELEMENT_TYPES) || db_is_composite(table))
                continue;
            status = describe_domain(db, view, v, table);
        } else if (db_is_module(table)) {
            if (view->info != INFO_MODULES) continue;
            v[3] = text_value(table->view_text + 7);
            status = append(db, view, v);
        } else if (view->info == INFO_ROUTINES || view->info == INFO_PARAMETERS || view->info == INFO_TRIGGERS ||
                   view->info == INFO_DOMAINS || view->info == INFO_DOMAIN_CONSTRAINTS ||
                   view->info == INFO_ASSERTIONS || view->info == INFO_MODULES) {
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
            if (!table->view_text && !table->temporary && db_is_matview(db, table->name)) {
                /* Not the standard's: its rows can only be refreshed. */
                v[3] = text_value("MATERIALIZED VIEW");
                updatable = 0;
            } else if (!table->view_text && !table->temporary && db_is_foreign_table(db, table->name)) {
                /* PostgreSQL's: a foreign table, read from its file. */
                v[3] = text_value("FOREIGN");
                updatable = 0;
            }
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
            for (i = 0; status == DB_OK && i < ds_vec_size(&table->columns); i++) {
                if (db_hidden_column((db_column_t *)ds_vec_at(&table->columns, i))) continue;
                status = describe_column(db, view, v, table, (db_column_t *)ds_vec_at(&table->columns,i), i);
            }
        } else if (view->info == INFO_ELEMENT_TYPES) {
            status = DB_OK;
            for (i = 0; status == DB_OK && i < ds_vec_size(&table->columns); i++) {
                if (db_hidden_column((db_column_t *)ds_vec_at(&table->columns, i))) continue;
                status = describe_element(db, view, v, (db_column_t *)ds_vec_at(&table->columns, i), "TABLE",
                                          visible_ordinal(table, i));
            }
        } else if (view->info == INFO_INDEXES) {
            size_t j, part;
            status = DB_OK;
            for (i = 0; status == DB_OK && i < ds_vec_size(&table->uniques); i++) {
                db_unique_t *u;
                u = *(db_unique_t **)ds_vec_at(&table->uniques, i);
                v[3] = text_value(u->name);
                v[4] = text_value(u->exclusion ? "NO" : "YES");
                for (j = part = 0; status == DB_OK && j < u->count; j++) {
                    if (!index_part(table, u->columns[j], &v[5])) continue;
                    v[6] = integer_value((long)++part);
                    status = append(db, view, v);
                }
            }
            for (i = 0; status == DB_OK && i < ds_vec_size(&table->indexes); i++) {
                db_index_t *ix;
                ix = *(db_index_t **)ds_vec_at(&table->indexes, i);
                v[3] = text_value(ix->name);
                v[4] = text_value("NO");
                for (j = part = 0; status == DB_OK && j < ix->count; j++) {
                    if (!index_part(table, ix->columns[j], &v[5])) continue;
                    v[6] = integer_value((long)++part);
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
                v[3] = text_value(db_check_condition(check->text));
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
                /* EXCLUDE is PostgreSQL's own: not a standard constraint. */
                if (u->index || u->exclusion) continue;
                v[2] = text_value(u->name);
                if (view->info == INFO_CONSTRAINTS) {
                    v[6] = text_value(u->primary ? "PRIMARY KEY" : "UNIQUE");
                    v[7] = text_value(u->deferrable ? "YES" : "NO");
                    v[8] = text_value(u->initially_deferred ? "YES" : "NO");
                    status = append(db, view, v);
                    v[7] = v[8] = text_value("NO");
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

/* For pg_catalog.c. */
db_status_t db_info_append(db_t *db, db_table_t *view, const db_value_t *values)
{
    return append(db, view, values);
}

long db_pg_name_oid(const char *name)
{
    return name_oid(name);
}

db_status_t db_info_default(db_t *db, const db_column_t *col, db_value_t *out, char *buffer, char **owned)
{
    return default_value(db, col, out, buffer, owned);
}
