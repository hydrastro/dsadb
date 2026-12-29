#include "internal.h"
#include "jsonb.h"

/* Validate the entire document, even after the requested value is found.
 * A lookup uses a bounded C stack and retains only a slice of the selected
 * token. JSON_QUERY can also expand a final array using its original
 * span. No DOM or file format change is needed. */
#define DB_JSON_MAX_DEPTH 128
#define DB_JSON_MAX_STEPS 64

typedef struct json_input {
    const char *s;
    size_t n, pos;
} json_input_t;

typedef struct json_step {
    db_text_t key;
    size_t index;
    int array, quoted;
} json_step_t;

typedef struct json_walk {
    json_step_t steps[DB_JSON_MAX_STEPS];
    int count, too_deep, all_elements, duplicate;
    db_t *unique_db;
    db_status_t status;
} json_walk_t;

static void json_walk_init(json_walk_t *walk)
{
    walk->count = walk->too_deep = walk->all_elements = walk->duplicate = 0;
    walk->unique_db = NULL;
    walk->status = DB_OK;
}

typedef struct json_result {
    db_text_t raw;
    int kind;
} json_result_t;

static int json_peek(const json_input_t *in)
{
    return in->pos < in->n ? (unsigned char)in->s[in->pos] : -1;
}

static int json_take(json_input_t *in, int ch)
{
    if (json_peek(in) != ch) return 0;
    in->pos++;
    return 1;
}

static void json_space(json_input_t *in)
{
    int ch;
    while ((ch = json_peek(in)) == ' ' || ch == '\t' || ch == '\n' || ch == '\r')
        in->pos++;
}

static int json_hex4(json_input_t *in, unsigned long *out)
{
    unsigned long value;
    int i, ch;
    value = 0;
    for (i = 0; i < 4; i++) {
        ch = json_peek(in);
        if (ch >= '0' && ch <= '9') ch -= '0';
        else if (ch >= 'a' && ch <= 'f') ch -= 'a' - 10;
        else if (ch >= 'A' && ch <= 'F') ch -= 'A' - 10;
        else return 0;
        in->pos++;
        value = value * 16UL + (unsigned long)ch;
    }
    *out = value;
    return 1;
}

/* Return 0 for the final quote, -1 for an invalid character/escape, or
 * the number of decoded bytes. Raw UTF-8 was validated in the caller. */
static int json_character(json_input_t *in, unsigned char *bytes)
{
    unsigned long cp, lo;
    int ch;
    ch = json_peek(in);
    if (ch < 32) return -1;
    in->pos++;
    if (ch == '"') return 0;
    if (ch != '\\') {
        bytes[0] = (unsigned char)ch;
        return 1;
    }
    ch = json_peek(in);
    if (ch < 0) return -1;
    in->pos++;
    switch (ch) {
    case '"': case '\\': case '/': break;
    case 'b': ch = 8; break;
    case 'f': ch = 12; break;
    case 'n': ch = 10; break;
    case 'r': ch = 13; break;
    case 't': ch = 9; break;
    case 'u':
        if (!json_hex4(in, &cp)) return -1;
        if (cp >= 0xD800UL && cp <= 0xDBFFUL) {
            if (!json_take(in, '\\') || !json_take(in, 'u') || !json_hex4(in, &lo) ||
                lo < 0xDC00UL || lo > 0xDFFFUL) return -1;
            cp = 0x10000UL + (cp - 0xD800UL) * 1024UL + (lo - 0xDC00UL);
        } else if (cp >= 0xDC00UL && cp <= 0xDFFFUL) return -1;
        if (cp < 128UL) { bytes[0] = (unsigned char)cp; return 1; }
        if (cp < 2048UL) {
            bytes[0] = (unsigned char)(192UL | (cp >> 6));
            bytes[1] = (unsigned char)(128UL | (cp & 63UL));
            return 2;
        }
        if (cp < 65536UL) {
            bytes[0] = (unsigned char)(224UL | (cp >> 12));
            bytes[1] = (unsigned char)(128UL | ((cp >> 6) & 63UL));
            bytes[2] = (unsigned char)(128UL | (cp & 63UL));
            return 3;
        }
        bytes[0] = (unsigned char)(240UL | (cp >> 18));
        bytes[1] = (unsigned char)(128UL | ((cp >> 12) & 63UL));
        bytes[2] = (unsigned char)(128UL | ((cp >> 6) & 63UL));
        bytes[3] = (unsigned char)(128UL | (cp & 63UL));
        return 4;
    default: return -1;
    }
    bytes[0] = (unsigned char)ch;
    return 1;
}

static void json_set_input(json_input_t *in, const db_text_t *text)
{
    in->s = text->data;
    in->n = text->size;
    in->pos = 0;
}

static int json_string(json_input_t *in, db_text_t *raw)
{
    size_t start;
    unsigned char bytes[4];
    int status;
    start = in->pos;
    if (!json_take(in, '"')) return 0;
    do { status = json_character(in, bytes); } while (status > 0);
    if (status < 0) return 0;
    raw->data = in->s + start;
    raw->size = in->pos - start;
    return 1;
}

typedef struct json_key_stream {
    json_input_t in;
    unsigned char bytes[4];
    int pos, count, quoted;
} json_key_stream_t;

static int json_key_byte(json_key_stream_t *key)
{
    if (!key->quoted) {
        if (key->in.pos == key->in.n) return -1;
        return (unsigned char)key->in.s[key->in.pos++];
    }
    if (key->pos == key->count) {
        key->count = json_character(&key->in, key->bytes);
        key->pos = 0;
        if (key->count <= 0) return -1;
    }
    return key->bytes[key->pos++];
}

static void json_key_init(json_key_stream_t *stream, const db_text_t *text, int quoted)
{
    json_set_input(&stream->in, text);
    stream->pos = stream->count = 0;
    stream->quoted = quoted;
    stream->in.pos = quoted ? 1 : 0;
}

static int json_key_equal(const db_text_t *raw, const db_text_t *other, int quoted)
{
    json_key_stream_t a, b;
    int ch;
    json_key_init(&a, raw, 1);
    json_key_init(&b, other, quoted);
    do {
        ch = json_key_byte(&a);
        if (ch != json_key_byte(&b)) return 0;
    } while (ch >= 0);
    return 1;
}

/* For UNIQUE KEYS each object owns a map of its decoded names. Retain
 * validated slices, not copies of the keys. Equal escaped and literal
 * names must have identical hashes, regardless of their JSON spelling. */
static unsigned long json_name_hash(const void *p, void *user)
{
    json_key_stream_t stream;
    unsigned long hash;
    int ch;
    json_key_init(&stream, (const db_text_t *)p, user != NULL);
    hash = 2166136261UL;
    while ((ch = json_key_byte(&stream)) >= 0)
        hash = (hash ^ (unsigned long)ch) * 16777619UL;
    return hash & 0xFFFFFFFFUL;
}

static bool json_name_equal(const void *a, const void *b, void *user)
{
    const db_text_t *x, *y;
    x = (const db_text_t *)a;
    y = (const db_text_t *)b;
    if (user) return json_key_equal(x, y, 1) != 0;
    return x->size == y->size && (!x->size || !memcmp(x->data, y->data, x->size));
}

typedef struct json_members {
    db_text_t first;
    ds_rh_map_t map;
    int count; /* 0 empty, 1 one inline name, 2 map initialized */
} json_members_t;

/* Quoted names came from a parsed document; unquoted names are already
 * decoded SQL TEXT. The caller owns all input slices until map destruction. */
static ds_status_t json_record_name(db_t *db, json_members_t *members,
                                    const db_text_t *key, int quoted)
{
    ds_rh_map_config_t config;
    ds_status_t status;
    void *user;
    user = quoted ? members : NULL;
    if (!members->count) {
        members->first = *key;
        members->count = 1;
        return DS_OK;
    }
    if (members->count == 1) {
        if (json_name_equal(&members->first, key, user)) return DS_EXISTS;
        ds_rh_map_config_init(&config);
        config.key_size = sizeof(db_text_t);
        config.hash = json_name_hash;
        config.equal = json_name_equal;
        config.context = &db->context;
        config.user = user;
        status = ds_rh_map_init(&members->map, &config, 0);
        if (status != DS_OK) return status;
        members->count = 2;
        status = ds_rh_map_insert(&members->map, &members->first, NULL);
        if (status != DS_OK) return status;
    }
    return ds_rh_map_insert(&members->map, key, NULL);
}

static int json_digit(int c)
{
    return c >= '0' && c <= '9';
}

/* A member name's first character: a letter, _, or any character past
 * ASCII (the path is UTF-8, checked before), as names are in PostgreSQL. */
static int json_name_start(int c)
{
    return c == '_' || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c >= 0x80;
}

static int json_path(const db_text_t *path, json_walk_t *walk, int allow_expansion)
{
    json_input_t in;
    json_step_t *step;
    size_t start, ignored, digit;
    int ch;
    json_walk_init(walk);
    if (!db_utf8_length(path, &ignored)) return 0;
    json_set_input(&in, path);
    json_space(&in);
    if (!json_take(&in, '$')) return 0;
    for (;;) {
        json_space(&in);
        if (in.pos == in.n) return 1;
        if (walk->count == DB_JSON_MAX_STEPS) { walk->too_deep = 1; return 0; }
        step = &walk->steps[walk->count++];
        memset(step, 0, sizeof(*step));
        if (json_take(&in, '.')) {
            if (json_peek(&in) == '"') {
                step->quoted = 1;
                if (!json_string(&in, &step->key)) return 0;
            } else {
                start = in.pos;
                if (!json_name_start(json_peek(&in))) return 0;
                while (json_name_start(ch = json_peek(&in)) || json_digit(ch)) in.pos++;
                step->key.data = path->data + start;
                step->key.size = in.pos - start;
            }
        } else if (json_take(&in, '[')) {
            step->array = 1;
            json_space(&in);
            if (allow_expansion && json_take(&in, '*')) {
                json_space(&in);
                if (!json_take(&in, ']')) return 0;
                json_space(&in);
                if (in.pos != in.n) return 0;
                walk->count--;
                walk->all_elements = 1;
                return 1;
            }
            if (!json_digit(json_peek(&in))) return 0;
            while (json_digit(ch = json_peek(&in))) {
                digit = (size_t)(ch - '0');
                if (step->index > (DB_NONE - digit) / 10) return 0;
                step->index = step->index * 10 + digit;
                in.pos++;
            }
            json_space(&in);
            if (!json_take(&in, ']')) return 0;
        } else return 0;
    }
}

static int json_word(json_input_t *in, const char *word, size_t n)
{
    if (n > in->n - in->pos || memcmp(in->s + in->pos, word, n)) return 0;
    in->pos += n;
    return 1;
}

static int json_number(json_input_t *in)
{
    json_take(in, '-');
    if (!json_take(in, '0')) {
        if (!json_digit(json_peek(in))) return 0;
        while (json_digit(json_peek(in))) in->pos++;
    }
    if (json_take(in, '.')) {
        if (!json_digit(json_peek(in))) return 0;
        while (json_digit(json_peek(in))) in->pos++;
    }
    if (json_take(in, 'e') || json_take(in, 'E')) {
        if (!json_take(in, '+')) json_take(in, '-');
        if (!json_digit(json_peek(in))) return 0;
        while (json_digit(json_peek(in))) in->pos++;
    }
    return 1;
}

static int json_value(json_input_t *in, json_walk_t *walk, int depth, int level, json_result_t *result);

static int json_container(json_input_t *in, json_walk_t *walk, int depth, int level,
                          int object, json_result_t *result)
{
    db_text_t key;
    json_members_t members;
    json_step_t *step;
    size_t index;
    int next, closing, valid;
    ds_status_t status;
    members.count = 0;
    valid = 0;
    closing = object ? '}' : ']';
    index = 0;
    step = (level >= 0 && level < walk->count) ? &walk->steps[level] : NULL;
    json_space(in);
    if (json_take(in, closing)) return 1;
    for (;;) {
        next = -1;
        if (object) {
            if (!json_string(in, &key)) break;
            json_space(in);
            if (!json_take(in, ':')) break;
            if (walk->unique_db && !walk->duplicate) {
                status = json_record_name(walk->unique_db, &members, &key, 1);
                if (status == DS_EXISTS) walk->duplicate = 1;
                else if (status != DS_OK) { walk->status = db_alloc_error(walk->unique_db); break; }
            }
            if (step && !step->array && json_key_equal(&key, &step->key, step->quoted)) {
                /* A later duplicate member replaces the whole earlier value. */
                result->kind = 0;
                next = level + 1;
            }
        } else if (step && step->array && step->index == index) next = level + 1;
        if (!json_value(in, walk, depth + 1, next, result)) break;
        json_space(in);
        if (json_take(in, closing)) { valid = 1; break; }
        if (!json_take(in, ',')) break;
        json_space(in);
        index++;
    }
    if (members.count == 2) ds_rh_map_destroy(&members.map);
    return valid;
}

static int json_value(json_input_t *in, json_walk_t *walk, int depth, int level, json_result_t *result)
{
    db_text_t raw;
    size_t start;
    int kind, ok;
    json_space(in);
    start = in->pos;
    kind = json_peek(in);
    if (depth == DB_JSON_MAX_DEPTH && (kind == '{' || kind == '[')) {
        walk->too_deep = 1;
        return 0;
    }
    switch (kind) {
    case '{': case '[':
        in->pos++;
        ok = json_container(in, walk, depth, level, kind == '{', result);
        break;
    case '"': ok = json_string(in, &raw); break;
    case 't': ok = json_word(in, "true", 4); break;
    case 'f': ok = json_word(in, "false", 5); break;
    case 'n': ok = json_word(in, "null", 4); break;
    default: ok = json_number(in); break;
    }
    if (ok && level == walk->count) {
        result->kind = kind;
        result->raw.data = in->s + start;
        result->raw.size = in->pos - start;
    }
    return ok;
}

static void json_fallback(db_value_t *out, int policy, int empty)
{
    if (policy & (empty ? DB_JSON_ARRAY_EMPTY : DB_JSON_ARRAY_ERROR)) {
        out->type = DB_TEXT;
        out->u.basic.text.data = "[]";
        out->u.basic.text.size = 2;
    } else if (policy & (empty ? DB_JSON_OBJECT_EMPTY : DB_JSON_OBJECT_ERROR)) {
        out->type = DB_TEXT;
        out->u.basic.text.data = "{}";
        out->u.basic.text.size = 2;
    }
}

static db_status_t json_empty(db_t *db, const db_instruction_t *ins, db_value_t *out)
{
    if (ins->value.zone & DB_JSON_EMPTY)
        return db_fail_state(db, "22035", DB_TYPE, ins->offset, "JSON path did not find an item");
    if (ins->op == OP_JSON_QUERY) json_fallback(out, ins->value.zone, 1);
    return DB_OK;
}

static db_status_t json_error(db_t *db, const db_instruction_t *ins, db_value_t *out,
                            const char *state, const char *message)
{
    if (ins->value.zone & DB_JSON_ERROR)
        return db_fail_state(db, state, DB_TYPE, ins->offset, message);
    db_value_clear(out);
    if (ins->op == OP_JSON_EXISTS && !(ins->value.zone & DB_JSON_UNKNOWN_ERROR)) {
        out->type = DB_BOOLEAN;
        out->u.basic.integer = (ins->value.zone & DB_JSON_TRUE_ERROR) != 0;
    } else if (ins->op == OP_JSON_QUERY) json_fallback(out, ins->value.zone, 0);
    return DB_OK;
}

static db_status_t json_return(db_stmt_t *s, const db_instruction_t *ins,
                             const json_result_t *found, db_value_t *out)
{
    db_instruction_t cast;
    db_value_t item;
    db_status_t status;
    json_input_t in;
    unsigned char bytes[4];
    char *copy;
    size_t length;
    int count;
    db_value_clear(&item);
    item.type = DB_TEXT;
    item.u.basic.text = found->raw;
    if (found->kind == '"') {
        /* Decoding never expands beyond the original token's byte size. */
        copy = (char *)db_text_alloc(s, found->raw.size);
        if (!copy) return db_alloc_error(s->db);
        json_set_input(&in, &found->raw);
        in.pos = 1;
        length = 0;
        while ((count = json_character(&in, bytes)) > 0) {
            memcpy(copy + length, bytes, (size_t)count);
            length += (size_t)count;
        }
        copy[length] = 0;
        item.u.basic.text.data = copy;
        item.u.basic.text.size = length;
    } else if (ins->value.type == DB_TEXT) {
        copy = (char *)db_text_alloc(s, found->raw.size + 1);
        if (!copy) return db_alloc_error(s->db);
        memcpy(copy, found->raw.data, found->raw.size);
        copy[found->raw.size] = 0;
        item.u.basic.text.data = copy;
    }
    cast = *ins;
    cast.op = OP_CAST;
    cast.index = 1;
    status = db_scalar(s, &cast, &item, out);
    if ((status == DB_RANGE || status == DB_TYPE) && !(ins->value.zone & DB_JSON_ERROR)) {
        db_clear_error(s->db);
        db_value_clear(out);
        return DB_OK;
    }
    return status;
}

/* The validated source token already has the desired JSON spelling.
 * Keep inner whitespace, Unicode escapes and numeric digits intact. */
static db_status_t json_query_text(db_stmt_t *s, const db_instruction_t *ins,
                                   const db_text_t *raw, int wrap, db_value_t *out)
{
    char *copy;
    size_t count;
    if (raw->size > DB_NONE - (wrap ? 3 : 1))
        return db_fail(s->db, DB_LIMIT, ins->offset, "JSON result exceeds text size limit");
    count = raw->size + (wrap ? 2 : 0);
    copy = (char *)db_text_alloc(s, count + 1);
    if (!copy) return db_alloc_error(s->db);
    if (wrap) {
        copy[0] = '[';
        copy[count - 1] = ']';
    }
    memcpy(copy + (wrap ? 1 : 0), raw->data, raw->size);
    copy[count] = 0;
    out->type = DB_TEXT;
    out->u.basic.text.data = copy;
    out->u.basic.text.size = count;
    return DB_OK;
}

/* OMIT QUOTES: a string item's characters, its escapes decoded. */
static db_status_t json_query_unquoted(db_stmt_t *s, const json_result_t *found, db_value_t *out)
{
    json_input_t in;
    unsigned char bytes[4];
    char *copy;
    size_t length;
    int count;
    copy = (char *)db_text_alloc(s, found->raw.size + 1);
    if (!copy) return db_alloc_error(s->db);
    json_set_input(&in, &found->raw);
    in.pos = 1;
    length = 0;
    while ((count = json_character(&in, bytes)) > 0) {
        memcpy(copy + length, bytes, (size_t)count);
        length += (size_t)count;
    }
    copy[length] = 0;
    db_value_clear(out);
    out->type = DB_TEXT;
    out->u.basic.text.data = copy;
    out->u.basic.text.size = length;
    return DB_OK;
}

static db_status_t json_query_result(db_stmt_t *s, const db_instruction_t *ins,
                                     json_walk_t *walk, const json_result_t *found, db_value_t *out)
{
    json_input_t in;
    json_result_t first;
    int wrap;
    wrap = (ins->value.zone & DB_JSON_WRAP) != 0;
    if (!walk->all_elements && !wrap && found->kind == '"' && (ins->value.zone & DB_JSON_OMIT_QUOTES))
        return json_query_unquoted(s, found, out);
    if (!walk->all_elements) return json_query_text(s, ins, &found->raw, wrap, out);
    if (found->kind != '[') return json_empty(s->db, ins, out);

    /* A terminal wildcard over a validated array takes its direct
     * elements. For a wrapper, the original array is already that
     * sequence serialized as JSON; no per-element storage is required. */
    json_set_input(&in, &found->raw);
    in.pos = 1;
    json_space(&in);
    if (json_peek(&in) == ']') return json_empty(s->db, ins, out);
    if (wrap) return json_query_text(s, ins, &found->raw, 0, out);
    first.kind = 0;
    if (!json_value(&in, walk, 0, walk->count, &first))
        return json_error(s->db, ins, out, "22032", "invalid JSON array item");
    json_space(&in);
    if (json_peek(&in) == ']') return json_query_text(s, ins, &first.raw, 0, out);
    if (ins->value.zone & DB_JSON_WRAP_CONDITIONAL)
        return json_query_text(s, ins, &found->raw, 0, out);
    return json_error(s->db, ins, out, "22034", "JSON_QUERY found more than one item without a wrapper");
}

static db_status_t json_predicate(db_t *db, const db_instruction_t *ins,
                                  const db_value_t *arg, db_value_t *out)
{
    json_walk_t walk;
    json_input_t in;
    json_result_t root;
    size_t ignored;
    int valid, kind;
    if (arg->type == DB_NULL) return DB_OK;
    out->type = DB_BOOLEAN;
    out->u.basic.integer = 0;
    if (!db_utf8_length(&arg->u.basic.text, &ignored)) return DB_OK;
    json_walk_init(&walk);
    if (ins->value.zone & DB_JSON_TEST_UNIQUE) walk.unique_db = db;
    json_set_input(&in, &arg->u.basic.text);
    valid = json_value(&in, &walk, 0, 0, &root);
    if (walk.status != DB_OK) return walk.status;
    if (walk.too_deep)
        return db_fail(db, DB_LIMIT, ins->offset, "JSON text nesting exceeds 128 levels");
    json_space(&in);
    if (!valid || in.pos != in.n || walk.duplicate) return DB_OK;
    kind = ins->value.zone & DB_JSON_TEST_KIND;
    out->u.basic.integer = kind == DB_JSON_TEST_ARRAY ? root.kind == '[' :
                           kind == DB_JSON_TEST_OBJECT ? root.kind == '{' :
                           kind == DB_JSON_TEST_SCALAR ? root.kind != '[' && root.kind != '{' : 1;
    return DB_OK;
}

/* Read one complete token with a caller-provided starting depth. FORMAT
 * reserves one level for its parent's bracket/brace; SERIALIZE is at root. */
static db_status_t json_validated_token(db_t *db, const db_instruction_t *ins,
                                       const db_value_t *arg, int depth, db_text_t *raw)
{
    json_walk_t walk;
    json_input_t in;
    json_result_t root;
    size_t ignored;
    int valid;
    if (arg->type != DB_TEXT)
        return db_fail(db, DB_TYPE, ins->offset, depth ?
                       "FORMAT JSON requires a character string" : "JSON_SERIALIZE requires a character string");
    if (!db_utf8_length(&arg->u.basic.text, &ignored))
        return db_fail_state(db, "22032", DB_TYPE, ins->offset, "JSON text is not valid UTF-8");
    json_walk_init(&walk);
    json_set_input(&in, &arg->u.basic.text);
    valid = json_value(&in, &walk, depth, 0, &root);
    if (walk.too_deep)
        return db_fail(db, DB_LIMIT, ins->offset, "JSON text nesting exceeds 128 levels");
    json_space(&in);
    if (!valid || in.pos != in.n)
        return db_fail_state(db, "22032", DB_TYPE, ins->offset, depth ?
                             "invalid FORMAT JSON input" : "invalid JSON_SERIALIZE input");
    *raw = root.raw;
    return DB_OK;
}

static db_status_t json_format_or_serialize(db_stmt_t *s, const db_instruction_t *ins,
                                            const db_value_t *arg, db_value_t *out)
{
    db_text_t raw;
    int fragment;
    db_status_t status;
    if (arg->type == DB_NULL) return DB_OK;
    fragment = ins->op == OP_JSON_FORMAT;
    status = json_validated_token(s->db, ins, arg, fragment, &raw);
    if (status != DB_OK) return status;
    if (fragment) {
        /* This immediate constructor operand shares the input's lifetime. */
        out->type = (db_type_t)DB_JSON_FRAGMENT;
        out->u.basic.text = raw;
        return DB_OK;
    }
    status = json_query_text(s, ins, &raw, 0, out);
    if (status == DB_OK) out->type = ins->value.type;
    return status;
}

/* Count then write, so the finished result needs only one statement
 * allocation regardless of the number of items or of escapes. */
typedef struct json_output {
    char *data;
    size_t size, capacity;
} json_output_t;

static int json_append(json_output_t *dst, const char *text, size_t size)
{
    if (size > dst->capacity - dst->size) return 0;
    if (dst->data && size) memcpy(dst->data + dst->size, text, size);
    dst->size += size;
    return 1;
}

static int json_quote(json_output_t *dst, const db_text_t *text)
{
    static const char digits[] = "0123456789abcdef";
    size_t i, start;
    unsigned char ch;
    char escape[6];
    if (!json_append(dst, "\"", 1)) return 0;
    for (i = start = 0; i < text->size; i++) {
        ch = (unsigned char)text->data[i];
        if (ch >= 32 && ch != '\\' && ch != '"') continue;
        if (!json_append(dst, text->data + start, i - start)) return 0;
        escape[0] = '\\';
        if (ch == '\\' || ch == '"') {
            escape[1] = (char)ch;
            if (!json_append(dst, escape, 2)) return 0;
        } else {
            escape[1] = 'u';
            escape[2] = escape[3] = '0';
            escape[4] = digits[ch >> 4];
            escape[5] = digits[ch & 15];
            if (!json_append(dst, escape, sizeof(escape))) return 0;
        }
        start = i + 1;
    }
    if (start < text->size && !json_append(dst, text->data + start, text->size - start)) return 0;
    return json_append(dst, "\"", 1);
}

static db_status_t json_check_names(db_t *db, const db_instruction_t *ins,
                                    const db_value_t *args)
{
    json_members_t members;
    const db_value_t *key;
    size_t i, ignored;
    db_status_t status;
    ds_status_t inserted;
    members.count = 0;
    status = DB_OK;
    for (i = 0; i < ins->index; i += 2) {
        key = &args[i];
        if (key->type == DB_NULL) {
            status = db_fail_state(db, "22004", DB_TYPE, ins->offset, "JSON_OBJECT key must not be null");
            break;
        }
        if (key->type != DB_TEXT) {
            status = db_fail(db, DB_TYPE, ins->offset, "JSON_OBJECT keys must be character strings");
            break;
        }
        if (!db_utf8_length(&key->u.basic.text, &ignored)) {
            status = db_fail_state(db, "22021", DB_TYPE, ins->offset, "JSON_OBJECT key is not valid UTF-8");
            break;
        }
        /* A name still participates when ABSENT ON NULL drops its value. */
        if (ins->value.zone & DB_JSON_UNIQUE_NAMES) {
            inserted = json_record_name(db, &members, &key->u.basic.text, 0);
            if (inserted == DS_EXISTS)
                status = db_fail_state(db, "22030", DB_TYPE, ins->offset, "duplicate JSON_OBJECT key");
            else if (inserted != DS_OK) status = db_alloc_error(db);
            if (status != DB_OK) break;
        }
    }
    if (members.count == 2) ds_rh_map_destroy(&members.map);
    return status;
}

static db_status_t json_construct(db_stmt_t *stmt, const db_instruction_t *ins,
                                  const db_value_t *args, db_value_t *out)
{
    json_output_t result;
    char number[DB_VALUE_TEXT];
    size_t i, length, ignored;
    const db_value_t *item;
    int pass, separator, object;
    db_status_t status;
    object = ins->op == OP_JSON_OBJECT;
    if (object) {
        status = json_check_names(stmt->db, ins, args);
        if (status != DB_OK) return status;
    }
    result.data = NULL;
    result.capacity = DB_NONE - 1; /* Reserve the C terminator. */
    for (pass = 0; pass < 2; pass++) {
        result.size = 0;
        separator = 0;
        if (!json_append(&result, object ? "{" : "[", 1)) goto oversized;
        for (i = (size_t)object; i < ins->index; i += (size_t)(1 + object)) {
            item = &args[i];
            if (item->type == DB_NULL && !(ins->value.zone & DB_JSON_KEEP_NULLS)) continue;
            if (separator && !json_append(&result, ",", 1)) goto oversized;
            separator = 1;
            if (object && (!json_quote(&result, &args[i - 1].u.basic.text) ||
                           !json_append(&result, ":", 1))) goto oversized;
            if (item->type == DB_NULL) {
                if (!json_append(&result, "null", 4)) goto oversized;
            } else if (item->type == DB_BOOLEAN) {
                if (item->u.basic.integer) {
                    if (!json_append(&result, "true", 4)) goto oversized;
                } else if (!json_append(&result, "false", 5)) goto oversized;
            } else if (item->type == DB_JSON_FRAGMENT) {
                if (!json_append(&result, item->u.basic.text.data, item->u.basic.text.size)) goto oversized;
            } else if (item->type == DB_TEXT) {
                if (!pass && !db_utf8_length(&item->u.basic.text, &ignored))
                    return db_fail_state(stmt->db, "22021", DB_TYPE, ins->offset,
                                         object ? "JSON_OBJECT text is not valid UTF-8" : "JSON_ARRAY text is not valid UTF-8");
                if (!json_quote(&result, &item->u.basic.text)) goto oversized;
            } else if (db_is_numeric(item->type)) {
                length = item->type == DB_DOUBLE ? db_format_double(item->u.real, number) :
                         db_format_number(item, number);
                if (!json_append(&result, number, length)) goto oversized;
            } else return db_fail(stmt->db, DB_TYPE, ins->offset,
                                  object ? "JSON_OBJECT requires text, Boolean or numeric values" :
                                  "JSON_ARRAY requires text, Boolean or numeric items");
        }
        if (!json_append(&result, object ? "}" : "]", 1)) goto oversized;
        if (!pass) {
            result.capacity = result.size;
            result.data = (char *)db_text_alloc(stmt, result.capacity + 1);
            if (!result.data) return db_alloc_error(stmt->db);
        }
    }
    result.data[result.size] = '\0';
    out->type = DB_TEXT;
    out->u.basic.text.data = result.data;
    out->u.basic.text.size = result.size;
    return DB_OK;

oversized:
    return db_fail(stmt->db, DB_LIMIT, ins->offset,
                   object ? "JSON_OBJECT result exceeds text size limit" : "JSON_ARRAY result exceeds text size limit");
}

/* ---- json_set and json_remove: a document's text, spliced -------------- */

/* The item the walk selects in a valid document: 1, found->kind 0 when
 * none; 0 for invalid text. */
static int json_locate(const db_text_t *doc, json_walk_t *walk, json_result_t *found)
{
    json_input_t in;
    found->kind = 0;
    json_set_input(&in, doc);
    if (!json_value(&in, walk, 0, 0, found)) return 0;
    json_space(&in);
    return in.pos == in.n;
}

/* doc[0, from) + parts + doc[to, end), as the statement's text. */
static db_status_t json_splice(db_stmt_t *s, const db_text_t *doc, size_t from, size_t to, const db_text_t *parts,
                               size_t count, db_text_t *out)
{
    size_t size, i;
    char *copy, *p;
    size = from + (doc->size - to);
    for (i = 0; i < count; i++) {
        if (parts[i].size > DB_NONE - size - 1) return db_fail(s->db, DB_LIMIT, 0, "JSON result exceeds text size limit");
        size += parts[i].size;
    }
    copy = (char *)db_text_alloc(s, size + 1);
    if (!copy) return db_alloc_error(s->db);
    p = copy;
    memcpy(p, doc->data, from);
    p += from;
    for (i = 0; i < count; i++) {
        if (parts[i].size) memcpy(p, parts[i].data, parts[i].size);
        p += parts[i].size;
    }
    memcpy(p, doc->data + to, doc->size - to);
    copy[size] = 0;
    out->data = copy;
    out->size = size;
    return DB_OK;
}

static void json_part(db_text_t *part, const char *text, size_t size)
{
    part->data = text;
    part->size = size;
}

/* The document with the item at the walk's first `count` steps set to
 * `fragment`: replaced when there, added to its object when not (parent
 * objects too); unchanged when the path ends in a missing array slot or
 * passes through a value that is no object. */
static db_status_t json_set_at(db_stmt_t *s, const db_text_t *doc, json_walk_t *walk, int count,
                               const db_text_t *fragment, db_text_t *out)
{
    json_result_t found, parent;
    db_text_t parts[4], with_parent;
    const json_step_t *last;
    size_t from, close, i;
    int full, empty;
    db_status_t status;
    full = walk->count;
    walk->count = count;
    json_locate(doc, walk, &found);
    walk->count = full;
    if (found.kind) {
        from = (size_t)(found.raw.data - doc->data);
        json_part(&parts[0], fragment->data, fragment->size);
        return json_splice(s, doc, from, from + found.raw.size, parts, 1, out);
    }
    last = count ? &walk->steps[count - 1] : NULL;
    if (!last || last->array) {
        *out = *doc;
        return DB_OK;
    }
    walk->count = count - 1;
    json_locate(doc, walk, &parent);
    walk->count = full;
    if (!parent.kind) {
        /* The parent first, as an empty object. */
        db_text_t braces;
        json_part(&braces, "{}", 2);
        status = json_set_at(s, doc, walk, count - 1, &braces, &with_parent);
        if (status != DB_OK) return status;
        if (with_parent.data == doc->data) {
            *out = *doc;
            return DB_OK;
        }
        return json_set_at(s, &with_parent, walk, count, fragment, out);
    }
    if (parent.kind != '{') {
        *out = *doc;
        return DB_OK;
    }
    close = (size_t)(parent.raw.data - doc->data) + parent.raw.size - 1;
    empty = 1;
    for (i = (size_t)(parent.raw.data - doc->data) + 1; i < close; i++)
        if (doc->data[i] != ' ' && doc->data[i] != '\t' && doc->data[i] != '\n' && doc->data[i] != '\r') empty = 0;
    json_part(&parts[0], empty ? "\"" : ",\"", empty ? 1 : 2);
    if (last->quoted) json_part(&parts[1], last->key.data + 1, last->key.size - 2);
    else json_part(&parts[1], last->key.data, last->key.size);
    json_part(&parts[2], "\":", 2);
    json_part(&parts[3], fragment->data, fragment->size);
    return json_splice(s, doc, close, close, parts, 4, out);
}

static int json_blank(int c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

/* The document without the item the walk selects: a member with its
 * name, an element, each with one comma; unchanged when there is none. */
static db_status_t json_remove_at(db_stmt_t *s, const db_text_t *doc, json_walk_t *walk, db_text_t *out)
{
    json_result_t found;
    size_t from, to, i;
    const char *d;
    json_locate(doc, walk, &found);
    if (!found.kind || !walk->count) {
        *out = *doc;
        return DB_OK;
    }
    d = doc->data;
    from = (size_t)(found.raw.data - d);
    to = from + found.raw.size;
    if (!walk->steps[walk->count - 1].array) {
        /* Back over the colon to the name's opening quote: the first
         * quote not escaped by an odd run of backslashes. */
        i = from;
        while (i && json_blank(d[i - 1])) i--;
        if (i && d[i - 1] == ':') i--;
        while (i && json_blank(d[i - 1])) i--;
        if (i && d[i - 1] == '"') {
            i--;
            while (i) {
                size_t k, slashes;
                if (d[i - 1] == '"') {
                    slashes = 0;
                    for (k = i - 1; k && d[k - 1] == '\\'; k--) slashes++;
                    if (!(slashes & 1)) {
                        i--;
                        break;
                    }
                }
                i--;
            }
        }
        from = i;
    }
    i = from;
    while (i && json_blank(d[i - 1])) i--;
    if (i && d[i - 1] == ',') from = i - 1;
    else {
        i = to;
        while (i < doc->size && json_blank(d[i])) i++;
        if (i < doc->size && d[i] == ',') {
            to = i + 1;
            while (to < doc->size && json_blank(d[to])) to++;
        }
    }
    return json_splice(s, doc, from, to, NULL, 0, out);
}

/* A JSONB document's text (as written: members in their order, numbers
 * as spelled), in the statement's text, for the text functions. */
static db_status_t document_text(db_stmt_t *s, const db_value_t *doc, db_value_t *out)
{
    size_t n;
    char *text;
    n = db_jsonb_value_text(doc, DB_JSONB_TEXT_DOCUMENT, NULL, 0);
    text = (char *)db_text_alloc(s, n + 1);
    if (!text) return db_alloc_error(s->db);
    (void)db_jsonb_value_text(doc, DB_JSONB_TEXT_DOCUMENT, text, n);
    text[n] = '\0';
    db_value_clear(out);
    out->type = DB_TEXT;
    out->u.basic.text.data = text;
    out->u.basic.text.size = n;
    return DB_OK;
}

db_status_t db_json_function(db_stmt_t *s, const db_instruction_t *ins,
                            const db_value_t *args, db_value_t *out)
{
    json_walk_t walk;
    json_input_t in;
    json_result_t found;
    size_t ignored;
    db_value_t read[4];
    if (ins->op == OP_JSON_QUERY && ins->result_type == DB_JSONB) {
        /* The item's JSON text, then its document (PostgreSQL's jsonb). */
        db_instruction_t text;
        db_value_t document;
        db_status_t status;
        char *copy;
        text = *ins;
        text.result_type = DB_TEXT;
        status = db_json_function(s, &text, args, out);
        if (status != DB_OK || out->type != DB_TEXT) return status;
        status = db_jsonb_value(s->db, out->u.basic.text.data, out->u.basic.text.size, ins->offset, &document);
        /* An item that is no JSON (OMIT QUOTES's text): as ON ERROR says. */
        if (status == DB_TYPE && !(ins->value.zone & DB_JSON_ERROR)) {
            db_clear_error(s->db);
            db_value_clear(out);
            return DB_OK;
        }
        if (status != DB_OK) return status;
        copy = (char *)db_text_alloc(s, document.u.basic.text.size ? document.u.basic.text.size : 1);
        if (copy) memcpy(copy, document.u.basic.text.data, document.u.basic.text.size);
        db_free(s->db, (void *)document.u.basic.text.data);
        if (!copy) return db_alloc_error(s->db);
        document.u.basic.text.data = copy;
        *out = document;
        return DB_OK;
    }
    if (args[0].type == DB_JSONB && ins->index <= 4) {
        db_status_t status;
        memcpy(read, args, ins->index * sizeof(*args));
        status = document_text(s, &args[0], &read[0]);
        if (status != DB_OK) return status;
        args = read;
    }
    if (ins->op == OP_JSON_FORMAT || ins->op == OP_JSON_SERIALIZE)
        return json_format_or_serialize(s, ins, args, out);
    if (ins->op == OP_JSON_ARRAY || ins->op == OP_JSON_OBJECT) return json_construct(s, ins, args, out);
    if (ins->op == OP_IS_JSON) return json_predicate(s->db, ins, args, out);
    if (args[0].type == DB_NULL || args[1].type == DB_NULL) return DB_OK;
    if (!json_path(&args[1].u.basic.text, &walk, ins->op == OP_JSON_QUERY)) {
        if (walk.too_deep)
            return db_fail(s->db, DB_LIMIT, ins->offset, "JSON path exceeds 64 selectors");
        return db_fail_state(s->db, "22023", DB_TYPE, ins->offset,
                             ins->op == OP_JSON_QUERY ?
                             "JSON_QUERY path must use $, .member, [index], or a final [*]" :
                             "JSON path must use $, .member, or [index]");
    }
    if (!db_utf8_length(&args[0].u.basic.text, &ignored))
        return json_error(s->db, ins, out, "22032", "JSON text is not valid UTF-8");
    if (ins->op == OP_JSON_SET || ins->op == OP_JSON_REMOVE) {
        db_text_t result;
        db_status_t status;
        json_walk_t value;
        json_result_t whole;
        if (!json_locate(&args[0].u.basic.text, &walk, &found))
            return db_fail_state(s->db, "22032", DB_TYPE, ins->offset, "invalid JSON text");
        if (ins->op == OP_JSON_SET) {
            if (args[2].type == DB_NULL) return DB_OK;
            json_walk_init(&value);
            if (args[2].type != DB_TEXT || !db_utf8_length(&args[2].u.basic.text, &ignored) ||
                !json_locate(&args[2].u.basic.text, &value, &whole))
                return db_fail_state(s->db, "22032", DB_TYPE, ins->offset, "json_set requires a JSON value");
            status = json_set_at(s, &args[0].u.basic.text, &walk, walk.count, &args[2].u.basic.text, &result);
        } else status = json_remove_at(s, &args[0].u.basic.text, &walk, &result);
        if (status != DB_OK) return status;
        if (result.data == args[0].u.basic.text.data) {
            /* Unchanged: the statement's own copy. */
            status = json_splice(s, &args[0].u.basic.text, 0, 0, NULL, 0, &result);
            if (status != DB_OK) return status;
        }
        out->type = DB_TEXT;
        out->u.basic.text = result;
        return DB_OK;
    }
    found.kind = 0;
    json_set_input(&in, &args[0].u.basic.text);
    if (!json_value(&in, &walk, 0, 0, &found)) {
        if (walk.too_deep)
            return db_fail(s->db, DB_LIMIT, ins->offset, "JSON text nesting exceeds 128 levels");
        return json_error(s->db, ins, out, "22032", "invalid JSON text");
    }
    json_space(&in);
    if (in.pos != in.n)
        return json_error(s->db, ins, out, "22032", "extra input after JSON value");
    if (ins->op == OP_JSON_EXISTS) {
        out->type = DB_BOOLEAN;
        out->u.basic.integer = found.kind != 0;
        return DB_OK;
    }
    if (ins->op == OP_JSON_TYPE) {
        /* The item's type by its first character, as JSON spells it;
         * no item: SQL NULL. */
        static const char *const names[] = {"object", "array", "string", "boolean", "null", "number"};
        const char *name;
        if (!found.kind) return DB_OK;
        name = found.kind == '{' ? names[0] : found.kind == '[' ? names[1] : found.kind == '"' ? names[2] :
               found.kind == 't' || found.kind == 'f' ? names[3] : found.kind == 'n' ? names[4] : names[5];
        {
            char *copy;
            size_t size;
            size = strlen(name);
            copy = (char *)db_text_alloc(s, size + 1);
            if (!copy) return db_alloc_error(s->db);
            memcpy(copy, name, size + 1);
            out->type = DB_TEXT;
            out->u.basic.text.data = copy;
            out->u.basic.text.size = size;
        }
        return DB_OK;
    }
    if (!found.kind) return json_empty(s->db, ins, out);
    if (ins->op == OP_JSON_QUERY) return json_query_result(s, ins, &walk, &found, out);
    if (found.kind == 'n') return DB_OK;
    if (found.kind == '{' || found.kind == '[')
        return json_error(s->db, ins, out, "2203F", "JSON_VALUE requires a scalar item");
    return json_return(s, ins, &found, out);
}
