/* Statistics (ANALYZE, pg_stats) and the order of a query's joins.
 *
 * ANALYZE reads a sample of a table's rows: all of them up to 300 times
 * default_statistics_target, a reservoir of that many past it (Vitter's
 * algorithm R, drawn the same way each time). Per column it keeps what
 * PostgreSQL keeps: the fraction of NULLs, the average width, the number
 * of distinct values (exact when every row was read; past that, Haas and
 * Stokes's Duj1 estimate from the values the sample met once), the most
 * common values with their frequencies, an equi-depth histogram of the
 * others, and the correlation between their order and the rows' order.
 * pg_stats shows them. The planner analyzes a table of 1,000 rows or more
 * itself when it has no statistics, or when its committed changes since
 * outnumber a tenth of its rows and 50 (PostgreSQL's autovacuum analyze
 * thresholds), or when its columns changed.
 *
 * A SELECT whose FROM is two to join_collapse_limit base tables joined by
 * inner and comma joins (no LATERAL, USING, NATURAL, derived table, LIMIT
 * or TABLESAMPLE), then any LEFT JOINs (which keep their place after them,
 * their input the same rows whatever the order before), takes its tables
 * in the order that costs least, as the
 * executor runs joins: left deep, each table probed by a key of the ones
 * before it (its primary key or an index, else a hash table built once),
 * or scanned for each row of them without one. The estimates: each table's
 * rows (exact: they are in memory), the selectivity of its own conditions
 * (most common values and histogram, else PostgreSQL's defaults), and of
 * each equality between two tables, 1 / the larger number of distinct
 * values. A dynamic program over the subsets of tables finds the order
 * (Selinger et al., System R) up to 12 tables, a greedy choice past that.
 * The order changes only when its cost is under half the written order's
 * and that is at least 10,000 row operations: small queries keep theirs.
 * The conditions of the ON clauses go to the first join where all their
 * tables are; SELECT * still lists the columns in the written order. */
#include "internal.h"
#include "jsonb.h"

#include <stdio.h>

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define AUTO_MIN_ROWS 1000.0
#define REORDER_MIN_COST 10000.0
#define DP_ITEMS 12
#define MAX_ITEMS 32
#define MAX_CONJUNCTS 128
#define DEFAULT_EQ 0.005
#define DEFAULT_INEQ (1.0 / 3.0)
#define DEFAULT_OTHER 0.25
#define DEFAULT_DISTINCT 200.0
/* Costs, in row operations. */
#define COST_PROBE 1.0
#define COST_BUILD 1.5
#define COST_PAIR 0.5
#define COST_ROW 0.05
#define COST_FETCH 1.0                 /* A row a probe reads past the first, as a scan's row. */
#define COST_SEEK 0.5                  /* A comparison of a search through an ordered index. */
#define MAX_KEYS 16

/* ---- statistics -------------------------------------------------------- */

static unsigned long changes_of(const db_table_t *t)
{
    return t->stat_inserted + t->stat_updated + t->stat_deleted;
}

static double live_rows(const db_table_t *t)
{
    return (double)(ds_vec_size(&t->rows) - t->holes);
}

static int analyzable(const db_table_t *t)
{
    return t && !t->info && !t->view_text && !t->sequence && !t->disk && !t->detached && !db_is_schema(t) &&
           !db_is_function(t) && !db_is_trigger(t) && !db_is_domain(t) && !db_is_assertion(t) && !db_is_module(t);
}

static void free_column(db_t *db, db_column_stats_t *c)
{
    size_t i;
    for (i = 0; i < c->mcv_count; i++) db_value_release(db, &c->mcv[i]);
    for (i = 0; i < c->bounds; i++) db_value_release(db, &c->histogram[i]);
    db_free(db, c->mcv);
    db_free(db, c->mcv_freq);
    db_free(db, c->histogram);
}

static void free_stats(db_t *db, db_table_stats_t *st)
{
    size_t i;
    if (!st) return;
    for (i = 0; st->columns && i < st->width; i++) free_column(db, &st->columns[i]);
    db_free(db, st->columns);
    db_free(db, st);
}

void db_stats_free(db_t *db, db_table_t *t)
{
    free_stats(db, t->stats);
    t->stats = NULL;
}

/* Statistics made for the table's columns as they are now. */
static int valid(const db_table_t *t)
{
    size_t i;
    if (!t->stats || t->stats->width != ds_vec_size(&t->columns)) return 0;
    for (i = 0; i < t->stats->width; i++)
        if (t->stats->columns[i].type != (int)((db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, i))->type)
            return 0;
    return 1;
}

static int fresh(const db_table_t *t)
{
    return valid(t) && (double)(changes_of(t) - t->stats->changes) <= 0.1 * t->stats->rows + 50.0;
}

typedef struct sample_row {
    const db_value_t *row;
    size_t position;
} sample_row_t;

typedef struct cell {
    const db_value_t *value;
    size_t ordinal;
} cell_t;

typedef struct run {
    size_t start, count;
    int common;
} run_t;

static int compare_positions(const void *a, const void *b)
{
    size_t x, y;
    x = ((const sample_row_t *)a)->position;
    y = ((const sample_row_t *)b)->position;
    return x < y ? -1 : x > y;
}

static int compare_cells(const void *a, const void *b)
{
    const cell_t *x, *y;
    int c;
    x = (const cell_t *)a;
    y = (const cell_t *)b;
    c = db_compare_values(x->value, y->value);
    if (c) return c < 0 ? -1 : 1;
    return x->ordinal < y->ordinal ? -1 : x->ordinal > y->ordinal;
}

static int compare_starts(const void *a, const void *b)
{
    size_t x, y;
    x = ((const run_t *)a)->start;
    y = ((const run_t *)b)->start;
    return x < y ? -1 : x > y;
}

/* Most common first; equal counts in value order. */
static int compare_runs(const void *a, const void *b)
{
    const run_t *x, *y;
    x = (const run_t *)a;
    y = (const run_t *)b;
    if (x->count != y->count) return x->count > y->count ? -1 : 1;
    return x->start < y->start ? -1 : x->start > y->start;
}

static unsigned long next_random(unsigned long *state)
{
    unsigned long x;
    x = *state;
    x ^= (x << 13) & 0xffffffffUL;
    x ^= x >> 17;
    x ^= (x << 5) & 0xffffffffUL;
    *state = x & 0xffffffffUL;
    return *state;
}

/* Bytes a value takes, as PostgreSQL counts avg_width. */
static double value_width(const db_value_t *v)
{
    switch (v->type) {
    case DB_BOOLEAN: return 1;
    case DB_INTEGER: case DB_DATE: return 4;
    case DB_TEXT: case DB_BINARY: case DB_JSONB: case DB_RECORD: return (double)v->u.basic.text.size + 1;
    case DB_DECIMAL: return 12;
    case DB_TIME_TZ: return 12;
    case DB_INTERVAL_YM: case DB_INTERVAL_DT: return 16;
    default: return db_is_collection(v->type) ? (double)v->u.basic.text.size + 1 : 8;
    }
}

static db_status_t keep_value(db_t *db, const db_value_t *v, db_value_t *out)
{
    char *copy;
    *out = *v;
    if (!db_is_string(v->type)) return DB_OK;
    copy = db_copy(db, v->u.basic.text.data, v->u.basic.text.size);
    if (!copy) {
        db_value_clear(out);
        return db_alloc_error(db);
    }
    out->u.basic.text.data = copy;
    return DB_OK;
}

static db_status_t column_stats(db_t *db, const db_table_t *t, size_t c, const sample_row_t *sample, size_t n,
                                double live, size_t target, cell_t *cells, run_t *runs, db_column_stats_t *out)
{
    const db_column_t *column;
    size_t m, nulls, i, j, count, singles, common, rest, bounds, k;
    double width, total, mx, my, sxy, sxx, syy, threshold;
    int all;
    db_status_t status;
    column = (const db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, c);
    memset(out, 0, sizeof(*out));
    out->type = (int)column->type;
    out->distinct = -1;
    if (!n) return DB_OK;
    m = nulls = 0;
    width = 0;
    for (i = 0; i < n; i++) {
        const db_value_t *v;
        v = &sample[i].row[c];
        if (v->type == DB_NULL) {
            nulls++;
            continue;
        }
        width += value_width(v);
        cells[m].value = v;
        cells[m].ordinal = i;
        m++;
    }
    out->null_frac = (double)nulls / (double)n;
    out->width = m ? width / (double)m : 0;
    if (!m) {
        out->distinct = 0;
        return DB_OK;
    }
    if (db_is_collection(column->type)) return DB_OK;
    if (cells[0].value->type == DB_TEXT) out->tag = cells[0].value->zone;
    qsort(cells, m, sizeof(*cells), compare_cells);
    count = singles = 0;
    for (i = 0; i < m; i = j) {
        for (j = i + 1; j < m && !db_compare_values(cells[i].value, cells[j].value); j++) continue;
        runs[count].start = i;
        runs[count].count = j - i;
        runs[count].common = 0;
        if (j - i == 1) singles++;
        count++;
    }
    /* Distinct values: those of the sample when it is every row; past
     * that, Duj1: n d / (n - f1 + f1 n / N). */
    all = (double)n >= live;
    total = live * (1.0 - out->null_frac);
    if (all || !singles) out->distinct = (double)count;
    else if (singles == m) out->distinct = total;
    else {
        out->distinct = (double)m * (double)count /
                        ((double)(m - singles) + (double)singles * (double)m / total);
        if (out->distinct < (double)count) out->distinct = (double)count;
        if (out->distinct > total) out->distinct = total;
    }
    /* The most common values: every value when they all fit and the
     * sample saw each more than once (or read every row); else those at
     * least 1.25 times as common as the average, and twice. */
    qsort(runs, count, sizeof(*runs), compare_runs);
    threshold = 1.25 * (double)m / (double)count;
    if (threshold < 2) threshold = 2;
    common = 0;
    for (i = 0; i < count && common < target; i++) {
        if (!((all || !singles) && count <= target) && (double)runs[i].count < threshold) break;
        runs[i].common = 1;
        common++;
    }
    if (common) {
        out->mcv = (db_value_t *)db_calloc(db, common, sizeof(db_value_t));
        out->mcv_freq = (double *)db_calloc(db, common, sizeof(double));
        if (!out->mcv || !out->mcv_freq) return db_alloc_error(db);
        for (i = 0; i < common; i++) {
            status = keep_value(db, cells[runs[i].start].value, &out->mcv[i]);
            if (status != DB_OK) return status;
            out->mcv_freq[i] = (double)runs[i].count / (double)n;
            out->mcv_count++;
        }
    }
    /* The others, in value order, into equi-depth buckets. */
    rest = 0;
    for (i = 0; i < count; i++)
        if (!runs[i].common) runs[rest++] = runs[i];
    if (rest >= 2) {
        size_t values, seen;
        /* Value order: the runs' starts. */
        qsort(runs, rest, sizeof(*runs), compare_starts);
        values = 0;
        for (i = 0; i < rest; i++) values += runs[i].count;
        bounds = target + 1 < rest ? target + 1 : rest;
        out->histogram = (db_value_t *)db_calloc(db, bounds, sizeof(db_value_t));
        if (!out->histogram) return db_alloc_error(db);
        i = seen = 0;
        for (k = 0; k < bounds; k++) {
            size_t want;
            want = (size_t)((double)k * (double)(values - 1) / (double)(bounds - 1) + 0.5);
            while (i + 1 < rest && seen + runs[i].count <= want) {
                seen += runs[i].count;
                i++;
            }
            status = keep_value(db, cells[runs[i].start].value, &out->histogram[k]);
            if (status != DB_OK) return status;
            out->bounds++;
        }
    }
    /* Correlation between value order (cells' ranks) and physical order. */
    if (m >= 2) {
        mx = my = 0;
        for (i = 0; i < m; i++) {
            mx += (double)cells[i].ordinal;
            my += (double)i;
        }
        mx /= (double)m;
        my /= (double)m;
        sxy = sxx = syy = 0;
        for (i = 0; i < m; i++) {
            double dx, dy;
            dx = (double)cells[i].ordinal - mx;
            dy = (double)i - my;
            sxy += dx * dy;
            sxx += dx * dx;
            syy += dy * dy;
        }
        out->correlation = sxx > 0 && syy > 0 ? sxy / sqrt(sxx * syy) : 0;
        out->correlated = 1;
    }
    return DB_OK;
}

db_status_t db_analyze_table(db_t *db, db_table_t *t, int automatic)
{
    db_table_stats_t *st;
    sample_row_t *sample;
    cell_t *cells;
    run_t *runs;
    size_t target, room, n, seen, i, width, c;
    unsigned long seed;
    db_status_t status;
    if (!analyzable(t)) return DB_OK;
    target = (size_t)db->settings[DB_SETTING_STATISTICS_TARGET];
    room = 300 * target;
    width = ds_vec_size(&t->columns);
    n = (size_t)live_rows(t);
    if (n > room) n = room;
    sample = (sample_row_t *)db_alloc(db, (n ? n : 1) * sizeof(*sample));
    cells = (cell_t *)db_alloc(db, (n ? n : 1) * sizeof(*cells));
    runs = (run_t *)db_alloc(db, (n ? n : 1) * sizeof(*runs));
    st = (db_table_stats_t *)db_calloc(db, 1, sizeof(*st));
    if (st) st->columns = (db_column_stats_t *)db_calloc(db, width ? width : 1, sizeof(db_column_stats_t));
    if (!sample || !cells || !runs || !st || !st->columns) {
        db_free(db, sample);
        db_free(db, cells);
        db_free(db, runs);
        free_stats(db, st);
        return db_alloc_error(db);
    }
    /* Algorithm R: the first rows, then each later one in place of a
     * random one with probability room / its number. */
    n = seen = 0;
    seed = 0x2545F491UL;
    for (i = 0; i < ds_vec_size(&t->rows); i++) {
        if (!db_slot(t, i)->stored) continue;
        if (n < room) {
            sample[n].row = NULL;
            sample[n].position = i;
            n++;
        } else {
            size_t slot;
            slot = (size_t)(next_random(&seed) % (unsigned long)(seen + 1));
            if (slot < room) sample[slot].position = i;
        }
        seen++;
    }
    if (seen > room) qsort(sample, n, sizeof(*sample), compare_positions);
    /* The sample's rows, evicted ones brought back (evict.c). */
    for (i = 0; i < n; i++) sample[i].row = db_row_get(db, t, db_slot(t, sample[i].position));
    if (db->row_fault != DB_OK) {
        db_free(db, sample);
        db_free(db, cells);
        db_free(db, runs);
        free_stats(db, st);
        return db_row_fault_check(db);
    }
    st->rows = (double)seen;
    st->changes = changes_of(t);
    st->width = width;
    st->sampled = (unsigned long)n;
    st->automatic = automatic;
    status = DB_OK;
    for (c = 0; c < width && status == DB_OK; c++)
        status = column_stats(db, t, c, sample, n, (double)seen, target, cells, runs, &st->columns[c]);
    db_free(db, sample);
    db_free(db, cells);
    db_free(db, runs);
    if (status != DB_OK) {
        free_stats(db, st);
        return status;
    }
    db_stats_free(db, t);
    t->stats = st;
    db_stat_analyzed(db, t, automatic);
    return DB_OK;
}

/* ANALYZE [table, ...]: the tables named, or every table the user sees. */
db_status_t db_analyze(db_t *db, char **names, size_t count)
{
    size_t i, cursor;
    const void *key;
    void *entry;
    db_status_t status;
    for (i = 0; i < count; i++) {
        db_table_t **found;
        const char *name;
        name = names[i];
        found = (db_table_t **)ds_rh_map_get(&db->catalog, &name);
        if (!found) return db_fail(db, DB_NOT_FOUND, 0, "unknown table");
        status = db_analyze_table(db, *found, 0);
        if (status != DB_OK) return status;
    }
    if (count) return DB_OK;
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &entry)) {
        db_table_t *t;
        t = *(db_table_t **)entry;
        if (!analyzable(t) || !db_auth_visible(db, t) || t->name[0] == '.' || db_history_name(t->name)) continue;
        status = db_analyze_table(db, t, 0);
        if (status != DB_OK) return status;
    }
    return DB_OK;
}

/* The statistics the planner reads: kept ones while fresh; past that,
 * made again for tables of AUTO_MIN_ROWS or more. NULL without. */
const db_table_stats_t *db_table_statistics(db_t *db, db_table_t *t)
{
    if (!analyzable(t)) return NULL;
    if (fresh(t)) return t->stats;
    if (live_rows(t) >= AUTO_MIN_ROWS) {
        if (db_analyze_table(db, t, 1) == DB_OK) return t->stats;
        db_clear_error(db);
    }
    return valid(t) ? t->stats : NULL;
}

/* A value's hash for the sketches (approx_count_distinct): the 32 bits of
 * db_tuple_hash, which equal values share (1 and 1.0 too), mixed by
 * MurmurHash3's finalizer, as HyperLogLog needs every bit random. */
unsigned long db_sketch_hash(const db_value_t *value)
{
    unsigned long h;
    h = db_tuple_hash(value, 1);
    h = (h ^ ((h >> 16) >> 16)) & 0xffffffffUL;
    h ^= h >> 16;
    h = (h * 0x85ebca6bUL) & 0xffffffffUL;
    h ^= h >> 13;
    h = (h * 0xc2b2ae35UL) & 0xffffffffUL;
    h ^= h >> 16;
    return h;
}

/* ---- pg_stats ---------------------------------------------------------- */

typedef struct text_out {
    char *data;
    size_t used, room;
    int failed;
} text_out_t;

static void put(db_t *db, text_out_t *b, const char *s, size_t n)
{
    if (b->failed) return;
    if (b->used + n + 1 > b->room) {
        size_t room;
        char *grown;
        room = b->room ? b->room : 256;
        while (room < b->used + n + 1) room *= 2;
        grown = (char *)db_alloc(db, room);
        if (!grown) {
            b->failed = 1;
            return;
        }
        if (b->used) memcpy(grown, b->data, b->used);
        db_free(db, b->data);
        b->data = grown;
        b->room = room;
    }
    memcpy(b->data + b->used, s, n);
    b->used += n;
    b->data[b->used] = '\0';
}

/* An array literal's element: quoted when PostgreSQL would quote it. */
static void put_element(db_t *db, text_out_t *b, const db_value_t *v)
{
    char buffer[DB_VALUE_TEXT];
    db_text_t text;
    size_t i;
    int quote;
    if (v->type == DB_BOOLEAN) {
        put(db, b, v->u.basic.integer ? "t" : "f", 1);
        return;
    }
    if (v->type == DB_BINARY) {
        static const char digits[] = "0123456789abcdef";
        put(db, b, "\"\\\\x", 4);
        for (i = 0; i < v->u.basic.text.size; i++) {
            char pair[2];
            pair[0] = digits[((const unsigned char *)v->u.basic.text.data)[i] >> 4];
            pair[1] = digits[((const unsigned char *)v->u.basic.text.data)[i] & 15];
            put(db, b, pair, 2);
        }
        put(db, b, "\"", 1);
        return;
    }
    if (v->type == DB_JSONB || v->type == DB_RECORD) {
        /* A document or a composite value as its text, quoted as an
         * element. */
        char *json;
        size_t n;
        n = v->type == DB_RECORD ? db_record_pg_text(&v->u.basic.text, NULL, 0) :
            db_jsonb_value_text(v, DB_JSONB_TEXT_SQL, NULL, 0);
        json = (char *)db_alloc(db, n + 1);
        if (!json) return;
        if (v->type == DB_RECORD) (void)db_record_pg_text(&v->u.basic.text, json, n);
        else (void)db_jsonb_value_text(v, DB_JSONB_TEXT_SQL, json, n);
        put(db, b, "\"", 1);
        for (i = 0; i < n; i++) {
            if (json[i] == '"' || json[i] == '\\') put(db, b, "\\", 1);
            put(db, b, json + i, 1);
        }
        put(db, b, "\"", 1);
        db_free(db, json);
        return;
    }
    text = db_text_form(v, buffer);
    quote = !text.size || (text.size == 4 && !memcmp(text.data, "NULL", 4));
    for (i = 0; i < text.size && !quote; i++)
        quote = strchr(",{}\"\\ \t\n\r", text.data[i]) != NULL;
    if (!quote) {
        put(db, b, text.data, text.size);
        return;
    }
    put(db, b, "\"", 1);
    for (i = 0; i < text.size; i++) {
        if (text.data[i] == '"' || text.data[i] == '\\') put(db, b, "\\", 1);
        put(db, b, text.data + i, 1);
    }
    put(db, b, "\"", 1);
}

static db_value_t text_cell(const char *s)
{
    db_value_t v;
    db_value_clear(&v);
    if (!s) return v;
    v.type = DB_TEXT;
    v.u.basic.text.data = s;
    v.u.basic.text.size = strlen(s);
    return v;
}

static db_value_t real_cell(double d)
{
    db_value_t v;
    db_value_clear(&v);
    v.type = DB_DOUBLE;
    v.u.real = d;
    return v;
}

/* pg_stats: a row for each column of each analyzed table. */
db_status_t db_stats_rows(db_t *db, db_table_t *view)
{
    size_t cursor, c, i, n;
    const void *key;
    void *entry;
    db_value_t v[14];
    char schema[64];
    text_out_t mcv, freqs, bounds;
    db_status_t status;
    status = DB_OK;
    memset(&mcv, 0, sizeof(mcv));
    memset(&freqs, 0, sizeof(freqs));
    memset(&bounds, 0, sizeof(bounds));
    cursor = 0;
    while (status == DB_OK && ds_rh_map_next(&db->catalog, &cursor, &key, &entry)) {
        db_table_t *t;
        const db_table_stats_t *st;
        t = *(db_table_t **)entry;
        if (!analyzable(t) || !valid(t) || !t->stats->sampled || !db_auth_visible(db, t)) continue;
        st = t->stats;
        n = db_schema_length(t->name);
        if (n && n < sizeof(schema)) {
            memcpy(schema, t->name, n);
            schema[n] = '\0';
        } else strcpy(schema, "public");
        for (c = 0; c < st->width && status == DB_OK; c++) {
            const db_column_stats_t *cs;
            double distinct;
            cs = &st->columns[c];
            for (i = 0; i < 14; i++) db_value_clear(&v[i]);
            v[0] = text_cell(schema);
            v[1] = text_cell(db_bare_name(t->name));
            v[2] = text_cell(((db_column_t *)ds_vec_at(&t->columns, c))->name);
            v[3].type = DB_BOOLEAN;
            v[4] = real_cell(cs->null_frac);
            v[5].type = DB_INTEGER;
            v[5].u.basic.integer = (long)(cs->width + 0.5);
            /* n_distinct as PostgreSQL keeps it: a negative fraction of the
             * rows when it seems to grow with them (over a tenth). */
            distinct = cs->distinct;
            if (distinct >= 0 && st->rows > 0 && distinct > 0.1 * st->rows) distinct = -distinct / st->rows;
            if (distinct < -1) distinct = -1;
            if (cs->distinct >= 0) v[6] = real_cell(distinct);
            mcv.used = freqs.used = bounds.used = 0;
            if (cs->mcv_count) {
                put(db, &mcv, "{", 1);
                put(db, &freqs, "{", 1);
                for (i = 0; i < cs->mcv_count; i++) {
                    char number[48];
                    if (i) {
                        put(db, &mcv, ",", 1);
                        put(db, &freqs, ",", 1);
                    }
                    put_element(db, &mcv, &cs->mcv[i]);
                    put(db, &freqs, number, db_format_double(cs->mcv_freq[i], number));
                }
                put(db, &mcv, "}", 1);
                put(db, &freqs, "}", 1);
            }
            if (cs->bounds) {
                put(db, &bounds, "{", 1);
                for (i = 0; i < cs->bounds; i++) {
                    if (i) put(db, &bounds, ",", 1);
                    put_element(db, &bounds, &cs->histogram[i]);
                }
                put(db, &bounds, "}", 1);
            }
            if (mcv.failed || freqs.failed || bounds.failed) {
                status = db_alloc_error(db);
                break;
            }
            if (cs->mcv_count) {
                v[7] = text_cell(mcv.data);
                v[8] = text_cell(freqs.data);
            }
            if (cs->bounds) v[9] = text_cell(bounds.data);
            if (cs->correlated) v[10] = real_cell(cs->correlation);
            status = db_info_append(db, view, v);
        }
    }
    db_free(db, mcv.data);
    db_free(db, freqs.data);
    db_free(db, bounds.data);
    return status;
}

/* ---- selectivity ------------------------------------------------------- */

typedef struct item {
    char *name, *alias;
    db_table_t *table;
    const db_table_stats_t *stats;
    double rows, local, access;
} item_t;

typedef struct conjunct {
    db_expr_t *expr;
    unsigned long mask;
    int on;
    double selectivity;
    /* An equality of a column of one table to a column (or an expression)
     * of another: the join's key. */
    int key;
    size_t left_item, left_column, right_item, right_column;
} conjunct_t;

typedef struct reorder {
    db_stmt_t *s;
    db_t *db;
    size_t n, count;
    db_join_t *suffix;             /* The LEFT JOINs after the tables that move. */
    size_t suffix_n;
    int beyond;                    /* A condition read one of them. */
    item_t items[MAX_ITEMS];
    conjunct_t conj[MAX_CONJUNCTS];
} reorder_t;

static const db_column_stats_t *stats_of(const item_t *it, size_t column)
{
    if (!it->stats || column >= it->stats->width) return NULL;
    return &it->stats->columns[column];
}

static int find_column(const db_table_t *t, const char *name)
{
    size_t i;
    for (i = 0; i < ds_vec_size((ds_vec_t *)&t->columns); i++)
        if (!strcmp(((db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, i))->name, name)) return (int)i;
    return -1;
}

/* The table a column reference reads: 1, with it and its column; 0 when
 * none has it (an enclosing query's column); -1 when ambiguous, or a name
 * one of them qualifies without the column. */
static int resolve(const reorder_t *r, const db_expr_t *e, size_t *item, size_t *column)
{
    size_t i;
    int found, col;
    if (!e->name || e->period_part) return -1;
    found = 0;
    for (i = 0; i < r->n; i++) {
        if (e->qualifier && strcmp(e->qualifier, r->items[i].alias)) continue;
        col = find_column(r->items[i].table, e->name);
        if (col < 0) {
            if (e->qualifier) return -1;
            continue;
        }
        if (found) return -1;
        found = 1;
        *item = i;
        *column = (size_t)col;
    }
    if (!found && e->qualifier) {
        for (i = 0; i < r->n; i++)
            if (!strcmp(e->qualifier, r->items[i].name)) return -1;
        for (i = 0; i < r->suffix_n; i++)
            if (r->suffix[i].alias && !strcmp(e->qualifier, r->suffix[i].alias)) return 2;
    }
    return found;
}

/* The tables an expression reads, as bits; -1 when that cannot be told
 * (a subquery, an aggregate, an ambiguous name), or, strict, when a
 * column is none of theirs. */
static int expr_mask(const reorder_t *r, const db_expr_t *e, unsigned long *mask, int strict, int depth)
{
    const db_expr_t *arg;
    size_t item, column;
    int rc;
    if (!e) return 0;
    if (depth > 64 || e->op == OP_SUBQUERY || e->op == OP_AGG || e->op == OP_WINDOW || e->op == OP_STAR ||
        e->op == OP_GROUP || e->op == OP_ROW_ID)
        return -1;
    if (e->op == OP_COLUMN) {
        rc = resolve(r, e, &item, &column);
        if (rc < 0 || (!rc && strict)) return -1;
        if (rc == 2) ((reorder_t *)r)->beyond = 1;
        else if (rc) *mask |= 1UL << item;
        return 0;
    }
    for (arg = e->left; arg; arg = arg->next)
        if (expr_mask(r, arg, mask, strict, depth + 1) < 0) return -1;
    return e->right ? expr_mask(r, e->right, mask, strict, depth + 1) : 0;
}

static int column_of(const reorder_t *r, const db_expr_t *e, size_t *item, size_t *column)
{
    return e && e->op == OP_COLUMN && resolve(r, e, item, column) == 1;
}

/* A literal operand: 1 with its value. */
static int constant(const db_expr_t *e, db_value_t *out)
{
    if (!e) return 0;
    if (e->op == OP_LITERAL) {
        *out = e->value;
        return 1;
    }
    if (e->op == OP_NEG && e->left && e->left->op == OP_LITERAL && !e->left->next) {
        *out = e->left->value;
        if (out->type == DB_INTEGER) out->u.basic.integer = -out->u.basic.integer;
        else if (out->type == DB_DOUBLE) out->u.real = -out->u.real;
        else return 0;
        return 1;
    }
    return 0;
}

/* The constant as the column's values compare with it; 0 when they do not. */
static int comparable(db_t *db, const db_column_stats_t *cs, const db_value_t *in, db_value_t *out)
{
    int type;
    type = cs->type;
    *out = *in;
    if (in->type == DB_NULL) return 0;
    if (db_is_numeric(type) && db_is_numeric(in->type)) return 1;
    if (type == DB_TEXT && in->type == DB_TEXT) {
        out->zone = cs->tag;
        return 1;
    }
    if ((int)in->type == type && !db_is_collection(type)) return 1;
    if (in->type == DB_TEXT && (db_is_temporal(type) || db_is_numeric(type) || type == DB_BOOLEAN)) {
        if (db_untyped_value(db, in, type, out, 0) == DB_OK && !db_is_string(out->type)) return 1;
        db_clear_error(db);
    }
    return 0;
}

static double scalar(const db_value_t *v)
{
    if (db_is_numeric(v->type)) return db_to_double(v);
    if (db_is_temporal(v->type) || v->type == DB_TIME_TZ || v->type == DB_TIMESTAMP_TZ)
        return (double)v->u.temporal.day * 86400.0 + (double)v->u.temporal.second +
               (double)v->u.temporal.microsecond / 1e6;
    return 0;
}

static int interpolable(int type)
{
    return db_is_numeric(type) || db_is_temporal(type) || type == DB_TIME_TZ || type == DB_TIMESTAMP_TZ;
}

/* The fraction of the histogram's values below v; -1 without one. */
static double histogram_fraction(const db_column_stats_t *cs, const db_value_t *v)
{
    size_t lo, hi, mid, b;
    double within, x0, x1, x;
    b = cs->bounds;
    if (b < 2) return -1;
    if (db_compare_values(v, &cs->histogram[0]) <= 0) return 0;
    if (db_compare_values(v, &cs->histogram[b - 1]) > 0) return 1;
    lo = 0;
    hi = b - 1;
    while (hi - lo > 1) {
        mid = (lo + hi) / 2;
        if (db_compare_values(&cs->histogram[mid], v) < 0) lo = mid;
        else hi = mid;
    }
    within = 0.5;
    if (interpolable(cs->type) && interpolable(v->type)) {
        x0 = scalar(&cs->histogram[lo]);
        x1 = scalar(&cs->histogram[hi]);
        x = scalar(v);
        if (x1 > x0) within = (x - x0) / (x1 - x0);
        if (within < 0) within = 0;
        if (within > 1) within = 1;
    }
    return ((double)lo + within) / (double)(b - 1);
}

static double eq_selectivity(const db_column_stats_t *cs, const db_value_t *v)
{
    double common, rest, others;
    size_t i;
    if (!cs || cs->distinct < 0) return DEFAULT_EQ;
    if (cs->distinct <= 0) return 0;
    if (!v) return (1.0 - cs->null_frac) / cs->distinct;
    common = 0;
    for (i = 0; i < cs->mcv_count; i++) {
        if (!db_compare_values(v, &cs->mcv[i])) return cs->mcv_freq[i];
        common += cs->mcv_freq[i];
    }
    rest = 1.0 - cs->null_frac - common;
    others = cs->distinct - (double)cs->mcv_count;
    if (rest <= 0 || others < 1) return 0;
    return rest / others;
}

/* The fraction of the rows whose value is below v (or at it, inclusive). */
static double below(const db_column_stats_t *cs, const db_value_t *v, int inclusive)
{
    double common, under, rest, fraction;
    size_t i;
    int c;
    common = under = 0;
    for (i = 0; i < cs->mcv_count; i++) {
        common += cs->mcv_freq[i];
        c = db_compare_values(&cs->mcv[i], v);
        if (c < 0 || (inclusive && !c)) under += cs->mcv_freq[i];
    }
    rest = 1.0 - cs->null_frac - common;
    if (rest < 0) rest = 0;
    fraction = histogram_fraction(cs, v);
    if (fraction < 0) fraction = cs->mcv_count ? 0.5 : DEFAULT_INEQ;
    return under + rest * fraction;
}

static double clamp(double s)
{
    return s < 1e-9 ? 1e-9 : s > 1 ? 1 : s;
}

static double local_selectivity(reorder_t *r, size_t item, const db_expr_t *e, int depth);

/* Only the executor supplies a bound statement. Keep parameters out
 * of the expression tree shared by successive executions. */
static int filter_value(const db_stmt_t *bound, const db_expr_t *e, db_value_t *out)
{
    const db_parameter_t *p;
    if (!bound || !e || e->op != OP_PARAM) return constant(e, out);
    if (e->index >= ds_vec_size(&bound->parameters)) return 0;
    p = (const db_parameter_t *)ds_vec_at((ds_vec_t *)&bound->parameters, e->index);
    if (!p->bound) return 0;
    *out = p->value;
    return 1;
}

/* A column's measured share, for both the cost report and vector access.
 * The caller chooses the fallback when the statistics cannot say (-1).
 * An equality on an unbound parameter uses the average frequency. */
double db_column_share(db_t *db, const db_column_stats_t *cs, db_op_t op, const db_expr_t *value)
{
    return db_filter_share(db, cs, op, value, NULL);
}

double db_filter_share(db_t *db, const db_column_stats_t *cs, db_op_t op, const db_expr_t *value,
                       const db_stmt_t *bound)
{
    db_value_t literal, v, hi;
    double nonnull, share;
    if (!cs || cs->distinct < 0 || !value) return -1;
    if (!filter_value(bound, value, &literal)) {
        if (op == OP_EQ && (value->op == OP_PARAM || value->op == OP_OUTER || value->op == OP_VARIABLE))
            return eq_selectivity(cs, NULL);
        return -1;
    }
    if (literal.type == DB_NULL) return 0;
    if (!comparable(db, cs, &literal, &v)) return -1;
    nonnull = 1.0 - cs->null_frac;
    switch (op) {
    case OP_EQ: return eq_selectivity(cs, &v);
    case OP_NE: return nonnull - eq_selectivity(cs, &v);
    case OP_LT: return below(cs, &v, 0);
    case OP_LE: return below(cs, &v, 1);
    case OP_GT: share = nonnull - below(cs, &v, 1); break;
    case OP_GE: share = nonnull - below(cs, &v, 0); break;
    case OP_BETWEEN:
        if (!filter_value(bound, value->next, &literal)) return -1;
        if (literal.type == DB_NULL) return 0;
        if (!comparable(db, cs, &literal, &hi)) return -1;
        share = below(cs, &hi, 1) - below(cs, &v, 0);
        break;
    default: return -1;
    }
    return share > 0 ? share : 0;
}

/* column op constant, as the column's statistics say. */
static double comparison(reorder_t *r, size_t item, db_op_t op, const db_expr_t *a, const db_expr_t *b)
{
    const db_column_stats_t *cs;
    db_value_t literal;
    size_t it, column;
    double eq, share;
    if (!column_of(r, a, &it, &column)) {
        const db_expr_t *t;
        t = a;
        a = b;
        b = t;
        op = op == OP_LT ? OP_GT : op == OP_GT ? OP_LT : op == OP_LE ? OP_GE : op == OP_GE ? OP_LE : op;
        if (!column_of(r, a, &it, &column)) return op == OP_EQ ? DEFAULT_EQ : op == OP_NE ? 1 - DEFAULT_EQ :
                                                                                           DEFAULT_INEQ;
    }
    (void)item;
    cs = stats_of(&r->items[it], column);
    share = db_column_share(r->db, cs, op, b);
    if (share >= 0) return share;
    if (!constant(b, &literal)) {
        /* A parameter, or another column of the table. */
        if (b && b->op == OP_COLUMN) return op == OP_EQ ? DEFAULT_EQ : op == OP_NE ? 1 - DEFAULT_EQ : DEFAULT_INEQ;
        eq = eq_selectivity(cs, NULL);
        return op == OP_EQ ? eq : op == OP_NE ? 1 - eq : DEFAULT_INEQ;
    }
    if (literal.type == DB_NULL) return 1e-9;
    return op == OP_EQ ? DEFAULT_EQ : op == OP_NE ? 1 - DEFAULT_EQ : DEFAULT_INEQ;
}

static double local_selectivity(reorder_t *r, size_t item, const db_expr_t *e, int depth)
{
    const db_column_stats_t *cs;
    db_value_t low;
    size_t it, column;
    double a, b;
    if (!e || depth > 32) return DEFAULT_OTHER;
    switch (e->op) {
    case OP_AND:
        return local_selectivity(r, item, e->left, depth + 1) * local_selectivity(r, item, e->right, depth + 1);
    case OP_OR:
        a = local_selectivity(r, item, e->left, depth + 1);
        b = local_selectivity(r, item, e->right, depth + 1);
        return a + b - a * b;
    case OP_NOT:
        return 1.0 - local_selectivity(r, item, e->left, depth + 1);
    case OP_EQ: case OP_NE: case OP_LT: case OP_LE: case OP_GT: case OP_GE:
        return comparison(r, item, e->op, e->left, e->right);
    case OP_IS_NULL: case OP_IS_NOT_NULL:
        if (!column_of(r, e->left, &it, &column)) return e->op == OP_IS_NULL ? DEFAULT_EQ : 1 - DEFAULT_EQ;
        cs = stats_of(&r->items[it], column);
        if (!cs) return e->op == OP_IS_NULL ? DEFAULT_EQ : 1 - DEFAULT_EQ;
        return e->op == OP_IS_NULL ? cs->null_frac : 1.0 - cs->null_frac;
    case OP_BETWEEN:
        if (!e->left || !e->left->next || !e->left->next->next || !column_of(r, e->left, &it, &column))
            return DEFAULT_INEQ * DEFAULT_INEQ;
        cs = stats_of(&r->items[it], column);
        a = db_column_share(r->db, cs, OP_BETWEEN, e->left->next);
        return a < 0 ? 0.005 : a;
    case OP_IN: {
        const db_expr_t *arg;
        double sum;
        if (!e->left || !column_of(r, e->left, &it, &column)) return DEFAULT_EQ * 3;
        cs = stats_of(&r->items[it], column);
        sum = 0;
        for (arg = e->left->next; arg; arg = arg->next) {
            a = db_column_share(r->db, cs, OP_EQ, arg);
            if (a >= 0) sum += a;
            else if (!constant(arg, &low)) sum += eq_selectivity(cs, NULL);
            else if (low.type != DB_NULL) sum += DEFAULT_EQ;
        }
        return sum;
    }
    case OP_LIKE: case OP_ILIKE: {
        const db_expr_t *pattern;
        size_t n;
        pattern = e->left ? e->left->next : NULL;
        if (!pattern || !constant(pattern, &low) || low.type != DB_TEXT) return DEFAULT_EQ * 2;
        for (n = 0; n < low.u.basic.text.size; n++)
            if (low.u.basic.text.data[n] == '%' || low.u.basic.text.data[n] == '_' ||
                low.u.basic.text.data[n] == '\\') break;
        if (e->op == OP_LIKE && n == low.u.basic.text.size) return comparison(r, item, OP_EQ, e->left, pattern);
        return n ? 0.01 : 0.05;
    }
    default:
        return DEFAULT_OTHER;
    }
}

static int unique_column(const db_table_t *t, size_t column)
{
    size_t i;
    if (t->primary == column) return 1;
    for (i = 0; i < ds_vec_size((ds_vec_t *)&t->uniques); i++) {
        const db_unique_t *u;
        u = *(db_unique_t **)ds_vec_at((ds_vec_t *)&t->uniques, i);
        if (u->count == 1 && u->columns[0] == column && !u->overlaps) return 1;
    }
    return 0;
}

static int indexed_column(const db_table_t *t, size_t column)
{
    size_t i;
    if (unique_column(t, column)) return 1;
    for (i = 0; i < ds_vec_size((ds_vec_t *)&t->indexes); i++) {
        const db_index_t *x;
        x = *(db_index_t **)ds_vec_at((ds_vec_t *)&t->indexes, i);
        if (x->count >= 1 && x->columns[0] == column) return 1;
    }
    /* A composite key's first column: its companion is probed (plan.c). */
    for (i = 0; !t->disk && i < ds_vec_size((ds_vec_t *)&t->uniques); i++) {
        const db_unique_t *u;
        u = *(db_unique_t **)ds_vec_at((ds_vec_t *)&t->uniques, i);
        if (u->count >= 2 && !u->overlaps && u->columns[0] == column) return 1;
    }
    return 0;
}

static double distinct_of(const item_t *it, size_t column)
{
    const db_column_stats_t *cs;
    double d;
    cs = stats_of(it, column);
    if (cs && cs->distinct >= 0) {
        d = cs->distinct;
        /* A column whose values grow with the rows grows with them. */
        if (it->stats->rows > 0 && d > 0.1 * it->stats->rows) d *= it->rows / it->stats->rows;
        return d < 1 ? 1 : d;
    }
    if (unique_column(it->table, column)) return it->rows < 1 ? 1 : it->rows;
    d = it->rows < DEFAULT_DISTINCT ? it->rows : DEFAULT_DISTINCT;
    return d < 1 ? 1 : d;
}

static double nulls_of(const item_t *it, size_t column)
{
    const db_column_stats_t *cs;
    cs = stats_of(it, column);
    return cs ? cs->null_frac : 0;
}

/* ---- the order --------------------------------------------------------- */

static unsigned long bits(unsigned long mask)
{
    unsigned long n;
    for (n = 0; mask; mask &= mask - 1) n++;
    return n;
}

static double card(const reorder_t *r, unsigned long mask)
{
    double rows;
    size_t i;
    rows = 1;
    for (i = 0; i < r->n; i++)
        if (mask & (1UL << i)) rows *= r->items[i].rows * r->items[i].local;
    for (i = 0; i < r->count; i++)
        if (bits(r->conj[i].mask) >= 2 && (r->conj[i].mask & mask) == r->conj[i].mask)
            rows *= r->conj[i].selectivity;
    return rows;
}

/* Whether each of columns[0..count) is one of keys[0..n). */
static int covered(const size_t *columns, size_t count, const size_t *keys, size_t n)
{
    size_t i, k;
    for (i = 0; i < count; i++) {
        for (k = 0; k < n && keys[k] != columns[i]; k++) continue;
        if (k == n) return 0;
    }
    return 1;
}

/* The rows of it a value of columns[0..count) holds: at most the fewest
 * of any one of them. */
static double rows_of_value(const item_t *it, const size_t *columns, size_t count)
{
    size_t i;
    double least, each;
    least = it->rows;
    for (i = 0; i < count; i++) {
        each = it->rows / distinct_of(it, columns[i]);
        if (each < least) least = each;
    }
    return least < 1 ? 1 : least;
}

/* A probe of it by the columns keys[0..n), which the conditions equate
 * with the tables before it, as plan.c chooses one: a unique key they
 * cover reads one row; a btree or hash index they cover, the rows of a
 * value through its chains; else a composite key's companion or an index
 * of more columns led by one of them, whose ordered pairs a search finds
 * first. *fanout: the rows it reads; *seek: the comparisons it searches
 * through. 0 when no index serves. */
static int probe_of(const item_t *it, const size_t *keys, size_t n, double *fanout, double *seek)
{
    const db_table_t *t;
    size_t i, m;
    double each;
    int found;
    t = it->table;
    *seek = 0;
    for (i = 0; i < n; i++)
        if (t->primary == keys[i]) {
            *fanout = 1;
            return 1;
        }
    for (i = 0; i < ds_vec_size((ds_vec_t *)&t->uniques); i++) {
        const db_unique_t *u;
        u = *(db_unique_t **)ds_vec_at((ds_vec_t *)&t->uniques, i);
        if (!u->overlaps && covered(u->columns, u->count, keys, n)) {
            *fanout = 1;
            return 1;
        }
    }
    found = 0;
    for (i = 0; i < ds_vec_size((ds_vec_t *)&t->indexes); i++) {
        const db_index_t *x;
        x = *(db_index_t **)ds_vec_at((ds_vec_t *)&t->indexes, i);
        if (!x->count || (x->options.method != DB_METHOD_BTREE && x->options.method != DB_METHOD_HASH) ||
            !covered(x->columns, x->count, keys, n))
            continue;
        each = rows_of_value(it, x->columns, x->count);
        if (!found || each < *fanout) *fanout = each;
        found = 1;
    }
    if (found) return 1;
    for (i = 0; i < ds_vec_size((ds_vec_t *)&t->indexes); i++) {
        const db_index_t *x;
        x = *(db_index_t **)ds_vec_at((ds_vec_t *)&t->indexes, i);
        if (x->options.method != DB_METHOD_BTREE) continue;
        for (m = 0; m < x->count && covered(x->columns + m, 1, keys, n); m++) continue;
        if (!m) continue;
        each = rows_of_value(it, x->columns, m);
        if (!found || each < *fanout) *fanout = each;
        found = 1;
    }
    for (i = 0; !t->disk && i < ds_vec_size((ds_vec_t *)&t->uniques); i++) {
        const db_unique_t *u;
        u = *(db_unique_t **)ds_vec_at((ds_vec_t *)&t->uniques, i);
        if (u->overlaps || u->count < 2) continue;
        for (m = 0; m < u->count && covered(u->columns + m, 1, keys, n); m++) continue;
        if (!m) continue;
        each = rows_of_value(it, u->columns, m);
        if (!found || each < *fanout) *fanout = each;
        found = 1;
    }
    if (found && it->rows > 2) *seek = log(it->rows) / log(2.0);
    return found;
}

/* Joining item j to the tables of prefix (rows of them): a probe of its
 * key, a hash table built on its column, or a scan for each row. A probe
 * finds the rows of its key (probe_of), its own conditions read after. */
static double step_cost(const reorder_t *r, unsigned long prefix, double rows, size_t j)
{
    size_t i, n, keys[MAX_KEYS];
    double fanout, seek;
    n = 0;
    for (i = 0; i < r->count; i++) {
        const conjunct_t *c;
        size_t column;
        c = &r->conj[i];
        if (!c->key || !(c->mask & (1UL << j)) || (c->mask & ~(1UL << j) & ~prefix) || !(c->mask & prefix))
            continue;
        if (c->left_item == j) column = c->left_column;
        else if (c->right_column != DB_NONE) column = c->right_column;
        else continue;
        if (n < MAX_KEYS) keys[n++] = column;
    }
    if (n && probe_of(&r->items[j], keys, n, &fanout, &seek))
        return rows * (COST_PROBE + seek * COST_SEEK + (fanout > 1 ? fanout - 1 : 0) * COST_FETCH);
    if (n) return r->items[j].rows * COST_BUILD + rows * COST_PROBE;
    return rows * r->items[j].rows * COST_PAIR + r->items[j].rows;
}

static double order_cost(const reorder_t *r, const size_t *order)
{
    unsigned long mask;
    double cost, rows;
    size_t k;
    mask = 1UL << order[0];
    rows = card(r, mask);
    cost = r->items[order[0]].access + rows * COST_ROW;
    for (k = 1; k < r->n; k++) {
        cost += step_cost(r, mask, rows, order[k]);
        mask |= 1UL << order[k];
        rows = card(r, mask);
        cost += rows * COST_ROW;
    }
    return cost;
}

/* Selinger's dynamic program over the subsets, left deep. */
static double best_order(db_t *db, const reorder_t *r, size_t *order)
{
    double *best, *rows, cost, step;
    unsigned char *last;
    unsigned long mask, full, next;
    size_t j, k, size;
    full = (1UL << r->n) - 1;
    size = (size_t)full + 1;
    best = (double *)db_alloc(db, size * sizeof(double));
    rows = (double *)db_alloc(db, size * sizeof(double));
    last = (unsigned char *)db_alloc(db, size);
    if (!best || !rows || !last) {
        db_free(db, best);
        db_free(db, rows);
        db_free(db, last);
        db_clear_error(db);
        return -1;
    }
    for (mask = 0; mask <= full; mask++) {
        best[mask] = -1;
        rows[mask] = mask ? card(r, mask) : 1;
    }
    for (j = 0; j < r->n; j++) {
        best[1UL << j] = r->items[j].access + rows[1UL << j] * COST_ROW;
        last[1UL << j] = (unsigned char)j;
    }
    for (mask = 1; mask < full; mask++) {
        if (best[mask] < 0) continue;
        for (j = 0; j < r->n; j++) {
            if (mask & (1UL << j)) continue;
            next = mask | (1UL << j);
            step = step_cost(r, mask, rows[mask], j);
            cost = best[mask] + step + rows[next] * COST_ROW;
            if (best[next] < 0 || cost < best[next]) {
                best[next] = cost;
                last[next] = (unsigned char)j;
            }
        }
    }
    cost = best[full];
    mask = full;
    for (k = r->n; k-- > 0; ) {
        order[k] = last[mask];
        mask &= ~(1UL << order[k]);
    }
    db_free(db, best);
    db_free(db, rows);
    db_free(db, last);
    return cost;
}

/* Past DP_ITEMS tables: the cheapest start, then each time the cheapest
 * table to add. */
static double greedy_order(const reorder_t *r, size_t *order)
{
    unsigned long mask;
    double rows, cost, best, c;
    size_t k, j, pick;
    pick = 0;
    best = -1;
    for (j = 0; j < r->n; j++) {
        c = r->items[j].access + card(r, 1UL << j) * COST_ROW;
        if (best < 0 || c < best) {
            best = c;
            pick = j;
        }
    }
    order[0] = pick;
    mask = 1UL << pick;
    rows = card(r, mask);
    cost = best;
    for (k = 1; k < r->n; k++) {
        best = -1;
        for (j = 0; j < r->n; j++) {
            if (mask & (1UL << j)) continue;
            c = step_cost(r, mask, rows, j) + card(r, mask | (1UL << j)) * COST_ROW;
            if (best < 0 || c < best) {
                best = c;
                pick = j;
            }
        }
        order[k] = pick;
        mask |= 1UL << pick;
        rows = card(r, mask);
        cost += best;
    }
    return cost;
}

static int split(reorder_t *r, db_expr_t *e, int on, int depth)
{
    if (!e) return 0;
    if (e->op == OP_AND && depth < 64)
        return split(r, e->left, on, depth + 1) < 0 ? -1 : split(r, e->right, on, depth + 1);
    if (r->count == MAX_CONJUNCTS) return -1;
    memset(&r->conj[r->count], 0, sizeof(r->conj[0]));
    r->conj[r->count].expr = e;
    r->conj[r->count].on = on;
    r->count++;
    return 0;
}

static db_expr_t *conjoin(db_stmt_t *s, db_expr_t *left, db_expr_t *right)
{
    db_expr_t *e;
    if (!left) return right;
    e = (db_expr_t *)db_arena_alloc(s, sizeof(*e));
    if (!e) return NULL;
    memset(e, 0, sizeof(*e));
    e->op = OP_AND;
    e->offset = left->offset;
    e->left = left;
    e->right = right;
    return e;
}

/* Each table's own conditions (their selectivity in its local), the keys
 * between two tables, and the rest. */
static void weigh(reorder_t *r)
{
    size_t i, k;
    for (k = 0; k < r->count; k++) {
        conjunct_t *c;
        size_t a, ac, b, bc;
        unsigned long other;
        c = &r->conj[k];
        if (!c->mask) {
            c->selectivity = 1;
            continue;
        }
        if (bits(c->mask) == 1) {
            for (i = 0; !(c->mask & (1UL << i)); i++) continue;
            c->selectivity = clamp(local_selectivity(r, i, c->expr, 0));
            r->items[i].local *= c->selectivity;
            continue;
        }
        c->selectivity = c->expr->op == OP_NE ? 1 - DEFAULT_EQ : DEFAULT_INEQ;
        if (c->expr->op != OP_EQ || bits(c->mask) != 2) continue;
        if (column_of(r, c->expr->left, &a, &ac) && column_of(r, c->expr->right, &b, &bc) && a != b) {
            c->key = 1;
            c->left_item = a;
            c->left_column = ac;
            c->right_item = b;
            c->right_column = bc;
            c->selectivity = (1 - nulls_of(&r->items[a], ac)) * (1 - nulls_of(&r->items[b], bc)) /
                             (distinct_of(&r->items[a], ac) > distinct_of(&r->items[b], bc) ?
                              distinct_of(&r->items[a], ac) : distinct_of(&r->items[b], bc));
        } else if (column_of(r, c->expr->left, &a, &ac) || column_of(r, c->expr->right, &a, &ac)) {
            /* A column of one table equal to an expression of the other. */
            other = c->mask & ~(1UL << a);
            if (!other) continue;
            c->key = 1;
            c->left_item = a;
            c->left_column = ac;
            for (b = 0; !(other & (1UL << b)); b++) continue;
            c->right_item = b;
            c->right_column = DB_NONE;
            c->selectivity = (1 - nulls_of(&r->items[a], ac)) / distinct_of(&r->items[a], ac);
        }
        c->selectivity = clamp(c->selectivity);
    }
}

/* A table of the FROM list as reorder_t needs it; 0 when it is not one
 * this can move. */
static int take_item(reorder_t *r, char *name, char *alias, size_t i)
{
    db_table_t **found;
    item_t *it;
    if (!name || db_transition_table(r->db, name)) return 0;
    found = (db_table_t **)ds_rh_map_get(&r->db->catalog, &name);
    if (!found || !analyzable(*found)) return 0;
    it = &r->items[i];
    memset(it, 0, sizeof(*it));
    it->name = name;
    it->alias = alias ? alias : (char *)db_bare_name(name);
    it->table = *found;
    it->rows = live_rows(*found);
    it->local = 1;
    return 1;
}

/* An OR of WHERE whose every branch restricts one table (a plain
 * comparison of its columns alone): the OR of those restrictions holds
 * of the rows WHERE keeps, a conjunct of that table alone, which WHERE
 * gains and the order weighs (PostgreSQL derives the same). 0, or -1 when
 * memory ran out. */
static int derive_or_restrictions(reorder_t *r)
{
    db_expr_t *branches[16], *terms[32], *derived, *branch, *e, *added;
    unsigned long mask;
    size_t k, count, i, b, n, j, size;
    added = NULL;
    count = r->count;
    for (k = 0; k < count; k++) {
        conjunct_t *c;
        c = &r->conj[k];
        if (c->on || c->expr->op != OP_OR || bits(c->mask) < 2) continue;
        n = 0;
        branches[n++] = c->expr;
        for (b = 0; b < n; ) {
            if (branches[b]->op == OP_OR) {
                if (n == 16) break;
                e = branches[b];
                branches[b] = e->left;
                branches[n++] = e->right;
            } else b++;
        }
        if (b < n) continue;
        for (i = 0; i < r->n && r->count < MAX_CONJUNCTS; i++) {
            if (!(c->mask & (1UL << i))) continue;
            derived = NULL;
            for (b = 0; b < n; b++) {
                size = db_expr_conjuncts(branches[b], terms, 32);
                branch = NULL;
                for (j = 0; j < size; j++) {
                    mask = 0;
                    r->beyond = 0;
                    if (!db_plain_restriction(terms[j]) || expr_mask(r, terms[j], &mask, 1, 0) < 0 || r->beyond ||
                        mask != 1UL << i)
                        continue;
                    e = db_restriction_copy(r->s, terms[j]);
                    branch = e ? db_expr_both(r->s, branch, e, 0) : NULL;
                    if (!branch) return -1;
                }
                if (!branch) break;
                derived = db_expr_both(r->s, derived, branch, 1);
                if (!derived) return -1;
            }
            if (b < n || !derived) continue;
            r->conj[r->count].expr = derived;
            r->conj[r->count].mask = 1UL << i;
            r->conj[r->count].on = 0;
            r->conj[r->count].key = 0;
            r->count++;
            added = db_expr_both(r->s, added, derived, 0);
            if (!added) return -1;
        }
    }
    r->beyond = 0;
    if (!added || !db_stmt_rare(r->s)) return added ? -1 : 0;
    r->s->where = db_expr_both(r->s, r->s->where, added, 0);
    if (!r->s->where) return -1;
    r->s->rare->restrictions_derived = 1;
    return 0;
}

db_status_t db_reorder_joins(db_stmt_t *s)
{
    reorder_t *r;
    size_t i, j, k, order[MAX_ITEMS], written[MAX_ITEMS], limit, at[MAX_ITEMS];
    double total, before, after;
    db_join_t *joins;
    db_status_t status;
    size_t prefix;
    limit = (size_t)s->db->settings[DB_SETTING_JOIN_COLLAPSE_LIMIT];
    if (s->reordered || s->kind != ST_SELECT || limit < 2 || !ds_vec_size(&s->joins) || !s->table_name ||
        s->info || s->left_derived || s->series || s->sample_filter || s->left_refs || s->compound ||
        s->instead || s->has_named_joins || s->preserves_right || s->percent)
        return DB_OK;
    /* A LIMIT or OFFSET may stop the joins early, in their order, unless
     * the rows are grouped first. */
    if ((s->limit != DB_NONE || s->limit_parameter || s->offset || s->offset_parameter) &&
        !ds_vec_size(&s->groups) && !s->group_all && !s->empty_group && !s->having)
        return DB_OK;
    /* Subqueries of expressions read the joined rows by their names, as
     * they would in any order; a FROM item's own query stops the moving
     * tables below. */
    {
        const db_derived_t *d;
        for (d = s->sources; d; d = d->next)
            if (d->kind == SOURCE_TABLE && !d->exists) {
                size_t k;
                for (k = 0; k < ds_vec_size(&s->joins); k++)
                    if (((db_join_t *)ds_vec_at(&s->joins, k))->derived == d) break;
                if (k == ds_vec_size(&s->joins)) return DB_OK;
            }
    }
    joins = (db_join_t *)ds_vec_data(&s->joins);
    /* The inner and comma joins of base tables first, any LEFT JOINs after. */
    for (prefix = 0; prefix < ds_vec_size(&s->joins); prefix++)
        if ((joins[prefix].kind != JOIN_INNER && joins[prefix].kind != JOIN_CROSS) || joins[prefix].derived ||
            joins[prefix].info || joins[prefix].lateral_refs || joins[prefix].natural ||
            joins[prefix].using_columns || joins[prefix].hidden || joins[prefix].enclosing)
            break;
    for (i = prefix; i < ds_vec_size(&s->joins); i++)
        if (joins[i].kind != JOIN_LEFT || joins[i].hidden) return DB_OK;
    if (!prefix || prefix + 1 > limit || prefix + 1 > MAX_ITEMS) return DB_OK;
    r = (reorder_t *)db_alloc(s->db, sizeof(*r));
    if (!r) {
        db_clear_error(s->db);
        return DB_OK;
    }
    r->s = s;
    r->db = s->db;
    r->n = prefix + 1;
    r->count = 0;
    r->suffix = joins + prefix;
    r->suffix_n = ds_vec_size(&s->joins) - prefix;
    r->beyond = 0;
    status = DB_OK;
    if (!take_item(r, s->table_name, s->alias, 0)) goto keep;
    for (i = 1; i < r->n; i++)
        if (!take_item(r, joins[i - 1].name, joins[i - 1].alias, i)) goto keep;
    for (i = 0; i < r->n; i++)
        for (j = 0; j < i; j++)
            if (!strcmp(r->items[i].alias, r->items[j].alias)) goto keep;
    /* Small inputs: any order is quick, the written one stays. */
    total = 0;
    for (i = 0; i < r->n; i++) total += r->items[i].rows;
    if (total < REORDER_MIN_COST / 4) goto keep;
    /* The conditions: WHERE's, then each ON's, and the tables they read. */
    if (split(r, s->where, 0, 0) < 0) goto keep;
    for (i = 0; i < prefix; i++)
        if (split(r, joins[i].on, 1, 0) < 0) goto keep;
    for (k = 0; k < r->count; k++) {
        conjunct_t *c;
        c = &r->conj[k];
        r->beyond = 0;
        if (expr_mask(r, c->expr, &c->mask, c->on, 0) < 0 || r->beyond) {
            /* A WHERE condition on a LEFT JOIN's table filters after them. */
            if (c->on) goto keep;
            c->mask = 0;
        }
    }
    if (derive_or_restrictions(r) < 0) {
        db_free(s->db, r);
        return db_alloc_error(s->db);
    }
    for (i = 0; i < r->n; i++) r->items[i].stats = db_table_statistics(s->db, r->items[i].table);
    weigh(r);
    /* The first table's access: a probe or range of an index its own
     * conditions on one column allow, else a scan of every row. */
    for (i = 0; i < r->n; i++) {
        double reach;
        reach = 1;
        for (k = 0; k < r->count; k++) {
            const db_expr_t *e;
            size_t it, column;
            e = r->conj[k].expr;
            if (r->conj[k].mask != (1UL << i) || !(e->op == OP_EQ || e->op == OP_LT || e->op == OP_LE ||
                                                   e->op == OP_GT || e->op == OP_GE || e->op == OP_BETWEEN ||
                                                   e->op == OP_IN))
                continue;
            if (!column_of(r, e->left, &it, &column) && !(e->right && column_of(r, e->right, &it, &column)))
                continue;
            if (it == i && indexed_column(r->items[i].table, column)) reach *= r->conj[k].selectivity;
        }
        r->items[i].access = r->items[i].rows * reach + 1;
    }
    for (i = 0; i < r->n; i++) written[i] = i;
    before = order_cost(r, written);
    if (before < REORDER_MIN_COST) goto keep;
    after = r->n <= DP_ITEMS ? best_order(s->db, r, order) : greedy_order(r, order);
    if (after < 0 || after >= 0.5 * before) goto keep;
    for (i = 0; i < r->n && order[i] == i; i++) continue;
    if (i == r->n) goto keep;
    /* The new FROM list: the first table's fields, the joins after it,
     * each ON condition with the first join where all its tables are. */
    {
        db_join_t moved[MAX_ITEMS];
        db_expr_t *where;
        char *note;
        size_t length;
        for (i = 0; i < r->n; i++) at[order[i]] = i;
        for (i = 0; i < r->n; i++) {
            size_t from;
            from = order[i];
            if (from) moved[i] = joins[from - 1];
            else {
                memset(&moved[i], 0, sizeof(moved[i]));
                moved[i].name = s->table_name;
                moved[i].probe = moved[i].hash_column = DB_NONE;
            }
            moved[i].alias = r->items[from].alias;
            moved[i].on = NULL;
            moved[i].kind = JOIN_CROSS;
            moved[i].written = from;
        }
        where = s->where;
        for (k = 0; k < r->count; k++) {
            size_t place;
            if (!r->conj[k].on) continue;
            place = 0;
            for (i = 0; i < r->n; i++)
                if ((r->conj[k].mask & (1UL << i)) && at[i] > place) place = at[i];
            if (!place) {
                where = conjoin(s, where, r->conj[k].expr);
                if (!where) goto failed;
                continue;
            }
            moved[place].on = conjoin(s, moved[place].on, r->conj[k].expr);
            if (!moved[place].on) goto failed;
            moved[place].kind = JOIN_INNER;
        }
        length = strlen(" | JOIN ORDER BY COST ()") + 1;
        for (i = 0; i < r->n; i++) length += strlen(r->items[order[i]].alias) + 2;
        note = (char *)db_arena_alloc(s, length);
        if (!note) goto failed;
        strcpy(note, " | JOIN ORDER BY COST (");
        for (i = 0; i < r->n; i++) {
            if (i) strcat(note, ", ");
            strcat(note, r->items[order[i]].alias);
        }
        strcat(note, ")");
        s->table_name = moved[0].name;
        s->alias = moved[0].alias;
        s->left_written = moved[0].written;
        for (i = 1; i < r->n; i++) joins[i - 1] = moved[i];
        for (i = prefix; i < ds_vec_size(&s->joins); i++) joins[i].written = i + 1;
        s->where = where;
        s->reordered = 1;
        s->join_order_note = note;
    }
keep:
    db_free(s->db, r);
    return status;
failed:
    db_free(s->db, r);
    return db_alloc_error(s->db);
}

/* ---- EXPLAIN (COSTS) ------------------------------------------------------ */

#define MAX_PATHS 12

/* An access path of one table: its engine, the index or key it reads, its
 * cost (and the unit the entry prints), its total over the rows before
 * it, or why it cannot serve. */
typedef struct path {
    const char *engine;
    char name[64];
    const void *what;              /* The index or unique constraint. */
    double cost, total;
    const char *unit, *unusable;
} path_t;

/* How a condition of item's own can drive an access on a column: 'e'
 * equality, 'i' an IN list (count values), 'r' a range; 0 for none. */
static int drives(reorder_t *r, size_t item, const db_expr_t *e, size_t *column, size_t *count)
{
    size_t it;
    *count = 1;
    if (!e) return 0;
    switch (e->op) {
    case OP_EQ: case OP_LT: case OP_LE: case OP_GT: case OP_GE: {
        const db_expr_t *other;
        unsigned long mask;
        if (column_of(r, e->left, &it, column) && it == item) other = e->right;
        else if (e->right && column_of(r, e->right, &it, column) && it == item) other = e->left;
        else return 0;
        mask = 0;
        if (expr_mask(r, other, &mask, 0, 0) < 0 || (mask & (1UL << item))) return 0;
        return e->op == OP_EQ ? 'e' : 'r';
    }
    case OP_BETWEEN:
        return e->left && column_of(r, e->left, &it, column) && it == item ? 'r' : 0;
    case OP_IN: {
        const db_expr_t *arg;
        if (!e->left || !column_of(r, e->left, &it, column) || it != item) return 0;
        *count = 0;
        for (arg = e->left->next; arg; arg = arg->next) (*count)++;
        return *count ? 'i' : 0;
    }
    case OP_LIKE: {
        db_value_t pattern;
        if (!e->left || !e->left->next || !column_of(r, e->left, &it, column) || it != item ||
            !constant(e->left->next, &pattern) || pattern.type != DB_TEXT || !pattern.u.basic.text.size ||
            pattern.u.basic.text.data[0] == '%' || pattern.u.basic.text.data[0] == '_')
            return 0;
        return 'r';
    }
    default:
        return 0;
    }
}

/* The ways each of the table's keys and indexes could read it, beside a
 * row scan: by its own conditions for the first table, by a join key for
 * a joined one (costs a row before, totals over the rows before). A row a
 * key or an index hands over costs fetched (cost_index_row). */
static size_t alternatives(reorder_t *r, size_t i, int joined, double before, double row, double probe,
                           double fetched, path_t *paths)
{
    const db_table_t *t;
    const item_t *it;
    size_t n, x, k, column, count, keys, uniques;
    int conditioned;
    t = r->items[i].table;
    it = &r->items[i];
    n = 0;
    memset(&paths[n], 0, sizeof(paths[n]));
    paths[n].engine = "row scan";
    paths[n].cost = it->rows * row;
    paths[n].total = joined ? before * paths[n].cost : paths[n].cost;
    paths[n].unit = joined ? " a row before" : "";
    n++;
    uniques = ds_vec_size((ds_vec_t *)&t->uniques);
    keys = uniques + ds_vec_size((ds_vec_t *)&t->indexes) + 1;
    conditioned = 0;
    for (k = 0; k < r->count; k++)
        if (joined ? r->conj[k].key && (r->conj[k].mask & (1UL << i)) : r->conj[k].mask == 1UL << i) conditioned = 1;
    for (x = 0; x < keys && n < MAX_PATHS; x++) {
        path_t best;
        size_t first;
        int hash, found;
        /* The INTEGER primary key, then the unique constraints and the indexes. */
        memset(&best, 0, sizeof(best));
        if (!x) {
            if (t->primary == DB_NONE) continue;
            first = t->primary;
            hash = 1;
            best.engine = "primary key";
        } else if (x - 1 < uniques) {
            const db_unique_t *u;
            u = *(db_unique_t **)ds_vec_at((ds_vec_t *)&t->uniques, x - 1);
            if (u->count != 1 || u->overlaps) continue;
            first = u->columns[0];
            hash = 1;
            best.engine = "btree index";
            if (u->name) strncpy(best.name, u->name, sizeof(best.name) - 1);
            best.what = u;
        } else {
            const db_index_t *ix;
            ix = *(db_index_t **)ds_vec_at((ds_vec_t *)&t->indexes, x - 1 - uniques);
            if (!ix->count || (ix->options.method != DB_METHOD_BTREE && ix->options.method != DB_METHOD_HASH))
                continue;
            first = ix->columns[0];
            hash = ix->options.method == DB_METHOD_HASH;
            best.engine = hash ? "hash index" : "btree index";
            if (ix->name) strncpy(best.name, ix->name, sizeof(best.name) - 1);
            best.what = ix;
        }
        found = 0;
        for (k = 0; k < r->count; k++) {
            const conjunct_t *c;
            double cost, total;
            int how;
            c = &r->conj[k];
            if (!joined) {
                if (c->mask != 1UL << i) continue;
                how = drives(r, i, c->expr, &column, &count);
                if (!how || column != first) continue;
                if (hash && how == 'r') {
                    if (!found) best.unusable = x && x - 1 < uniques ? "a unique key answers only equality" :
                                                "a hash index answers only equality";
                    continue;
                }
                cost = (double)count * probe + it->rows * clamp(local_selectivity(r, i, c->expr, 0)) * fetched;
                total = cost;
            } else {
                /* A key of this table equal to a column of a table before it. */
                if (!c->key || (c->mask & ~((1UL << (i + 1)) - 1)) || !(c->mask & (1UL << i))) continue;
                if (!(c->left_item == i && c->left_column == first) &&
                    !(c->right_item == i && c->right_column == first))
                    continue;
                cost = probe + it->rows / distinct_of(it, first) * fetched;
                total = before * cost;
            }
            if (!found || total < best.total) {
                best.cost = cost;
                best.total = total;
                best.unit = joined ? " a row before" : "";
                best.unusable = NULL;
            }
            found = 1;
        }
        if (!found && !best.unusable) {
            /* Unusable: worth naming only beside a condition that is not its. */
            if (!x || !conditioned) continue;
            best.unusable = joined ? "no join key on its first column" : "no condition on its first column";
        }
        paths[n++] = best;
    }
    if (joined && n < MAX_PATHS)
        /* A hash table built on a join key, then a lookup a row before. */
        for (k = 0; k < r->count; k++) {
            const conjunct_t *c;
            c = &r->conj[k];
            if (c->key && !(c->mask & ~((1UL << (i + 1)) - 1)) && (c->mask & (1UL << i)) &&
                (c->left_item == i || (c->right_item == i && c->right_column != DB_NONE))) {
                memset(&paths[n], 0, sizeof(paths[n]));
                paths[n].engine = "hash join";
                paths[n].cost = it->rows * row;
                paths[n].total = paths[n].cost + before * row;
                paths[n].unit = " to build, a lookup a row before";
                n++;
                break;
            }
        }
    return n;
}

static void put_number(char *out, double x)
{
    if (x < 0) x = 0;
    if (x > 1e18) sprintf(out, "%.3g", x);
    else sprintf(out, "%.0f", x + 0.5 >= 1 || x == 0 ? x : 1.0);
}

/* ---- index advice ------------------------------------------------------- */

int db_advice_indexed(const db_table_t *t, size_t column)
{
    size_t i;
    if (t->primary == column) return 1;
    for (i = 0; i < ds_vec_size((ds_vec_t *)&t->uniques); i++) {
        const db_unique_t *u;
        u = *(db_unique_t **)ds_vec_at((ds_vec_t *)&t->uniques, i);
        if (u->count >= 1 && u->columns[0] == column && !u->overlaps) return 1;
    }
    for (i = 0; i < ds_vec_size((ds_vec_t *)&t->indexes); i++) {
        const db_index_t *x;
        x = *(db_index_t **)ds_vec_at((ds_vec_t *)&t->indexes, i);
        if (x->count >= 1 && x->columns[0] == column &&
            (x->options.method == DB_METHOD_BTREE || x->options.method == DB_METHOD_HASH))
            return 1;
    }
    return 0;
}

void db_advice_free(db_t *db)
{
    size_t i;
    for (i = 0; i < db->advice_count; i++) {
        db_free(db, db->advice[i].table);
        db_free(db, db->advice[i].column);
    }
    db_free(db, db->advice);
    db->advice = NULL;
    db->advice_count = db->advice_room = 0;
}

static void advise(db_t *db, const char *table, const char *column, int kind, double read, double kept,
                   double probes)
{
    db_advice_t *a;
    size_t i;
    for (i = 0; i < db->advice_count; i++) {
        a = &db->advice[i];
        if (a->kind == kind && !strcmp(a->table, table) && !strcmp(a->column, column)) break;
    }
    if (i == db->advice_count) {
        if (db->advice_count == DB_ADVICE_LIMIT) return;
        if (db->advice_count == db->advice_room) {
            db_advice_t *grown;
            size_t room;
            room = db->advice_room ? db->advice_room * 2 : 8;
            grown = (db_advice_t *)db_alloc(db, room * sizeof(*grown));
            if (!grown) return;
            if (db->advice_count) memcpy(grown, db->advice, db->advice_count * sizeof(*grown));
            db_free(db, db->advice);
            db->advice = grown;
            db->advice_room = room;
        }
        a = &db->advice[i];
        memset(a, 0, sizeof(*a));
        a->table = db_copy(db, table, strlen(table));
        a->column = db_copy(db, column, strlen(column));
        if (!a->table || !a->column) {
            db_free(db, a->table);
            db_free(db, a->column);
            return;
        }
        a->kind = kind;
        db->advice_count++;
    }
    a->scans++;
    a->read += read;
    a->kept += kept;
    a->probes += probes;
    a->last = db_wall_seconds();
}

/* A scan of the statement's own table just ran: its conditions on one
 * column that an index leading with the column would have driven, noted
 * with the rows the scan read and those each condition keeps. */
void db_advice_note(db_stmt_t *s)
{
    reorder_t *r;
    size_t k, column, count;
    int any;
    db_t *db;
    db = s->db;
    if (!s->table || !s->table_name || s->left_derived || s->series || s->info || s->table->disk ||
        s->rows_before < DB_ADVICE_MIN_ROWS)
        return;
    r = (reorder_t *)db_calloc(db, 1, sizeof(*r));
    if (!r) {
        db_clear_error(db);
        return;
    }
    r->s = s;
    r->db = db;
    if (!take_item(r, s->table_name, s->alias, 0)) goto done;
    r->n = 1;
    r->items[0].rows = s->rows_before;     /* The rows the scan read, as it started. */
    if (split(r, s->where, 0, 0) < 0) goto done;
    for (k = 0, any = 0; k < r->count; k++) {
        conjunct_t *c;
        c = &r->conj[k];
        r->beyond = 0;
        if (expr_mask(r, c->expr, &c->mask, 0, 0) < 0 || r->beyond) c->mask = 0;
        if (c->mask == 1 && drives(r, 0, c->expr, &column, &count) && !db_advice_indexed(s->table, column)) any = 1;
    }
    /* The statistics that weigh the conditions are made only for one an
     * index would drive on a column without one: a scan of other
     * conditions (DBSIZE's) or none makes none. */
    if (!any) goto done;
    r->items[0].stats = db_table_statistics(db, r->items[0].table);
    weigh(r);
    for (k = 0; k < r->count; k++) {
        const db_column_t *col;
        int how;
        if (r->conj[k].mask != 1) continue;
        how = drives(r, 0, r->conj[k].expr, &column, &count);
        if (!how || db_advice_indexed(s->table, column)) continue;
        col = (const db_column_t *)ds_vec_at(&s->table->columns, column);
        if (db_hidden_column((db_column_t *)col)) continue;
        advise(db, s->table->name, col->name, r->conj[k].expr->op == OP_LIKE ? 'l' : how, r->items[0].rows,
               r->items[0].rows * r->conj[k].selectivity, (double)count);
    }
done:
    db_free(db, r);
    db_clear_error(db);
}

/* EXPLAIN (COSTS): for each base table the plan reads, the engine that
 * reads it (as dsadb_engines names it), its rows, the rows its own
 * conditions keep (by ANALYZE's statistics, or the planner's defaults
 * without them) and the read's cost in the engines' units, after the
 * plan: " | COSTS t: row scan, 10000 rows, keeps 1200, cost 1000000; ...".
 * Tables it cannot estimate (derived tables, paged and system tables)
 * are left out. */
db_status_t db_plan_costs(db_stmt_t *s)
{
    reorder_t *r;
    size_t i, k, source[MAX_ITEMS];
    db_join_t *joins;
    char *text, number[3][48], entry[320];
    size_t room, used;
    double row, probe, fetched;
    if (!s->plan) return DB_OK;
    if (!s->plan_base) s->plan_base = s->plan;
    r = (reorder_t *)db_calloc(s->db, 1, sizeof(*r));
    if (!r) return db_alloc_error(s->db);
    r->s = s;
    r->db = s->db;
    joins = (db_join_t *)ds_vec_data(&s->joins);
    /* The tables, the statement's own first (source 0), then its joins'
     * (source i + 1). */
    if (s->table && s->table_name && !s->left_derived && !s->series && !s->info &&
        take_item(r, s->table_name, s->alias, r->n))
        source[r->n++] = 0;
    for (i = 0; i < ds_vec_size(&s->joins) && r->n < MAX_ITEMS; i++)
        if (!joins[i].derived && !joins[i].info && joins[i].name && take_item(r, joins[i].name, joins[i].alias, r->n))
            source[r->n++] = i + 1;
    for (i = 0; i < r->n; i++)
        for (k = 0; k < i; k++)
            if (!strcmp(r->items[i].alias, r->items[k].alias)) r->n = 0;
    if (!r->n) {
        db_free(s->db, r);
        return DB_OK;
    }
    for (i = 0; i < r->n; i++) r->items[i].stats = db_table_statistics(s->db, r->items[i].table);
    /* Each table's own conditions: WHERE's and the joins' ON. */
    if (split(r, s->where, 0, 0) < 0) r->count = 0;
    for (i = 0; i < ds_vec_size(&s->joins) && r->count; i++)
        if (split(r, joins[i].on, 1, 0) < 0) r->count = 0;
    for (k = 0; k < r->count; k++) {
        conjunct_t *c;
        c = &r->conj[k];
        c->mask = 0;
        r->beyond = 0;
        if (expr_mask(r, c->expr, &c->mask, 0, 0) < 0 || r->beyond) c->mask = 0;
    }
    weigh(r);
    row = db_cost_row(s->db);
    probe = db_cost_probe(s->db);
    fetched = db_cost_index_row(s->db);
    room = strlen(s->plan_base) + 16 + r->n * (200 + MAX_PATHS * 256);
    for (i = 0; i < r->n; i++) room += strlen(r->items[i].alias);
    text = (char *)db_alloc(s->db, room);
    if (!text) {
        db_free(s->db, r);
        return db_alloc_error(s->db);
    }
    strcpy(text, s->plan_base);
    strcat(text, " | COSTS ");
    used = strlen(text);
    for (i = 0; i < r->n; i++) {
        const item_t *it;
        const char *engine, *unit;
        const void *chosen;
        double rows, kept, cost, total, before;
        path_t paths[MAX_PATHS];
        size_t npaths, p;
        it = &r->items[i];
        rows = it->rows;
        kept = rows * it->local;
        unit = "";
        chosen = NULL;
        before = i ? card(r, (1UL << i) - 1) : 1;
        if (!source[i]) {
            /* The statement's own table, by its access path. */
            const db_index_t *ix;
            ix = s->unique_probe ? NULL : s->index_probe ? s->index_probe : s->range_index ? s->range_index :
                 s->order_index;
            if (s->spatial_index) engine = "r-tree";
            else if (DB_PERIOD_INDEX(s)) engine = "interval tree";
            else if (s->range_index && s->range_text)
                engine = s->range_text->op == OP_TS_MATCH ? "text index" :
                         db_is_array(((const db_column_t *)ds_vec_at(&s->table->columns,
                                                                       s->range_index->columns[0]))->type) ?
                         "array index" : "jsonb index";
            else if (s->unique_probe) engine = "btree index";
            else if (ix) engine = ix->options.method == DB_METHOD_HASH ? "hash index" : "btree index";
            else if (s->lookup || s->lookup_row_id || s->probe_list || s->key_range || s->lower_id || s->upper_id)
                engine = "primary key";
            else engine = "row scan";
            chosen = s->unique_probe ? (const void *)s->unique_probe : (const void *)ix;
            cost = !strcmp(engine, "row scan") ? rows * row : probe + kept * fetched;
            total = cost;
        } else {
            const db_join_t *j;
            j = &joins[source[i] - 1];
            if (j->unique || j->index_probe) {
                /* A probe of the key's map or the index's chains a row before. */
                engine = j->unique ? "unique key" : j->index_probe->options.method == DB_METHOD_HASH ?
                         "hash index" : "btree index";
                cost = probe + (j->unique ? 1 : rows / distinct_of(it, j->index_probe->columns[0])) * fetched;
                total = before * cost;
                unit = " a row before";
            } else if (j->hash_column != DB_NONE) {
                engine = "hash join";
                cost = rows * row;
                total = cost + before * row;
                unit = " to build, a lookup a row before";
            } else if (j->probe != DB_NONE) {
                engine = "primary key";
                cost = probe + fetched;
                total = before * cost;
                unit = " a row before";
            } else {
                engine = "row scan";
                cost = rows * row;
                total = before * cost;
                unit = " a row before";
            }
        }
        put_number(number[0], rows);
        put_number(number[1], kept);
        put_number(number[2], cost);
        sprintf(entry, "%s%.63s: %s, %s rows, keeps %s, cost %s%s", i ? "; " : "", it->alias, engine, number[0],
                number[1], number[2], unit);
        k = strlen(entry);
        memcpy(text + used, entry, k + 1);
        used += k;
        /* The paths not taken, priced the same way, and why each lost. */
        npaths = alternatives(r, i, source[i] != 0, before, row, probe, fetched, paths);
        for (p = 0, k = 0; p < npaths; p++) {
            const path_t *alt;
            const char *reason;
            alt = &paths[p];
            if (!strcmp(alt->engine, engine) && (!alt->what || !chosen || alt->what == chosen)) continue;
            if (alt->unusable) reason = alt->unusable;
            else if (alt->total >= total) reason = "costs more";
            else reason = "cheaper by this estimate, not chosen by the planner's rules";
            put_number(number[2], alt->cost);
            sprintf(entry, "%s%s%s%.63s%s%s%s (%s)", k++ ? ", " : " [rejected: ", alt->engine,
                    alt->name[0] ? " " : "", alt->name, alt->unusable ? "" : " cost ", alt->unusable ? "" : number[2],
                    alt->unusable ? "" : alt->unit, reason);
            memcpy(text + used, entry, strlen(entry) + 1);
            used += strlen(entry);
        }
        if (k) {
            memcpy(text + used, "]", 2);
            used++;
        }
    }
    db_free(s->db, s->costs_text);
    s->plan = s->costs_text = text;
    db_free(s->db, r);
    return DB_OK;
}

