#ifndef DSADB_GRAPH_PROJECTION_H
#define DSADB_GRAPH_PROJECTION_H

/* Internal to the optional adapters. IDs are the first field for sorting. */
#include "internal.h"

typedef struct db_graph_edge {
    long id, src, dst;
} db_graph_edge_t;

typedef struct db_graph_weighted_edge {
    db_graph_edge_t edge;
    long weight; /* -1 means NULL, -2 means a negative input */
} db_graph_weighted_edge_t;

typedef struct db_graph_projection {
    db_t *db;
    ds_vec_t ids, edges;
    long first;
    int dense, mapped;
    ds_rh_map_t map;
} db_graph_projection_t;

/* Release with db_graph_projection_destroy even when the read fails. */
db_status_t db_graph_projection_read(db_graph_projection_t *p, db_stmt_t *s, int weighted, size_t max_rows);
db_status_t db_graph_projection_select(db_graph_projection_t *p, db_stmt_t *s, int weighted, size_t max_rows,
                                       const db_graph_closures_t *closures);
db_status_t db_graph_projection_check_ids(db_t *db, const long *ids, size_t n);
db_status_t db_graph_projection_filter(db_graph_projection_t *p, const db_graph_closures_t *closures);
void db_graph_projection_release_map(db_graph_projection_t *p);
size_t db_graph_projection_vertex(db_graph_projection_t *p, long id);
int db_graph_projection_endpoints(db_graph_projection_t *p, size_t i, size_t *a, size_t *b);
/* Mandatory workspace takes precedence over the optional sparse ID map. */
void *db_graph_projection_calloc(db_graph_projection_t *p, size_t count, size_t size);
void db_graph_projection_release_edges(db_graph_projection_t *p);
void db_graph_projection_destroy(db_graph_projection_t *p);
#endif
