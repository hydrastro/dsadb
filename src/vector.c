#include "internal.h"
#include <dsa/algorithms/lsh.h>
#include <dsa/algorithms/hash.h>
#include <float.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* pgvector's operator classes for vector indexes, by DB_VECTOR_*. */
static const char *const metric_names[DB_VECTOR_METRICS] = {
    NULL, "vector_l2_ops", "vector_ip_ops", "vector_cosine_ops", "vector_l1_ops"
};

const char *db_vector_metric_name(int metric)
{
    return metric > 0 && metric < DB_VECTOR_METRICS ? metric_names[metric] : NULL;
}

/* An operator class's DB_VECTOR_*, halfvec's as vector's; 0 for another. */
int db_vector_metric_find(const char *name)
{
    int i;
    if (!name) return 0;
    if (!strncmp(name, "halfvec_", 8)) {
        char text[32];
        if (strlen(name) >= sizeof(text) - 1) return 0;
        sprintf(text, "vector_%s", name + 8);
        return db_vector_metric_find(text);
    }
    for (i = 1; i < DB_VECTOR_METRICS; i++)
        if (!strcmp(name, metric_names[i])) return i;
    return 0;
}

#ifdef DSADB_OMIT_VECTOR
/* This build leaves vectors out (make OMIT=...): calls that need it fail
 * with SQLSTATE 0A000, and the engine keeps working without it. */

static db_status_t omitted(db_t *db)
{
    return db_fail_state(db, "0A000", DB_UNSUPPORTED, 0, "vector support is not in this build (OMIT=vector)");
}

db_status_t db_vector_function(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    (void)ins; (void)args; (void)out;
    return omitted(s->db);
}
db_status_t db_vector_knn_build(db_stmt_t *projection, size_t dimensions, unsigned int signature_bits,
                                size_t max_rows, db_vector_knn_t **out)
{
    (void)dimensions; (void)signature_bits; (void)max_rows;
    *out = NULL;
    return omitted(projection->db);
}
void db_vector_knn_free(db_vector_knn_t *index) { (void)index; }
void db_vector_texts_free(db_stmt_t *s) { (void)s; }
db_status_t db_vector_knn_search(db_vector_knn_t *index, const double *query, size_t dimensions, size_t k,
                                 const db_vector_ann_options_t *approximate, db_vector_neighbor_t *hits,
                                 size_t *count, db_vector_knn_stats_t *stats)
{
    (void)index; (void)query; (void)dimensions; (void)k; (void)approximate; (void)hits; (void)stats;
    if (count) *count = 0;
    return DB_UNSUPPORTED;
}
db_status_t db_vector_text(db_t *db, const db_value_t *text, int type, db_value_t *out)
{
    (void)text; (void)type; (void)out;
    return omitted(db);
}
db_status_t db_vector_type(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, int *out)
{
    (void)ins; (void)args; (void)out;
    return omitted(s->db);
}
db_status_t db_vector_numbers(db_t *db, const db_value_t *v, double **values, size_t *count)
{
    (void)v;
    *values = NULL;
    *count = 0;
    return omitted(db);
}

#else

/* Vectors as pgvector has them. VECTOR(n) is DOUBLE PRECISION ARRAY[n],
 * and any array of numbers is a vector: <-> is the L2 (Euclidean)
 * distance, <=> the cosine distance, <#> the negative inner product and
 * <+> the L1 (taxicab) distance, also written L2_DISTANCE,
 * COSINE_DISTANCE, INNER_PRODUCT (not negated) and L1_DISTANCE; with
 * VECTOR_DIMS, VECTOR_NORM and L2_NORMALIZE. A string '[1, 2, 3]' or
 * '{1, 2, 3}' reads as a vector, so a column takes one too. Between two
 * operands neither of which is an array, <=> is MySQL's NULL-safe
 * equality. A NULL vector gives NULL; a NULL element is an error, as are
 * vectors of different dimensions. */

/* The elements of a vector operand as doubles: *values, owned when the
 * operand needed converting (*owned), else read in place. */
typedef struct vector_view {
    size_t count;
    double *values;
    int owned;
} vector_view_t;

static int number_char(int c)
{
    return (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '+' || c == 'e' || c == 'E';
}

/* '[1, 2, 3]' or '{1, 2, 3}' (white space anywhere): the numbers. */
static db_status_t parse_vector(db_t *db, const char *text, size_t size, double **out, size_t *count)
{
    size_t i, n, capacity, start;
    double *values;
    char close, number[64];
    char *end;
    i = 0;
    while (i < size && (text[i] == ' ' || text[i] == '\t' || text[i] == '\n' || text[i] == '\r')) i++;
    if (i == size || (text[i] != '[' && text[i] != '{')) goto invalid;
    close = text[i] == '[' ? ']' : '}';
    i++;
    capacity = 8;
    values = (double *)db_alloc(db, capacity * sizeof(*values));
    if (!values) return db_alloc_error(db);
    n = 0;
    for (;;) {
        while (i < size && (text[i] == ' ' || text[i] == '\t' || text[i] == '\n' || text[i] == '\r')) i++;
        if (i < size && text[i] == close && n == 0) { i++; break; }
        start = i;
        while (i < size && number_char((unsigned char)text[i])) i++;
        if (i == start || i - start >= sizeof(number)) { db_free(db, values); goto invalid; }
        memcpy(number, text + start, i - start);
        number[i - start] = '\0';
        if (n == capacity) {
            double *grown;
            if (capacity >= (size_t)DB_MAX_CARDINALITY) { db_free(db, values); goto invalid; }
            grown = (double *)db_alloc(db, 2 * capacity * sizeof(*values));
            if (!grown) { db_free(db, values); return db_alloc_error(db); }
            memcpy(grown, values, n * sizeof(*values));
            db_free(db, values);
            values = grown;
            capacity *= 2;
        }
        values[n] = strtod(number, &end);
        if (*end || values[n] != values[n] || values[n] > DBL_MAX || values[n] < -DBL_MAX) {
            db_free(db, values);
            goto invalid;
        }
        n++;
        while (i < size && (text[i] == ' ' || text[i] == '\t' || text[i] == '\n' || text[i] == '\r')) i++;
        if (i < size && text[i] == ',') { i++; continue; }
        if (i < size && text[i] == close) { i++; break; }
        db_free(db, values);
        goto invalid;
    }
    while (i < size && (text[i] == ' ' || text[i] == '\t' || text[i] == '\n' || text[i] == '\r')) i++;
    if (i != size) { db_free(db, values); goto invalid; }
    *out = values;
    *count = n;
    return DB_OK;
invalid:
    return db_fail_state(db, "22P02", DB_TYPE, 0, "invalid input syntax for a vector");
}

/* An array of DOUBLEs without NULLs: its elements are 9 bytes apart (a
 * flag, then the IEEE 754 bytes, little-endian), read in place. */
static int plain_doubles(const db_value_t *v, size_t *count)
{
    const unsigned char *p;
    size_t n;
    if (v->type != DB_ARRAY + DB_DOUBLE || v->u.basic.text.size < 4) return 0;
    p = (const unsigned char *)v->u.basic.text.data;
    n = (size_t)p[0] | ((size_t)p[1] << 8) | ((size_t)p[2] << 16) | ((size_t)p[3] << 24);
    if (n > (size_t)DB_MAX_CARDINALITY || v->u.basic.text.size != 4 + 9 * n) return 0;
    *count = n;
    return 1;
}

static double double_at(const db_value_t *v, size_t i)
{
    const unsigned char *p;
    unsigned char bytes[8];
    double d;
    size_t k;
    int little;
    unsigned long probe;
    p = (const unsigned char *)v->u.basic.text.data + 4 + 9 * i + 1;
    probe = 1;
    little = *(const unsigned char *)&probe == 1;
    if (little && sizeof(d) == 8) {
        /* Packed doubles may be unaligned. Compilers can still lower
         * this constant-size copy to an unaligned load. */
        memcpy(&d, p, sizeof(d));
        return d;
    }
    for (k = 0; k < 8; k++) bytes[k] = p[7 - k];
    memcpy(&d, bytes, sizeof(d));
    return d;
}

static db_status_t view_vector(db_t *db, const db_value_t *v, vector_view_t *out)
{
    db_value_t *elements;
    size_t i, n;
    db_status_t status;
    out->count = 0;
    out->values = NULL;
    out->owned = 0;
    if (plain_doubles(v, &n)) {
        out->values = (double *)db_alloc(db, (n ? n : 1) * sizeof(double));
        if (!out->values) return db_alloc_error(db);
        out->owned = 1;
        for (i = 0; i < n; i++) out->values[i] = double_at(v, i);
        out->count = n;
        return DB_OK;
    }
    if (v->type == DB_TEXT) {
        status = parse_vector(db, v->u.basic.text.data, v->u.basic.text.size, &out->values, &out->count);
        out->owned = status == DB_OK;
        return status;
    }
    if (!db_is_array(v->type) || !db_is_numeric(db_element_type(v->type)))
        return db_fail(db, DB_TYPE, 0, "a vector is an array of numbers");
    status = db_collection_unpack(db, v, &elements, &n);
    if (status != DB_OK) return status;
    out->values = (double *)db_alloc(db, (n ? n : 1) * sizeof(double));
    if (!out->values) { db_free(db, elements); return db_alloc_error(db); }
    out->owned = 1;
    for (i = 0; i < n; i++) {
        if (elements[i].type == DB_NULL) {
            db_free(db, elements);
            db_free(db, out->values);
            out->values = NULL;
            out->owned = 0;
            return db_fail_state(db, "22004", DB_TYPE, 0, "a vector has no NULL elements");
        }
        out->values[i] = db_to_double(&elements[i]);
    }
    db_free(db, elements);
    out->count = n;
    return DB_OK;
}

db_status_t db_vector_numbers(db_t *db, const db_value_t *v, double **values, size_t *count)
{
    vector_view_t view;
    db_status_t status;
    *values = NULL;
    *count = 0;
    if (v->type == DB_NULL) return DB_OK;
    status = view_vector(db, v, &view);
    if (status != DB_OK) {
        /* A NULL element: no vector, as a NULL one. */
        if (db->error.code == DB_TYPE && !strcmp(db->error.sqlstate, "22004")) {
            db_clear_error(db);
            return DB_OK;
        }
        return status;
    }
    if (!view.owned) {
        double *copy;
        copy = (double *)db_alloc(db, (view.count ? view.count : 1) * sizeof(double));
        if (!copy) return db_alloc_error(db);
        if (view.count) memcpy(copy, view.values, view.count * sizeof(double));
        view.values = copy;
    }
    *values = view.values;
    *count = view.count;
    return DB_OK;
}

static void release(db_t *db, vector_view_t *v)
{
    if (v->owned) db_free(db, v->values);
    v->values = NULL;
    v->owned = 0;
}

/* The last vector a statement's distances read from text in each operand
 * place, and its numbers: a query vector bound or written as text is the
 * same text on every row, so it is read once. Matched by its bytes, so a
 * vector that changes from row to row (a TEXT column) is read anew. The
 * other operand's doubles, once there is a text, go to a buffer kept for
 * it (scratch), not to one of their own on each row. */
struct db_vector_texts {
    struct {
        char *text;
        size_t size;
        double *values;
        size_t count;
        double *scratch;
        size_t room;
    } at[2];
};

void db_vector_texts_free(db_stmt_t *s)
{
    size_t i;
    if (!s->vector_texts) return;
    for (i = 0; i < 2; i++) {
        db_free(s->db, s->vector_texts->at[i].text);
        db_free(s->db, s->vector_texts->at[i].values);
        db_free(s->db, s->vector_texts->at[i].scratch);
    }
    db_free(s->db, s->vector_texts);
    s->vector_texts = NULL;
}

/* view_vector for operand place of a distance, a text's numbers kept for
 * the next row (db_vector_texts). */
static db_status_t view_operand(db_stmt_t *s, size_t place, const db_value_t *v, vector_view_t *out)
{
    struct db_vector_texts *kept;
    char *text;
    size_t size, n, i;
    db_status_t status;
    kept = s->vector_texts;
    if (kept && place <= 1 && plain_doubles(v, &n)) {
        if (n > kept->at[place].room) {
            double *room;
            room = (double *)db_alloc(s->db, n * sizeof(double));
            if (!room) return db_alloc_error(s->db);
            db_free(s->db, kept->at[place].scratch);
            kept->at[place].scratch = room;
            kept->at[place].room = n;
        }
        for (i = 0; i < n; i++) kept->at[place].scratch[i] = double_at(v, i);
        out->values = kept->at[place].scratch;
        out->count = n;
        out->owned = 0;
        return DB_OK;
    }
    if (v->type != DB_TEXT || place > 1) return view_vector(s->db, v, out);
    size = v->u.basic.text.size;
    if (kept && kept->at[place].text && kept->at[place].size == size &&
        !memcmp(kept->at[place].text, v->u.basic.text.data, size)) {
        out->values = kept->at[place].values;
        out->count = kept->at[place].count;
        out->owned = 0;
        return DB_OK;
    }
    status = view_vector(s->db, v, out);
    if (status != DB_OK || !out->owned) return status;
    if (!kept) {
        kept = (struct db_vector_texts *)db_calloc(s->db, 1, sizeof(*kept));
        if (!kept) return DB_OK;
        s->vector_texts = kept;
    }
    text = (char *)db_alloc(s->db, size ? size : 1);
    if (!text) return DB_OK;
    memcpy(text, v->u.basic.text.data, size);
    db_free(s->db, kept->at[place].text);
    db_free(s->db, kept->at[place].values);
    kept->at[place].text = text;
    kept->at[place].size = size;
    kept->at[place].values = out->values;
    kept->at[place].count = out->count;
    out->owned = 0;
    return DB_OK;
}

/* Result type of a vector operation, from its operands' types. */
db_status_t db_vector_type(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, int *out)
{
    size_t i, n;
    int arrays;
    n = ins->index;
    arrays = 0;
    for (i = 0; i < n; i++) {
        int t;
        t = (int)args[i].u.basic.integer;
        if (db_is_array(t)) {
            if (!db_is_numeric(db_element_type(t))) return db_fail(s->db, DB_TYPE, ins->offset, "a vector is an array of numbers");
            arrays++;
        } else if (t != DB_TEXT && t != DB_NULL && t != DB_UNKNOWN && ins->op != OP_SPACESHIP)
            return db_fail(s->db, DB_TYPE, ins->offset, "a vector is an array of numbers");
    }
    if (ins->op == OP_SPACESHIP && !arrays) {
        /* MySQL's NULL-safe equality. */
        if (n == 2 && !db_comparable_types((int)args[0].u.basic.integer, (int)args[1].u.basic.integer) &&
            (int)args[0].u.basic.integer != DB_NULL && (int)args[1].u.basic.integer != DB_NULL &&
            (int)args[0].u.basic.integer != DB_UNKNOWN && (int)args[1].u.basic.integer != DB_UNKNOWN)
            return db_fail(s->db, DB_TYPE, ins->offset, "incompatible scalar expression types");
        *out = DB_BOOLEAN;
        return DB_OK;
    }
    *out = ins->op == OP_VECTOR_DIMS ? DB_INTEGER : ins->op == OP_L2_NORMALIZE ? DB_ARRAY + DB_DOUBLE : DB_DOUBLE;
    return DB_OK;
}

/* Keep the one-pass sum of squares for ordinary values. Subnormal squares
 * can lose most of their precision, so rescale before taking a root when
 * the accumulator is near underflow or has overflowed. */
static int ordinary_square_sum(double value)
{
    return value >= DBL_MIN / DBL_EPSILON && value <= DBL_MAX;
}

typedef struct scaled_squares {
    double scale, sum;
} scaled_squares_t;

static void add_square(scaled_squares_t *acc, double x)
{
    double ratio;
    x = fabs(x);
    if (x == 0.0) return;
    if (x > acc->scale) {
        ratio = acc->scale / x;
        acc->sum = 1.0 + acc->sum * (ratio * ratio);
        acc->scale = x;
    } else {
        ratio = x / acc->scale;
        acc->sum += ratio * ratio;
    }
}

static double element(const db_value_t *packed, const double *view, size_t i)
{
    return view ? view[i] : double_at(packed, i);
}

/* Both the no-allocation packed path and converted operands use the same
 * fallback. NULL views mean the corresponding operand is packed. */
static db_status_t finish_distance(db_stmt_t *s, const db_instruction_t *ins,
                                   const db_value_t *args, const double *a,
                                   const double *b, size_t n, double sum,
                                   double na, double nb, db_value_t *out)
{
    size_t i;
    double x, y, denominator;
    if (ins->op == OP_L2_DISTANCE) {
        if (ordinary_square_sum(sum)) sum = sqrt(sum);
        else {
            scaled_squares_t acc;
            acc.scale = acc.sum = 0.0;
            for (i = 0; i < n; i++) {
                x = element(&args[0], a, i) - element(&args[1], b, i);
                /* An overflowing difference cannot have a finite norm. */
                if (fabs(x) > DBL_MAX) return db_double_value(s->db, x, ins->offset, out);
                add_square(&acc, x);
            }
            sum = acc.scale * sqrt(acc.sum);
        }
    } else if (ins->op == OP_NEG_INNER_PRODUCT) sum = -sum;
    else if (ins->op == OP_COSINE_DISTANCE || ins->op == OP_SPACESHIP) {
        if (ordinary_square_sum(na) && ordinary_square_sum(nb)) {
            /* Dividing separately avoids overflowing the product of the
             * norms. Choose the larger divisor first: the intermediate
             * quotient then has magnitude no greater than the smaller norm. */
            if (na < nb) { x = na; na = nb; nb = x; }
            sum = (sum / sqrt(na)) / sqrt(nb);
        } else {
            /* Positive scaling leaves direction unchanged, even if the
             * actual norms would be too large for DOUBLE PRECISION. */
            double sa, sb;
            sa = sb = 0.0;
            for (i = 0; i < n; i++) {
                x = fabs(element(&args[0], a, i));
                y = fabs(element(&args[1], b, i));
                if (x > sa) sa = x;
                if (y > sb) sb = y;
            }
            if (sa == 0.0 || sb == 0.0) return DB_OK;
            sum = na = nb = 0.0;
            for (i = 0; i < n; i++) {
                x = element(&args[0], a, i) / sa;
                y = element(&args[1], b, i) / sb;
                sum += x * y;
                na += x * x;
                nb += y * y;
            }
            denominator = sqrt(na) * sqrt(nb);
            sum /= denominator;
        }
        sum = 1.0 - sum;
        if (sum < 0.0) sum = 0.0;
        if (sum > 2.0) sum = 2.0;
    }
    return db_double_value(s->db, sum, ins->offset, out);
}

static int host_little(void)
{
    unsigned long probe;
    probe = 1;
    return *(const unsigned char *)&probe == 1 && sizeof(double) == 8;
}

/* A distance's sums over two vectors' doubles (simd.c's four lanes): the
 * squares of the differences, the absolute differences, the products,
 * or for the cosine the products and each one's squares. */
static void distance_sums(int op, const unsigned char *a, const unsigned char *b, size_t stride, size_t n,
                          double *sum, double *na, double *nb)
{
    *na = *nb = 0.0;
    if (op == OP_L2_DISTANCE) *sum = db_simd_l2sq(a, b, stride, n);
    else if (op == OP_L1_DISTANCE) *sum = db_simd_l1(a, b, stride, n);
    else if (op == OP_NEG_INNER_PRODUCT || op == OP_INNER_PRODUCT) *sum = db_simd_dot(a, b, stride, n);
    else db_simd_cosine(a, b, stride, n, sum, na, nb);
}

db_status_t db_vector_function(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    vector_view_t a, b;
    db_status_t status;
    double sum, na, nb;
    size_t i, n, m;
    db_value_clear(out);
    if (ins->index == 2 && args[0].type != DB_NULL && args[1].type != DB_NULL &&
        (ins->op != OP_SPACESHIP || db_is_array(args[0].type) || db_is_array(args[1].type)))
        s->search_stats.distance_calls++;
    if (ins->index == 2 && ins->op != OP_VECTOR_DIMS && ins->op != OP_VECTOR_NORM && ins->op != OP_L2_NORMALIZE &&
        args[0].type != DB_NULL && args[1].type != DB_NULL && host_little() &&
        plain_doubles(&args[0], &n) && plain_doubles(&args[1], &m) && n == m) {
        /* Two arrays of DOUBLEs, read in place, each element after its
         * tag byte: no copies per row. The same loops as converted
         * operands' below, so both give the same bits. */
        distance_sums(ins->op, (const unsigned char *)args[0].u.basic.text.data + 5,
                      (const unsigned char *)args[1].u.basic.text.data + 5, 9, n, &sum, &na, &nb);
        return finish_distance(s, ins, args, NULL, NULL, n, sum, na, nb, out);
    }
    if (ins->op == OP_SPACESHIP && !db_is_array(args[0].type) && !db_is_array(args[1].type) &&
        ins->result_type == DB_BOOLEAN) {
        int same;
        if (args[0].type == DB_NULL || args[1].type == DB_NULL) same = args[0].type == args[1].type;
        else same = !db_compare_values(&args[0], &args[1]);
        out->type = DB_BOOLEAN;
        out->u.basic.integer = same;
        return DB_OK;
    }
    for (i = 0; i < ins->index; i++) if (args[i].type == DB_NULL) return DB_OK;
    status = view_operand(s, 0, &args[0], &a);
    if (status != DB_OK) return status;
    if (ins->op == OP_VECTOR_DIMS || ins->op == OP_VECTOR_NORM || ins->op == OP_L2_NORMALIZE) {
        scaled_squares_t acc;
        double norm;
        if (ins->op == OP_VECTOR_DIMS) {
            out->type = DB_INTEGER;
            out->u.basic.integer = (long)a.count;
            release(s->db, &a);
            return DB_OK;
        }
        sum = 0.0;
        for (i = 0; i < a.count; i++) sum += a.values[i] * a.values[i];
        if (ordinary_square_sum(sum)) {
            acc.scale = 1.0;
            acc.sum = sum;
        } else {
            acc.scale = acc.sum = 0.0;
            for (i = 0; i < a.count; i++) add_square(&acc, a.values[i]);
        }
        norm = sqrt(acc.sum);
        if (ins->op == OP_VECTOR_NORM) {
            release(s->db, &a);
            return db_double_value(s->db, acc.scale * norm, ins->offset, out);
        }
        {
            /* Divide before reconstructing the norm, which need not fit
             * in a double. As before, leave an all-zero vector at zero. */
            db_value_t *elements;
            elements = (db_value_t *)db_alloc(s->db, (a.count ? a.count : 1) * sizeof(*elements));
            if (!elements) { release(s->db, &a); return db_alloc_error(s->db); }
            for (i = 0; i < a.count; i++) {
                db_value_clear(&elements[i]);
                elements[i].type = DB_DOUBLE;
                elements[i].u.real = acc.scale > 0.0 ? (a.values[i] / acc.scale) / norm : 0.0;
            }
            status = db_collection_pack(s->db, s, DB_ARRAY + DB_DOUBLE, elements, a.count, out);
            db_free(s->db, elements);
            release(s->db, &a);
            return status;
        }
    }
    status = view_operand(s, 1, &args[1], &b);
    if (status != DB_OK) { release(s->db, &a); return status; }
    if (a.count != b.count) {
        char message[96];
        sprintf(message, "different vector dimensions %lu and %lu", (unsigned long)a.count, (unsigned long)b.count);
        release(s->db, &a);
        release(s->db, &b);
        return db_fail_state(s->db, "22000", DB_TYPE, ins->offset, message);
    }
    distance_sums(ins->op, (const unsigned char *)a.values, (const unsigned char *)b.values, sizeof(double),
                  a.count, &sum, &na, &nb);
    status = finish_distance(s, ins, args, a.values, b.values, a.count, sum, na, nb, out);
    release(s->db, &a);
    release(s->db, &b);
    return status;
}

/* A string assigned to an array of numbers: its vector, as DOUBLEs. */
db_status_t db_vector_text(db_t *db, const db_value_t *text, int type, db_value_t *out)
{
    double *values;
    db_value_t *elements;
    size_t n, i;
    db_status_t status;
    status = parse_vector(db, text->u.basic.text.data, text->u.basic.text.size, &values, &n);
    if (status != DB_OK) return status;
    elements = (db_value_t *)db_alloc(db, (n ? n : 1) * sizeof(*elements));
    if (!elements) { db_free(db, values); return db_alloc_error(db); }
    for (i = 0; i < n; i++) {
        db_value_clear(&elements[i]);
        elements[i].type = DB_DOUBLE;
        elements[i].u.real = values[i];
    }
    db_free(db, values);
    status = db_collection_pack(db, NULL, DB_ARRAY + DB_DOUBLE, elements, n, out);
    db_free(db, elements);
    (void)type;
    return status;
}

/* This host-only cosine projection is deliberately separate from SQL's
 * index catalog, optimizer, recovery and exact distance evaluation. */
typedef struct ann_entry {
    size_t offset;
    long id;
    unsigned long signature;
} ann_entry_t;

/* Keep the ID next to each normalized vector in projection order. An
 * exhaustive scan then streams one contiguous allocation rather than
 * following the signature-sorted (and scattered) bucket offsets.
 * The union keeps the immediately following coordinates double-aligned. */
typedef union ann_row_header {
    long id;
    double alignment;
} ann_row_header_t;

struct db_vector_knn {
    db_t *db;
    ds_vec_t entries, coords;
    unsigned long *features;
    size_t dimensions, row_bytes;
    unsigned int bits;
    unsigned long session, auth, rls, ddl, commits, transaction, statements, resolution;
};

static int compare_entry_id(const void *a, const void *b, void *user)
{
    long x, y;
    (void)user;
    x = ((const ann_entry_t *)a)->id;
    y = ((const ann_entry_t *)b)->id;
    return (x > y) - (x < y);
}

static int compare_signature(const void *a, const void *b, void *user)
{
    unsigned long x, y;
    x = ((const ann_entry_t *)a)->signature;
    y = ((const ann_entry_t *)b)->signature;
    return x == y ? compare_entry_id(a, b, user) : (x > y) - (x < y);
}

/* Scale before squaring or summing: valid DOUBLEs include subnormals
 * and values that would overflow either the norm or SimHash votes. */
static int unit_vector(double *out, const double *in, size_t n)
{
    size_t i;
    double largest, sum, x;
    largest = sum = 0.0;
    for (i = 0; i < n; i++) {
        x = fabs(in[i]);
        if (!(x <= DBL_MAX)) return -1;
        if (x > largest) largest = x;
    }
    if (!largest) return 0;
    for (i = 0; i < n; i++) {
        x = in[i] / largest;
        out[i] = x;
        sum += x * x;
    }
    sum = sqrt(sum);
    for (i = 0; i < n; i++) out[i] /= sum;
    return 1;
}

static db_status_t collect_index(db_stmt_t *s, db_vector_knn_t *index, size_t max_rows)
{
    const db_batch_t *batch;
    const db_vector_t *c;
    db_value_t v;
    db_t *db;
    db_status_t status;
    unsigned char *row;
    double *unit;
    size_t i, j, n;
    int rc;
    ann_entry_t entry;
    db = s->db;
    row = (unsigned char *)db_alloc(db, index->row_bytes);
    if (!row) return db_alloc_error(db);
    memset(row, 0, sizeof(ann_row_header_t));
    unit = (double *)(row + sizeof(ann_row_header_t));
    status = db_execute(s);
    if (status == DB_OK && (db_column_type(s, 0) != DB_INTEGER ||
                          db_column_type(s, 1) != DB_ARRAY + DB_DOUBLE))
        status = db_fail(db, DB_TYPE, 0, "expected INTEGER and DOUBLE PRECISION ARRAY projection");
    memset(&v, 0, sizeof(v));
    v.type = DB_ARRAY + DB_DOUBLE;
    if (status == DB_OK) {
        while ((status = db_next(s, &batch)) == DB_ROW) {
            c = batch->columns;
            for (i = 0; i < batch->row_count; i++) {
                if (DB_INTERRUPTED(db)) { status = DB_CANCELLED; goto done; }
                if (!max_rows) { status = db_fail(db, DB_LIMIT, 0, "vector projection exceeds max_rows"); goto done; }
                --max_rows;
                if (!c[0].valid[i]) {
                    status = db_fail_state(db, "22004", DB_TYPE, 0, "NULL vector ID"); goto done;
                }
                if (!c[1].valid[i]) continue;
                v.u.basic.text = c[1].texts[i];
                /* The projection type fixes the element type. A serialized
                 * DOUBLE ARRAY without NULLs has fixed-width elements. */
                if (!plain_doubles(&v, &n) || n != index->dimensions) {
                    status = db_fail(db, DB_TYPE, 0, "wrong vector dimension or NULL vector element"); goto done;
                }
                for (j = 0; j < n; j++) unit[j] = double_at(&v, j);
                rc = unit_vector(unit, unit, n);
                if (rc < 0) {
                    status = db_fail(db, DB_RANGE, 0, "non-finite vector element"); goto done;
                }
                if (!rc) continue;
                entry.id = c[0].integers[i];
                entry.offset = ds_vec_size(&index->coords);
                entry.signature = ds_simhash(index->features, unit, n, index->bits);
                memcpy(row, &entry.id, sizeof(entry.id));
                if (ds_vec_push(&index->coords, row) != DS_OK ||
                    ds_vec_push(&index->entries, &entry) != DS_OK) {
                    status = db_alloc_error(db); goto done;
                }
            }
        }
        if (status == DB_DONE) status = DB_OK;
    }
done:
    db_reset(s);
    db_free(db, row);
    return status;
}

static void destroy_knn(db_vector_knn_t *index)
{
    ds_vec_destroy(&index->entries);
    ds_vec_destroy(&index->coords);
    db_free(index->db, index->features);
    db_free(index->db, index);
}

db_status_t db_vector_knn_build(db_stmt_t *s, size_t dimensions, unsigned int signature_bits,
                                size_t max_rows, db_vector_knn_t **out)
{
    db_vector_knn_t *index;
    db_t *db;
    size_t i, count;
    const ann_entry_t *e;
    db_status_t status;
    if (out) *out = NULL;
    if (!s || !out) return DB_ERROR;
    db = s->db;
    db_clear_error(db);
    if (db_check_usable(db) != DB_OK) return db->error.code;
    if (db->transaction || s->state == ST_RUNNING || s->kind != ST_SELECT || s->explain_only ||
        s->has_delta || s->lock_mode || s->advisory_calls || db_column_count(s) != 2)
        return db_fail(db, DB_STATE, 0, "expected an idle two-column SELECT in autocommit");
    /* Dynamic policies can change on a session setting or clock tick
     * without executing SQL. Do not retain limited RLS sessions' rows. */
    if (db_rls_present(db) && !db_is_owner_user(db_current_user(db)))
        return db_fail(db, DB_DENIED, 0, "retained vector projections are not available under row security");
    if (!dimensions || dimensions > 16000 || dimensions > (DB_NONE - sizeof(ann_row_header_t)) / sizeof(double) ||
        dimensions > DB_NONE / sizeof(unsigned long) || !signature_bits || signature_bits > 16 || !max_rows)
        return db_fail(db, DB_RANGE, 0, "invalid dimensions, signature bits, or max_rows");
    /* The first privilege check can initialize auth_serial on a freshly
     * opened handle. Authorize before taking the visibility fence, and
     * still recheck all generations after the projection executes. */
    status = db_check_privileges(s);
    if (status != DB_OK) return status;
    index = (db_vector_knn_t *)db_calloc(db, 1, sizeof(*index));
    if (!index) return db_alloc_error(db);
    index->db = db;
    index->dimensions = dimensions;
    index->row_bytes = sizeof(ann_row_header_t) + dimensions * sizeof(double);
    index->bits = signature_bits;
    ds_vec_init(&index->entries, sizeof(ann_entry_t), &db->context);
    ds_vec_init(&index->coords, index->row_bytes, &db->context);
    index->features = (unsigned long *)db_alloc(db, dimensions * sizeof(*index->features));
    if (!index->features) { destroy_knn(index); return db_alloc_error(db); }
    for (i = 0; i < dimensions; i++) index->features[i] = ds_hash_mix32((unsigned long)i + 0x9E3779B9UL);
    index->session = db->temp_id;
    index->auth = db->auth_serial;
    index->rls = db->rls_serial;
    index->ddl = db->ddl_serial;
    index->commits = db->commit_serial;
    index->resolution = db->resolution_serial;
    status = collect_index(s, index, max_rows);
    if (status == DB_OK && (db->transaction || db->temp_id != index->session ||
        db->auth_serial != index->auth || db->rls_serial != index->rls || db->ddl_serial != index->ddl ||
        db->commit_serial != index->commits || db->resolution_serial != index->resolution))
        status = db_fail(db, DB_STATE, 0, "vector projection changed database visibility while building");
    count = ds_vec_size(&index->entries);
    if (status == DB_OK && count > 1) {
        ds_vec_sort(&index->entries, compare_entry_id, NULL);
        e = (const ann_entry_t *)ds_vec_data(&index->entries);
        for (i = 1; i < count; i++) {
            if (DB_INTERRUPTED(db)) { status = DB_CANCELLED; break; }
            if (e[i-1].id == e[i].id) {
                status = db_fail(db, DB_CONSTRAINT, 0, "duplicate vector ID"); break;
            }
        }
        if (status == DB_OK) ds_vec_sort(&index->entries, compare_signature, NULL);
    }
    if (status != DB_OK) { destroy_knn(index); return status; }
    index->transaction = db->transaction_serial;
    index->statements = db->statement_serial;
    db->vector_indexes++;
    *out = index;
    return DB_OK;
}

void db_vector_knn_free(db_vector_knn_t *index)
{
    if (!index) return;
    index->db->vector_indexes--;
    destroy_knn(index);
}

typedef struct ann_search {
    db_vector_knn_t *index;
    const double *unit;
    const unsigned char *rows;       /* The published projection never grows. */
    db_vector_neighbor_t *hits;
    size_t used, k, limit;
    db_vector_knn_stats_t stats;
} ann_search_t;

static int compare_hit(const void *a, const void *b)
{
    const db_vector_neighbor_t *x, *y;
    x = (const db_vector_neighbor_t *)a;
    y = (const db_vector_neighbor_t *)b;
    if (x->distance != y->distance) return x->distance > y->distance ? 1 : -1;
    return (x->id > y->id) - (x->id < y->id);
}

static db_status_t consider(ann_search_t *s, const unsigned char *row, long id)
{
    const double *v;
    db_vector_neighbor_t next, *h;
    size_t i, p, child;
    double sum;
    if (DB_INTERRUPTED(s->index->db)) return DB_CANCELLED;
    v = (const double *)(row + sizeof(ann_row_header_t));
    sum = 0.0;
    for (i = 0; i < s->index->dimensions; i++) sum += s->unit[i] * v[i];
    next.id = id;
    next.distance = sum > 1.0 ? 0.0 : sum < -1.0 ? 2.0 : 1.0 - sum;
    ++s->stats.examined;
    /* A max-heap, with the worst retained hit at the root. */
    h = s->hits;
    if (s->used < s->k) {
        i = s->used++;
        while (i) {
            p = (i - 1) / 2;
            if (compare_hit(&next, &h[p]) <= 0) break;
            h[i] = h[p]; i = p;
        }
    } else {
        if (compare_hit(&next, &h[0]) >= 0) return DB_OK;
        i = 0;
        while (i < s->used / 2) {
            child = 2 * i + 1;
            if (child + 1 < s->used && compare_hit(&h[child+1], &h[child]) > 0) ++child;
            if (compare_hit(&next, &h[child]) >= 0) break;
            h[i] = h[child]; i = child;
        }
    }
    h[i] = next;
    return DB_OK;
}

static db_status_t probe(ann_search_t *s, const ann_entry_t *entries, unsigned long signature)
{
    size_t lo, hi, mid;
    db_status_t status;
    if (DB_INTERRUPTED(s->index->db)) return DB_CANCELLED;
    if (s->stats.examined == s->limit) return DB_OK;
    ++s->stats.buckets_probed;
    lo = 0; hi = s->stats.indexed;
    while (lo < hi) {
        mid = lo + (hi - lo) / 2;
        if (entries[mid].signature < signature) lo = mid + 1;
        else hi = mid;
    }
    while (lo < s->stats.indexed && entries[lo].signature == signature && s->stats.examined < s->limit) {
        status = consider(s, s->rows + entries[lo].offset * s->index->row_bytes, entries[lo].id);
        lo++;
        if (status != DB_OK) return status;
    }
    return DB_OK;
}

db_status_t db_vector_knn_search(db_vector_knn_t *index, const double *query, size_t dimensions, size_t k,
                                 const db_vector_ann_options_t *approximate, db_vector_neighbor_t *hits,
                                 size_t *count, db_vector_knn_stats_t *stats)
{
    const ann_entry_t *e;
    ann_search_t s;
    double *unit;
    db_t *db;
    db_status_t status;
    unsigned long hash;
    size_t i, j;
    int rc;
    if (count) *count = 0;
    if (stats) memset(stats, 0, sizeof(*stats));
    if (!index || !count) return DB_ERROR;
    db = index->db;
    db_clear_error(db);
    if (db_check_usable(db) != DB_OK) return db->error.code;
    if (db->temp_id != index->session || db->auth_serial != index->auth || db->rls_serial != index->rls)
        return db_fail(db, DB_DENIED, 0, "vector projection authorization changed; rebuild it");
    if (db->transaction || db->transaction_serial != index->transaction || db->commit_serial != index->commits ||
        db->ddl_serial != index->ddl || db->resolution_serial != index->resolution ||
        db->statement_serial != index->statements)
        return db_fail(db, DB_STATE, 0, "vector projection visibility changed; rebuild it");
    if (!query || !k || !hits || dimensions != index->dimensions || k > DB_NONE / sizeof(*hits) ||
        (approximate && (!approximate->max_candidates || approximate->hamming_radius > 2)))
        return db_fail(db, DB_RANGE, 0, "invalid query dimensions, result capacity, or ANN options");
    if (db->settings[DB_SETTING_STATEMENT_TIMEOUT] > 0) db->statement_started = (unsigned long)clock();
    db_progress_reconfigure(db);
    if (DB_INTERRUPTED(db)) return DB_CANCELLED;
    unit = (double *)db_alloc(db, dimensions * sizeof(*unit));
    if (!unit) return db_alloc_error(db);
    rc = unit_vector(unit, query, dimensions);
    if (rc <= 0) {
        db_free(db, unit);
        return db_fail(db, DB_RANGE, 0, "cosine query requires a finite nonzero vector");
    }
    memset(&s, 0, sizeof(s));
    s.index = index; s.unit = unit; s.hits = hits; s.k = k;
    s.stats.indexed = ds_vec_size(&index->entries);
    e = (const ann_entry_t *)ds_vec_data(&index->entries);
    status = DB_OK;
    s.rows = (const unsigned char *)ds_vec_data(&index->coords);
    if (!approximate) {
        const unsigned char *row;
        long id;
        row = s.rows;
        for (i = 0; i < s.stats.indexed && status == DB_OK; i++, row += index->row_bytes) {
            memcpy(&id, row, sizeof(id));
            status = consider(&s, row, id);
        }
    } else {
        s.limit = approximate->max_candidates;
        hash = ds_simhash(index->features, unit, dimensions, index->bits);
        status = probe(&s, e, hash);
        /* Reaching the candidate cap also ends mask enumeration. Do not
         * run empty progress checks for buckets we will not inspect. */
        if (approximate->hamming_radius >= 1)
            for (i = 0; i < index->bits && status == DB_OK && s.stats.examined < s.limit; i++)
                status = probe(&s, e, hash ^ (1UL << i));
        if (approximate->hamming_radius >= 2)
            for (i = 0; i < index->bits && status == DB_OK && s.stats.examined < s.limit; i++)
                for (j = i + 1; j < index->bits && status == DB_OK && s.stats.examined < s.limit; j++)
                    status = probe(&s, e, hash ^ (1UL << i) ^ (1UL << j));
    }
    db_free(db, unit);
    if (status != DB_OK) return status;
    if (s.used > 1) qsort(hits, s.used, sizeof(*hits), compare_hit);
    *count = s.used;
    if (stats) *stats = s.stats;
    return DB_OK;
}
#endif /* DSADB_OMIT_VECTOR */
