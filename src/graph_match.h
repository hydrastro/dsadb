#ifndef DSADB_GRAPH_MATCH_H
#define DSADB_GRAPH_MATCH_H

#include "graph_catalog.h"

/* A one-hop GRAPH_TABLE's exact prepared catalog binding. Owned by its
 * statement's arena. Revalidate mapping and invoking rights before use. */
typedef struct db_graph_match {
    struct db_graph_match *next;
    const char *graph, *src_label, *edge_label, *dst_label;
    db_named_graph_edge_t edge;
    size_t offset, field_count;
    db_graph_field_t *fields;
    unsigned long auth_serial, resolution_serial; /* RLS is compiled for this context. */
} db_graph_match_t;

db_status_t db_graph_check_matches(db_stmt_t *s);
#endif
