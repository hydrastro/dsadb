/* JSONB's operators and functions, as PostgreSQL's, over the binary form
 * (jsonb.c): -> and ->> (a member by key, an element by position, from
 * the end when negative), #> and #>> (a path of text[]), @> and <@, ?,
 * ?| and ?&, || and - and #-, and jsonb_typeof, jsonb_array_length,
 * jsonb_extract_path[_text], jsonb_set, jsonb_insert, jsonb_strip_nulls,
 * jsonb_pretty, jsonb_build_object, jsonb_build_array and to_jsonb.
 *
 * Reading navigates the document in place. A new document is written as
 * JSON text, the parts it keeps copied as they are, and encoded once. */
#include "jsonb.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* A path's steps kept: more than a document's depth find nothing. */
#define PATH_STEPS (DB_JSONB_MAX_DEPTH + 2)

/* ---- arguments --------------------------------------------------------------- */

int db_jsonb_argument(int op, size_t k)
{
    switch (op) {
    case OP_JSONB_BUILD_OBJECT: case OP_JSONB_BUILD_ARRAY: case OP_TO_JSONB: case OP_JSONB_PAIR:
        return DB_NULL;
    case OP_JSON_OBJECT_ARRAYS:
        /* json_object's keys and values: text[]. */
        return DB_ARRAY + DB_TEXT;
    case OP_JSONB_CONTAINS: case OP_JSONB_CONTAINED: case OP_JSONB_CONCAT:
        return DB_JSONB;
    case OP_JSONB_PATH: case OP_JSONB_PATH_TEXT: case OP_JSONB_DELETE_PATH: case OP_JSONB_EXISTS_ANY:
    case OP_JSONB_EXISTS_ALL:
        return k == 0 ? DB_JSONB : DB_ARRAY + DB_TEXT;
    case OP_JSONB_SET: case OP_JSONB_INSERT:
        return k == 1 ? DB_ARRAY + DB_TEXT : k == 3 ? DB_NULL : DB_JSONB;
    case OP_JSONB_PATH_EXISTS: case OP_JSONB_PATH_MATCH: case OP_JSONB_PATH_EXISTS_FN: case OP_JSONB_PATH_MATCH_FN:
    case OP_JSONB_PATH_QUERY_FIRST: case OP_JSONB_PATH_QUERY_ARRAY:
        /* The target, the path (text), $variables, silent. */
        return k == 0 || k == 2 ? DB_JSONB : DB_NULL;
    case OP_JSONPATH_IN: case OP_JSON_IN: case OP_JSON_SPLIT:
        return DB_NULL;
    default:
        return k == 0 ? DB_JSONB : DB_NULL;
    }
}

/* Reads of a document that take a json value too, a string here (->,
 * ->>, #>, #>>, json_typeof, json_array_length, json_extract_path[_text],
 * json_strip_nulls, json_each and its kin): it reads as the document. */
static int json_text_reader(int op)
{
    switch (op) {
    case OP_JSONB_GET: case OP_JSONB_GET_TEXT: case OP_JSONB_PATH: case OP_JSONB_PATH_TEXT: case OP_JSONB_TYPEOF:
    case OP_JSONB_ARRAY_LENGTH: case OP_JSONB_EXTRACT_PATH: case OP_JSONB_EXTRACT_PATH_TEXT:
    case OP_JSONB_STRIP_NULLS: case OP_JSONB_PRETTY: case OP_JSONB_ITEMS: case OP_JSONB_ITEM_KEY:
    case OP_JSONB_ITEM_VALUE: case OP_JSONB_ITEM_TEXT:
        return 1;
    default:
        return 0;
    }
}

static int loose(int actual, int wanted)
{
    return actual == wanted || actual == DB_NULL || actual == DB_UNKNOWN;
}

static int known_type(int type)
{
    return type != DB_NULL && type != DB_UNKNOWN;
}

/* An argument of op at k that is no document or path. */
static int other_argument(int op, size_t k, int actual)
{
    switch (op) {
    case OP_JSONB_PATH_EXISTS: case OP_JSONB_PATH_MATCH: case OP_JSONB_PATH_EXISTS_FN: case OP_JSONB_PATH_MATCH_FN:
    case OP_JSONB_PATH_QUERY_FIRST: case OP_JSONB_PATH_QUERY_ARRAY: case OP_JSONPATH_IN:
        return loose(actual, k == 3 ? DB_BOOLEAN : DB_TEXT);
    case OP_JSONB_SET: case OP_JSONB_INSERT:
        return loose(actual, DB_BOOLEAN);
    case OP_JSONB_GET: case OP_JSONB_GET_TEXT:
        return loose(actual, DB_TEXT) || actual == DB_INTEGER || actual == DB_BIGINT;
    case OP_JSONB_DELETE:
        return loose(actual, DB_TEXT) || actual == DB_INTEGER || actual == DB_BIGINT || actual == DB_ARRAY + DB_TEXT;
    case OP_JSONB_ITEMS: case OP_JSONB_ITEM_KEY: case OP_JSONB_ITEM_VALUE: case OP_JSONB_ITEM_TEXT:
        return loose(actual, DB_INTEGER) || actual == DB_BIGINT;
    case OP_JSON_IN:
        return loose(actual, DB_TEXT) || actual == DB_JSONB;
    case OP_JSON_SPLIT:
        return k ? loose(actual, DB_INTEGER) : loose(actual, DB_TEXT) || actual == DB_JSONB;
    default:
        return loose(actual, DB_TEXT);
    }
}

/* The json functions' operands and their text results. */
static db_status_t json_build_type(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, int *out)
{
    size_t i;
    int actual;
    if (ins->op == OP_JSON_BUILD_OBJECT && ins->index % 2)
        return db_fail_state(s->db, "22023", DB_TYPE, ins->offset, "argument list must have even number of elements");
    for (i = 0; i < ins->index; i++) {
        actual = (int)args[i].u.basic.integer;
        if (actual == DB_PAIR) goto mismatch;
        if (ins->op == OP_ROW_TO_JSON && !i && known_type(actual) && actual != DB_RECORD &&
            !db_is_collection(actual))
            goto mismatch;
        if (ins->op == OP_ROW_TO_JSON && i == 1 && !loose(actual, DB_BOOLEAN)) goto mismatch;
        if (ins->op == OP_JSON_OBJECT_ARRAYS && known_type(actual) && !db_is_array(actual)) goto mismatch;
    }
    *out = DB_TEXT;
    return DB_OK;
mismatch:
    return db_fail_state(s->db, "42883", DB_TYPE, ins->offset, "a json function takes no argument of this type");
}

db_status_t db_jsonb_type(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, int *out)
{
    size_t i;
    int op, actual, wanted;
    op = ins->op;
    if (DB_JSON_BUILD_OP(op)) return json_build_type(s, ins, args, out);
    if (op == OP_JSONB_BUILD_OBJECT && ins->index % 2)
        return db_fail_state(s->db, "22023", DB_TYPE, ins->offset, "argument list must have even number of elements");
    for (i = 0; i < ins->index; i++) {
        actual = (int)args[i].u.basic.integer;
        wanted = db_jsonb_argument(op, i);
        if (op == OP_JSONB_BUILD_OBJECT || op == OP_JSONB_BUILD_ARRAY || op == OP_TO_JSONB || op == OP_JSONB_PAIR) {
            if (actual == DB_PAIR) goto mismatch;
            continue;
        }
        if (!i && actual == DB_TEXT && json_text_reader(op)) continue;
        if (wanted == DB_NULL ? !other_argument(op, i, actual) : !loose(actual, wanted)) goto mismatch;
    }
    /* A json value's parts are json, its text as written. */
    if (ins->index && (int)args[0].u.basic.integer == DB_TEXT &&
        (op == OP_JSONB_GET || op == OP_JSONB_PATH || op == OP_JSONB_EXTRACT_PATH || op == OP_JSONB_STRIP_NULLS ||
         op == OP_JSONB_ITEM_VALUE)) {
        *out = DB_TEXT;
        return DB_OK;
    }
    switch (op) {
    case OP_JSONB_GET_TEXT: case OP_JSONB_PATH_TEXT: case OP_JSONB_EXTRACT_PATH_TEXT: case OP_JSONB_TYPEOF:
    case OP_JSONB_PRETTY: case OP_JSONB_ITEM_KEY: case OP_JSONB_ITEM_TEXT: case OP_JSONPATH_IN: case OP_JSON_IN:
        *out = DB_TEXT;
        break;
    case OP_JSONB_CONTAINS: case OP_JSONB_CONTAINED: case OP_JSONB_EXISTS: case OP_JSONB_EXISTS_ANY:
    case OP_JSONB_EXISTS_ALL: case OP_JSONB_PATH_EXISTS: case OP_JSONB_PATH_MATCH: case OP_JSONB_PATH_EXISTS_FN:
    case OP_JSONB_PATH_MATCH_FN:
        *out = DB_BOOLEAN;
        break;
    case OP_JSONB_ARRAY_LENGTH: case OP_JSONB_ITEMS:
        *out = DB_INTEGER;
        break;
    default:
        *out = DB_JSONB;
    }
    return DB_OK;
mismatch:
    return db_fail_state(s->db, "42883", DB_TYPE, ins->offset,
                         "a jsonb operator or function takes no argument of this type");
}

/* ---- building documents -------------------------------------------------------- */

typedef db_jsonb_builder_t jbuild_t;

static int reserve(jbuild_t *b, size_t n)
{
    size_t room;
    char *grown;
    if (b->failed) return 0;
    if (n <= b->room - b->size) return 1;
    room = b->room ? b->room : 256;
    while (room - b->size < n) {
        if (room > ((size_t)-1) / 2) {
            b->failed = 1;
            return 0;
        }
        room *= 2;
    }
    grown = (char *)db_alloc(b->db, room);
    if (!grown) {
        b->failed = 1;
        return 0;
    }
    if (b->size) memcpy(grown, b->data, b->size);
    db_free(b->db, b->data);
    b->data = grown;
    b->room = room;
    return 1;
}

static void put(jbuild_t *b, const char *s, size_t n)
{
    if (!n || !reserve(b, n)) return;
    memcpy(b->data + b->size, s, n);
    b->size += n;
}

static void puts_(jbuild_t *b, const char *s)
{
    put(b, s, strlen(s));
}

static void comma(jbuild_t *b, int *first)
{
    if (!*first) put(b, ",", 1);
    *first = 0;
}

/* A value of a document, in its document form (in json text, as jsonb's
 * output writes it, as PostgreSQL's json functions do). */
static void put_value(jbuild_t *b, const db_jsonb_t *v)
{
    size_t n;
    int form;
    form = b->json ? DB_JSONB_TEXT_SQL : DB_JSONB_TEXT_DOCUMENT;
    n = db_jsonb_text(v, form, NULL, 0);
    if (!reserve(b, n)) return;
    (void)db_jsonb_text(v, form, b->data + b->size, n);
    b->size += n;
}

/* A value of type json: the JSON it is, as it is written, spaces around
 * it too (22P02 if it is no JSON). */
static void put_json(jbuild_t *b, const char *s, size_t n)
{
    int valid;
    if (b->failed) return;
    valid = db_json_valid(b->db, s, n);
    if (valid <= 0) {
        if (!valid) b->invalid = 1;
        b->failed = 1;
        return;
    }
    put(b, s, n);
}

/* The separator before a member or an element: "," in json text's nested
 * values and in documents, ",\n " at a pretty value's top level. */
static void member_comma(jbuild_t *b, int *first, int pretty)
{
    if (!*first) put(b, pretty ? ",\n " : ",", pretty ? 3 : 1);
    *first = 0;
}

/* A JSON string, escaped as PostgreSQL's escape_json does. */
static void put_string(jbuild_t *b, const char *s, size_t n)
{
    static const char hex[] = "0123456789abcdef";
    char esc[6];
    size_t i, run;
    if (!n) {
        put(b, "\"\"", 2);
        return;
    }
    put(b, "\"", 1);
    run = 0;
    for (i = 0; i < n; i++) {
        unsigned char c;
        size_t k;
        c = (unsigned char)s[i];
        if (c >= 32 && c != '"' && c != '\\') continue;
        put(b, s + run, i - run);
        run = i + 1;
        esc[0] = '\\';
        k = 2;
        switch (c) {
        case '\b': esc[1] = 'b'; break;
        case '\f': esc[1] = 'f'; break;
        case '\n': esc[1] = 'n'; break;
        case '\r': esc[1] = 'r'; break;
        case '\t': esc[1] = 't'; break;
        case '"': case '\\': esc[1] = (char)c; break;
        default:
            esc[1] = 'u';
            esc[2] = esc[3] = '0';
            esc[4] = hex[c >> 4];
            esc[5] = hex[c & 15];
            k = 6;
        }
        put(b, esc, k);
    }
    put(b, s + run, n - run);
    put(b, "\"", 1);
}

static void builder(db_stmt_t *s, jbuild_t *b)
{
    memset(b, 0, sizeof(*b));
    b->db = s->db;
}

static void drop(jbuild_t *b)
{
    db_free(b->db, b->data);
    b->data = NULL;
}

/* The text built, encoded as the result in the statement's text. */
static db_status_t finish(db_stmt_t *s, jbuild_t *b, size_t offset, db_value_t *out)
{
    db_value_t made;
    db_status_t status;
    char *copy;
    size_t size;
    if (b->failed) {
        drop(b);
        if (b->invalid) return db_fail_state(s->db, "22P02", DB_TYPE, offset, "invalid input syntax for type json");
        return db_alloc_error(s->db);
    }
    if (b->json) {
        /* json text: as written, in the statement's text memory. */
        copy = (char *)db_text_alloc(s, b->size + 1);
        if (copy && b->size) memcpy(copy, b->data, b->size);
        drop(b);
        if (!copy) return db_alloc_error(s->db);
        copy[size = b->size] = '\0';
        db_value_clear(out);
        out->type = DB_TEXT;
        out->u.basic.text.data = copy;
        out->u.basic.text.size = size;
        return DB_OK;
    }
    status = db_jsonb_value(s->db, b->data ? b->data : "", b->size, offset, &made);
    drop(b);
    if (status != DB_OK) return status;
    size = made.u.basic.text.size;
    copy = (char *)db_text_alloc(s, size + 1);
    if (copy) memcpy(copy, made.u.basic.text.data, size);
    db_value_release(s->db, &made);
    if (!copy) return db_alloc_error(s->db);
    db_value_clear(out);
    out->type = DB_JSONB;
    out->u.basic.text.data = copy;
    out->u.basic.text.size = size;
    return DB_OK;
}

/* A part of a document (a member's value, an element) as a document. */
static db_status_t part(db_stmt_t *s, const db_jsonb_t *v, db_value_t *out)
{
    char *copy;
    copy = (char *)db_text_alloc(s, v->size + 2);
    if (!copy) return db_alloc_error(s->db);
    copy[0] = DB_JSONB_VERSION;
    memcpy(copy + 1, v->at, v->size);
    db_value_clear(out);
    out->type = DB_JSONB;
    out->u.basic.text.data = copy;
    out->u.basic.text.size = v->size + 1;
    return DB_OK;
}

static db_status_t text_result(db_stmt_t *s, const char *text, size_t n, db_value_t *out)
{
    char *copy;
    copy = (char *)db_text_alloc(s, n + 1);
    if (!copy) return db_alloc_error(s->db);
    if (n) memcpy(copy, text, n);
    copy[n] = '\0';
    db_value_clear(out);
    out->type = DB_TEXT;
    out->u.basic.text.data = copy;
    out->u.basic.text.size = n;
    return DB_OK;
}

/* A part as ->> gives it: a string's own text, null as NULL, any other
 * value as PostgreSQL prints it. */
static db_status_t part_text(db_stmt_t *s, const db_jsonb_t *v, db_value_t *out)
{
    db_text_t scalar;
    char *copy;
    size_t n;
    db_value_clear(out);
    if (db_jsonb_kind(v) == DB_JSONB_NULL) return DB_OK;
    if (db_jsonb_kind(v) == DB_JSONB_STRING) {
        (void)db_jsonb_scalar(v, &scalar);
        return text_result(s, scalar.data, scalar.size, out);
    }
    n = db_jsonb_text(v, DB_JSONB_TEXT_SQL, NULL, 0);
    copy = (char *)db_text_alloc(s, n + 1);
    if (!copy) return db_alloc_error(s->db);
    (void)db_jsonb_text(v, DB_JSONB_TEXT_SQL, copy, n);
    copy[n] = '\0';
    out->type = DB_TEXT;
    out->u.basic.text.data = copy;
    out->u.basic.text.size = n;
    return DB_OK;
}

static void boolean(db_value_t *out, int yes)
{
    db_value_clear(out);
    out->type = DB_BOOLEAN;
    out->u.basic.integer = yes != 0;
}

static db_status_t refuse(db_stmt_t *s, const db_instruction_t *ins, const char *what)
{
    return db_fail_state(s->db, "22023", DB_RANGE, ins->offset, what);
}

/* ---- reading -------------------------------------------------------------------- */

/* A position as PostgreSQL's strtoint reads a path step: blanks, a sign,
 * digits, within a 32-bit int. 1 with it, or 0. */
static int position_of(const char *t, size_t n, long *out)
{
    unsigned long v;
    size_t i;
    int negative, digits, over;
    i = 0;
    while (i < n && (t[i] == ' ' || (t[i] >= '\t' && t[i] <= '\r'))) i++;
    negative = 0;
    if (i < n && (t[i] == '+' || t[i] == '-')) negative = t[i++] == '-';
    v = 0;
    digits = over = 0;
    for (; i < n && t[i] >= '0' && t[i] <= '9'; i++) {
        unsigned long d;
        d = (unsigned long)(t[i] - '0');
        digits = 1;
        if (v > 214748364UL || (v == 214748364UL && d > 8)) over = 1;
        else v = v * 10 + d;
    }
    if (!digits || i != n || over || (!negative && v > 2147483647UL)) return 0;
    *out = negative && v ? -(long)(v - 1) - 1 : (long)v;
    return 1;
}

static int position_text(const db_text_t *t, long *out)
{
    return position_of(t->data, t->size, out);
}

/* An array's element at a position, from the end when negative. */
static int element_at(const db_jsonb_t *a, long at, db_jsonb_t *out)
{
    long n;
    n = (long)db_jsonb_count(a);
    if (at < 0) {
        if (at < -n) return 0;
        at += n;
    }
    return at < n && db_jsonb_element(a, (size_t)at, out);
}

/* One step of #>: a member by text, or an element by text read as a
 * position; nothing in a scalar. */
static int step(const db_jsonb_t *v, const db_text_t *key, db_jsonb_t *out)
{
    long at;
    if (db_jsonb_kind(v) == DB_JSONB_OBJECT) return db_jsonb_member(v, key->data, key->size, out);
    if (db_jsonb_kind(v) == DB_JSONB_ARRAY) return position_text(key, &at) && element_at(v, at, out);
    return 0;
}

/* A path's steps from a text array, its NULL steps marked. */
typedef struct path {
    db_text_t steps[PATH_STEPS];
    unsigned char nulls[PATH_STEPS];
    size_t count;
    int nulled, cut;
} path_t;

static void read_path(const db_value_t *arg, path_t *p)
{
    size_t offset;
    int valid;
    long integer;
    db_text_t text;
    char buffer[DB_ELEMENT_BUFFER];
    p->count = 0;
    p->nulled = p->cut = 0;
    offset = 0;
    while (db_collection_next(&arg->u.basic.text, DB_TEXT, &offset, &valid, &integer, &text, buffer)) {
        if (!valid) p->nulled = 1;
        if (p->count == PATH_STEPS) {
            p->cut = 1;
            continue;
        }
        p->nulls[p->count] = (unsigned char)!valid;
        p->steps[p->count++] = text;
    }
}

static int key_exists(const db_jsonb_t *v, const char *key, size_t n)
{
    db_jsonb_t x;
    db_text_t s;
    size_t i, count;
    if (db_jsonb_kind(v) == DB_JSONB_OBJECT) return db_jsonb_member(v, key, n, &x);
    if (db_jsonb_kind(v) == DB_JSONB_STRING)
        return db_jsonb_scalar(v, &s) && s.size == n && !memcmp(s.data, key, n);
    if (db_jsonb_kind(v) != DB_JSONB_ARRAY) return 0;
    count = db_jsonb_count(v);
    for (i = 0; i < count; i++) {
        (void)db_jsonb_element(v, i, &x);
        if (db_jsonb_kind(&x) == DB_JSONB_STRING && db_jsonb_scalar(&x, &s) && s.size == n &&
            !memcmp(s.data, key, n))
            return 1;
    }
    return 0;
}

/* ---- writing -------------------------------------------------------------------- */

/* What a rewrite does at the end of its path: PostgreSQL's setPath. */
typedef struct edit {
    int kind;                    /* 'd' delete, 's' set, 'i' insert. */
    int create, after;           /* jsonb_set's create_if_missing; jsonb_insert's insert_after. */
    const db_jsonb_t *value;
    const path_t *path;
    const char *state;           /* A refusal on the way, PostgreSQL's. */
    char message[160];
} edit_t;

static int same_key(const db_text_t *a, const db_text_t *b)
{
    return a->size == b->size && !memcmp(a->data, b->data, a->size);
}

/* A refusal: what (a message), or a step at level that is NULL (no
 * step) or no integer. */
static void refused(edit_t *e, const char *state, const char *what, size_t level, const db_text_t *step,
                    int null)
{
    char shown[64];
    size_t n;
    e->state = state;
    if (null) {
        sprintf(e->message, "path element at position %lu is null", (unsigned long)level + 1);
        return;
    }
    if (!step) {
        sprintf(e->message, "%s", what);
        return;
    }
    n = step->size < sizeof(shown) - 4 ? step->size : sizeof(shown) - 4;
    if (n) memcpy(shown, step->data, n);
    if (n < step->size) {
        memcpy(shown + n, "...", 3);
        n += 3;
    }
    shown[n] = '\0';
    sprintf(e->message, "path element at position %lu is not an integer: \"%s\"", (unsigned long)level + 1, shown);
}

/* v as written, the edit applied at its path from level. */
static void rewrite(jbuild_t *b, const db_jsonb_t *v, size_t level, edit_t *e)
{
    const path_t *p;
    const db_text_t *at;
    db_jsonb_t x;
    db_text_t key;
    size_t i, n;
    long index;
    int first, found, last, create, front;
    if (e->state) return;
    p = e->path;
    if (p->nulls[level]) {
        refused(e, "22004", "", level, NULL, 1);
        return;
    }
    at = &p->steps[level];
    last = level + 1 == p->count && !p->cut;
    create = e->kind == 'i' || (e->kind == 's' && e->create);
    n = db_jsonb_count(v);
    first = 1;
    if (db_jsonb_kind(v) == DB_JSONB_OBJECT) {
        found = 0;
        put(b, "{", 1);
        for (i = 0; i < n && !e->state; i++) {
            (void)db_jsonb_member_at(v, i, &key, &x);
            if (!found && same_key(&key, at)) {
                found = 1;
                if (last && e->kind == 'i') {
                    refused(e, "22023", "cannot replace existing key", level, NULL, 0);
                    return;
                }
                if (last && e->kind == 'd') continue;
                comma(b, &first);
                put_string(b, key.data, key.size);
                put(b, ":", 1);
                if (last) put_value(b, e->value);
                else rewrite(b, &x, level + 1, e);
                continue;
            }
            comma(b, &first);
            put_string(b, key.data, key.size);
            put(b, ":", 1);
            put_value(b, &x);
        }
        if (!found && last && create) {
            comma(b, &first);
            put_string(b, at->data, at->size);
            put(b, ":", 1);
            put_value(b, e->value);
        }
        put(b, "}", 1);
        return;
    }
    if (db_jsonb_kind(v) != DB_JSONB_ARRAY) {
        /* A scalar on the way: as it is. */
        put_value(b, v);
        return;
    }
    if (!position_text(at, &index)) {
        refused(e, "22P02", "", level, at, 0);
        return;
    }
    front = 0;
    if (index < 0) {
        if (index < -(long)n) front = 1;
        else index += (long)n;
    }
    found = 0;
    put(b, "[", 1);
    if ((front || !n) && last && create) {
        comma(b, &first);
        put_value(b, e->value);
        found = 1;
    }
    for (i = 0; i < n && !e->state; i++) {
        (void)db_jsonb_element(v, i, &x);
        if (!front && (long)i == index) {
            found = 1;
            if (!last) {
                comma(b, &first);
                rewrite(b, &x, level + 1, e);
                continue;
            }
            if (e->kind == 'i' && !e->after) {
                comma(b, &first);
                put_value(b, e->value);
            }
            if (e->kind == 'i') {
                comma(b, &first);
                put_value(b, &x);
            }
            if (e->kind == 's' || (e->kind == 'i' && e->after)) {
                comma(b, &first);
                put_value(b, e->value);
            }
            continue;
        }
        comma(b, &first);
        put_value(b, &x);
    }
    if (!found && last && create) {
        comma(b, &first);
        put_value(b, e->value);
    }
    put(b, "]", 1);
}

/* a || b: objects merged (b's members replace a's), arrays joined, and
 * any other value an element of an array with the other. */
static void concat(jbuild_t *b, const db_jsonb_t *x, const db_jsonb_t *y)
{
    db_jsonb_t v, w;
    db_text_t key;
    size_t i, n;
    int first;
    first = 1;
    if (db_jsonb_kind(x) == DB_JSONB_OBJECT && db_jsonb_kind(y) == DB_JSONB_OBJECT) {
        put(b, "{", 1);
        n = db_jsonb_count(x);
        for (i = 0; i < n; i++) {
            (void)db_jsonb_member_at(x, i, &key, &v);
            comma(b, &first);
            put_string(b, key.data, key.size);
            put(b, ":", 1);
            put_value(b, db_jsonb_member(y, key.data, key.size, &w) ? &w : &v);
        }
        n = db_jsonb_count(y);
        for (i = 0; i < n; i++) {
            (void)db_jsonb_member_at(y, i, &key, &v);
            if (db_jsonb_member(x, key.data, key.size, &w)) continue;
            comma(b, &first);
            put_string(b, key.data, key.size);
            put(b, ":", 1);
            put_value(b, &v);
        }
        put(b, "}", 1);
        return;
    }
    put(b, "[", 1);
    if (db_jsonb_kind(x) == DB_JSONB_ARRAY) {
        n = db_jsonb_count(x);
        for (i = 0; i < n; i++) {
            (void)db_jsonb_element(x, i, &v);
            comma(b, &first);
            put_value(b, &v);
        }
    } else {
        comma(b, &first);
        put_value(b, x);
    }
    if (db_jsonb_kind(y) == DB_JSONB_ARRAY) {
        n = db_jsonb_count(y);
        for (i = 0; i < n; i++) {
            (void)db_jsonb_element(y, i, &v);
            comma(b, &first);
            put_value(b, &v);
        }
    } else {
        comma(b, &first);
        put_value(b, y);
    }
    put(b, "]", 1);
}

/* The keys of a text[] (NULLs left out), db_alloc'd. */
static db_status_t read_keys(db_t *db, const db_value_t *arg, db_text_t **out, size_t *count)
{
    size_t offset, n;
    int valid;
    long integer;
    db_text_t text;
    char buffer[DB_ELEMENT_BUFFER];
    *count = 0;
    *out = (db_text_t *)db_alloc(db, (db_collection_count(arg) + 1) * sizeof(db_text_t));
    if (!*out) return db_alloc_error(db);
    offset = 0;
    n = 0;
    while (db_collection_next(&arg->u.basic.text, DB_TEXT, &offset, &valid, &integer, &text, buffer))
        if (valid) (*out)[n++] = text;
    *count = n;
    return DB_OK;
}

static int listed(const db_text_t *key, const db_text_t *keys, size_t count)
{
    size_t i;
    for (i = 0; i < count; i++)
        if (same_key(key, &keys[i])) return 1;
    return 0;
}

/* v less the members of the keys (an object) or the strings among them
 * (an array). */
static void without(jbuild_t *b, const db_jsonb_t *v, const db_text_t *keys, size_t count)
{
    db_jsonb_t x;
    db_text_t key;
    size_t i, n;
    int first, object;
    object = db_jsonb_kind(v) == DB_JSONB_OBJECT;
    n = db_jsonb_count(v);
    first = 1;
    put(b, object ? "{" : "[", 1);
    for (i = 0; i < n; i++) {
        if (object) {
            (void)db_jsonb_member_at(v, i, &key, &x);
            if (listed(&key, keys, count)) continue;
            comma(b, &first);
            put_string(b, key.data, key.size);
            put(b, ":", 1);
        } else {
            (void)db_jsonb_element(v, i, &x);
            if (db_jsonb_kind(&x) == DB_JSONB_STRING && db_jsonb_scalar(&x, &key) && listed(&key, keys, count))
                continue;
            comma(b, &first);
        }
        put_value(b, &x);
    }
    put(b, object ? "}" : "]", 1);
}

static void strip_nulls(jbuild_t *b, const db_jsonb_t *v)
{
    db_jsonb_t x;
    db_text_t key;
    size_t i, n;
    int first, object;
    object = db_jsonb_kind(v) == DB_JSONB_OBJECT;
    if (!object && db_jsonb_kind(v) != DB_JSONB_ARRAY) {
        put_value(b, v);
        return;
    }
    n = db_jsonb_count(v);
    first = 1;
    put(b, object ? "{" : "[", 1);
    for (i = 0; i < n; i++) {
        if (object) {
            (void)db_jsonb_member_at(v, i, &key, &x);
            if (db_jsonb_kind(&x) == DB_JSONB_NULL) continue;
            comma(b, &first);
            put_string(b, key.data, key.size);
            put(b, ":", 1);
        } else {
            (void)db_jsonb_element(v, i, &x);
            comma(b, &first);
        }
        strip_nulls(b, &x);
    }
    put(b, object ? "}" : "]", 1);
}

static void indent(jbuild_t *b, size_t level)
{
    static const char spaces[] = "                                                                ";
    size_t n;
    for (n = level * 4; n; ) {
        size_t k;
        k = n < 64 ? n : 64;
        put(b, spaces, k);
        n -= k;
    }
}

/* jsonb_pretty's layout, PostgreSQL's: four spaces a level. */
static void pretty(jbuild_t *b, const db_jsonb_t *v, size_t level)
{
    db_jsonb_t x;
    db_text_t key;
    size_t i, n;
    int object;
    object = db_jsonb_kind(v) == DB_JSONB_OBJECT;
    if (!object && db_jsonb_kind(v) != DB_JSONB_ARRAY) {
        n = db_jsonb_text(v, DB_JSONB_TEXT_SQL, NULL, 0);
        if (!reserve(b, n)) return;
        (void)db_jsonb_text(v, DB_JSONB_TEXT_SQL, b->data + b->size, n);
        b->size += n;
        return;
    }
    n = db_jsonb_count(v);
    put(b, object ? "{" : "[", 1);
    for (i = 0; i < n; i++) {
        put(b, i ? ",\n" : "\n", i ? 2 : 1);
        indent(b, level + 1);
        if (object) {
            (void)db_jsonb_member_sorted(v, i, &key, &x);
            put_string(b, key.data, key.size);
            put(b, ": ", 2);
        } else (void)db_jsonb_element(v, i, &x);
        pretty(b, &x, level + 1);
    }
    put(b, "\n", 1);
    indent(b, level);
    put(b, object ? "}" : "]", 1);
}

/* ---- SQL values as JSON ------------------------------------------------------------- */

enum { AS_STRING, AS_NUMBER, AS_LITERAL };

/* A scalar SQL value's text as to_jsonb writes it: numbers as numbers
 * (but NaN and the infinities, strings), Booleans true and false,
 * datetimes ISO 8601, anything else its text as a string. text points
 * into the value or into buffer. */
static int scalar_parts(const db_value_t *v, char buffer[DB_NUMBER_BUFFER + 32], db_text_t *text)
{
    size_t n, i;
    switch (v->type) {
    case DB_BOOLEAN:
        text->data = v->u.basic.integer ? "true" : "false";
        text->size = strlen(text->data);
        return AS_LITERAL;
    case DB_INTEGER: case DB_BIGINT: case DB_DECIMAL: case DB_DOUBLE:
        if (v->type == DB_INTEGER) n = (size_t)sprintf(buffer, "%ld", v->u.basic.integer);
        else if (v->type == DB_DOUBLE) n = db_format_double(v->u.real, buffer);
        else n = db_format_number(v, buffer);
        text->data = buffer;
        text->size = n;
        for (i = 0; i < n; i++)
            if (buffer[i] == 'n' || buffer[i] == 'N') return AS_STRING;
        return AS_NUMBER;
    case DB_TEXT:
        *text = v->u.basic.text;
        return AS_STRING;
    default:
        break;
    }
    if (db_is_temporal(v->type)) {
        n = db_format_temporal(v, buffer);
        if (v->type == DB_TIMESTAMP || v->type == DB_TIMESTAMP_TZ)
            for (i = 0; i < n; i++)
                if (buffer[i] == ' ') {
                    buffer[i] = 'T';
                    break;
                }
        /* A time with a zone in its text form: +HH for whole hours. */
        if (v->type == DB_TIME_TZ && n >= 6 && buffer[n - 3] == ':' && buffer[n - 2] == '0' && buffer[n - 1] == '0')
            n -= 3;
        text->data = buffer;
        text->size = n;
        return AS_STRING;
    }
    *text = db_text_form(v, buffer);
    return AS_STRING;
}

static void put_binary(jbuild_t *b, const db_text_t *t)
{
    static const char hex[] = "0123456789abcdef";
    size_t i;
    if (!reserve(b, t->size * 2 + 6)) return;
    put(b, "\"\\\\x", 4);
    for (i = 0; i < t->size; i++) {
        b->data[b->size++] = hex[(unsigned char)t->data[i] >> 4];
        b->data[b->size++] = hex[(unsigned char)t->data[i] & 15];
    }
    put(b, "\"", 1);
}

/* An SQL value as JSON: to_jsonb's. */
static void sql_value(jbuild_t *b, const db_value_t *v);

/* A composite value: an object of its fields, named by its type's columns
 * when the type is known, f1, f2, ... otherwise, as PostgreSQL's. */
static void record_value(jbuild_t *b, const db_value_t *v, const db_table_t *shape, size_t depth)
{
    const db_column_t *c;
    db_value_t field;
    char name[32];
    size_t offset, i, at;
    int first, pretty;
    if (depth > DB_JSONB_MAX_DEPTH) {
        b->failed = 1;
        return;
    }
    /* row_to_json's pretty form: a line for each of the top's members. */
    pretty = b->pretty;
    b->pretty = 0;
    first = 1;
    put(b, "{", 1);
    offset = at = 0;
    for (i = 0; db_record_field(v, &offset, &field); i++) {
        c = shape ? db_field_next(shape, &at) : NULL;
        member_comma(b, &first, pretty);
        if (c) put_string(b, c->name, strlen(c->name));
        else {
            sprintf(name, "f%lu", (unsigned long)i + 1);
            put_string(b, name, strlen(name));
        }
        put(b, ":", 1);
        if (field.type == DB_RECORD)
            record_value(b, &field, c && c->domain ? db_composite_shape(b->db, c->domain) : NULL, depth + 1);
        else if (field.type == DB_TEXT && c && c->pg_type == DB_PG_JSON)
            put_json(b, field.u.basic.text.data, field.u.basic.text.size);
        else sql_value(b, &field);
    }
    put(b, "}", 1);
}

static void sql_value(jbuild_t *b, const db_value_t *v)
{
    char buffer[DB_NUMBER_BUFFER + 32];
    db_text_t text;
    if (b->failed) return;
    if (v->type == DB_RECORD) {
        record_value(b, v, b->shape, 0);
        return;
    }
    if (v->type == DB_NULL) {
        puts_(b, "null");
        return;
    }
    if (v->type == DB_JSONB) {
        db_jsonb_t root;
        db_jsonb_of(v, &root);
        put_value(b, &root);
        return;
    }
    if (v->type == DB_JSON_FRAGMENT) {
        put(b, v->u.basic.text.data, v->u.basic.text.size);
        return;
    }
    if (v->type == DB_BINARY) {
        put_binary(b, &v->u.basic.text);
        return;
    }
    if (db_is_collection(v->type)) {
        db_value_t *elements;
        size_t count, i;
        int first, pretty;
        if (db_collection_unpack(b->db, v, &elements, &count) != DB_OK) {
            b->failed = 1;
            return;
        }
        /* array_to_json's pretty form: a line for each top element. */
        pretty = b->pretty;
        b->pretty = 0;
        first = 1;
        put(b, "[", 1);
        for (i = 0; i < count; i++) {
            member_comma(b, &first, pretty);
            sql_value(b, &elements[i]);
        }
        put(b, "]", 1);
        db_free(b->db, elements);
        return;
    }
    switch (scalar_parts(v, buffer, &text)) {
    case AS_STRING:
        put_string(b, text.data, text.size);
        break;
    default:
        put(b, text.data, text.size);
    }
}

/* A jsonb_build_object key: a scalar's text, always a string. NULL, or
 * what refuses the value. */
static const char *sql_key(jbuild_t *b, const db_value_t *v)
{
    char buffer[DB_NUMBER_BUFFER + 32];
    db_text_t text;
    if (v->type == DB_JSONB || v->type == DB_JSON_FRAGMENT || v->type == DB_RECORD || db_is_collection(v->type))
        return "key value must be scalar, not array, composite, or json";
    if (v->type == DB_BINARY) put_binary(b, &v->u.basic.text);
    else {
        (void)scalar_parts(v, buffer, &text);
        put_string(b, text.data, text.size);
    }
    return NULL;
}

/* ---- the functions ---------------------------------------------------------------- */

/* Whether a builder's operand k is of type json (db_check_program). */
static int json_operand(const db_instruction_t *ins, size_t k)
{
    if (ins->op == OP_TO_JSONB || ins->op == OP_TO_JSON || ins->op == OP_ROW_TO_JSON) return !k && ins->value.zone == 1;
    return k < sizeof(long) * 8 - 1 && ((unsigned long)ins->value.u.basic.integer >> k) & 1;
}

/* An operand as JSON: a json one as the JSON it is. */
static void operand_value(jbuild_t *b, const db_instruction_t *ins, const db_value_t *args, size_t k)
{
    if (args[k].type == DB_TEXT && json_operand(ins, k))
        put_json(b, args[k].u.basic.text.data, args[k].u.basic.text.size);
    else sql_value(b, &args[k]);
}

static db_status_t build(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    jbuild_t b;
    const char *refusal;
    char message[64];
    size_t i;
    int op, first, object, json;
    op = ins->op;
    builder(s, &b);
    if (op == OP_TO_JSONB || op == OP_TO_JSON || op == OP_ROW_TO_JSON) {
        /* A composite value's type (plan.c). */
        b.shape = ins->value.u.relation;
        b.json = op != OP_TO_JSONB;
        b.pretty = op == OP_ROW_TO_JSON && ins->index > 1 && args[1].type == DB_BOOLEAN && args[1].u.basic.integer;
        operand_value(&b, ins, args, 0);
        return finish(s, &b, ins->offset, out);
    }
    /* json_build_object's "key" : value, ... and json_build_array's
     * value, ...; jsonb's documents as they read. */
    json = op == OP_JSON_BUILD_OBJECT || op == OP_JSON_BUILD_ARRAY;
    object = op == OP_JSONB_BUILD_OBJECT || op == OP_JSON_BUILD_OBJECT;
    b.json = json;
    first = 1;
    put(&b, object ? "{" : "[", 1);
    for (i = 0; i < ins->index; i++) {
        if (!object) {
            if (!first) put(&b, ", ", json ? 2 : 1);
            first = 0;
            operand_value(&b, ins, args, i);
            continue;
        }
        if (i % 2) {
            if (json) put(&b, " : ", 3);
            else put(&b, ":", 1);
            operand_value(&b, ins, args, i);
            continue;
        }
        if (!first) put(&b, ", ", json ? 2 : 1);
        first = 0;
        if (args[i].type == DB_NULL) {
            drop(&b);
            if (json)
                return db_fail_state(s->db, "22004", DB_TYPE, ins->offset, "null value not allowed for object key");
            sprintf(message, "argument %lu: key must not be null", (unsigned long)i + 1);
            return refuse(s, ins, message);
        }
        refusal = args[i].type == DB_TEXT && json_operand(ins, i) ?
                  "key value must be scalar, not array, composite, or json" : sql_key(&b, &args[i]);
        if (refusal) {
            drop(&b);
            return refuse(s, ins, refusal);
        }
    }
    put(&b, object ? "}" : "]", 1);
    return finish(s, &b, ins->offset, out);
}

/* json_object (text[]) of keys and values in turn, or json_object (keys,
 * values): an object of strings and nulls, "key" : "value", ... */
static db_status_t object_of_arrays(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args,
                                    db_value_t *out)
{
    jbuild_t b;
    db_value_t *keys, *values;
    size_t count, values_count, i, step;
    db_status_t status;
    status = db_collection_unpack(s->db, &args[0], &keys, &count);
    if (status != DB_OK) return status;
    values = NULL;
    values_count = 0;
    if (ins->index > 1) {
        status = db_collection_unpack(s->db, &args[1], &values, &values_count);
        if (status != DB_OK) {
            db_free(s->db, keys);
            return status;
        }
    }
    status = DB_OK;
    if (ins->index > 1 && values_count != count)
        status = db_fail_state(s->db, "2202E", DB_RANGE, ins->offset, "mismatched array dimensions");
    else if (ins->index == 1 && count % 2)
        status = db_fail_state(s->db, "2202E", DB_RANGE, ins->offset, "array must have even number of elements");
    step = ins->index > 1 ? 1 : 2;
    builder(s, &b);
    b.json = 1;
    put(&b, "{", 1);
    for (i = 0; status == DB_OK && i < count; i += step) {
        const db_value_t *value;
        value = ins->index > 1 ? &values[i] : &keys[i + 1];
        if (keys[i].type == DB_NULL) {
            status = db_fail_state(s->db, "22004", DB_TYPE, ins->offset, "null value not allowed for object key");
            break;
        }
        if (i) put(&b, ", ", 2);
        put_string(&b, keys[i].u.basic.text.data, keys[i].u.basic.text.size);
        put(&b, " : ", 3);
        if (value->type == DB_NULL) puts_(&b, "null");
        else put_string(&b, value->u.basic.text.data, value->u.basic.text.size);
    }
    put(&b, "}", 1);
    db_free(s->db, keys);
    db_free(s->db, values);
    if (status != DB_OK) {
        drop(&b);
        return status;
    }
    return finish(s, &b, ins->offset, out);
}

static db_status_t get(db_stmt_t *s, const db_instruction_t *ins, const db_jsonb_t *root, const db_value_t *key,
                       db_value_t *out)
{
    db_jsonb_t x;
    long at;
    int found;
    if (key->type == DB_TEXT) found = db_jsonb_member(root, key->u.basic.text.data, key->u.basic.text.size, &x);
    else {
        if (key->type == DB_INTEGER) at = key->u.basic.integer;
        else {
            char number[DB_VALUE_TEXT];
            db_text_t t;
            t = db_text_form(key, number);
            if (!position_text(&t, &at)) return DB_OK;
        }
        /* PostgreSQL's jsonb_array_element: a scalar is an array of one. */
        if (db_jsonb_kind(root) == DB_JSONB_ARRAY) found = element_at(root, at, &x);
        else {
            found = db_jsonb_kind(root) != DB_JSONB_OBJECT && (at == 0 || at == -1);
            x = *root;
        }
    }
    if (!found) return DB_OK;
    return ins->op == OP_JSONB_GET ? part(s, &x, out) : part_text(s, &x, out);
}

static db_status_t extract(db_stmt_t *s, const db_instruction_t *ins, const db_jsonb_t *root, const db_value_t *args,
                           db_value_t *out)
{
    db_jsonb_t x;
    db_status_t status;
    path_t *p;
    size_t i, count;
    int op;
    op = ins->op;
    x = *root;
    if (op == OP_JSONB_PATH || op == OP_JSONB_PATH_TEXT) {
        p = (path_t *)db_alloc(s->db, sizeof(*p));
        if (!p) return db_alloc_error(s->db);
        read_path(&args[1], p);
        status = DB_OK;
        if (!p->nulled && !p->cut) {
            for (i = 0; i < p->count; i++)
                if (!step(&x, &p->steps[i], &x)) break;
            if (i == p->count)
                status = op == OP_JSONB_PATH ? part(s, &x, out) : part_text(s, &x, out);
        }
        db_free(s->db, p);
        return status;
    }
    count = ins->index - 1;
    for (i = 0; i < count; i++)
        if (!step(&x, &args[i + 1].u.basic.text, &x)) return DB_OK;
    return op == OP_JSONB_EXTRACT_PATH ? part(s, &x, out) : part_text(s, &x, out);
}

static db_status_t edit(db_stmt_t *s, const db_instruction_t *ins, const db_jsonb_t *root, const db_value_t *args,
                        db_value_t *out)
{
    db_jsonb_t value;
    jbuild_t b;
    edit_t e;
    path_t *p;
    db_status_t status;
    int op, kind;
    op = ins->op;
    kind = db_jsonb_kind(root);
    if (kind != DB_JSONB_OBJECT && kind != DB_JSONB_ARRAY)
        return refuse(s, ins, op == OP_JSONB_DELETE_PATH ? "cannot delete path in scalar" : "cannot set path in scalar");
    memset(&e, 0, sizeof(e));
    e.kind = op == OP_JSONB_DELETE_PATH ? 'd' : op == OP_JSONB_SET ? 's' : 'i';
    e.create = 1;
    if (op != OP_JSONB_DELETE_PATH) {
        db_jsonb_of(&args[2], &value);
        e.value = &value;
        if (ins->index > 3) {
            if (op == OP_JSONB_SET) e.create = args[3].u.basic.integer != 0;
            else e.after = args[3].u.basic.integer != 0;
        }
    }
    /* An empty container: nothing to delete, nothing set unless created. */
    if (!db_jsonb_count(root) && (e.kind == 'd' || (e.kind == 's' && !e.create))) return part(s, root, out);
    p = (path_t *)db_alloc(s->db, sizeof(*p));
    if (!p) return db_alloc_error(s->db);
    read_path(&args[1], p);
    if (!p->count) {
        db_free(s->db, p);
        return part(s, root, out);
    }
    e.path = p;
    builder(s, &b);
    rewrite(&b, root, 0, &e);
    db_free(s->db, p);
    if (e.state) {
        drop(&b);
        return db_fail_state(s->db, e.state, DB_RANGE, ins->offset, e.message);
    }
    status = finish(s, &b, ins->offset, out);
    return status;
}

/* The positions a set-returning function reads: an array's elements, an
 * object's members; others refused as PostgreSQL's are. */
static db_status_t items(db_stmt_t *s, const db_instruction_t *ins, const db_jsonb_t *root, long kind,
                         db_value_t *out)
{
    static const char *const wants[] = {"cannot extract elements from a scalar",
                                        "cannot extract elements from an object",
                                        "cannot call jsonb_each on a non-object",
                                        "cannot call jsonb_each_text on a non-object",
                                        "cannot call jsonb_object_keys on a scalar",
                                        "cannot call jsonb_object_keys on an array"};
    int k;
    k = db_jsonb_kind(root);
    if (kind == 0 && k != DB_JSONB_ARRAY) return refuse(s, ins, wants[k == DB_JSONB_OBJECT]);
    if ((kind == 1 || kind == 2) && k != DB_JSONB_OBJECT) return refuse(s, ins, wants[kind + 1]);
    if (kind == 3 && k != DB_JSONB_OBJECT) return refuse(s, ins, wants[k == DB_JSONB_ARRAY ? 5 : 4]);
    out->type = DB_INTEGER;
    out->u.basic.integer = (long)db_jsonb_count(root);
    return DB_OK;
}

/* The n-th (from 1) member in key order, or element. */
static db_status_t item(db_stmt_t *s, const db_instruction_t *ins, const db_jsonb_t *root, const db_value_t *n,
                        db_value_t *out)
{
    db_jsonb_t x;
    db_text_t key;
    long at;
    int found;
    at = n->type == DB_INTEGER ? n->u.basic.integer : 0;
    if (at < 1) return DB_OK;
    if (db_jsonb_kind(root) == DB_JSONB_OBJECT) found = db_jsonb_member_sorted(root, (size_t)at - 1, &key, &x);
    else {
        found = db_jsonb_element(root, (size_t)at - 1, &x);
        if (ins->op == OP_JSONB_ITEM_KEY) found = 0;
    }
    if (!found) return DB_OK;
    if (ins->op == OP_JSONB_ITEM_KEY) return text_result(s, key.data, key.size, out);
    return ins->op == OP_JSONB_ITEM_VALUE ? part(s, &x, out) : part_text(s, &x, out);
}

/* jsonb_object_agg's (key, value): one member. */
/* jsonb_object_agg's key and value as a document of one member; json_object_agg's
 * as the text "key" : value its object takes. */
static db_status_t pair(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    jbuild_t b;
    const char *refusal;
    int json;
    json = ins->op == OP_JSON_PAIR;
    if (args[0].type == DB_NULL && json)
        return db_fail_state(s->db, "22004", DB_TYPE, ins->offset, "null value not allowed for object key");
    if (args[0].type == DB_NULL) return refuse(s, ins, "field name must not be null");
    builder(s, &b);
    b.json = json;
    if (!json) put(&b, "{", 1);
    refusal = args[0].type == DB_TEXT && json_operand(ins, 0) ?
              "key value must be scalar, not array, composite, or json" : sql_key(&b, &args[0]);
    if (refusal) {
        drop(&b);
        return refuse(s, ins, refusal);
    }
    if (json) put(&b, " : ", 3);
    else put(&b, ":", 1);
    operand_value(&b, ins, args, 1);
    if (!json) put(&b, "}", 1);
    return finish(s, &b, ins->offset, out);
}

/* ---- jsonb_agg and jsonb_object_agg ---------------------------------------------- */

void db_jsonb_builder_start(db_t *db, db_jsonb_builder_t *b, int kind)
{
    memset(b, 0, sizeof(*b));
    b->db = db;
    b->object = DB_DOCUMENT_OBJECT_AGG(kind);
    b->json = kind == AGG_JSON_AGG || kind == AGG_JSON_OBJECT_AGG;
    b->first = 1;
    if (b->object && b->json) put(b, "{ ", 2);
    else put(b, b->object ? "{" : "[", 1);
}

void db_jsonb_builder_add(db_jsonb_builder_t *b, const db_value_t *v)
{
    db_jsonb_t root, x;
    db_text_t key;
    size_t i, n;
    if (b->json) {
        /* json_agg's value, ... (a line for each composite or array after
         * the first), json_object_agg's "key" : value, ... */
        if (!b->first) {
            put(b, ", ", 2);
            if (!b->object && (v->type == DB_RECORD || db_is_collection(v->type))) put(b, "\n ", 2);
        }
        b->first = 0;
        if (b->object) {
            if (v->type == DB_TEXT) put(b, v->u.basic.text.data, v->u.basic.text.size);
        } else if (v->type == DB_TEXT && b->verbatim) put_json(b, v->u.basic.text.data, v->u.basic.text.size);
        else sql_value(b, v);
        return;
    }
    if (!b->object) {
        comma(b, &b->first);
        if (v->type == DB_TEXT && b->verbatim) put_json(b, v->u.basic.text.data, v->u.basic.text.size);
        else sql_value(b, v);
        return;
    }
    /* A pair document's members (the one), later keys over earlier. */
    if (v->type != DB_JSONB) return;
    db_jsonb_of(v, &root);
    n = db_jsonb_count(&root);
    for (i = 0; i < n; i++) {
        (void)db_jsonb_member_at(&root, i, &key, &x);
        comma(b, &b->first);
        put_string(b, key.data, key.size);
        put(b, ":", 1);
        put_value(b, &x);
    }
}

void db_jsonb_builder_drop(db_jsonb_builder_t *b)
{
    drop(b);
}

db_status_t db_jsonb_builder_finish(db_jsonb_builder_t *b, db_value_t *out)
{
    db_status_t status;
    if (b->object && b->json) put(b, " }", 2);
    else put(b, b->object ? "}" : "]", 1);
    if (b->failed || (b->json && !reserve(b, 1))) {
        drop(b);
        if (b->invalid) return db_fail_state(b->db, "22P02", DB_TYPE, 0, "invalid input syntax for type json");
        return db_alloc_error(b->db);
    }
    if (b->json) {
        /* The text built, the result's own. */
        db_value_clear(out);
        b->data[b->size] = '\0';
        out->type = DB_TEXT;
        out->u.basic.text.data = b->data;
        out->u.basic.text.size = b->size;
        b->data = NULL;
        return DB_OK;
    }
    status = db_jsonb_value(b->db, b->data, b->size, 0, out);
    drop(b);
    return status;
}

static int json_space(int c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

/* A string at *at (its quote): escapes of one character or \u and four
 * hexadecimal digits, no control characters. */
static int json_string(const char *s, size_t n, size_t *at)
{
    size_t i, k;
    unsigned char c;
    i = *at + 1;
    for (;;) {
        if (i >= n) return 0;
        c = (unsigned char)s[i];
        if (c == '"') break;
        if (c < 0x20) return 0;
        if (c == '\\') {
            if (++i >= n) return 0;
            c = (unsigned char)s[i];
            if (c == 'u') {
                for (k = 1; k <= 4; k++)
                    if (i + k >= n || !isxdigit((unsigned char)s[i + k])) return 0;
                i += 4;
            } else if (!strchr("\"\\/bfnrt", c) || !c) return 0;
        }
        i++;
    }
    *at = i + 1;
    return 1;
}

/* A number at *at: -, an integer without leading zeros, a fraction and
 * an exponent. */
static int json_number(const char *s, size_t n, size_t *at)
{
    size_t i, start;
    i = *at;
    if (i < n && s[i] == '-') i++;
    if (i < n && s[i] == '0') i++;
    else {
        start = i;
        while (i < n && s[i] >= '0' && s[i] <= '9') i++;
        if (i == start) return 0;
    }
    if (i < n && s[i] == '.') {
        start = ++i;
        while (i < n && s[i] >= '0' && s[i] <= '9') i++;
        if (i == start) return 0;
    }
    if (i < n && (s[i] == 'e' || s[i] == 'E')) {
        i++;
        if (i < n && (s[i] == '+' || s[i] == '-')) i++;
        start = i;
        while (i < n && s[i] >= '0' && s[i] <= '9') i++;
        if (i == start) return 0;
    }
    *at = i;
    return 1;
}

/* An object member's name and colon at *at, spaces before and after. */
static int json_name(const char *s, size_t n, size_t *at)
{
    size_t i;
    i = *at;
    while (i < n && json_space((unsigned char)s[i])) i++;
    if (i >= n || s[i] != '"' || !json_string(s, n, &i)) return 0;
    while (i < n && json_space((unsigned char)s[i])) i++;
    if (i >= n || s[i] != ':') return 0;
    *at = i + 1;
    return 1;
}

int db_json_valid(db_t *db, const char *s, size_t n)
{
    unsigned char small[64], *stack, *grown;
    size_t i, depth, room;
    db_text_t text;
    int c, valid;
    text.data = s;
    text.size = n;
    if (!db_utf8_length(&text, &i)) return 0;
    stack = small;
    room = sizeof(small);
    depth = i = 0;
    valid = 0;
    for (;;) {
        /* A value. */
        while (i < n && json_space((unsigned char)s[i])) i++;
        if (i >= n) goto done;
        c = (unsigned char)s[i];
        if (c == '{' || c == '[') {
            if (depth == room) {
                grown = (unsigned char *)db_alloc(db, room * 2);
                if (!grown) { valid = -1; goto done; }
                memcpy(grown, stack, room);
                if (stack != small) db_free(db, stack);
                stack = grown;
                room *= 2;
            }
            stack[depth++] = (unsigned char)c;
            i++;
            while (i < n && json_space((unsigned char)s[i])) i++;
            if (i < n && s[i] == (c == '{' ? '}' : ']')) {
                depth--;
                i++;
            } else {
                if (c == '{' && !json_name(s, n, &i)) goto done;
                continue;
            }
        } else if (c == '"') {
            if (!json_string(s, n, &i)) goto done;
        } else if (c == '-' || (c >= '0' && c <= '9')) {
            if (!json_number(s, n, &i)) goto done;
        } else if (n - i >= 4 && !memcmp(s + i, "true", 4)) i += 4;
        else if (n - i >= 5 && !memcmp(s + i, "false", 5)) i += 5;
        else if (n - i >= 4 && !memcmp(s + i, "null", 4)) i += 4;
        else goto done;
        /* After it: a comma and the next, the end of its container, or the
         * end of the text. */
        for (;;) {
            while (i < n && json_space((unsigned char)s[i])) i++;
            if (!depth) {
                valid = i == n;
                goto done;
            }
            if (i >= n) goto done;
            if (s[i] == ',') {
                i++;
                if (stack[depth - 1] == '{' && !json_name(s, n, &i)) goto done;
                break;
            }
            if (s[i] != (stack[depth - 1] == '{' ? '}' : ']')) goto done;
            depth--;
            i++;
        }
    }
done:
    if (stack != small) db_free(db, stack);
    return valid;
}

/* ---- reading json text ------------------------------------------------------------ */

/* PostgreSQL's json reads (->, ->>, #>, #>>, json_extract_path[_text],
 * json_typeof, json_array_length, json_strip_nulls, json_each and its
 * kin) over the text as written, checked JSON: members in their order,
 * repeated keys kept (-> finds the last), values as their text is. */

/* The end of the value at *at, spaces before it skipped (*at its start). */
static size_t jt_end(const char *s, size_t n, size_t *at)
{
    size_t i, depth;
    i = *at;
    while (i < n && json_space((unsigned char)s[i])) i++;
    *at = i;
    if (i >= n) return i;
    if (s[i] == '"') {
        (void)json_string(s, n, &i);
        return i;
    }
    if (s[i] == '{' || s[i] == '[') {
        depth = 0;
        while (i < n) {
            if (s[i] == '"') {
                (void)json_string(s, n, &i);
                continue;
            }
            if (s[i] == '{' || s[i] == '[') depth++;
            else if ((s[i] == '}' || s[i] == ']') && !--depth) return i + 1;
            i++;
        }
        return i;
    }
    while (i < n && !json_space((unsigned char)s[i]) && s[i] != ',' && s[i] != '}' && s[i] != ']') i++;
    return i;
}

/* A member or element: its key's string (quotes too) and its value. */
typedef struct jt_item {
    size_t key, key_end, value, value_end;
} jt_item_t;

/* The next item of the container whose text from *at follows its "{" or
 * "[", or an item: 1 and it, 0 past the last. */
static int jt_next(const char *s, size_t n, int object, size_t *at, jt_item_t *it)
{
    size_t i;
    i = *at;
    while (i < n && json_space((unsigned char)s[i])) i++;
    if (i < n && s[i] == ',') i++;
    while (i < n && json_space((unsigned char)s[i])) i++;
    if (i >= n || s[i] == '}' || s[i] == ']') return 0;
    if (object) {
        it->key = i;
        (void)json_string(s, n, &i);
        it->key_end = i;
        while (i < n && json_space((unsigned char)s[i])) i++;
        if (i < n) i++;
    }
    it->value = i;
    it->value_end = jt_end(s, n, &it->value);
    *at = it->value_end;
    return 1;
}

/* A json value: its text and extent. */
typedef struct jt {
    const char *s;
    size_t n, start, end;
} jt_t;

static int jt_kind(const jt_t *v)
{
    int c;
    if (v->start >= v->end) return DB_JSONB_NULL;
    c = v->s[v->start];
    return c == '{' ? DB_JSONB_OBJECT : c == '[' ? DB_JSONB_ARRAY : c == '"' ? DB_JSONB_STRING :
           c == 't' ? DB_JSONB_TRUE : c == 'f' ? DB_JSONB_FALSE : c == 'n' ? DB_JSONB_NULL : DB_JSONB_NUMBER;
}

/* A string token's text, its escapes read (into the statement's memory
 * when it has any): 0 when memory is short. */
static int jt_unquote(db_stmt_t *s, const char *t, size_t n, const char **out, size_t *size)
{
    db_value_t doc;
    db_jsonb_t root;
    db_text_t text;
    char *copy;
    if (n < 2) {
        *out = "";
        *size = 0;
        return 1;
    }
    if (!memchr(t + 1, '\\', n - 2)) {
        *out = t + 1;
        *size = n - 2;
        return 1;
    }
    if (db_jsonb_value(s->db, t, n, 0, &doc) != DB_OK) return 0;
    db_jsonb_of(&doc, &root);
    (void)db_jsonb_scalar(&root, &text);
    copy = (char *)db_text_alloc(s, text.size + 1);
    if (copy) {
        if (text.size) memcpy(copy, text.data, text.size);
        copy[text.size] = '\0';
    }
    db_value_release(s->db, &doc);
    if (!copy) return 0;
    *out = copy;
    *size = text.size;
    return 1;
}

/* An object's member of a key, the last of it as PostgreSQL's json ->
 * finds; or an array's element at a position, from the end when
 * negative. 1 with it in out. */
static int jt_member(db_stmt_t *s, const jt_t *v, const char *key, size_t n, jt_t *out, int *failed)
{
    jt_item_t it;
    const char *name;
    size_t at, size;
    int found;
    if (jt_kind(v) != DB_JSONB_OBJECT) return 0;
    at = v->start + 1;
    found = 0;
    while (jt_next(v->s, v->end, 1, &at, &it)) {
        if (!jt_unquote(s, v->s + it.key, it.key_end - it.key, &name, &size)) {
            *failed = 1;
            return 0;
        }
        if (size == n && !memcmp(name, key, n)) {
            *out = *v;
            out->start = it.value;
            out->end = it.value_end;
            found = 1;
        }
    }
    return found;
}

static long jt_count(const jt_t *v)
{
    jt_item_t it;
    size_t at;
    long n;
    at = v->start + 1;
    for (n = 0; jt_next(v->s, v->end, jt_kind(v) == DB_JSONB_OBJECT, &at, &it); n++) {}
    return n;
}

static int jt_element(const jt_t *v, long at, jt_t *out)
{
    jt_item_t it;
    size_t pos;
    long i, n;
    if (jt_kind(v) != DB_JSONB_ARRAY) return 0;
    if (at < 0) {
        n = jt_count(v);
        if (at < -n) return 0;
        at += n;
    }
    pos = v->start + 1;
    for (i = 0; jt_next(v->s, v->end, 0, &pos, &it); i++)
        if (i == at) {
            *out = *v;
            out->start = it.value;
            out->end = it.value_end;
            return 1;
        }
    return 0;
}

/* A step of a path, a key or a position as text. */
static int jt_step(db_stmt_t *s, const jt_t *v, const db_text_t *key, jt_t *out, int *failed)
{
    long at;
    if (jt_kind(v) == DB_JSONB_OBJECT) return jt_member(s, v, key->data, key->size, out, failed);
    return jt_kind(v) == DB_JSONB_ARRAY && position_text(key, &at) && jt_element(v, at, out);
}

/* A value as json gives it (its text as written), or as ->> does: a
 * string's own text, null as NULL. */
static db_status_t jt_result(db_stmt_t *s, const jt_t *v, int text, db_value_t *out)
{
    const char *t;
    size_t n;
    db_value_clear(out);
    if (text && jt_kind(v) == DB_JSONB_NULL) return DB_OK;
    if (text && jt_kind(v) == DB_JSONB_STRING) {
        if (!jt_unquote(s, v->s + v->start, v->end - v->start, &t, &n)) return db_alloc_error(s->db);
        return text_result(s, t, n, out);
    }
    return text_result(s, v->s + v->start, v->end - v->start, out);
}

/* json_strip_nulls: the value without the members whose value is null, at
 * every depth, written compactly with its strings escaped again, as
 * PostgreSQL's. */
static void jt_strip(db_stmt_t *s, jbuild_t *b, const jt_t *v, size_t depth)
{
    jt_item_t it;
    const char *t;
    size_t at, n;
    int kind, first;
    jt_t x;
    if (b->failed) return;
    if (depth > DB_JSONB_MAX_DEPTH) {
        b->failed = 1;
        return;
    }
    kind = jt_kind(v);
    if (kind == DB_JSONB_STRING) {
        if (!jt_unquote(s, v->s + v->start, v->end - v->start, &t, &n)) b->failed = 1;
        else put_string(b, t, n);
        return;
    }
    if (kind != DB_JSONB_OBJECT && kind != DB_JSONB_ARRAY) {
        put(b, v->s + v->start, v->end - v->start);
        return;
    }
    put(b, kind == DB_JSONB_OBJECT ? "{" : "[", 1);
    at = v->start + 1;
    first = 1;
    x = *v;
    while (jt_next(v->s, v->end, kind == DB_JSONB_OBJECT, &at, &it)) {
        x.start = it.value;
        x.end = it.value_end;
        if (kind == DB_JSONB_OBJECT && jt_kind(&x) == DB_JSONB_NULL) continue;
        comma(b, &first);
        if (kind == DB_JSONB_OBJECT) {
            if (!jt_unquote(s, v->s + it.key, it.key_end - it.key, &t, &n)) {
                b->failed = 1;
                return;
            }
            put_string(b, t, n);
            put(b, ":", 1);
        }
        jt_strip(s, b, &x, depth + 1);
    }
    put(b, kind == DB_JSONB_OBJECT ? "}" : "]", 1);
}

/* json_each and its kin's positions (kind 10 json_array_elements, 11
 * json_array_elements_text, 12 json_each, 13 json_each_text, 14
 * json_object_keys), refused as PostgreSQL's are; and the n-th item. */
static db_status_t jt_items(db_stmt_t *s, const db_instruction_t *ins, const jt_t *v, long kind, db_value_t *out)
{
    static const char *const names[] = {"json_array_elements", "json_array_elements_text"};
    char message[96];
    int k;
    k = jt_kind(v);
    if (kind <= 11 && k != DB_JSONB_ARRAY) {
        sprintf(message, "cannot call %s on %s", names[kind - 10], k == DB_JSONB_OBJECT ? "a non-array" : "a scalar");
        return refuse(s, ins, message);
    }
    if ((kind == 12 || kind == 13) && k != DB_JSONB_OBJECT)
        return refuse(s, ins, k == DB_JSONB_ARRAY ? "cannot deconstruct an array as an object" :
                      "cannot deconstruct a scalar");
    if (kind == 14 && k != DB_JSONB_OBJECT)
        return refuse(s, ins, k == DB_JSONB_ARRAY ? "cannot call json_object_keys on an array" :
                      "cannot call json_object_keys on a scalar");
    out->type = DB_INTEGER;
    out->u.basic.integer = jt_count(v);
    return DB_OK;
}

static db_status_t jt_item(db_stmt_t *s, const db_instruction_t *ins, const jt_t *v, const db_value_t *n,
                           db_value_t *out)
{
    jt_item_t it;
    const char *t;
    size_t at, size;
    long i, want;
    int object;
    jt_t x;
    want = n->type == DB_INTEGER ? n->u.basic.integer : 0;
    object = jt_kind(v) == DB_JSONB_OBJECT;
    if (want < 1 || (!object && jt_kind(v) != DB_JSONB_ARRAY)) return DB_OK;
    at = v->start + 1;
    for (i = 1; jt_next(v->s, v->end, object, &at, &it); i++) {
        if (i != want) continue;
        if (ins->op == OP_JSONB_ITEM_KEY) {
            if (!object) return DB_OK;
            if (!jt_unquote(s, v->s + it.key, it.key_end - it.key, &t, &size)) return db_alloc_error(s->db);
            return text_result(s, t, size, out);
        }
        x = *v;
        x.start = it.value;
        x.end = it.value_end;
        return jt_result(s, &x, ins->op == OP_JSONB_ITEM_TEXT, out);
    }
    return DB_OK;
}

/* json_split (j, kind): the items of a json value read once, into a
 * JSONB array the query reads by position, refused as PostgreSQL's are:
 * for 10 json_array_elements, 15 json_populate_recordset and 16
 * json_to_recordset (each element an object) its elements' texts as
 * written; for 11 json_array_elements_text as ->> reads them (a string's
 * text, null as null); for 12 json_each and 13 json_each_text each
 * member's key, then its value so; for 14 json_object_keys the keys. Of
 * a JSONB document, 17 jsonb_populate_recordset and 18
 * jsonb_to_recordset check it is an array of objects, and give it. */
static db_status_t text_document(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *text,
                                 db_value_t *out);

static db_status_t json_split(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    static const char *const sets[] = {"json_populate_recordset", "json_to_recordset", "jsonb_populate_recordset",
                                       "jsonb_to_recordset"};
    char message[96];
    jt_item_t it;
    jbuild_t b;
    jt_t root, x;
    db_value_t count;
    db_status_t status;
    size_t at;
    long kind;
    int k, first, valid, object;
    kind = args[1].type == DB_INTEGER ? args[1].u.basic.integer : 0;
    if (kind < 10 || kind > 18) return db_fail(s->db, DB_ERROR, ins->offset, "unknown json_split kind");
    if (kind >= 17) {
        db_value_t document;
        db_jsonb_t doc, e;
        size_t i, n;
        if (args[0].type == DB_TEXT) {
            status = text_document(s, ins, &args[0], &document);
            if (status != DB_OK) return status;
            db_jsonb_of(&document, &doc);
        } else db_jsonb_of(&args[0], &doc);
        if (db_jsonb_kind(&doc) != DB_JSONB_ARRAY) {
            sprintf(message, "cannot call %s on a non-array", sets[kind - 15]);
            return refuse(s, ins, message);
        }
        n = db_jsonb_count(&doc);
        for (i = 0; i < n; i++)
            if (!db_jsonb_element(&doc, i, &e) || db_jsonb_kind(&e) != DB_JSONB_OBJECT) {
                sprintf(message, "argument of %s must be an array of objects", sets[kind - 15]);
                return refuse(s, ins, message);
            }
        return part(s, &doc, out);
    }
    if (args[0].type != DB_TEXT) return db_fail(s->db, DB_TYPE, ins->offset, "json_split reads a json value");
    root.s = args[0].u.basic.text.data;
    root.n = args[0].u.basic.text.size;
    valid = db_json_valid(s->db, root.s, root.n);
    if (valid < 0) return db_alloc_error(s->db);
    if (!valid) return db_fail_state(s->db, "22P02", DB_TYPE, ins->offset, "invalid input syntax for type json");
    root.start = 0;
    root.end = jt_end(root.s, root.n, &root.start);
    k = jt_kind(&root);
    if (kind <= 14) {
        status = jt_items(s, ins, &root, kind, &count);
        if (status != DB_OK) return status;
    } else if (k != DB_JSONB_ARRAY) {
        sprintf(message, "cannot call %s on %s", sets[kind - 15], k == DB_JSONB_OBJECT ? "an object" : "a scalar");
        return refuse(s, ins, message);
    }
    object = k == DB_JSONB_OBJECT;
    builder(s, &b);
    put(&b, "[", 1);
    first = 1;
    at = root.start + 1;
    x = root;
    while (!b.failed && jt_next(root.s, root.end, object, &at, &it)) {
        x.start = it.value;
        x.end = it.value_end;
        if (kind >= 15 && jt_kind(&x) != DB_JSONB_OBJECT) {
            drop(&b);
            sprintf(message, "argument of %s must be an array of objects", sets[kind - 15]);
            return refuse(s, ins, message);
        }
        if (object) {
            /* A key as written: a JSON string, its escapes read once
             * the array is encoded. */
            comma(&b, &first);
            put(&b, root.s + it.key, it.key_end - it.key);
            if (kind == 14) continue;
        }
        comma(&b, &first);
        if ((kind == 11 || kind == 13) && (jt_kind(&x) == DB_JSONB_STRING || jt_kind(&x) == DB_JSONB_NULL))
            put(&b, root.s + x.start, x.end - x.start);
        else put_string(&b, root.s + x.start, x.end - x.start);
    }
    put(&b, "]", 1);
    return finish(s, &b, ins->offset, out);
}

/* The reads of a json value, its text as written (22P02 if it is no
 * JSON); NULL where nothing is there. */
static db_status_t json_text_read(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    jt_t root, x;
    path_t *p;
    long at;
    size_t i, count;
    int valid, failed, op;
    db_status_t status;
    op = ins->op;
    root.s = args[0].u.basic.text.data;
    root.n = args[0].u.basic.text.size;
    valid = db_json_valid(s->db, root.s, root.n);
    if (valid < 0) return db_alloc_error(s->db);
    if (!valid) return db_fail_state(s->db, "22P02", DB_TYPE, ins->offset, "invalid input syntax for type json");
    root.start = 0;
    root.end = jt_end(root.s, root.n, &root.start);
    failed = 0;
    x = root;
    switch (op) {
    case OP_JSONB_TYPEOF: {
        const char *kind;
        int k;
        k = jt_kind(&root);
        kind = k == DB_JSONB_NULL ? "null" : k == DB_JSONB_TRUE || k == DB_JSONB_FALSE ? "boolean" :
               k == DB_JSONB_NUMBER ? "number" :
               k == DB_JSONB_STRING ? "string" : k == DB_JSONB_ARRAY ? "array" : "object";
        return text_result(s, kind, strlen(kind), out);
    }
    case OP_JSONB_ARRAY_LENGTH:
        if (jt_kind(&root) != DB_JSONB_ARRAY)
            return refuse(s, ins, jt_kind(&root) == DB_JSONB_OBJECT ? "cannot get array length of a non-array" :
                          "cannot get array length of a scalar");
        out->type = DB_INTEGER;
        out->u.basic.integer = jt_count(&root);
        return DB_OK;
    case OP_JSONB_STRIP_NULLS: {
        jbuild_t b;
        builder(s, &b);
        b.json = 1;
        jt_strip(s, &b, &root, 0);
        return finish(s, &b, ins->offset, out);
    }
    case OP_JSONB_ITEMS:
        if (args[1].type != DB_INTEGER || args[1].u.basic.integer < 10) break;
        return jt_items(s, ins, &root, args[1].u.basic.integer, out);
    case OP_JSONB_ITEM_KEY: case OP_JSONB_ITEM_VALUE: case OP_JSONB_ITEM_TEXT:
        return jt_item(s, ins, &root, &args[1], out);
    case OP_JSONB_GET: case OP_JSONB_GET_TEXT:
        if (args[1].type == DB_TEXT) {
            if (!jt_member(s, &root, args[1].u.basic.text.data, args[1].u.basic.text.size, &x, &failed)) {
                return failed ? db_alloc_error(s->db) : DB_OK;
            }
        } else {
            if (args[1].type == DB_INTEGER) at = args[1].u.basic.integer;
            else {
                char number[DB_VALUE_TEXT];
                db_text_t t;
                t = db_text_form(&args[1], number);
                if (!position_text(&t, &at)) return DB_OK;
            }
            if (!jt_element(&root, at, &x)) return DB_OK;
        }
        return jt_result(s, &x, op == OP_JSONB_GET_TEXT, out);
    case OP_JSONB_PATH: case OP_JSONB_PATH_TEXT:
        p = (path_t *)db_alloc(s->db, sizeof(*p));
        if (!p) return db_alloc_error(s->db);
        read_path(&args[1], p);
        status = DB_OK;
        if (!p->nulled && !p->cut) {
            for (i = 0; i < p->count; i++)
                if (!jt_step(s, &x, &p->steps[i], &x, &failed)) break;
            if (failed) status = db_alloc_error(s->db);
            else if (i == p->count) status = jt_result(s, &x, op == OP_JSONB_PATH_TEXT, out);
        }
        db_free(s->db, p);
        return status;
    case OP_JSONB_EXTRACT_PATH: case OP_JSONB_EXTRACT_PATH_TEXT:
        count = ins->index - 1;
        for (i = 0; i < count; i++)
            if (!jt_step(s, &x, &args[i + 1].u.basic.text, &x, &failed))
                return failed ? db_alloc_error(s->db) : DB_OK;
        return jt_result(s, &x, op == OP_JSONB_EXTRACT_PATH_TEXT, out);
    default:
        break;
    }
    return db_fail(s->db, DB_ERROR, ins->offset, "no json text read of the operator");
}

/* CAST(x AS json): json values are strings here, a document as its text and
 * a string as written, once it reads as JSON (22P02 otherwise). */
static db_status_t json_in(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *arg, db_value_t *out)
{
    char *copy;
    size_t n;
    int valid;
    if (arg->type == DB_JSONB) {
        n = db_jsonb_value_text(arg, DB_JSONB_TEXT_SQL, NULL, 0);
        copy = (char *)db_text_alloc(s, n + 1);
        if (!copy) return db_alloc_error(s->db);
        (void)db_jsonb_value_text(arg, DB_JSONB_TEXT_SQL, copy, n + 1);
    } else {
        valid = db_json_valid(s->db, arg->u.basic.text.data, arg->u.basic.text.size);
        if (valid < 0) return db_alloc_error(s->db);
        if (!valid) return db_fail_state(s->db, "22P02", DB_TYPE, ins->offset, "invalid input syntax for type json");
        n = arg->u.basic.text.size;
        copy = (char *)db_text_alloc(s, n + 1);
        if (!copy) return db_alloc_error(s->db);
        if (n) memcpy(copy, arg->u.basic.text.data, n);
    }
    copy[n] = '\0';
    out->type = DB_TEXT;
    out->u.basic.text.data = copy;
    out->u.basic.text.size = n;
    return DB_OK;
}

/* A json value, a string, as the document it reads as: in the statement's
 * text memory, like a result (22P02 for one that is no JSON). */
static db_status_t text_document(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *text, db_value_t *out)
{
    unsigned char *doc;
    char *copy;
    size_t size;
    db_status_t status;
    status = db_jsonb_encode(s->db, text->u.basic.text.data, text->u.basic.text.size, &doc, &size, NULL);
    if (status == DB_FORMAT)
        return db_fail_state(s->db, "22P02", DB_TYPE, ins->offset, "invalid input syntax for type json");
    if (status != DB_OK) return status;
    copy = (char *)db_text_alloc(s, size ? size : 1);
    if (copy && size) memcpy(copy, doc, size);
    db_free(s->db, doc);
    if (!copy) return db_alloc_error(s->db);
    db_value_clear(out);
    out->type = DB_JSONB;
    out->u.basic.text.data = copy;
    out->u.basic.text.size = size;
    return DB_OK;
}

db_status_t db_jsonb_function(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    db_value_t document;
    db_jsonb_t root, y;
    jbuild_t b;
    db_text_t *keys;
    db_status_t status;
    size_t i, count;
    int op;
    op = ins->op;
    db_value_clear(out);
    if (op == OP_JSONB_BUILD_OBJECT || op == OP_JSONB_BUILD_ARRAY || op == OP_JSON_BUILD_OBJECT ||
        op == OP_JSON_BUILD_ARRAY)
        return build(s, ins, args, out);
    if (op == OP_JSONB_PAIR || op == OP_JSON_PAIR) return pair(s, ins, args, out);
    /* NULL in, NULL out. */
    for (i = 0; i < ins->index; i++)
        if (args[i].type == DB_NULL) return DB_OK;
    if (op == OP_TO_JSONB || op == OP_TO_JSON || op == OP_ROW_TO_JSON) return build(s, ins, args, out);
    if (op == OP_JSON_OBJECT_ARRAYS) return object_of_arrays(s, ins, args, out);
    if (op == OP_JSON_IN) return json_in(s, ins, &args[0], out);
    if (op == OP_JSON_SPLIT) return json_split(s, ins, args, out);
    if (op >= OP_JSONB_PATH_EXISTS && op <= OP_JSONPATH_IN) return db_jsonpath_function(s, ins, args, out);
    /* A json value's reads: its text as written. */
    if (args[0].type == DB_TEXT && json_text_reader(op) && op != OP_JSONB_PRETTY &&
        !(op == OP_JSONB_ITEMS && (args[1].type != DB_INTEGER || args[1].u.basic.integer < 10)))
        return json_text_read(s, ins, args, out);
    if (args[0].type == DB_TEXT && json_text_reader(op)) {
        status = text_document(s, ins, &args[0], &document);
        if (status != DB_OK) return status;
        db_jsonb_of(&document, &root);
    } else db_jsonb_of(&args[0], &root);
    switch (op) {
    case OP_JSONB_GET: case OP_JSONB_GET_TEXT:
        return get(s, ins, &root, &args[1], out);
    case OP_JSONB_PATH: case OP_JSONB_PATH_TEXT: case OP_JSONB_EXTRACT_PATH: case OP_JSONB_EXTRACT_PATH_TEXT:
        return extract(s, ins, &root, args, out);
    case OP_JSONB_CONTAINS: case OP_JSONB_CONTAINED:
        db_jsonb_of(&args[1], &y);
        boolean(out, op == OP_JSONB_CONTAINS ? db_jsonb_contains(&root, &y) : db_jsonb_contains(&y, &root));
        return DB_OK;
    case OP_JSONB_EXISTS:
        boolean(out, key_exists(&root, args[1].u.basic.text.data, args[1].u.basic.text.size));
        return DB_OK;
    case OP_JSONB_EXISTS_ANY: case OP_JSONB_EXISTS_ALL: {
        int any, all, has;
        status = read_keys(s->db, &args[1], &keys, &count);
        if (status != DB_OK) return status;
        any = 0;
        all = 1;
        for (i = 0; i < count; i++) {
            has = key_exists(&root, keys[i].data, keys[i].size);
            any |= has;
            all &= has;
        }
        db_free(s->db, keys);
        boolean(out, op == OP_JSONB_EXISTS_ANY ? any : all);
        return DB_OK;
    }
    case OP_JSONB_CONCAT:
        db_jsonb_of(&args[1], &y);
        builder(s, &b);
        concat(&b, &root, &y);
        return finish(s, &b, ins->offset, out);
    case OP_JSONB_DELETE:
        if (db_jsonb_kind(&root) != DB_JSONB_OBJECT && db_jsonb_kind(&root) != DB_JSONB_ARRAY)
            return refuse(s, ins, "cannot delete from scalar");
        if (args[1].type == DB_TEXT || db_is_collection(args[1].type)) {
            if (args[1].type == DB_TEXT) {
                keys = NULL;
                count = 1;
            } else {
                status = read_keys(s->db, &args[1], &keys, &count);
                if (status != DB_OK) return status;
            }
            builder(s, &b);
            without(&b, &root, keys ? keys : &args[1].u.basic.text, count);
            db_free(s->db, keys);
            return finish(s, &b, ins->offset, out);
        }
        if (db_jsonb_kind(&root) == DB_JSONB_OBJECT)
            return refuse(s, ins, "cannot delete from object using integer index");
        {
            /* jsonb_delete_idx: an element by position, from the end when
             * negative; past either end, nothing. */
            db_jsonb_t x;
            long at, n;
            int first;
            if (args[1].type == DB_INTEGER) at = args[1].u.basic.integer;
            else {
                char number[DB_VALUE_TEXT];
                db_text_t t;
                t = db_text_form(&args[1], number);
                if (!position_text(&t, &at)) return part(s, &root, out);
            }
            n = (long)db_jsonb_count(&root);
            if (at < 0) at = at < -n ? n : at + n;
            if (at >= n) return part(s, &root, out);
            builder(s, &b);
            first = 1;
            put(&b, "[", 1);
            for (i = 0; i < (size_t)n; i++) {
                if ((long)i == at) continue;
                (void)db_jsonb_element(&root, i, &x);
                comma(&b, &first);
                put_value(&b, &x);
            }
            put(&b, "]", 1);
            return finish(s, &b, ins->offset, out);
        }
    case OP_JSONB_DELETE_PATH: case OP_JSONB_SET: case OP_JSONB_INSERT:
        return edit(s, ins, &root, args, out);
    case OP_JSONB_TYPEOF: {
        static const char *const names[] = {"null", "boolean", "boolean", "number", "string", "array", "object"};
        const char *name;
        name = names[db_jsonb_kind(&root)];
        return text_result(s, name, strlen(name), out);
    }
    case OP_JSONB_ARRAY_LENGTH:
        if (db_jsonb_kind(&root) != DB_JSONB_ARRAY)
            return refuse(s, ins, db_jsonb_kind(&root) == DB_JSONB_OBJECT ? "cannot get array length of a non-array" :
                                  "cannot get array length of a scalar");
        out->type = DB_INTEGER;
        out->u.basic.integer = (long)db_jsonb_count(&root);
        return DB_OK;
    case OP_JSONB_ITEMS:
        return items(s, ins, &root, args[1].type == DB_INTEGER ? args[1].u.basic.integer : 0, out);
    case OP_JSONB_ITEM_KEY: case OP_JSONB_ITEM_VALUE: case OP_JSONB_ITEM_TEXT:
        return item(s, ins, &root, &args[1], out);
    case OP_JSONB_STRIP_NULLS:
        builder(s, &b);
        strip_nulls(&b, &root);
        return finish(s, &b, ins->offset, out);
    case OP_JSONB_PRETTY:
        builder(s, &b);
        pretty(&b, &root, 0);
        if (b.failed) {
            drop(&b);
            return db_alloc_error(s->db);
        }
        status = text_result(s, b.data ? b.data : "", b.size, out);
        drop(&b);
        return status;
    default:
        return db_fail(s->db, DB_ERROR, ins->offset, "unknown jsonb operation");
    }
}

/* ---- json[b]_populate_record ----------------------------------------------------- */

/* A statement's conversions for them: a statement of their own, whose
 * text memory a conversion may clear, and the rules of the last domains
 * met. Both are finalized with the statement (its domain_rules). */
#define POPULATE_DOMAINS 8

typedef struct db_populate {
    db_stmt_t *scratch;
    struct {
        const db_table_t *domain;
        db_stmt_t *rules;
        unsigned long serial;
    } domains[POPULATE_DOMAINS];
    size_t next;
} db_populate_t;

static db_populate_t *populate_cache(db_stmt_t *s)
{
    db_populate_t *c;
    db_stmt_t *scratch;
    if (!s->rare) s->rare = (db_stmt_rare_t *)db_arena_alloc(s, sizeof(db_stmt_rare_t));
    if (!s->rare) return NULL;
    c = s->rare->populate;
    if (!c) {
        c = (db_populate_t *)db_arena_alloc(s, sizeof(*c));
        if (!c) return NULL;
        s->rare->populate = c;
    }
    if (!c->scratch) {
        if (db_statement_new(s->db, &scratch) != DB_OK) return NULL;
        if (ds_vec_push(&s->domain_rules, &scratch) != DS_OK) {
            db_finalize(scratch);
            return NULL;
        }
        c->scratch = scratch;
    }
    return c;
}

/* A field's value, against its domain's rules when it is of a domain
 * (not of a composite type). */
static db_status_t populate_domain(db_stmt_t *s, db_populate_t *pc, const db_column_t *c, const db_value_t *v)
{
    db_table_t **entry;
    db_stmt_t *rules;
    const char *key;
    size_t i;
    db_status_t status;
    if (!c->domain) return DB_OK;
    key = c->domain;
    entry = (db_table_t **)ds_rh_map_get(&s->db->catalog, &key);
    if (!entry || !db_is_domain(*entry) || db_is_composite(*entry)) return DB_OK;
    for (i = 0; i < POPULATE_DOMAINS; i++)
        if (pc->domains[i].domain == *entry && pc->domains[i].serial == s->db->ddl_serial) break;
    if (i < POPULATE_DOMAINS) rules = pc->domains[i].rules;
    else {
        status = db_domain_rules(s->db, *entry, &rules);
        if (status != DB_OK) return status;
        if (ds_vec_push(&s->domain_rules, &rules) != DS_OK) {
            db_finalize(rules);
            return db_alloc_error(s->db);
        }
        i = pc->next++ % POPULATE_DOMAINS;
        pc->domains[i].domain = *entry;
        pc->domains[i].rules = rules;
        pc->domains[i].serial = s->db->ddl_serial;
    }
    return db_domain_check(rules, v);
}

/* A JSON value to read: a json value's text as written, or a part of a
 * JSONB document. */
typedef struct pv {
    int json;
    jt_t t;
    db_jsonb_t j;
} pv_t;

static int pv_kind(const pv_t *v)
{
    return v->json ? jt_kind(&v->t) : (int)db_jsonb_kind(&v->j);
}

/* Its text: as written, or as jsonb writes it; a string's own text unless
 * raw. In the statement's text memory when made; 0 when memory is short. */
static int pv_text(db_stmt_t *s, const pv_t *v, int raw, const char **out, size_t *size)
{
    db_text_t text;
    char *copy;
    size_t n;
    if (v->json) {
        if (!raw && jt_kind(&v->t) == DB_JSONB_STRING)
            return jt_unquote(s, v->t.s + v->t.start, v->t.end - v->t.start, out, size);
        *out = v->t.s + v->t.start;
        *size = v->t.end - v->t.start;
        return 1;
    }
    if (!raw && db_jsonb_kind(&v->j) == DB_JSONB_STRING) {
        (void)db_jsonb_scalar(&v->j, &text);
        *out = text.data;
        *size = text.size;
        return 1;
    }
    n = db_jsonb_text(&v->j, DB_JSONB_TEXT_SQL, NULL, 0);
    copy = (char *)db_text_alloc(s, n + 1);
    if (!copy) return 0;
    (void)db_jsonb_text(&v->j, DB_JSONB_TEXT_SQL, copy, n);
    copy[n] = '\0';
    *out = copy;
    *size = n;
    return 1;
}

/* Its n-th element (an array's), 0 past the last; *at walks json text. */
static int pv_element(const pv_t *v, size_t i, size_t *at, pv_t *out)
{
    jt_item_t it;
    *out = *v;
    if (!v->json) return db_jsonb_element(&v->j, i, &out->j);
    if (!i) *at = v->t.start + 1;
    if (!jt_next(v->t.s, v->t.end, 0, at, &it)) return 0;
    out->t.start = it.value;
    out->t.end = it.value_end;
    return 1;
}

/* PostgreSQL's int2in, int4in and int8in: spaces around a sign and digits
 * (22P02 for any other text, 22003 past the type's range). */
static db_status_t integer_input(db_stmt_t *s, db_populate_t *pc, const db_column_t *c, const char *text,
                                 size_t n, db_value_t *out)
{
    static const char *const limits[][2] = {{"32767", "32768"}, {"2147483647", "2147483648"},
                                            {"9223372036854775807", "9223372036854775808"}};
    const char *name, *limit, *digits;
    char message[200];
    size_t start, end, i, count;
    int kind, negative;
    kind = c->type == DB_BIGINT ? 2 : c->smallint ? 0 : 1;
    name = kind == 2 ? "bigint" : kind ? "integer" : "smallint";
    start = 0;
    end = n;
    while (start < end && isspace((unsigned char)text[start])) start++;
    while (end > start && isspace((unsigned char)text[end - 1])) end--;
    i = start;
    negative = i < end && text[i] == '-';
    if (i < end && (text[i] == '+' || text[i] == '-')) i++;
    if (i == end) goto invalid;
    for (count = i; count < end; count++)
        if (!isdigit((unsigned char)text[count])) goto invalid;
    while (i + 1 < end && text[i] == '0') i++;
    digits = text + i;
    count = end - i;
    limit = limits[kind][negative];
    if (count > strlen(limit) || (count == strlen(limit) && memcmp(digits, limit, count) > 0)) {
        sprintf(message, "value \"%.*s\" is out of range for type %s", (int)(n > 120 ? 120 : n), text, name);
        return db_fail_state(s->db, "22003", DB_RANGE, 0, message);
    }
    return db_text_input_with(pc->scratch, c, text + start, end - start, out);
invalid:
    sprintf(message, "invalid input syntax for type %s: \"%.*s\"", name, (int)(n > 120 ? 120 : n), text);
    return db_fail_state(s->db, "22P02", DB_TYPE, 0, message);
}

static db_status_t populate_value(db_stmt_t *s, db_populate_t *pc, const db_column_t *column, const pv_t *v,
                                  const db_value_t *def, size_t depth, db_value_t *out);

/* A record of shape from an object's members, PostgreSQL's
 * populate_record: each field the member of its name (json text's last
 * of it), read as populate_value reads it; base's field where there is
 * none and base is a record (a member that is an object reads base's
 * field of a composite type as its own base), else what JSON null is.
 * In arena's text memory, owned without one. */
static db_status_t populate_record(db_stmt_t *s, db_populate_t *pc, const db_table_t *shape, const pv_t *object,
                                   const db_value_t *base, db_stmt_t *arena, size_t depth, db_value_t *out)
{
    typedef struct pfield {
        const db_column_t *column;
        size_t length;
        int found, owned;
        pv_t value;
        db_value_t def;
    } pfield_t;
    pfield_t *f;
    db_value_t *stored;
    size_t width, i, at, offset;
    db_status_t status;
    db_value_clear(out);
    width = db_field_count(shape);
    f = (pfield_t *)db_calloc(s->db, width + 1, sizeof(*f));
    stored = (db_value_t *)db_calloc(s->db, width + 1, sizeof(*stored));
    if (!f || !stored) {
        db_free(s->db, f);
        db_free(s->db, stored);
        return db_alloc_error(s->db);
    }
    status = DB_OK;
    offset = at = 0;
    for (i = 0; i < width; i++) {
        f[i].column = db_field_next(shape, &at);
        f[i].length = strlen(f[i].column->name);
        if (base && base->type == DB_RECORD && !db_record_field(base, &offset, &f[i].def)) db_value_clear(&f[i].def);
    }
    if (object->json) {
        /* Each member in turn: a later one of a key replaces an earlier. */
        jt_item_t it;
        const char *name;
        size_t n;
        at = object->t.start + 1;
        while (status == DB_OK && jt_next(object->t.s, object->t.end, 1, &at, &it)) {
            if (!jt_unquote(s, object->t.s + it.key, it.key_end - it.key, &name, &n)) {
                status = db_alloc_error(s->db);
                break;
            }
            for (i = 0; i < width; i++)
                if (f[i].length == n && !memcmp(f[i].column->name, name, n)) {
                    f[i].found = 1;
                    f[i].value = *object;
                    f[i].value.t.start = it.value;
                    f[i].value.t.end = it.value_end;
                    break;
                }
        }
    } else
        for (i = 0; i < width; i++) {
            f[i].value = *object;
            f[i].found = db_jsonb_member(&object->j, f[i].column->name, f[i].length, &f[i].value.j);
        }
    for (i = 0; status == DB_OK && i < width; i++) {
        if (!f[i].found && base && base->type == DB_RECORD) {
            stored[i] = f[i].def;
            continue;
        }
        status = populate_value(s, pc, f[i].column, f[i].found ? &f[i].value : NULL,
                                f[i].def.type == DB_RECORD ? &f[i].def : NULL, depth + 1, &stored[i]);
        f[i].owned = 1;
    }
    if (status == DB_OK) status = db_record_pack(s->db, arena, stored, width, out);
    for (i = 0; i < width; i++)
        if (f[i].owned) db_value_release(s->db, &stored[i]);
    db_free(s->db, f);
    db_free(s->db, stored);
    return status;
}

/* A JSON array as an array column reads it, PostgreSQL's populate_array:
 * each element as populate_value reads a field of the element type. An
 * array of arrays would be one of two dimensions (QL73). Owned. */
static db_status_t populate_array(db_stmt_t *s, db_populate_t *pc, const db_column_t *c, const pv_t *v,
                                  size_t depth, db_value_t *out)
{
    db_column_t element;
    db_value_t *items;
    pv_t e;
    size_t i, at, count, room;
    int nested, flat;
    db_status_t status;
    element = *c;
    element.type = (db_type_t)db_element_type(c->type);
    element.cardinality = 0;
    nested = flat = 0;
    at = 0;
    for (count = 0; pv_element(v, count, &at, &e); count++) {
        if (pv_kind(&e) == DB_JSONB_ARRAY) nested = 1;
        else flat = 1;
    }
    if (nested && flat) return db_fail_state(s->db, "22P02", DB_TYPE, 0, "expected JSON array");
    if (nested) return db_fail_state(s->db, "0A000", DB_UNSUPPORTED, 0, "multidimensional arrays are not supported");
    if (c->cardinality > 0 && count > (size_t)c->cardinality)
        return db_fail_state(s->db, "2202F", DB_RANGE, 0, "array data, right truncation");
    room = count ? count : 1;
    items = (db_value_t *)db_calloc(s->db, room, sizeof(*items));
    if (!items) return db_alloc_error(s->db);
    status = DB_OK;
    at = 0;
    for (i = 0; status == DB_OK && i < count && pv_element(v, i, &at, &e); i++)
        status = populate_value(s, pc, &element, &e, NULL, depth + 1, &items[i]);
    if (status == DB_OK) status = db_collection_pack(s->db, NULL, (int)c->type, items, count, out);
    for (i = 0; i < count; i++) db_value_release(s->db, &items[i]);
    db_free(s->db, items);
    return status;
}

/* A member's value as a field of its column's type reads it, PostgreSQL's
 * populate_record_field: NULL for JSON null or none (v NULL); for json
 * and jsonb the JSON itself; for a composite type an object's members
 * (def, a record, the base of its fields) or a string's record literal;
 * for an array a JSON array's elements or a string's array literal; for
 * any other type the text (a string's own) as the type's input reads it.
 * A domain's rules checked. Owned. */
static db_status_t populate_value(db_stmt_t *s, db_populate_t *pc, const db_column_t *column, const pv_t *v,
                                  const db_value_t *def, size_t depth, db_value_t *out)
{
    db_column_t c;
    const char *text;
    size_t n;
    int kind;
    db_status_t status;
    db_value_clear(out);
    if (depth > DB_JSONB_MAX_DEPTH) return db_fail_state(s->db, "54001", DB_LIMIT, 0, "stack depth limit exceeded");
    c = *column;
    c.not_null = c.primary = c.has_default = c.clock_default = 0;
    kind = v ? pv_kind(v) : DB_JSONB_NULL;
    if (kind == DB_JSONB_NULL) return populate_domain(s, pc, &c, out);
    if (c.type == DB_JSONB) {
        if (v->json) status = db_jsonb_value(s->db, v->t.s + v->t.start, v->t.end - v->t.start, 0, out);
        else {
            char *copy;
            copy = (char *)db_alloc(s->db, v->j.size + 2);
            if (!copy) return db_alloc_error(s->db);
            copy[0] = DB_JSONB_VERSION;
            memcpy(copy + 1, v->j.at, v->j.size);
            out->type = DB_JSONB;
            out->u.basic.text.data = copy;
            out->u.basic.text.size = v->j.size + 1;
            status = DB_OK;
        }
    } else if (c.type == DB_RECORD && kind == DB_JSONB_OBJECT) {
        db_table_t *shape;
        shape = c.domain ? db_composite_shape(s->db, c.domain) : NULL;
        if (!shape) return db_fail(s->db, DB_CORRUPT, 0, "unknown composite type of a field");
        status = populate_record(s, pc, shape, v, def, NULL, depth, out);
    } else if (c.type == DB_RECORD && kind != DB_JSONB_STRING) {
        return db_fail_state(s->db, "22023", DB_RANGE, 0, kind == DB_JSONB_ARRAY ?
                             "cannot call populate_composite on an array" :
                             "cannot call populate_composite on a scalar");
    } else if (db_is_array(c.type) && kind != DB_JSONB_STRING) {
        if (kind != DB_JSONB_ARRAY) return db_fail_state(s->db, "22P02", DB_TYPE, 0, "expected JSON array");
        status = populate_array(s, pc, &c, v, depth, out);
    } else {
        if (!pv_text(s, v, c.type == DB_TEXT && c.pg_type == DB_PG_JSON, &text, &n)) return db_alloc_error(s->db);
        if (c.type == DB_INTEGER || c.type == DB_BIGINT) status = integer_input(s, pc, &c, text, n, out);
        else status = db_text_input_with(pc->scratch, &c, text, n, out);
    }
    if (status == DB_OK) status = populate_domain(s, pc, &c, out);
    if (status != DB_OK) db_value_release(s->db, out);
    return status;
}

/* The document a populate function reads: a json value's text (22P02 if
 * it is no JSON), or a JSONB document (a string for jsonb_populate_record
 * read as one). */
static db_status_t populate_root(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *doc, pv_t *out)
{
    db_value_t document;
    db_status_t status;
    int valid;
    memset(out, 0, sizeof(*out));
    if (doc->type == DB_TEXT && !(ins->op == OP_POPULATE && ins->value.zone == 1)) {
        valid = db_json_valid(s->db, doc->u.basic.text.data, doc->u.basic.text.size);
        if (valid < 0) return db_alloc_error(s->db);
        if (!valid) return db_fail_state(s->db, "22P02", DB_TYPE, ins->offset, "invalid input syntax for type json");
        out->json = 1;
        out->t.s = doc->u.basic.text.data;
        out->t.n = doc->u.basic.text.size;
        out->t.start = 0;
        out->t.end = jt_end(out->t.s, out->t.n, &out->t.start);
        return DB_OK;
    }
    if (doc->type == DB_TEXT) {
        status = text_document(s, ins, doc, &document);
        if (status != DB_OK) return status;
        db_jsonb_of(&document, &out->j);
        return DB_OK;
    }
    if (doc->type != DB_JSONB)
        return db_fail_state(s->db, "42883", DB_TYPE, ins->offset, "a populate function reads json or jsonb");
    db_jsonb_of(doc, &out->j);
    return DB_OK;
}

/* An owned value as a result, its bytes in the statement's text memory. */
static db_status_t adopt(db_stmt_t *s, db_value_t *owned, db_value_t *out)
{
    char *copy;
    size_t n;
    *out = *owned;
    if (!db_is_string(owned->type)) return DB_OK;
    n = owned->u.basic.text.size;
    copy = (char *)db_text_alloc(s, n + 1);
    if (copy) {
        if (n) memcpy(copy, owned->u.basic.text.data, n);
        copy[n] = '\0';
    }
    db_value_release(s->db, owned);
    if (!copy) {
        db_value_clear(out);
        return db_alloc_error(s->db);
    }
    out->u.basic.text.data = copy;
    return DB_OK;
}

db_status_t db_json_populate_type(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, int *out)
{
    char message[120];
    int doc;
    if (ins->op == OP_POPULATE_FIELD) {
        *out = ins->value.type == DB_NULL ? DB_TEXT : (int)ins->value.type;
        return DB_OK;
    }
    if (!ins->value.u.relation) {
        sprintf(message, "first argument of %s must be a row type",
                ins->value.zone == 1 ? "jsonb_populate_record" : "json_populate_record");
        return db_fail_state(s->db, "42804", DB_TYPE, ins->offset, message);
    }
    doc = ins->index > 1 ? (int)args[1].u.basic.integer : DB_NULL;
    if (doc != DB_TEXT && doc != DB_JSONB && doc != DB_NULL && doc != DB_UNKNOWN)
        return db_fail_state(s->db, "42883", DB_TYPE, ins->offset, "a populate function reads json or jsonb");
    *out = DB_RECORD;
    return DB_OK;
}

db_status_t db_json_populate(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    db_populate_t *pc;
    db_table_t *shape;
    pv_t root, v;
    db_status_t status;
    int kind;
    db_value_clear(out);
    if (ins->op == OP_POPULATE_FIELD) {
        /* json[b]_to_record's column: its member as its type reads it. */
        db_column_t c;
        db_value_t made;
        int found, failed;
        if (args[0].type == DB_NULL || args[1].type != DB_TEXT) return DB_OK;
        status = populate_root(s, ins, &args[0], &root);
        if (status != DB_OK) return status;
        kind = pv_kind(&root);
        if (kind != DB_JSONB_OBJECT)
            return refuse(s, ins, kind == DB_JSONB_ARRAY ? "cannot call populate_composite on an array" :
                          "cannot call populate_composite on a scalar");
        v = root;
        failed = 0;
        if (root.json)
            found = jt_member(s, &root.t, args[1].u.basic.text.data, args[1].u.basic.text.size, &v.t, &failed);
        else found = db_jsonb_member(&root.j, args[1].u.basic.text.data, args[1].u.basic.text.size, &v.j);
        if (failed) return db_alloc_error(s->db);
        memset(&c, 0, sizeof(c));
        c.type = ins->value.type == DB_NULL ? DB_TEXT : ins->value.type;
        if (c.type == DB_RECORD) c.domain = ins->value.u.relation ? ins->value.u.relation->name : NULL;
        else {
            c.precision = ins->value.u.cast.precision;
            c.scale = ins->value.u.cast.scale;
            c.smallint = ins->value.u.cast.smallint;
            c.fixed_char = ins->value.u.cast.fixed_char;
            c.pg_type = ins->value.u.cast.pg_type;
            c.char_limit = ins->value.u.cast.char_limit;
            c.cardinality = ins->value.u.cast.cardinality;
        }
        pc = populate_cache(s);
        if (!pc) return db_alloc_error(s->db);
        status = populate_value(s, pc, &c, found ? &v : NULL, NULL, 0, &made);
        if (status != DB_OK) {
            if (!s->db->error.offset) s->db->error.offset = ins->offset;
            return status;
        }
        return adopt(s, &made, out);
    }
    shape = ins->value.u.relation ? db_row_shape(s->db, ins->value.u.relation) : NULL;
    if (!shape) return db_fail(s->db, DB_CORRUPT, ins->offset, "unknown composite type");
    if (args[1].type == DB_NULL) {
        /* No document: the base as it is. */
        if (args[0].type != DB_RECORD) return DB_OK;
        status = text_result(s, args[0].u.basic.text.data, args[0].u.basic.text.size, out);
        out->type = DB_RECORD;
        return status;
    }
    status = populate_root(s, ins, &args[1], &root);
    if (status != DB_OK) return status;
    kind = pv_kind(&root);
    if (kind != DB_JSONB_OBJECT)
        return refuse(s, ins, kind == DB_JSONB_ARRAY ? "cannot call populate_composite on an array" :
                      "cannot call populate_composite on a scalar");
    pc = populate_cache(s);
    if (!pc) return db_alloc_error(s->db);
    status = populate_record(s, pc, shape, &root, &args[0], s, 0, out);
    if (status != DB_OK && !s->db->error.offset) s->db->error.offset = ins->offset;
    return status;
}
