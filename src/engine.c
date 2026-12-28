/* The engines behind the planner, as one registry: what each serves, which
 * operators it answers, and what it costs in the shared cost units
 * (cost_row: one row read by a scan; cost_probe: one index probe). The
 * dsadb_engines view shows it; the planner's cost-based choices read the
 * same functions, so a tuned setting moves every choice that uses it.
 *
 * This is the first layer of the operator IR: engines report costs in one
 * currency. Choices made by costs so far: a join into a derived table or a
 * history, read by key per row before it or whole once (db.c). */
#include "internal.h"

static const db_engine_t engines[] = {
    {"row scan", "relational", "a table or derived table read whole", "rows * cost_row", 1},
    {"primary key", "relational", "= and IN on the key, key ranges, key order",
     "cost_probe + matches * cost_row", 1},
    {"btree index", "relational", "=, IN, ranges and order on its columns", "cost_probe + matches * cost_row", 1},
    {"hash index", "relational", "= and IN on its columns", "cost_probe + matches * cost_row", 1},
    {"column copy", "analytics",
     "COUNT, SUM, MIN, MAX, AVG and GROUP BY over one table, comparisons joined by AND",
     "rows * cost_column_row a query; a build, rows * cost_column_build, when the queries it is expected to "
     "answer save more", 1},
    {"keyed join", "relational, history",
     "a join into a derived table, view or history, by key per row before it",
     "rows before * arms * cost_probe, against rows of the arms * cost_row whole", 1},
    {"text index", "full text", "@@ over to_tsvector, ranking", "cost_probe per term + postings * cost_row",
#ifdef DSADB_OMIT_FTS
     0
#else
     1
#endif
    },
    {"r-tree", "spatial", "ST_Within, ST_Intersects, ST_DWithin, ST_Contains and the other relations",
     "cost_probe * log(rows) + candidates * cost_row",
#ifdef DSADB_OMIT_SPATIAL
     0
#else
     1
#endif
    },
    {"hybrid search", "search", "range, text and point candidates intersected before vector ranking",
     "the smallest complete candidate list * cost_row", 1},
    {"interval tree", "temporal", "a period CONTAINS, OVERLAPS or EQUALS a point or a period",
     "cost_probe * log(rows) + matches * cost_row",
#ifdef DSADB_OMIT_PERIOD
     0
#else
     1
#endif
    },
    {"exact vector scan", "vector", "ORDER BY a distance LIMIT k, exact", "rows * dimensions",
#ifdef DSADB_OMIT_VECTOR
     0
#else
     1
#endif
    },
    {"hnsw graph", "vector",
     "ORDER BY a distance LIMIT k through an hnsw index (ivfflat's declarations get the same graph): approximate, "
     "its candidates' distances exact",
     "max(hnsw_ef_search, k / share) * (16 * cost_distance + cost_index_row)",
#ifdef DSADB_OMIT_VECTOR
     0
#else
     1
#endif
    },
    {"vector signatures", "vector",
     "the C library's native candidates (db_vector_knn_build): k nearest by signatures, then exact distances "
     "on the candidates",
     "candidates * dimensions",
#ifdef DSADB_OMIT_VECTOR
     0
#else
     1
#endif
    },
    {"graph csr", "graph", "MATCH ANY over integer keys: a breadth-first search over the visible edges",
     "edges * cost_row once + visited states",
#ifdef DSADB_OMIT_NATIVE_GRAPH
     0
#else
     1
#endif
    },
    {"recursive query", "graph", "GRAPH_TABLE and GQL patterns, quantified paths", "per step: a join of the frontier",
     1},
    {"documents", "documents", "MongoDB shell calls, compiled into SQL over the engines above",
     "the compiled statement's", 1},
    {"wide column", "wide column", "CQL statements: partitions by their key's index, rows in token and "
     "clustering order, upserts, counters and collections, compiled into SQL",
     "cost_probe per partition + its rows * cost_row", 1},
    {"key-value", "key-value", "db_kv_* calls: get, put, scans, TTLs, compare-and-exchange",
     "cost_probe per key",
#ifdef DSADB_OMIT_KV
     0
#else
     1
#endif
    },
};

const db_engine_t *db_engines(size_t *count)
{
    *count = sizeof(engines) / sizeof(engines[0]);
    return engines;
}

double db_cost_row(const db_t *db)
{
    return (double)db->settings[DB_SETTING_COST_ROW];
}

double db_cost_probe(const db_t *db)
{
    return (double)db->settings[DB_SETTING_COST_PROBE];
}

double db_cost_index_row(const db_t *db)
{
    return (double)db->settings[DB_SETTING_COST_INDEX_ROW];
}

double db_cost_distance(const db_t *db, size_t values)
{
    return (double)db->settings[DB_SETTING_COST_DISTANCE] +
           (double)values * (double)db->settings[DB_SETTING_COST_DISTANCE_VALUE];
}

/* A column copy's build against the queries it is expected to answer
 * (reuse, in sixteenths): each saves a row read per row, the build costs
 * cost_column_build per row. */
int db_cost_column_build(const db_t *db, unsigned reuse)
{
    double saved;
    saved = (double)reuse / 16.0 * (db_cost_row(db) - (double)db->settings[DB_SETTING_COST_COLUMN_ROW]);
    return saved >= (double)db->settings[DB_SETTING_COST_COLUMN_BUILD];
}

/* A keyed join's fill against one whole fill: the first cheaper. */
int db_cost_keyed_join(const db_t *db, double rows_before, double arms, double rows_whole)
{
    return rows_before * arms * db_cost_probe(db) <= rows_whole * db_cost_row(db);
}
