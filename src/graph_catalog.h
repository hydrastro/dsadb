#ifndef DSADB_GRAPH_CATALOG_H
#define DSADB_GRAPH_CATALOG_H

#include "internal.h"

/* A copy of one current definition. Relation names are exact identifiers
 * in public; callers must quote all names and qualify the relations. */
typedef struct db_named_graph {
    char vertex_table[64], vertex_id[64], edge_table[64], edge_id[64], edge_src[64], edge_dst[64];
} db_named_graph_t;

#define DB_GRAPH_MAPPINGS DB_GRAPH_DEFINITION_LIMIT
#define DB_GRAPH_PROPERTY_LIMIT 8

typedef struct db_graph_property {
    char name[64], column[64];
} db_graph_property_t;

typedef struct db_graph_properties {
    size_t count;
    db_graph_property_t items[DB_GRAPH_PROPERTY_LIMIT];
} db_graph_properties_t;

/* A requested property and, after bind, its exact backing column. The
 * slot is source vertex, edge, or destination vertex (in that order). */
typedef struct db_graph_field {
    const char *name;
    unsigned char slot;
    char column[64];
} db_graph_field_t;

typedef struct db_graph_vertex_def {
    char table[64], id[64], label[64];
    db_graph_properties_t *properties;
} db_graph_vertex_def_t;

typedef struct db_graph_edge_def {
    char table[64], id[64], src[64], dst[64], label[64];
    char src_table[64], src_id[64], dst_table[64], dst_id[64];
    db_graph_properties_t *properties;
} db_graph_edge_def_t;

typedef struct db_graph_spec {
    size_t vertices, edges;
    db_graph_vertex_def_t vertex[DB_GRAPH_MAPPINGS];
    db_graph_edge_def_t edge[DB_GRAPH_MAPPINGS];
} db_graph_spec_t;

typedef struct db_named_graph_edge {
    char src_table[64], src_id[64], edge_table[64], edge_id[64];
    char edge_src[64], edge_dst[64], dst_table[64], dst_id[64];
} db_named_graph_edge_t;

/* Exact labels in distinct vertex/edge namespaces. No borrowed pointers.
 * The caller still reads all relations with the ordinary SQL binder/RLS. */
db_status_t db_graph_edge_get(db_t *db, const char *graph, const char *source_label,
                              const char *edge_label, const char *destination_label,
                              db_named_graph_edge_t *out);

/* Bind/revalidate only projected properties (the ordinary generated join
 * checks grants and policies again under the invoking SQL identity). */
/* The column backing a member's property: one it declares, or its key
 * (named as its column). */
db_status_t db_graph_property_column(db_t *db, const char *graph, int edge, const char *label,
                                     const char *property, const char *key, char *column);
/* The properties a member's label declares, by name (its key only when
 * declared). */
db_status_t db_graph_label_properties(db_t *db, const char *graph, int edge, const char *label,
                                      db_graph_properties_t *out);
db_status_t db_graph_bind_fields(db_t *db, const char *graph, const char *const *labels,
                                 const db_named_graph_edge_t *edge, db_graph_field_t *fields,
                                 size_t count, int recheck);

/* Resolves and rechecks all mapped key SELECT columns, not row policies.
 * The caller still reads the projection through ordinary session SQL. */
db_status_t db_graph_definition_get(db_t *db, const char *name, db_named_graph_t *out);
/* The database's only property graph's name (64 bytes), or an error. */
db_status_t db_graph_only(db_t *db, char *name);
/* The labels, tables and keys of a graph; the caller frees it. */
db_status_t db_graph_spec_get(db_t *db, const char *name, db_graph_spec_t **out);
db_status_t db_property_graph(db_stmt_t *s);
db_status_t db_graph_dependency(db_stmt_t *s);
db_status_t db_graph_dump(db_t *db, db_dump_writer_t write, void *user);

/* GQL graph types (graph_types.c): node and edge types of one label
 * each, with their properties' SQL types. */
typedef struct db_graph_type_property {
    char name[64];
    char type[96];
    int not_null;
} db_graph_type_property_t;

typedef struct db_graph_element_type {
    int edge;
    char label[64];
    char source[64], destination[64]; /* An edge type's ends: their node types' labels. */
    size_t properties;
    db_graph_type_property_t property[DB_GRAPH_PROPERTY_LIMIT];
} db_graph_element_type_t;

typedef struct db_graph_type {
    size_t count;
    db_graph_element_type_t element[2 * DB_GRAPH_MAPPINGS];
} db_graph_type_t;

/* A graph type specification, {element type, ...}; errors at base. */
db_status_t db_graph_type_parse(db_t *db, const char *text, size_t size, size_t base, db_graph_type_t *out);
/* A named graph type (42704 when there is none). */
db_status_t db_graph_type_get(db_t *db, const char *name, db_graph_type_t *out);
/* The type of a property graph: its labels, properties and their types. */
db_status_t db_graph_type_of(db_t *db, const char *graph, db_graph_type_t *out);
/* The canonical text of a type, {...}. */
void db_graph_type_text(const db_graph_type_t *t, db_sql_text_t *b);
/* The SQL statements making graph `graph` of type t, each ending "; ". */
db_status_t db_graph_type_make(db_t *db, const char *graph, const db_graph_type_t *t, db_sql_text_t *b);
#endif
