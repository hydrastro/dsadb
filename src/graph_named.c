/* Bind a named graph to the invoking session's ordinary SQL read path. */
#include "internal.h"
#include "graph_match.h"

static char *append(char *out, const char *text)
{
    size_t n;
    n = strlen(text);
    memcpy(out, text, n);
    return out + n;
}

static char *quote(char *out, const char *name)
{
    *out++ = '"';
    while (*name) {
        if (*name == '"') *out++ = '"';
        *out++ = *name++;
    }
    *out++ = '"';
    return out;
}

db_status_t db_graph_named_shortest_path(db_t *db, const char *name, long start, long target,
                                        db_graph_direction_t direction, size_t max_hops, db_graph_path_t *out)
{
    static const char select_vertex[] = "SELECT 0, ";
    static const char from_vertex[] = ", 0, 0 FROM \"public\".";
    static const char select_edge[] = " UNION ALL SELECT 1, ";
    static const char from_edge[] = " FROM \"public\".";
    db_named_graph_t graph;
    db_stmt_t *projection;
    db_status_t status;
    char *end;
    /* Six delimited identifiers, each at most 63 bytes before
     * doubling, plus two `, ` separators and the terminating NUL. */
    char sql[6 * (2 * 63 + 2) + sizeof(select_vertex) + sizeof(from_vertex) +
             sizeof(select_edge) + sizeof(from_edge) + 4];
    if (out) memset(out, 0, sizeof(*out));
    if (!db || !name || !out) return DB_ERROR;
    db_clear_error(db);
    status = db_check_usable(db);
    if (status != DB_OK) return status;
    status = db_graph_definition_get(db, name, &graph);
    if (status != DB_OK) return status;
    /* The resolver copied identifiers from the current catalog into
     * graph. Delimit each as one identifier; don't re-resolve them
     * through the caller's search path, and never interpolate name. */
    end = quote(append(sql, select_vertex), graph.vertex_id);
    end = quote(append(end, from_vertex), graph.vertex_table);
    end = quote(append(end, select_edge), graph.edge_id);
    end = quote(append(end, ", "), graph.edge_src);
    end = quote(append(end, ", "), graph.edge_dst);
    end = quote(append(end, from_edge), graph.edge_table);
    *end = '\0';
    /* This is generated standard SQL, so use the internal SQL parser
     * rather than applying the connection's client dialect rewrite.
     * Do not change the invoking role, authorization flags, or view. */
    status = db_prepare(db, sql, &projection);
    if (status != DB_OK) return status;
    status = db_graph_shortest_path(projection, start, target, direction, max_hops, out);
    db_finalize(projection);
    return status;
}

/* Do not execute a cached join against an old definition, even when its
 * tables still exist. Exact comparisons also cover rollback and pinned
 * read views without relying on a catalog counter being advanced. */
db_status_t db_graph_check_matches(db_stmt_t *s)
{
    const db_graph_match_t *m;
    const db_named_graph_edge_t *was;
    db_named_graph_edge_t now;
    const char *labels[3];
    db_status_t status;
    for (m = s->graph_matches; m; m = m->next) {
        if (!m->edge_label) {
            /* A vertex alone, from its own definition: the same table and
             * key, and each property still the same column. */
            db_graph_spec_t *spec;
            size_t i;
            char column[64];
            if (m->auth_serial != s->db->auth_serial || m->resolution_serial != s->db->resolution_serial)
                return db_fail(s->db, DB_STATE, m->offset, "graph read context changed; prepare again");
            status = db_graph_spec_get(s->db, m->graph, &spec);
            if (status != DB_OK) return status;
            for (i = 0; i < spec->vertices && strcmp(spec->vertex[i].label, m->src_label); i++) {}
            if (i == spec->vertices || strcmp(spec->vertex[i].table, m->edge.src_table) ||
                strcmp(spec->vertex[i].id, m->edge.src_id)) {
                db_free(s->db, spec);
                return db_fail(s->db, DB_STATE, m->offset, "property graph mapping changed; prepare again");
            }
            db_free(s->db, spec);
            for (i = 0; i < m->field_count; i++) {
                status = db_graph_property_column(s->db, m->graph, 0, m->src_label, m->fields[i].name,
                                                  m->edge.src_id, column);
                if (status != DB_OK) return status;
                if (strcmp(column, m->fields[i].column))
                    return db_fail(s->db, DB_STATE, m->offset, "property graph mapping changed; prepare again");
            }
            continue;
        }
        status = db_graph_edge_get(s->db, m->graph, m->src_label, m->edge_label, m->dst_label, &now);
        if (status != DB_OK) return status;
        /* Even a formerly unrestricted scan is stale when policies
         * are added. Enabled roles and membership affect the policies
         * compiled into all three backing scans. */
        if (m->auth_serial != s->db->auth_serial || m->resolution_serial != s->db->resolution_serial)
            return db_fail(s->db, DB_STATE, m->offset, "graph read context changed; prepare again");
        was = &m->edge;
        if (strcmp(now.src_table, was->src_table) || strcmp(now.src_id, was->src_id) ||
            strcmp(now.edge_table, was->edge_table) || strcmp(now.edge_id, was->edge_id) ||
            strcmp(now.edge_src, was->edge_src) || strcmp(now.edge_dst, was->edge_dst) ||
            strcmp(now.dst_table, was->dst_table) || strcmp(now.dst_id, was->dst_id))
            return db_fail(s->db, DB_STATE, m->offset, "property graph mapping changed; prepare again");
        if (m->field_count) {
            labels[0] = m->src_label; labels[1] = m->edge_label; labels[2] = m->dst_label;
            status = db_graph_bind_fields(s->db, m->graph, labels, &now, m->fields, m->field_count, 1);
            if (status != DB_OK) return status;
        }
    }
    return DB_OK;
}
