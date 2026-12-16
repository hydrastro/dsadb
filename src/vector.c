#include "internal.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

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
        if (*end || values[n] != values[n] || values[n] > 1.7e308 || values[n] < -1.7e308) {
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

static void release(db_t *db, vector_view_t *v)
{
    if (v->owned) db_free(db, v->values);
    v->values = NULL;
    v->owned = 0;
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

db_status_t db_vector_function(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    vector_view_t a, b;
    db_status_t status;
    double sum, x, y, na, nb;
    size_t i, n, m;
    db_value_clear(out);
    if (ins->index == 2 && args[0].type != DB_NULL && args[1].type != DB_NULL &&
        (ins->op != OP_SPACESHIP || db_is_array(args[0].type) || db_is_array(args[1].type)))
        s->search_stats.distance_calls++;
    if (ins->index == 2 && ins->op != OP_VECTOR_DIMS && ins->op != OP_VECTOR_NORM && ins->op != OP_L2_NORMALIZE &&
        args[0].type != DB_NULL && args[1].type != DB_NULL &&
        plain_doubles(&args[0], &n) && plain_doubles(&args[1], &m) && n == m) {
        /* Two arrays of DOUBLEs, read in place: no copies per row. */
        sum = na = nb = 0;
        /* Dispatch once per vector. Sum in the original order, with
         * exactly the same distance and zero-norm rules as the scalar VM. */
        if (ins->op == OP_L2_DISTANCE) {
            for (i = 0; i < n; i++) {
                x = double_at(&args[0], i) - double_at(&args[1], i);
                sum += x * x;
            }
        } else if (ins->op == OP_L1_DISTANCE) {
            for (i = 0; i < n; i++) {
                x = double_at(&args[0], i);
                y = double_at(&args[1], i);
                sum += x > y ? x - y : y - x;
            }
        } else if (ins->op == OP_NEG_INNER_PRODUCT || ins->op == OP_INNER_PRODUCT) {
            for (i = 0; i < n; i++) sum += double_at(&args[0], i) * double_at(&args[1], i);
        } else {
            for (i = 0; i < n; i++) {
                x = double_at(&args[0], i);
                y = double_at(&args[1], i);
                sum += x * y;
                na += x * x;
                nb += y * y;
            }
        }
        if (ins->op == OP_L2_DISTANCE) sum = sqrt(sum);
        else if (ins->op == OP_NEG_INNER_PRODUCT) sum = -sum;
        else if (ins->op == OP_COSINE_DISTANCE || ins->op == OP_SPACESHIP) {
            if (na == 0 || nb == 0) return DB_OK;
            sum = 1.0 - sum / (sqrt(na) * sqrt(nb));
            if (sum < 0) sum = 0;
            if (sum > 2) sum = 2;
        }
        return db_double_value(s->db, sum, ins->offset, out);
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
    status = view_vector(s->db, &args[0], &a);
    if (status != DB_OK) return status;
    if (ins->op == OP_VECTOR_DIMS || ins->op == OP_VECTOR_NORM || ins->op == OP_L2_NORMALIZE) {
        sum = 0;
        for (i = 0; i < a.count; i++) sum += a.values[i] * a.values[i];
        if (ins->op == OP_VECTOR_DIMS) {
            out->type = DB_INTEGER;
            out->u.basic.integer = (long)a.count;
            release(s->db, &a);
            return DB_OK;
        }
        if (ins->op == OP_VECTOR_NORM) {
            release(s->db, &a);
            return db_double_value(s->db, sqrt(sum), ins->offset, out);
        }
        {
            /* L2_NORMALIZE: the vector over its norm (a zero vector stays). */
            db_value_t *elements;
            double norm;
            norm = sqrt(sum);
            elements = (db_value_t *)db_alloc(s->db, (a.count ? a.count : 1) * sizeof(*elements));
            if (!elements) { release(s->db, &a); return db_alloc_error(s->db); }
            for (i = 0; i < a.count; i++) {
                db_value_clear(&elements[i]);
                elements[i].type = DB_DOUBLE;
                elements[i].u.real = norm > 0 ? a.values[i] / norm : 0.0;
            }
            status = db_collection_pack(s->db, s, DB_ARRAY + DB_DOUBLE, elements, a.count, out);
            db_free(s->db, elements);
            release(s->db, &a);
            return status;
        }
    }
    status = view_vector(s->db, &args[1], &b);
    if (status != DB_OK) { release(s->db, &a); return status; }
    if (a.count != b.count) {
        char message[96];
        sprintf(message, "different vector dimensions %lu and %lu", (unsigned long)a.count, (unsigned long)b.count);
        release(s->db, &a);
        release(s->db, &b);
        return db_fail_state(s->db, "22000", DB_TYPE, ins->offset, message);
    }
    sum = na = nb = 0;
    for (i = 0; i < a.count; i++) {
        x = a.values[i];
        y = b.values[i];
        switch (ins->op) {
        case OP_L2_DISTANCE: sum += (x - y) * (x - y); break;
        case OP_L1_DISTANCE: sum += x > y ? x - y : y - x; break;
        case OP_INNER_PRODUCT: case OP_NEG_INNER_PRODUCT: sum += x * y; break;
        default: sum += x * y; na += x * x; nb += y * y; break;
        }
    }
    release(s->db, &a);
    release(s->db, &b);
    switch (ins->op) {
    case OP_L2_DISTANCE: sum = sqrt(sum); break;
    case OP_NEG_INNER_PRODUCT: sum = -sum; break;
    case OP_L1_DISTANCE: case OP_INNER_PRODUCT: break;
    default:
        /* Cosine distance; a zero vector has no direction: NULL (pgvector
         * gives NaN, which DOUBLE PRECISION has not here). */
        if (na == 0 || nb == 0) return DB_OK;
        sum = 1.0 - sum / (sqrt(na) * sqrt(nb));
        if (sum < 0) sum = 0;
        if (sum > 2) sum = 2;
        break;
    }
    return db_double_value(s->db, sum, ins->offset, out);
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
