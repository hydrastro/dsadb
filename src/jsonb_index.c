/* An index of a JSONB column's documents that answers @>, ?, ?| and ?&
 * (PostgreSQL's GIN over jsonb, as jsonb_ops and jsonb_path_ops together),
 * and of an array column's elements that answers @>, <@ and && (its GIN
 * over arrays, array_ops).
 *
 * Built when a query first asks it, and kept as an inverted index (DSA's
 * ds_inverted_index_t): a document for each row version, its terms
 *  - 'k' and a key: each top-level key of an object, each string of a
 *    top-level array, a string document itself (what ? finds), exactly;
 *  - 'p' and a path's hash: each object member's path of keys, arrays
 *    passed through;
 *  - 'v', a path's hash and a value's hash: each scalar at its path, equal
 *    values hashing alike (numbers by value).
 * A query's terms name the candidates: ? one key, ?| any, ?& all of them,
 * exactly; a @> b every path and every scalar of b, a superset of the
 * matches that the WHERE then judges (array positions and containers are
 * not in the terms, and hashes may meet); a jsonpath's @? and @@ the
 * clauses its true answers need (jsonpath.c), each the rows of all its
 * terms, together. Writes note their slots, as for the text index
 * (fts.c), and the next query folds them in. */
#include "jsonb.h"

#include <dsa/structures/inverted_index.h>
#include <stdlib.h>
#include <string.h>

#define JSON_PENDING_FLOOR 4096

struct db_index_json {
    db_t *db;
    ds_inverted_index_t inv;       /* Documents and their terms. */
    ds_vec_t doc_slot;             /* size_t by document: the slot it was added for. */
    ds_vec_t slot_doc;             /* size_t by slot: its current document, DB_NONE for none. */
    ds_vec_t pending;              /* size_t: slots written since the last query. */
    ds_vec_t bytes;                /* Scratch: one document's terms, end to end. */
    ds_vec_t ends;                 /* size_t: where each term ends in bytes. */
    ds_vec_t tokens;               /* ds_invidx_term_t: scratch for one document. */
    size_t next_doc;
    unsigned long version;
    db_row_holder_t held;          /* An evicted row read for a document (evict.c). */
};

void db_json_drop(db_index_t *ix)
{
    struct db_index_json *x;
    x = ix->json;
    if (!x) return;
    ix->json = NULL;
    db_row_holder_release(x->db, &x->held);
    ds_invidx_destroy(&x->inv);
    ds_vec_destroy(&x->doc_slot);
    ds_vec_destroy(&x->slot_doc);
    ds_vec_destroy(&x->pending);
    ds_vec_destroy(&x->bytes);
    ds_vec_destroy(&x->ends);
    ds_vec_destroy(&x->tokens);
    db_free(x->db, x);
}

void db_json_note(db_index_t *ix, size_t slot)
{
    struct db_index_json *x;
    x = ix->json;
    if (!x) return;
    /* Past many writes a rebuild costs less than folding them in. */
    if (ds_vec_size(&x->pending) >= JSON_PENDING_FLOOR &&
        ds_vec_size(&x->pending) >= ds_invidx_documents(&x->inv) / 2) {
        db_json_drop(ix);
        return;
    }
    if (ds_vec_push(&x->pending, &slot) != DS_OK) db_json_drop(ix);
}

int db_json_index_built(const db_index_t *ix)
{
    return ix->json != NULL;
}

/* ---- terms ------------------------------------------------------------------ */

typedef struct terms {
    ds_vec_t *bytes, *ends;
    int failed;
} terms_t;

static unsigned long fnv(unsigned long h, const void *p, size_t n)
{
    const unsigned char *b;
    size_t i;
    b = (const unsigned char *)p;
    for (i = 0; i < n; i++) h = ((h ^ b[i]) * 16777619UL) & 0xFFFFFFFFUL;
    return h;
}

/* A path one key longer: its length, then its bytes. */
static unsigned long path_step(unsigned long path, const db_text_t *key)
{
    unsigned char length[4];
    length[0] = (unsigned char)(key->size >> 24);
    length[1] = (unsigned char)(key->size >> 16);
    length[2] = (unsigned char)(key->size >> 8);
    length[3] = (unsigned char)key->size;
    return fnv(fnv(path, length, 4), key->data, key->size);
}

unsigned long db_json_path_hash(unsigned long path, const db_text_t *key)
{
    return path_step(path, key);
}

static void put_word(unsigned char *at, unsigned long w)
{
    at[0] = (unsigned char)(w >> 24);
    at[1] = (unsigned char)(w >> 16);
    at[2] = (unsigned char)(w >> 8);
    at[3] = (unsigned char)w;
}

static void term(terms_t *t, int tag, const void *data, size_t n)
{
    unsigned char c;
    size_t i, end;
    if (t->failed) return;
    c = (unsigned char)tag;
    if (ds_vec_push(t->bytes, &c) != DS_OK) {
        t->failed = 1;
        return;
    }
    for (i = 0; i < n; i++)
        if (ds_vec_push(t->bytes, (const unsigned char *)data + i) != DS_OK) {
            t->failed = 1;
            return;
        }
    end = ds_vec_size(t->bytes);
    if (ds_vec_push(t->ends, &end) != DS_OK) t->failed = 1;
}

/* Paths and scalars, all the way down. */
static void walk(terms_t *t, const db_jsonb_t *v, unsigned long path, size_t depth)
{
    db_jsonb_t x;
    db_text_t key;
    unsigned char word[8];
    size_t i, n;
    unsigned long inner;
    if (depth > DB_JSONB_MAX_DEPTH) return;
    n = db_jsonb_count(v);
    if (db_jsonb_kind(v) == DB_JSONB_OBJECT) {
        for (i = 0; i < n && !t->failed; i++) {
            (void)db_jsonb_member_at(v, i, &key, &x);
            inner = path_step(path, &key);
            put_word(word, inner);
            term(t, 'p', word, 4);
            walk(t, &x, inner, depth + 1);
        }
        return;
    }
    if (db_jsonb_kind(v) == DB_JSONB_ARRAY) {
        for (i = 0; i < n && !t->failed; i++) {
            (void)db_jsonb_element(v, i, &x);
            walk(t, &x, path, depth + 1);
        }
        return;
    }
    put_word(word, path);
    put_word(word + 4, db_jsonb_hash(v));
    term(t, 'v', word, 8);
}

/* An array's terms: 'e' and the hash of each element that is not NULL,
 * equal elements hashing alike (numbers by value, as GROUP BY's), and 'z'
 * for an empty array, which <@ finds in any other. */
static int elements(terms_t *t, db_t *db, const db_value_t *v)
{
    db_value_t *e;
    size_t n, i;
    unsigned char word[4];
    if (db_collection_unpack(db, v, &e, &n) != DB_OK) return 0;
    if (!n) term(t, 'z', NULL, 0);
    for (i = 0; i < n; i++)
        if (e[i].type != DB_NULL) {
            put_word(word, db_tuple_hash(&e[i], 1));
            term(t, 'e', word, 4);
        }
    db_free(db, e);
    return 1;
}

/* What ? finds of a document. */
static void keys(terms_t *t, const db_jsonb_t *v)
{
    db_jsonb_t x;
    db_text_t key;
    size_t i, n;
    n = db_jsonb_count(v);
    if (db_jsonb_kind(v) == DB_JSONB_OBJECT)
        for (i = 0; i < n; i++) {
            (void)db_jsonb_member_at(v, i, &key, &x);
            term(t, 'k', key.data, key.size);
        }
    else if (db_jsonb_kind(v) == DB_JSONB_ARRAY)
        for (i = 0; i < n; i++) {
            (void)db_jsonb_element(v, i, &x);
            if (db_jsonb_kind(&x) == DB_JSONB_STRING && db_jsonb_scalar(&x, &key)) term(t, 'k', key.data, key.size);
        }
    else if (db_jsonb_kind(v) == DB_JSONB_STRING && db_jsonb_scalar(v, &key))
        term(t, 'k', key.data, key.size);
}

/* The terms gathered, as DSA takes them. */
static int tokens(ds_vec_t *bytes, ds_vec_t *ends, ds_vec_t *out)
{
    ds_invidx_term_t token;
    const unsigned char *data;
    const size_t *end;
    size_t i, start;
    ds_vec_clear(out);
    data = (const unsigned char *)ds_vec_data(bytes);
    end = (const size_t *)ds_vec_data(ends);
    for (i = start = 0; i < ds_vec_size(ends); i++) {
        token.text = data + start;
        token.length = end[i] - start;
        if (ds_vec_push(out, &token) != DS_OK) return 0;
        start = end[i];
    }
    return 1;
}

/* ---- building and keeping it ------------------------------------------------------ */

/* The row's document under its next id: 0 when memory runs out. */
static int json_add(struct db_index_json *x, const db_table_t *t, const db_index_t *ix, size_t slot)
{
    const db_value_t *row, *v;
    db_jsonb_t root;
    terms_t g;
    size_t doc, none;
    row = slot < ds_vec_size((ds_vec_t *)&t->rows) ?
          db_row_peek(x->db, (db_table_t *)t, db_slot((db_table_t *)t, slot), &x->held) : NULL;
    if (!row) return 1;
    v = &row[ix->columns[0]];
    if (v->type != DB_JSONB && !db_is_array(v->type)) return 1;
    ds_vec_clear(&x->bytes);
    ds_vec_clear(&x->ends);
    g.bytes = &x->bytes;
    g.ends = &x->ends;
    g.failed = 0;
    if (v->type == DB_JSONB) {
        db_jsonb_of(v, &root);
        keys(&g, &root);
        walk(&g, &root, DB_JSON_PATH_ROOT, 0);
    } else if (!elements(&g, x->db, v)) return 0;
    doc = x->next_doc;
    if (g.failed || !tokens(&x->bytes, &x->ends, &x->tokens) ||
        ds_invidx_add(&x->inv, doc, (const ds_invidx_term_t *)ds_vec_data(&x->tokens), ds_vec_size(&x->tokens)) !=
            DS_OK ||
        ds_vec_push(&x->doc_slot, &slot) != DS_OK)
        return 0;
    x->next_doc++;
    none = DB_NONE;
    if (ds_vec_size(&x->slot_doc) <= slot && ds_vec_resize(&x->slot_doc, slot + 1, &none) != DS_OK) return 0;
    *(size_t *)ds_vec_at(&x->slot_doc, slot) = doc;
    return 1;
}

static db_status_t json_build(db_t *db, const db_table_t *t, db_index_t *ix)
{
    struct db_index_json *x;
    ds_invidx_options_t options;
    size_t i, rows;
    x = (struct db_index_json *)db_calloc(db, 1, sizeof(*x));
    if (!x) return db_alloc_error(db);
    memset(&options, 0, sizeof(options));
    options.mode = DS_INVIDX_DOCUMENT;
    if (ds_invidx_init_opts(&x->inv, &options, &db->context) != DS_OK) {
        db_free(db, x);
        return db_alloc_error(db);
    }
    x->db = db;
    x->version = t->version;
    ds_vec_init(&x->doc_slot, sizeof(size_t), &db->context);
    ds_vec_init(&x->slot_doc, sizeof(size_t), &db->context);
    ds_vec_init(&x->pending, sizeof(size_t), &db->context);
    ds_vec_init(&x->bytes, 1, &db->context);
    ds_vec_init(&x->ends, sizeof(size_t), &db->context);
    ds_vec_init(&x->tokens, sizeof(ds_invidx_term_t), &db->context);
    ix->json = x;
    rows = ds_vec_size((ds_vec_t *)&t->rows);
    for (i = 0; i < rows; i++)
        if (!json_add(x, t, ix, i)) break;
    db_row_holder_release(db, &x->held);
    if (i < rows) {
        db_json_drop(ix);
        return db_alloc_error(db);
    }
    return DB_OK;
}

static int compare_slots(const void *a, const void *b)
{
    size_t x, y;
    x = *(const size_t *)a;
    y = *(const size_t *)b;
    return (x > y) - (x < y);
}

/* Current for a query: built, or the noted writes folded in. */
static db_status_t json_ready(db_t *db, const db_table_t *t, db_index_t *ix)
{
    struct db_index_json *x;
    size_t i, live, *slots, *doc;
    x = ix->json;
    live = ds_vec_size((ds_vec_t *)&t->rows) - t->holes;
    if (x && (x->version != t->version || ds_invidx_documents(&x->inv) > live + live / 2 + JSON_PENDING_FLOOR ||
              ds_invidx_deleted(&x->inv) > ds_invidx_documents(&x->inv) + JSON_PENDING_FLOOR)) {
        db_json_drop(ix);
        x = NULL;
    }
    if (!x) return json_build(db, t, ix);
    if (!ds_vec_size(&x->pending)) return DB_OK;
    slots = (size_t *)ds_vec_data(&x->pending);
    qsort(slots, ds_vec_size(&x->pending), sizeof(size_t), compare_slots);
    for (i = 0; i < ds_vec_size(&x->pending); i++) {
        if (i && slots[i] == slots[i - 1]) continue;
        if (slots[i] < ds_vec_size(&x->slot_doc)) {
            doc = (size_t *)ds_vec_at(&x->slot_doc, slots[i]);
            if (*doc != DB_NONE) ds_invidx_remove(&x->inv, *doc);
            *doc = DB_NONE;
        }
        if (!json_add(x, t, ix, slots[i])) {
            db_row_holder_release(db, &x->held);
            db_json_drop(ix);
            return db_alloc_error(db);
        }
    }
    db_row_holder_release(db, &x->held);
    ds_vec_clear(&x->pending);
    return DB_OK;
}

/* ---- answering ---------------------------------------------------------------------- */

/* The current rows of a result's documents into index_slots, in slot
 * order: 0 when memory runs out. */
static int result_slots(db_stmt_t *s, struct db_index_json *x, ds_invidx_result_t *result, size_t *count)
{
    const size_t *doc_slot, *slot_doc;
    size_t i, n, slot, slots, rows;
    n = 0;
    if (result->count > s->index_capacity) {
        size_t *grown;
        grown = (size_t *)db_alloc(s->db, result->count * sizeof(*grown));
        if (!grown) {
            ds_invidx_result_free(&x->inv, result);
            db_clear_error(s->db);
            return 0;
        }
        db_free(s->db, s->index_slots);
        s->index_slots = grown;
        s->index_capacity = result->count;
    }
    doc_slot = (const size_t *)ds_vec_data(&x->doc_slot);
    slot_doc = (const size_t *)ds_vec_data(&x->slot_doc);
    slots = ds_vec_size(&x->slot_doc);
    rows = ds_vec_size(&s->table->rows);
    for (i = 0; i < result->count; i++) {
        /* A row written since its document was added has a later one. */
        slot = doc_slot[result->docs[i]];
        if (slot >= slots || slot_doc[slot] != result->docs[i] || slot >= rows || !db_slot(s->table, slot)->stored)
            continue;
        s->index_slots[n++] = slot;
    }
    ds_invidx_result_free(&x->inv, result);
    /* Documents are added in slot order: rows written since come later. */
    for (i = 1; i < n && s->index_slots[i - 1] < s->index_slots[i]; i++) {}
    if (i < n) qsort(s->index_slots, n, sizeof(size_t), compare_slots);
    *count = n;
    return 1;
}

/* An array column's candidates for a op b, b fixed (the planner puts the
 * column first): for @> the rows with every element of b (none when b
 * has a NULL, every row when it is empty, which the index cannot narrow),
 * for && those with one of them, for <@ those with one of them or none at
 * all. Hashes may meet, so the WHERE judges them. */
static int array_candidates(db_stmt_t *s, db_index_t *ix, int type, int op, const db_value_t *query, size_t *count)
{
    struct db_index_json *x;
    ds_vec_t bytes, ends, toks;
    ds_invidx_result_t result;
    ds_invidx_term_t *t;
    db_value_t parsed, *e;
    terms_t g;
    size_t n, i, nulls;
    int all, ok;
    unsigned char word[4];
    all = op == OP_JSONB_CONTAINS || op == OP_ARRAY_CONTAINS;
    db_value_clear(&parsed);
    if (query->type == DB_TEXT) {
        /* '{a,b}': as the WHERE reads it, an array of the column's type. */
        db_column_t column;
        memset(&column, 0, sizeof(column));
        column.type = type;
        if (db_collection_literal(s, &column, query->u.basic.text.data, query->u.basic.text.size, &parsed) !=
            DB_OK) {
            db_clear_error(s->db);
            return 0;
        }
        query = &parsed;
    }
    if (!db_is_array(query->type) || db_collection_unpack(s->db, query, &e, &n) != DB_OK) {
        db_clear_error(s->db);
        return 0;
    }
    ds_vec_init(&bytes, 1, &s->db->context);
    ds_vec_init(&ends, sizeof(size_t), &s->db->context);
    ds_vec_init(&toks, sizeof(ds_invidx_term_t), &s->db->context);
    g.bytes = &bytes;
    g.ends = &ends;
    g.failed = 0;
    for (i = nulls = 0; i < n; i++)
        if (e[i].type == DB_NULL) nulls++;
        else {
            put_word(word, db_tuple_hash(&e[i], 1));
            term(&g, 'e', word, 4);
        }
    db_free(s->db, e);
    if (op == OP_JSONB_CONTAINED || op == OP_ARRAY_CONTAINED) term(&g, 'z', NULL, 0);
    ok = !g.failed && tokens(&bytes, &ends, &toks);
    *count = 0;
    if (ok && all && !ds_vec_size(&toks) && !nulls) ok = 0;
    else if (ok && (all ? !nulls : 1) && ds_vec_size(&toks)) {
        if (json_ready(s->db, s->table, ix) != DB_OK) ok = 0;
        else {
            x = ix->json;
            t = (ds_invidx_term_t *)ds_vec_data(&toks);
            n = ds_vec_size(&toks);
            memset(&result, 0, sizeof(result));
            ok = ds_invidx_boolean(&x->inv, all ? t : NULL, all ? n : 0, all ? NULL : t, all ? 0 : n, NULL, 0,
                                   &result) == DS_OK && result_slots(s, x, &result, count);
        }
    }
    ds_vec_destroy(&bytes);
    ds_vec_destroy(&ends);
    ds_vec_destroy(&toks);
    if (!ok) db_clear_error(s->db);
    return ok;
}

/* The slots of the documents with every term of one of a jsonpath's
 * clauses: 1 with them (none, when no row can answer true), 0 when the
 * index cannot narrow the rows. */
static int path_candidates(db_stmt_t *s, db_index_t *ix, int match, const db_value_t *query, size_t *count)
{
    db_jsonpath_clauses_t clauses;
    ds_invidx_term_t terms[DB_JSONPATH_TERMS];
    unsigned char bytes[DB_JSONPATH_TERMS][9];
    ds_invidx_result_t result;
    struct db_index_json *x;
    const size_t *doc_slot, *slot_doc;
    size_t c, i, n, slot, slots, rows, kept;
    if (!db_jsonpath_index_terms(s->db, query, match, &clauses)) return 0;
    if (json_ready(s->db, s->table, ix) != DB_OK) {
        db_clear_error(s->db);
        return 0;
    }
    x = ix->json;
    n = 0;
    for (c = 0; c < clauses.count; c++) {
        for (i = 0; i < clauses.terms[c]; i++) {
            const db_jsonpath_term_t *t;
            t = &clauses.term[c][i];
            bytes[i][0] = (unsigned char)t->tag;
            put_word(bytes[i] + 1, t->path);
            put_word(bytes[i] + 5, t->value);
            terms[i].text = bytes[i];
            terms[i].length = t->tag == 'v' ? 9 : 5;
        }
        memset(&result, 0, sizeof(result));
        if (ds_invidx_boolean(&x->inv, terms, clauses.terms[c], NULL, 0, NULL, 0, &result) != DS_OK) {
            db_clear_error(s->db);
            return 0;
        }
        if (n + result.count > s->index_capacity) {
            size_t *grown;
            grown = (size_t *)db_alloc(s->db, (n + result.count) * sizeof(*grown));
            if (!grown) {
                ds_invidx_result_free(&x->inv, &result);
                db_clear_error(s->db);
                return 0;
            }
            if (n) memcpy(grown, s->index_slots, n * sizeof(*grown));
            db_free(s->db, s->index_slots);
            s->index_slots = grown;
            s->index_capacity = n + result.count;
        }
        doc_slot = (const size_t *)ds_vec_data(&x->doc_slot);
        slot_doc = (const size_t *)ds_vec_data(&x->slot_doc);
        slots = ds_vec_size(&x->slot_doc);
        rows = ds_vec_size(&s->table->rows);
        for (i = 0; i < result.count; i++) {
            /* A row written since its document was added has a later one. */
            slot = doc_slot[result.docs[i]];
            if (slot >= slots || slot_doc[slot] != result.docs[i] || slot >= rows || !db_slot(s->table, slot)->stored)
                continue;
            s->index_slots[n++] = slot;
        }
        ds_invidx_result_free(&x->inv, &result);
    }
    if (n > 1) qsort(s->index_slots, n, sizeof(size_t), compare_slots);
    for (i = kept = 0; i < n; i++)
        if (!kept || s->index_slots[kept - 1] != s->index_slots[i]) s->index_slots[kept++] = s->index_slots[i];
    *count = kept;
    return 1;
}

/* The candidate rows of j op query, into index_slots in slot order: 1, or
 * 0 when the index cannot narrow them. exact: they are the matches. */
int db_json_candidates(db_stmt_t *s, db_index_t *ix, int op, const db_value_t *query, size_t *count, int *exact)
{
    struct db_index_json *x;
    ds_vec_t bytes, ends, toks;
    ds_invidx_result_t result;
    terms_t g;
    size_t n;
    int any, ok;
    db_value_t parsed;
    *count = 0;
    *exact = 0;
    if (s->table->disk) return 0;
    {
        const db_column_t *col;
        col = (const db_column_t *)ds_vec_at(&s->table->columns, ix->columns[0]);
        if (db_is_array(col->type)) return array_candidates(s, ix, col->type, op, query, count);
    }
    if (op == OP_JSONB_PATH_EXISTS || op == OP_JSONB_PATH_MATCH || op == OP_TS_MATCH)
        return path_candidates(s, ix, op != OP_JSONB_PATH_EXISTS, query, count);
    /* A quoted string, as the WHERE reads it: a document or a path. */
    db_value_clear(&parsed);
    if (query->type == DB_TEXT && op == OP_JSONB_CONTAINS) {
        if (db_jsonb_value(s->db, query->u.basic.text.data, query->u.basic.text.size, 0, &parsed) != DB_OK) {
            db_clear_error(s->db);
            return 0;
        }
        query = &parsed;
    } else if (query->type == DB_TEXT && op != OP_JSONB_EXISTS) {
        db_column_t column;
        memset(&column, 0, sizeof(column));
        column.type = DB_ARRAY + DB_TEXT;
        if (db_collection_literal(s, &column, query->u.basic.text.data, query->u.basic.text.size, &parsed) !=
            DB_OK) {
            db_clear_error(s->db);
            return 0;
        }
        query = &parsed;
    }
    if (op == OP_JSONB_CONTAINS ? query->type != DB_JSONB :
        op == OP_JSONB_EXISTS ? query->type != DB_TEXT : query->type != DB_ARRAY + DB_TEXT) {
        if (parsed.type == DB_JSONB) db_value_release(s->db, &parsed);
        return 0;
    }
    ds_vec_init(&bytes, 1, &s->db->context);
    ds_vec_init(&ends, sizeof(size_t), &s->db->context);
    ds_vec_init(&toks, sizeof(ds_invidx_term_t), &s->db->context);
    g.bytes = &bytes;
    g.ends = &ends;
    g.failed = 0;
    any = 0;
    if (op == OP_JSONB_CONTAINS) {
        db_jsonb_t root;
        db_jsonb_of(query, &root);
        walk(&g, &root, DB_JSON_PATH_ROOT, 0);
    } else if (op == OP_JSONB_EXISTS) term(&g, 'k', query->u.basic.text.data, query->u.basic.text.size);
    else {
        /* NULL keys are skipped, as ?| and ?& skip them. */
        size_t offset;
        int valid;
        long integer;
        db_text_t key;
        char buffer[DB_ELEMENT_BUFFER];
        offset = 0;
        while (db_collection_next(&query->u.basic.text, DB_TEXT, &offset, &valid, &integer, &key, buffer))
            if (valid) term(&g, 'k', key.data, key.size);
        any = op == OP_JSONB_EXISTS_ANY;
    }
    if (parsed.type == DB_JSONB) db_value_release(s->db, &parsed);
    ok = !g.failed && tokens(&bytes, &ends, &toks);
    /* No term: ?| finds nothing; @> and ?& every row may pass. */
    if (ok && !ds_vec_size(&toks) && !any) ok = 0;
    if (ok && ds_vec_size(&toks) && json_ready(s->db, s->table, ix) != DB_OK) {
        db_clear_error(s->db);
        ok = 0;
    }
    memset(&result, 0, sizeof(result));
    x = ix->json;
    if (ok && ds_vec_size(&toks)) {
        ds_invidx_term_t *t;
        t = (ds_invidx_term_t *)ds_vec_data(&toks);
        n = ds_vec_size(&toks);
        if (ds_invidx_boolean(&x->inv, any ? NULL : t, any ? 0 : n, any ? t : NULL, any ? n : 0, NULL, 0, &result) !=
            DS_OK)
            ok = 0;
    }
    ds_vec_destroy(&bytes);
    ds_vec_destroy(&ends);
    ds_vec_destroy(&toks);
    if (!ok) {
        db_clear_error(s->db);
        return 0;
    }
    n = 0;
    if (result.count && !result_slots(s, x, &result, &n)) return 0;
    *count = n;
    *exact = op != OP_JSONB_CONTAINS;
    return 1;
}

/* integrity_check: every live row with a document has its current one. */
db_status_t db_json_check(db_t *db, db_table_t *t, db_index_t *ix)
{
    struct db_index_json *x;
    size_t slot, doc, rows;
    x = ix->json;
    if (!x || ds_vec_size(&x->pending)) return DB_OK;
    rows = ds_vec_size(&t->rows);
    for (slot = 0; slot < rows; slot++) {
        const db_value_t *row;
        if (!db_slot(t, slot)->stored) continue;
        row = db_row_peek(db, t, db_slot(t, slot), &x->held);
        if (!row || (row[ix->columns[0]].type != DB_JSONB && !db_is_array(row[ix->columns[0]].type))) continue;
        doc = slot < ds_vec_size(&x->slot_doc) ? *(size_t *)ds_vec_at(&x->slot_doc, slot) : DB_NONE;
        if (doc == DB_NONE || !ds_invidx_contains(&x->inv, doc) || *(size_t *)ds_vec_at(&x->doc_slot, doc) != slot) {
            db_row_holder_release(db, &x->held);
            return db_fail(db, DB_CORRUPT, 0, "a JSONB index misses a row");
        }
    }
    db_row_holder_release(db, &x->held);
    return DB_OK;
}
