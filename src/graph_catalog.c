/* Restricted property graph definitions over public base tables.
 * Store the definition as ordinary journaled rows, including in live WAL
 * and snapshots. No cache retains an old row across roles or rollback. */
#include "graph_catalog.h"

#define GRAPH_CATALOG "\"public\".\".property_graphs\""
#define GRAPH_MEMBERS "\"public\".\".property_graph_members\""

#define GRAPH_FIELDS "\"public\".\".property_graph_fields\""

static int fields_present(db_t *db)
{
    const char *key;
    key = ".property_graph_fields";
    return ds_rh_map_contains(&db->catalog, &key);
}

static int members_present(db_t *db)
{
    const char *key;
    key = ".property_graph_members";
    return ds_rh_map_contains(&db->catalog, &key);
}

static int present(db_t *db)
{
    const char *key;
    key = ".property_graphs";
    return ds_rh_map_contains(&db->catalog, &key);
}

static int name_ok(const char *s)
{
    return s && s[0] && s[0] != '.' && strlen(s) < 64;
}

static db_status_t found_row(db_t *db, const db_batch_t *b, size_t i, void *u)
{
    const db_vector_t *v;
    db_named_graph_t *g;
    char *fields[6];
    size_t j, n;
    g = (db_named_graph_t *)u;
    fields[0] = g->vertex_table;
    fields[1] = g->vertex_id;
    fields[2] = g->edge_table;
    fields[3] = g->edge_id;
    fields[4] = g->edge_src;
    fields[5] = g->edge_dst;
    if (b->column_count != 6 || g->vertex_table[0])
        return db_fail(db, DB_CORRUPT, 0, "invalid property graph catalog row");
    for (j = 0; j < 6; ++j) {
        v = b->columns + j;
        if (v->type != DB_TEXT || !v->valid[i])
            return db_fail(db, DB_CORRUPT, 0, "invalid property graph catalog field");
        n = v->texts[i].size;
        if (!n || n >= 64 || memchr(v->texts[i].data, 0, n))
            return db_fail(db, DB_CORRUPT, 0, "invalid property graph identifier");
        memcpy(fields[j], v->texts[i].data, n);
        fields[j][n] = 0;
    }
    return DB_OK;
}

typedef db_status_t (*catalog_row_t)(db_t *, const db_batch_t *, size_t, void *);

/* Bind identifier values rather than embedding them as SQL literals.
 * This is independent of the session's string literal escape mode. */
static db_status_t catalog_sql(db_t *db, const char *sql, const char **values, size_t count,
                               catalog_row_t receive, void *user)
{
    db_stmt_t *s;
    const db_batch_t *batch;
    db_status_t status;
    size_t i;
    int saved;
    saved = db->internal_auth;
    db->internal_auth = 1;
    s = NULL;
    status = db_prepare(db, sql, &s);
    for (i = 0; status == DB_OK && i < count; ++i)
        status = values[i] ? db_bind_text(s, i+1, values[i], strlen(values[i])) : db_bind_null(s, i+1);
    if (status == DB_OK) status = db_execute(s);
    while (status == DB_OK && receive && (status = db_next(s, &batch)) == DB_ROW) {
        status = DB_OK;
        for (i = 0; status == DB_OK && i < batch->row_count; ++i)
            status = receive(db, batch, i, user);
    }
    if (status == DB_DONE) status = DB_OK;
    db_finalize(s);
    db->internal_auth = saved;
    return status;
}

static db_status_t lookup(db_t *db, const char *name, db_named_graph_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!present(db)) return DB_OK;
    return catalog_sql(db, "SELECT vertex_table,vertex_id,edge_table,edge_id,edge_src,edge_dst "
                       "FROM " GRAPH_CATALOG " WHERE name = ?", &name, 1, found_row, out);
}

static db_status_t base(db_t *db, const char *name, db_table_t **out)
{
    db_table_t **found;
    if (!name_ok(name) || strchr(name, '.'))
        return db_fail_state(db, "0A000", DB_TYPE, 0, "graph relations must be public base tables");
    found = (db_table_t **)ds_rh_map_get(&db->catalog, &name);
    if (!found) return db_fail_state(db, "42P01", DB_NOT_FOUND, 0, "unknown graph relation");
    if ((*found)->temporary || (*found)->view_text || (*found)->sequence || (*found)->info ||
        db_history_name(name) || db_is_matview(db, name) || db_is_partition(db, name) ||
        db_is_partitioned(db, name) || db_is_foreign_table(db, name))
        return db_fail_state(db, "0A000", DB_TYPE, 0, "graph relations must be public base tables");
    *out = *found;
    return DB_OK;
}

static db_status_t column(db_t *db, db_table_t *t, const char *name, int key)
{
    const db_column_t *c;
    size_t i;
    if (!name_ok(name))
        return db_fail_state(db, "42703", DB_NOT_FOUND, 0, "unknown graph column");
    for (i = 0; i < ds_vec_size(&t->columns); ++i) {
        c = (const db_column_t *)ds_vec_at(&t->columns, i);
        if (!strcmp(c->name, name) && !db_hidden_column(c)) {
            if (c->type != DB_INTEGER || c->smallint)
                return db_fail_state(db, "42804", DB_TYPE, 0, "graph columns must be INTEGER");
            if (key && t->primary != i)
                return db_fail_state(db, "42830", DB_CONSTRAINT, 0,
                                     "graph identifiers must be the table's INTEGER primary key");
            return DB_OK;
        }
    }
    return db_fail_state(db, "42703", DB_NOT_FOUND, 0, "unknown graph column");
}

static db_status_t property_column(db_t *db, db_table_t *t, const char *name)
{
    const db_column_t *c;
    size_t i;
    if (name_ok(name)) {
        for (i = 0; i < ds_vec_size(&t->columns); ++i) {
            c = (const db_column_t *)ds_vec_at(&t->columns, i);
            if (!strcmp(c->name, name) && !db_hidden_column(c)) {
                if (db_is_generated(t, i))
                    return db_fail_state(db, "0A000", DB_TYPE, 0,
                                         "graph properties must use plain backing columns");
                return DB_OK;
            }
        }
    }
    return db_fail_state(db, "42703", DB_NOT_FOUND, 0, "unknown graph property backing column");
}

static db_status_t validate_properties(db_t *db, db_table_t *t, const char *key,
                                        const db_graph_properties_t *properties)
{
    const db_graph_property_t *p;
    db_status_t status;
    size_t i, j;
    if (!properties) return DB_OK;
    for (i = 0; i < properties->count; i++) {
        p = &properties->items[i];
        if (!name_ok(p->name))
            return db_fail_state(db, "42602", DB_SYNTAX, 0, "invalid graph property name");
        if (!strcmp(p->name, key))
            return db_fail_state(db, "42701", DB_CONSTRAINT, 0,
                                 "graph property name duplicates the member key");
        for (j = 0; j < i; j++) if (!strcmp(p->name, properties->items[j].name))
            return db_fail_state(db, "42701", DB_CONSTRAINT, 0, "duplicate graph property");
        status = property_column(db, t, p->column);
        if (status != DB_OK) return status;
    }
    return DB_OK;
}

static db_status_t dependency_row(db_t *db, const db_batch_t *b, size_t i, void *u)
{
    (void)db;
    (void)b;
    (void)i;
    *(int *)u = 1;
    return DB_OK;
}

static db_status_t member_exists(db_t *db, const char *name, int *found)
{
    *found = 0;
    if (!members_present(db)) return DB_OK;
    return catalog_sql(db, "SELECT name FROM " GRAPH_MEMBERS " WHERE name = ? LIMIT 1",
                       &name, 1, dependency_row, found);
}

static db_status_t copy_member(db_t *db, const db_batch_t *b, size_t i, char **fields, size_t count)
{
    const db_vector_t *v;
    size_t j, n;
    for (j = 0; j < count; ++j) {
        v = b->columns + j + 1; /* kind is column zero */
        if (v->type != DB_TEXT || !v->valid[i])
            return db_fail(db, DB_CORRUPT, 0, "invalid property graph catalog field");
        n = v->texts[i].size;
        if (!n || n >= 64 || memchr(v->texts[i].data, 0, n))
            return db_fail(db, DB_CORRUPT, 0, "invalid property graph member identifier");
        memcpy(fields[j], v->texts[i].data, n);
        fields[j][n] = 0;
    }
    return DB_OK;
}

static db_status_t property_row(db_t *db, const db_batch_t *b, size_t i,
                                 char *kind, char *label, db_graph_property_t *p)
{
    const db_vector_t *k;
    char *fields[3];
    k = b->columns;
    if (b->column_count != 4 || k->type != DB_TEXT || !k->valid[i] || k->texts[i].size != 1)
        return db_fail(db, DB_CORRUPT, 0, "invalid graph property catalog row");
    *kind = k->texts[i].data[0];
    if (*kind != 'V' && *kind != 'E')
        return db_fail(db, DB_CORRUPT, 0, "invalid graph property member kind");
    fields[0] = label; fields[1] = p->name; fields[2] = p->column;
    return copy_member(db, b, i, fields, 3);
}

static db_status_t read_properties(db_t *db, const char *name, catalog_row_t read, void *u)
{
    if (!fields_present(db)) return DB_OK;
    return catalog_sql(db, "SELECT kind,label,field,backing FROM " GRAPH_FIELDS
                       " WHERE name = ? ORDER BY 1,2,3", &name, 1, read, u);
}

typedef struct field_bind {
    db_graph_field_t *fields;
    const char *const *labels;
    size_t count;
    unsigned char found[DB_MAX_COLUMNS];
    int recheck;
} field_bind_t;

static db_status_t bind_field_row(db_t *db, const db_batch_t *b, size_t i, void *u)
{
    field_bind_t *bind;
    db_graph_property_t p;
    db_graph_field_t *f;
    db_status_t status;
    char kind, label[64];
    size_t j;
    bind = (field_bind_t *)u;
    status = property_row(db, b, i, &kind, label, &p);
    if (status != DB_OK) return status;
    for (j = 0; j < bind->count; j++) {
        f = bind->fields + j;
        if ((f->slot == 1 ? 'E' : 'V') != kind ||
            strcmp(bind->labels[f->slot], label) || strcmp(f->name, p.name)) continue;
        if (bind->found[j])
            return db_fail(db, DB_CORRUPT, 0, "duplicate stored graph property");
        bind->found[j] = 1;
        if (!bind->recheck) strcpy(f->column, p.column);
        else if (strcmp(f->column, p.column))
            return db_fail(db, DB_STATE, 0, "property graph field changed; prepare again");
    }
    return DB_OK;
}

db_status_t db_graph_bind_fields(db_t *db, const char *graph, const char *const *labels,
                                 const db_named_graph_edge_t *edge, db_graph_field_t *fields,
                                 size_t count, int recheck)
{
    field_bind_t bind;
    const char *tables[3];
    db_table_t *t;
    db_stmt_t *s;
    db_status_t status;
    size_t i;
    if (count > DB_MAX_COLUMNS) return db_fail(db, DB_LIMIT, 0, "too many graph projections");
    if (!count) return DB_OK;
    memset(&bind, 0, sizeof(bind));
    bind.fields = fields;
    bind.labels = labels;
    bind.count = count;
    bind.recheck = recheck;
    status = read_properties(db, graph, bind_field_row, &bind);
    if (status != DB_OK) return status;
    for (i = 0; i < count; i++) if (!bind.found[i])
        return recheck ? db_fail(db, DB_STATE, 0, "property graph field changed; prepare again") :
                         db_fail_state(db, "42703", DB_NOT_FOUND, 0, "unknown graph property");
    tables[0] = edge->src_table; tables[1] = edge->edge_table; tables[2] = edge->dst_table;
    /* Internal catalog elevation has ended. Only SELECT on a requested
     * backing column can expose it, independently of access to the keys. */
    status = db_statement_new(db, &s);
    if (status != DB_OK) return status;
    for (i = 0; i < count; i++) {
        status = base(db, tables[fields[i].slot], &t);
        if (status == DB_OK) status = property_column(db, t, fields[i].column);
        if (status != DB_OK) break;
        db_require(s, tables[fields[i].slot], fields[i].column, PRIV_SELECT);
    }
    if (status == DB_OK) status = db_check_privileges(s);
    db_finalize(s);
    return status;
}

static db_status_t member_row(db_t *db, const db_batch_t *b, size_t i, void *u)
{
    const db_vector_t *k;
    db_graph_spec_t *g;
    db_graph_vertex_def_t *v;
    db_graph_edge_def_t *e;
    char *fields[9];
    g = (db_graph_spec_t *)u;
    k = b->columns;
    if (b->column_count != 10 || k->type != DB_TEXT || !k->valid[i] || k->texts[i].size != 1)
        return db_fail(db, DB_CORRUPT, 0, "invalid property graph member kind");
    if (k->texts[i].data[0] == 'V' && g->vertices < DB_GRAPH_MAPPINGS) {
        v = &g->vertex[g->vertices++];
        fields[0] = v->label; fields[1] = v->table; fields[2] = v->id;
        return copy_member(db, b, i, fields, 3);
    }
    if (k->texts[i].data[0] == 'E' && g->edges < DB_GRAPH_MAPPINGS) {
        e = &g->edge[g->edges++];
        fields[0] = e->label; fields[1] = e->table; fields[2] = e->id;
        fields[3] = e->src; fields[4] = e->dst;
        fields[5] = e->src_table; fields[6] = e->src_id;
        fields[7] = e->dst_table; fields[8] = e->dst_id;
        return copy_member(db, b, i, fields, 9);
    }
    return db_fail(db, DB_CORRUPT, 0, "invalid property graph member count or kind");
}

/* Old definitions keep their original persisted representation. The
 * legacy C adapter only accepts the equivalent homogeneous shape. */
static db_status_t read_spec(db_t *db, const char *name, db_named_graph_t *old, db_graph_spec_t **out)
{
    db_graph_spec_t *g;
    db_status_t status;
    int found;
    *out = NULL;
    if (!name_ok(name))
        return db_fail_state(db, "42602", DB_SYNTAX, 0, "expected a property graph name");
    status = lookup(db, name, old);
    if (status == DB_OK) status = member_exists(db, name, &found);
    if (status != DB_OK) return status;
    if (old->vertex_table[0] && found)
        return db_fail(db, DB_CORRUPT, 0, "duplicate property graph definition");
    if (old->vertex_table[0]) return DB_OK;
    if (!found)
        return db_fail_state(db, "42704", DB_NOT_FOUND, 0, "unknown property graph");
    g = (db_graph_spec_t *)db_calloc(db, 1, sizeof(*g));
    if (!g) return db_alloc_error(db);
    status = catalog_sql(db, "SELECT kind,label,relation,id_key,src_key,dst_key,"
                         "src_table,src_id,dst_table,dst_id FROM " GRAPH_MEMBERS " WHERE name = ?",
                         &name, 1, member_row, g);
    if (status == DB_OK && !g->vertices)
        status = db_fail(db, DB_CORRUPT, 0, "incomplete property graph definition");
    if (status == DB_OK) *out = g;
    else db_free(db, g);
    return status;
}

typedef struct only_graph {
    char name[64];
    size_t count;
} only_graph_t;

static db_status_t only_row(db_t *db, const db_batch_t *b, size_t i, void *u)
{
    only_graph_t *o;
    (void)db;
    o = (only_graph_t *)u;
    if (b->columns[0].type == DB_TEXT && b->columns[0].valid[i] && b->columns[0].texts[i].size < 64 && !o->count) {
        memcpy(o->name, b->columns[0].texts[i].data, b->columns[0].texts[i].size);
        o->name[b->columns[0].texts[i].size] = '\0';
    }
    o->count++;
    return DB_OK;
}

/* The database's property graph when it has exactly one (GQL without USE). */
db_status_t db_graph_only(db_t *db, char *name)
{
    only_graph_t o;
    db_status_t status;
    memset(&o, 0, sizeof(o));
    if (!members_present(db)) return db_fail_state(db, "42704", DB_NOT_FOUND, 0, "no property graph: create one first");
    status = catalog_sql(db, "SELECT DISTINCT name FROM " GRAPH_MEMBERS, NULL, 0, only_row, &o);
    if (status != DB_OK) return status;
    if (o.count != 1)
        return db_fail_state(db, "42601", DB_SYNTAX, 0,
                             o.count ? "name the graph: USE graph MATCH ..." : "no property graph: create one first");
    strcpy(name, o.name);
    return DB_OK;
}

/* A graph's labels with their tables and keys, for GQL (gql.c). Graphs
 * of the earlier homogeneous shape have no labels: an error here. */
db_status_t db_graph_spec_get(db_t *db, const char *name, db_graph_spec_t **out)
{
    db_named_graph_t old;
    db_status_t status;
    memset(&old, 0, sizeof(old));
    status = read_spec(db, name, &old, out);
    if (status == DB_OK && !*out)
        status = db_fail_state(db, "0A000", DB_SYNTAX, 0, "GQL reads graphs made with CREATE PROPERTY GRAPH");
    return status;
}

static void from_old(const db_named_graph_t *g, db_named_graph_edge_t *e)
{
    memset(e, 0, sizeof(*e));
    strcpy(e->src_table, g->vertex_table); strcpy(e->dst_table, g->vertex_table);
    strcpy(e->src_id, g->vertex_id); strcpy(e->dst_id, g->vertex_id);
    strcpy(e->edge_table, g->edge_table); strcpy(e->edge_id, g->edge_id);
    strcpy(e->edge_src, g->edge_src); strcpy(e->edge_dst, g->edge_dst);
}

static void from_member(const db_graph_edge_def_t *member, db_named_graph_edge_t *e)
{
    memset(e, 0, sizeof(*e));
    strcpy(e->src_table, member->src_table); strcpy(e->dst_table, member->dst_table);
    strcpy(e->src_id, member->src_id); strcpy(e->dst_id, member->dst_id);
    strcpy(e->edge_table, member->table); strcpy(e->edge_id, member->id);
    strcpy(e->edge_src, member->src); strcpy(e->edge_dst, member->dst);
}

static db_status_t validate_edge(db_t *db, const db_named_graph_edge_t *g)
{
    db_table_t *src, *dst, *e;
    db_status_t status;
    status = base(db, g->src_table, &src);
    if (status == DB_OK) status = base(db, g->dst_table, &dst);
    if (status == DB_OK) status = base(db, g->edge_table, &e);
    if (status == DB_OK) status = column(db, src, g->src_id, 1);
    if (status == DB_OK) status = column(db, dst, g->dst_id, 1);
    if (status == DB_OK) status = column(db, e, g->edge_id, 1);
    if (status == DB_OK) status = column(db, e, g->edge_src, 0);
    if (status == DB_OK) status = column(db, e, g->edge_dst, 0);
    return status;
}

static db_status_t authorize(db_t *db, const db_named_graph_edge_t *g)
{
    db_stmt_t *s;
    db_status_t status;
    status = db_statement_new(db, &s);
    if (status != DB_OK) return status;
    db_require(s, g->src_table, g->src_id, PRIV_SELECT);
    db_require(s, g->dst_table, g->dst_id, PRIV_SELECT);
    db_require(s, g->edge_table, g->edge_id, PRIV_SELECT);
    db_require(s, g->edge_table, g->edge_src, PRIV_SELECT);
    db_require(s, g->edge_table, g->edge_dst, PRIV_SELECT);
    status = db_check_privileges(s);
    db_finalize(s);
    return status;
}

static const db_graph_vertex_def_t *vertex(const db_graph_spec_t *g, const char *table, const char *key)
{
    size_t i;
    for (i = 0; i < g->vertices; ++i)
        if (!strcmp(g->vertex[i].table, table) && !strcmp(g->vertex[i].id, key))
            return &g->vertex[i];
    return NULL;
}

static db_status_t missing_mapping(db_t *db)
{
    return db_fail_state(db, "42704", DB_NOT_FOUND, 0, "unknown property graph label mapping");
}

db_status_t db_graph_edge_get(db_t *db, const char *graph, const char *source_label,
                              const char *edge_label, const char *destination_label,
                              db_named_graph_edge_t *out)
{
    db_graph_spec_t *g;
    db_named_graph_t old;
    db_named_graph_edge_t e;
    const db_graph_edge_def_t *m;
    const db_graph_vertex_def_t *a, *b;
    db_status_t status;
    size_t i;
    if (!out) return DB_STATE;
    memset(out, 0, sizeof(*out));
    if (!db) return DB_STATE;
    if (!name_ok(source_label) || !name_ok(edge_label) || !name_ok(destination_label))
        return db_fail_state(db, "42602", DB_SYNTAX, 0, "expected property graph labels");
    status = read_spec(db, graph, &old, &g);
    if (status != DB_OK) return status;
    if (!g) {
        if (strcmp(source_label, old.vertex_table) || strcmp(destination_label, old.vertex_table) ||
            strcmp(edge_label, old.edge_table)) return missing_mapping(db);
        from_old(&old, &e);
    } else {
        for (i = 0; i < g->edges; ++i) if (!strcmp(g->edge[i].label, edge_label)) break;
        if (i == g->edges) status = missing_mapping(db);
        else {
            m = &g->edge[i];
            a = vertex(g, m->src_table, m->src_id);
            b = vertex(g, m->dst_table, m->dst_id);
            if (!a || !b) status = db_fail(db, DB_CORRUPT, 0, "missing property graph endpoint");
            else if (strcmp(a->label, source_label) || strcmp(b->label, destination_label))
                status = missing_mapping(db);
            else from_member(m, &e);
        }
        db_free(db, g);
    }
    if (status == DB_OK) status = validate_edge(db, &e);
    if (status == DB_OK) status = authorize(db, &e);
    if (status == DB_OK) *out = e;
    return status;
}

db_status_t db_graph_definition_get(db_t *db, const char *name, db_named_graph_t *out)
{
    db_graph_spec_t *g;
    db_named_graph_t old;
    db_named_graph_edge_t e;
    db_status_t status;
    if (!out) return DB_STATE;
    memset(out, 0, sizeof(*out));
    if (!db) return DB_STATE;
    status = read_spec(db, name, &old, &g);
    if (status != DB_OK) return status;
    if (!g) from_old(&old, &e);
    else {
        if (g->vertices != 1 || g->edges != 1)
            status = db_fail_state(db, "0A000", DB_STATE, 0, "graph needs a labeled query");
        else if (!vertex(g, g->edge[0].src_table, g->edge[0].src_id) ||
                 !vertex(g, g->edge[0].dst_table, g->edge[0].dst_id))
            status = db_fail(db, DB_CORRUPT, 0, "missing property graph endpoint");
        else from_member(&g->edge[0], &e);
        db_free(db, g);
    }
    if (status == DB_OK) status = validate_edge(db, &e);
    if (status == DB_OK) status = authorize(db, &e);
    if (status == DB_OK) {
        strcpy(out->vertex_table, e.src_table); strcpy(out->vertex_id, e.src_id);
        strcpy(out->edge_table, e.edge_table); strcpy(out->edge_id, e.edge_id);
        strcpy(out->edge_src, e.edge_src); strcpy(out->edge_dst, e.edge_dst);
    }
    return status;
}

static db_status_t ensure(db_t *db)
{
    if (members_present(db)) return DB_OK;
    return db_sql_run(db, "CREATE TABLE " GRAPH_MEMBERS " ("
                      "name VARCHAR(63), kind VARCHAR(1), label VARCHAR(63), relation VARCHAR(63) NOT NULL,"
                      "id_key VARCHAR(63) NOT NULL, src_key VARCHAR(63), dst_key VARCHAR(63),"
                      "src_table VARCHAR(63), src_id VARCHAR(63), dst_table VARCHAR(63), dst_id VARCHAR(63),"
                      "PRIMARY KEY(name,kind,label), UNIQUE(name,kind,relation))", 1, NULL, NULL);
}

static db_status_t validate_spec(db_t *db, const db_graph_spec_t *g)
{
    const db_graph_vertex_def_t *v;
    const db_graph_edge_def_t *m;
    db_named_graph_edge_t e;
    db_table_t *t;
    db_status_t status;
    size_t i, j;
    for (i = 0; i < g->vertices; ++i) {
        v = &g->vertex[i];
        for (j = 0; j < i; ++j)
            if (!strcmp(v->label, g->vertex[j].label) || !strcmp(v->table, g->vertex[j].table))
                return db_fail_state(db, "42710", DB_CONSTRAINT, 0, "duplicate property graph vertex label or table");
        status = base(db, v->table, &t);
        if (status == DB_OK) status = column(db, t, v->id, 1);
        if (status == DB_OK) status = validate_properties(db, t, v->id, v->properties);
        if (status != DB_OK) return status;
    }
    for (i = 0; i < g->edges; ++i) {
        m = &g->edge[i];
        for (j = 0; j < i; ++j)
            if (!strcmp(m->label, g->edge[j].label) || !strcmp(m->table, g->edge[j].table))
                return db_fail_state(db, "42710", DB_CONSTRAINT, 0, "duplicate property graph edge label or table");
        if (!vertex(g, m->src_table, m->src_id) || !vertex(g, m->dst_table, m->dst_id))
            return db_fail_state(db, "42830", DB_CONSTRAINT, 0, "edge endpoints must reference declared vertex keys");
        from_member(m, &e);
        status = validate_edge(db, &e);
        if (status == DB_OK && m->properties && m->properties->count) {
            status = base(db, m->table, &t);
            if (status == DB_OK) status = validate_properties(db, t, m->id, m->properties);
        }
        if (status != DB_OK) return status;
    }
    return DB_OK;
}

static db_status_t inspect_denied(db_t *db)
{
    return db_fail_state(db, "42501", DB_DENIED, 0, "property graph definition is unavailable");
}

static db_status_t inspect_privileges(db_t *db, const db_graph_spec_t *g, const db_named_graph_t *old)
{
    db_stmt_t *s;
    const db_graph_edge_def_t *e;
    db_status_t status;
    size_t i;
    status = db_statement_new(db, &s);
    if (status != DB_OK) return status;
    if (!g) {
        db_require(s, old->vertex_table, old->vertex_id, PRIV_SELECT);
        db_require(s, old->edge_table, old->edge_id, PRIV_SELECT);
        db_require(s, old->edge_table, old->edge_src, PRIV_SELECT);
        db_require(s, old->edge_table, old->edge_dst, PRIV_SELECT);
    } else {
        for (i = 0; i < g->vertices; i++)
            db_require(s, g->vertex[i].table, g->vertex[i].id, PRIV_SELECT);
        for (i = 0; i < g->edges; i++) {
            e = &g->edge[i];
            db_require(s, e->table, e->id, PRIV_SELECT);
            db_require(s, e->table, e->src, PRIV_SELECT);
            db_require(s, e->table, e->dst, PRIV_SELECT);
        }
    }
    status = db_check_privileges(s);
    db_finalize(s);
    return status == DB_DENIED ? inspect_denied(db) : status;
}

static void inspect_sort(db_graph_definition_t *out)
{
    db_graph_vertex_mapping_t v;
    db_graph_edge_mapping_t e;
    size_t i, j;
    /* At most eight members of either kind. Do not rely on a libc
     * sorting implementation that may allocate untracked scratch. */
    for (i = 1; i < out->vertex_count; i++) {
        v = out->vertices[i];
        for (j = i; j && strcmp(v.label, out->vertices[j-1].label) < 0; j--)
            out->vertices[j] = out->vertices[j-1];
        out->vertices[j] = v;
    }
    for (i = 1; i < out->edge_count; i++) {
        e = out->edges[i];
        for (j = i; j && strcmp(e.label, out->edges[j-1].label) < 0; j--)
            out->edges[j] = out->edges[j-1];
        out->edges[j] = e;
    }
}

static void inspect_copy(db_graph_definition_t *out, const db_graph_spec_t *g, const db_named_graph_t *old)
{
    size_t i;
    db_graph_vertex_mapping_t *v;
    db_graph_edge_mapping_t *e;
    const db_graph_edge_def_t *m;
    if (!g) {
        out->vertex_count = out->edge_count = 1;
        v = out->vertices;
        e = out->edges;
        strcpy(v->label, old->vertex_table);
        strcpy(v->table, old->vertex_table);
        strcpy(v->key, old->vertex_id);
        strcpy(e->label, old->edge_table);
        strcpy(e->table, old->edge_table);
        strcpy(e->key, old->edge_id);
        strcpy(e->source_label, old->vertex_table);
        strcpy(e->destination_label, old->vertex_table);
        strcpy(e->source_key, old->edge_src);
        strcpy(e->destination_key, old->edge_dst);
        return;
    }
    out->vertex_count = g->vertices;
    out->edge_count = g->edges;
    for (i = 0; i < g->vertices; i++) {
        v = out->vertices + i;
        strcpy(v->label, g->vertex[i].label);
        strcpy(v->table, g->vertex[i].table);
        strcpy(v->key, g->vertex[i].id);
    }
    for (i = 0; i < g->edges; i++) {
        m = g->edge + i;
        e = out->edges + i;
        strcpy(e->label, m->label);
        strcpy(e->table, m->table);
        strcpy(e->key, m->id);
        strcpy(e->source_label, vertex(g, m->src_table, m->src_id)->label);
        strcpy(e->destination_label, vertex(g, m->dst_table, m->dst_id)->label);
        strcpy(e->source_key, m->src);
        strcpy(e->destination_key, m->dst);
    }
    inspect_sort(out);
}

db_status_t db_graph_inspect(db_t *db, const char *name, db_graph_definition_t *out)
{
    db_named_graph_t old;
    db_graph_spec_t *g;
    db_named_graph_edge_t edge;
    db_status_t status;
    int owner;
    if (out) memset(out, 0, sizeof(*out));
    if (!db || !out) return DB_ERROR;
    db_clear_error(db);
    status = db_check_usable(db);
    if (status != DB_OK) return status;
    /* This public read checks the invoker. An internal/definer operation
     * is not a way to disclose metadata via the public adapter. */
    if (db->internal_auth || db->scope_set) return inspect_denied(db);
    owner = db_is_owner_user(db_current_user(db));
    status = read_spec(db, name, &old, &g);
    if (status != DB_OK) return !owner && status == DB_NOT_FOUND ? inspect_denied(db) : status;
    if (g) status = validate_spec(db, g);
    else {
        from_old(&old, &edge);
        status = validate_edge(db, &edge);
    }
    if (status == DB_OK && !owner) status = inspect_privileges(db, g, &old);
    if (status == DB_OK) inspect_copy(out, g, &old);
    db_free(db, g);
    return !owner && status == DB_NOT_FOUND ? inspect_denied(db) : status;
}

typedef struct property_find {
    char kind;
    const char *label, *property;
    char *column;
    int found;
} property_find_t;

static db_status_t find_property_row(db_t *db, const db_batch_t *b, size_t i, void *u)
{
    property_find_t *f;
    db_graph_property_t p;
    db_status_t status;
    char kind, label[64];
    f = (property_find_t *)u;
    status = property_row(db, b, i, &kind, label, &p);
    if (status != DB_OK) return status;
    if (kind == f->kind && !strcmp(label, f->label) && !strcmp(p.name, f->property)) {
        strcpy(f->column, p.column);
        f->found = 1;
    }
    return DB_OK;
}

typedef struct property_list {
    char kind;
    const char *label;
    db_graph_properties_t *out;
} property_list_t;

static db_status_t list_property_row(db_t *db, const db_batch_t *b, size_t i, void *u)
{
    property_list_t *l;
    db_graph_property_t p;
    db_status_t status;
    char kind, label[64];
    l = (property_list_t *)u;
    status = property_row(db, b, i, &kind, label, &p);
    if (status != DB_OK || kind != l->kind || strcmp(label, l->label)) return status;
    if (l->out->count == DB_GRAPH_PROPERTY_LIMIT)
        return db_fail(db, DB_CORRUPT, 0, "too many graph properties for one label");
    l->out->items[l->out->count++] = p;
    return DB_OK;
}

db_status_t db_graph_label_properties(db_t *db, const char *graph, int edge, const char *label,
                                      db_graph_properties_t *out)
{
    property_list_t l;
    l.kind = edge ? 'E' : 'V';
    l.label = label;
    l.out = out;
    out->count = 0;
    return read_properties(db, graph, list_property_row, &l);
}

db_status_t db_graph_property_column(db_t *db, const char *graph, int edge, const char *label,
                                     const char *property, const char *key, char *column)
{
    property_find_t f;
    db_status_t status;
    f.kind = edge ? 'E' : 'V';
    f.label = label;
    f.property = property;
    f.column = column;
    f.found = 0;
    status = read_properties(db, graph, find_property_row, &f);
    if (status != DB_OK) return status;
    if (f.found) return DB_OK;
    if (!strcmp(property, key)) {
        strcpy(column, key);
        return DB_OK;
    }
    return db_fail_state(db, "42703", DB_NOT_FOUND, 0, "unknown graph property");
}

static db_status_t insert_properties(db_t *db, const char *name, const char *kind,
                                     const char *label, const db_graph_properties_t *properties)
{
    const char *values[5];
    db_status_t status;
    size_t i;
    if (!properties || !properties->count) return DB_OK;
    status = DB_OK;
    if (!fields_present(db))
        status = db_sql_run(db, "CREATE TABLE " GRAPH_FIELDS " ("
                            "name VARCHAR(63), kind VARCHAR(1), label VARCHAR(63), field VARCHAR(63),"
                            "backing VARCHAR(63) NOT NULL, PRIMARY KEY(name,kind,label,field))",
                            1, NULL, NULL);
    values[0] = name; values[1] = kind; values[2] = label;
    for (i = 0; status == DB_OK && i < properties->count; i++) {
        values[3] = properties->items[i].name;
        values[4] = properties->items[i].column;
        status = catalog_sql(db, "INSERT INTO " GRAPH_FIELDS " VALUES (?,?,?,?,?)",
                             values, 5, NULL, NULL);
    }
    return status;
}

static db_status_t insert_graph(db_t *db, const char *name, const db_graph_spec_t *g)
{
    const db_graph_vertex_def_t *v;
    const db_graph_edge_def_t *e;
    const char *values[11];
    db_status_t status;
    size_t i;
    status = validate_spec(db, g);
    if (status == DB_OK) status = ensure(db);
    memset(values, 0, sizeof(values));
    values[0] = name; values[1] = "V";
    for (i = 0; status == DB_OK && i < g->vertices; ++i) {
        v = &g->vertex[i];
        values[2] = v->label; values[3] = v->table; values[4] = v->id;
        status = catalog_sql(db, "INSERT INTO " GRAPH_MEMBERS " VALUES (?,?,?,?,?,?,?,?,?,?,?)",
                             values, 11, NULL, NULL);
        if (status == DB_OK) status = insert_properties(db, name, "V", v->label, v->properties);
    }
    values[1] = "E";
    for (i = 0; status == DB_OK && i < g->edges; ++i) {
        e = &g->edge[i];
        values[2] = e->label; values[3] = e->table; values[4] = e->id;
        values[5] = e->src; values[6] = e->dst; values[7] = e->src_table; values[8] = e->src_id;
        values[9] = e->dst_table; values[10] = e->dst_id;
        status = catalog_sql(db, "INSERT INTO " GRAPH_MEMBERS " VALUES (?,?,?,?,?,?,?,?,?,?,?)",
                             values, 11, NULL, NULL);
        if (status == DB_OK) status = insert_properties(db, name, "E", e->label, e->properties);
    }
    return status;
}

db_status_t db_property_graph(db_stmt_t *s)
{
    db_t *db;
    db_named_graph_t old;
    const db_graph_spec_t *g;
    const char *name;
    db_status_t status;
    int found;
    db = s->db;
    if (!db_is_owner_user(db_current_user(db)))
        return db_fail_state(db, "42501", DB_DENIED, 0, "property graph DDL needs the database owner");
    if (db->read_only)
        return db_fail_state(db, "25006", DB_STATE, 0, "cannot change a property graph in a read-only transaction");
    if (db->writer || db->read_store)
        return db_fail_state(db, "0A000", DB_STATE, 0, "property graph DDL needs a resident writer");
    name = s->table_name;
    status = lookup(db, name, &old);
    if (status == DB_OK) status = member_exists(db, name, &found);
    if (status != DB_OK) return status;
    g = s->graph_definition;
    if (g) {
        if (old.vertex_table[0] || found)
            return db_fail_state(db, "42710", DB_CONSTRAINT, 0, "property graph already exists");
        status = insert_graph(db, name, g);
    } else {
        if (!old.vertex_table[0] && !found)
            return db_fail_state(db, "42704", DB_NOT_FOUND, 0, "unknown property graph");
        if (old.vertex_table[0] && found)
            return db_fail(db, DB_CORRUPT, 0, "duplicate property graph definition");
        status = catalog_sql(db, old.vertex_table[0] ? "DELETE FROM " GRAPH_CATALOG " WHERE name = ?" :
                             "DELETE FROM " GRAPH_MEMBERS " WHERE name = ?", &name, 1, NULL, NULL);
        if (status == DB_OK && fields_present(db))
            status = catalog_sql(db, "DELETE FROM " GRAPH_FIELDS " WHERE name = ?", &name, 1, NULL, NULL);
    }
    if (status == DB_OK) db->resolution_serial++;
    return status;
}

/* Protect object names and column bindings explicitly rather than
 * rebinding an old definition to a same-named replacement. Even CASCADE
 * must drop the graph explicitly before touching a dependency. */
db_status_t db_graph_dependency(db_stmt_t *s)
{
    const char *values[2];
    db_status_t status;
    int found;
    if (!s->table_name || s->table_name[0] == '.' || db_schema_length(s->table_name))
        return DB_OK;
    switch (s->kind) {
    case ST_DROP: case ST_RENAME_TABLE: case ST_RENAME_COLUMN:
    case ST_DROP_COLUMN: case ST_ALTER_COLUMN: case ST_DROP_CONSTRAINT:
        break;
    case ST_PARTITION:
        if (s->partition_action == DB_PARTITION_ATTACH) break;
        return DB_OK;
    default:
        return DB_OK;
    }
    values[0] = values[1] = s->table_name;
    found = 0;
    status = DB_OK;
    if (present(s->db))
        status = catalog_sql(s->db, "SELECT name FROM " GRAPH_CATALOG
                             " WHERE vertex_table = ? OR edge_table = ? LIMIT 1",
                             values, 2, dependency_row, &found);
    if (status == DB_OK && !found && members_present(s->db))
        status = catalog_sql(s->db, "SELECT name FROM " GRAPH_MEMBERS " WHERE relation = ? LIMIT 1",
                             values, 1, dependency_row, &found);
    if (status == DB_OK && found)
        return db_fail_state(s->db, "2BP01", DB_CONSTRAINT, 0,
                            "table is used by a property graph; drop the graph first");
    return status;
}

/* ---- Logical backup --------------------------------------------------- */

typedef struct graph_dump {
    db_graph_spec_t *spec;
    db_graph_properties_t *properties;
    db_sql_text_t statement;
    db_dump_writer_t write;
    void *user;
    char name[64];
    long origin;
} graph_dump_t;

static void graph_dump_key(db_sql_text_t *b, const char *table, const char *key)
{
    if (table) {
        db_sql_put(b, "\"public\".");
        db_sql_quoted(b, table, '"');
        db_sql_put(b, " ");
    }
    db_sql_put(b, "(");
    db_sql_quoted(b, key, '"');
    db_sql_put(b, ")");
}

static db_status_t dump_property_row(db_t *db, const db_batch_t *b, size_t i, void *u)
{
    graph_dump_t *d;
    db_graph_properties_t *fields;
    db_graph_property_t p;
    db_status_t status;
    size_t j;
    char kind, label[64];
    d = (graph_dump_t *)u;
    status = property_row(db, b, i, &kind, label, &p);
    if (status != DB_OK) return status;
    fields = NULL;
    if (kind == 'V') {
        for (j = 0; j < d->spec->vertices; j++) if (!strcmp(label, d->spec->vertex[j].label)) {
            fields = &d->properties[j];
            d->spec->vertex[j].properties = fields;
            break;
        }
    } else {
        for (j = 0; j < d->spec->edges; j++) if (!strcmp(label, d->spec->edge[j].label)) {
            fields = &d->properties[DB_GRAPH_MAPPINGS+j];
            d->spec->edge[j].properties = fields;
            break;
        }
    }
    if (!fields || fields->count == DB_GRAPH_PROPERTY_LIMIT)
        return db_fail(db, DB_CORRUPT, 0, "invalid graph property catalog mapping");
    fields->items[fields->count++] = p;
    return DB_OK;
}

static void graph_dump_properties(db_sql_text_t *b, const db_graph_properties_t *fields)
{
    const db_graph_property_t *p;
    size_t i;
    if (!fields || !fields->count) return;
    db_sql_put(b, " PROPERTIES (");
    for (i = 0; i < fields->count; i++) {
        p = &fields->items[i];
        if (i) db_sql_put(b, ", ");
        db_sql_quoted(b, p->column, '"');
        if (strcmp(p->column, p->name)) {
            db_sql_put(b, " AS ");
            db_sql_quoted(b, p->name, '"');
        }
    }
    db_sql_put(b, ")");
}

static db_status_t graph_dump_send(graph_dump_t *d)
{
    db_graph_spec_t *g;
    db_sql_text_t *b;
    db_status_t status;
    const db_graph_vertex_def_t *v;
    const db_graph_edge_def_t *e;
    size_t i;
    int saved;
    if (!d->name[0]) return DB_OK;
    b = &d->statement;
    g = d->spec;
    if (!name_ok(d->name) || !g->vertices)
        return db_fail(b->db, DB_CORRUPT, 0, "incomplete property graph definition");
    if (d->properties && d->origin == 1) {
        memset(d->properties, 0, 2 * DB_GRAPH_MAPPINGS * sizeof(*d->properties));
        status = read_properties(b->db, d->name, dump_property_row, d);
        if (status != DB_OK) return status;
    }
    status = validate_spec(b->db, g);
    if (status != DB_OK) return status;
    db_sql_put(b, "CREATE PROPERTY GRAPH ");
    db_sql_quoted(b, d->name, '"');
    db_sql_put(b, " VERTEX TABLES (");
    for (i = 0; i < g->vertices; ++i) {
        v = &g->vertex[i];
        if (i) db_sql_put(b, ", ");
        db_sql_put(b, "\"public\".");
        db_sql_quoted(b, v->table, '"');
        db_sql_put(b, " KEY ");
        graph_dump_key(b, NULL, v->id);
        db_sql_put(b, " LABEL ");
        db_sql_quoted(b, v->label, '"');
        graph_dump_properties(b, v->properties);
    }
    /* A graph of vertices alone has no EDGE TABLES. */
    db_sql_put(b, g->edges ? ") EDGE TABLES (" : ")");
    for (i = 0; i < g->edges; ++i) {
        e = &g->edge[i];
        if (i) db_sql_put(b, ", ");
        db_sql_put(b, "\"public\".");
        db_sql_quoted(b, e->table, '"');
        db_sql_put(b, " KEY ");
        graph_dump_key(b, NULL, e->id);
        db_sql_put(b, " SOURCE KEY ");
        graph_dump_key(b, NULL, e->src);
        db_sql_put(b, " REFERENCES ");
        graph_dump_key(b, e->src_table, e->src_id);
        db_sql_put(b, " DESTINATION KEY ");
        graph_dump_key(b, NULL, e->dst);
        db_sql_put(b, " REFERENCES ");
        graph_dump_key(b, e->dst_table, e->dst_id);
        db_sql_put(b, " LABEL ");
        db_sql_quoted(b, e->label, '"');
        graph_dump_properties(b, e->properties);
    }
    db_sql_put(b, g->edges ? ");\n" : ";\n");
    if (b->failed) return db_alloc_error(b->db);
    /* A caller callback must not inherit the internal catalog reader's
     * elevated name resolution, even while the sorted scan is open. */
    saved = b->db->internal_auth;
    b->db->internal_auth = 0;
    status = d->write(d->user, b->data, b->size);
    b->db->internal_auth = saved;
    b->size = 0;
    memset(g, 0, sizeof(*g));
    return status;
}

static db_status_t graph_dump_row(db_t *db, const db_batch_t *batch, size_t i, void *u)
{
    graph_dump_t *d;
    db_batch_t member;
    const db_vector_t *n, *o;
    size_t size;
    db_status_t status;
    char name[64];
    d = (graph_dump_t *)u;
    if (batch->column_count != 12)
        return db_fail(db, DB_CORRUPT, 0, "invalid property graph dump row");
    n = batch->columns;
    o = n + 1;
    if (n->type != DB_TEXT || !n->valid[i] || o->type != DB_INTEGER || !o->valid[i])
        return db_fail(db, DB_CORRUPT, 0, "invalid property graph dump key");
    size = n->texts[i].size;
    if (!size || size >= sizeof(name) || memchr(n->texts[i].data, 0, size))
        return db_fail(db, DB_CORRUPT, 0, "invalid property graph name");
    memcpy(name, n->texts[i].data, size);
    name[size] = 0;
    if (strcmp(d->name, name)) {
        status = graph_dump_send(d);
        if (status != DB_OK) return status;
        strcpy(d->name, name);
        d->origin = o->integers[i];
    } else if (d->origin != o->integers[i]) {
        return db_fail(db, DB_CORRUPT, 0, "duplicate property graph definition");
    }
    member = *batch;
    member.columns += 2;
    member.column_count -= 2;
    return member_row(db, &member, i, d->spec);
}

db_status_t db_graph_dump(db_t *db, db_dump_writer_t write, void *user)
{
    graph_dump_t d;
    db_sql_text_t q;
    db_status_t status;
    int legacy, current;
    legacy = present(db);
    current = members_present(db);
    if (!legacy && !current) return DB_OK;
    memset(&d, 0, sizeof(d));
    memset(&q, 0, sizeof(q));
    q.db = d.statement.db = db;
    d.write = write;
    d.user = user;
    d.spec = (db_graph_spec_t *)db_calloc(db, 1, sizeof(*d.spec));
    if (!d.spec) return db_alloc_error(db);
    if (fields_present(db)) {
        d.properties = (db_graph_properties_t *)db_calloc(db, 2 * DB_GRAPH_MAPPINGS, sizeof(*d.properties));
        if (!d.properties) {
            db_free(db, d.spec);
            return db_alloc_error(db);
        }
    }
    /* One ordered read across both formats. Old graphs are emitted in the
     * same canonical form as newly restored graphs. All text here is
     * compile-time constant; identifiers are only quoted for output. */
    if (legacy)
        db_sql_put(&q, "SELECT name,0,'V',vertex_table,vertex_table,vertex_id,"
                       "CAST(NULL AS VARCHAR(63)),CAST(NULL AS VARCHAR(63)),CAST(NULL AS VARCHAR(63)),"
                       "CAST(NULL AS VARCHAR(63)),CAST(NULL AS VARCHAR(63)),CAST(NULL AS VARCHAR(63)) FROM "
                       GRAPH_CATALOG " UNION ALL SELECT name,0,'E',edge_table,edge_table,edge_id,edge_src,edge_dst,"
                       "vertex_table,vertex_id,vertex_table,vertex_id FROM " GRAPH_CATALOG);
    if (current) {
        if (legacy) db_sql_put(&q, " UNION ALL ");
        db_sql_put(&q, "SELECT name,1,kind,label,relation,id_key,src_key,dst_key,"
                       "src_table,src_id,dst_table,dst_id FROM " GRAPH_MEMBERS);
    }
    db_sql_put(&q, " ORDER BY 1,3,4");
    if (q.failed) status = db_alloc_error(db);
    else status = catalog_sql(db, q.data, NULL, 0, graph_dump_row, &d);
    if (status == DB_OK) status = graph_dump_send(&d);
    db_free(db, q.data);
    db_free(db, d.statement.data);
    db_free(db, d.properties);
    db_free(db, d.spec);
    return status;
}
