#include "internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <dsa/algorithms/hash.h>

/* Composite values (PostgreSQL's records): a composite type's values, a
 * table's rows as values, ROW(...). A DB_RECORD value owns its encoding in
 * u.basic.text, as a collection does (collection.c), so rows, spill files,
 * snapshots and the live log keep it as bytes:
 *
 *   u32 count, then for each field its type (a byte, 0 for NULL); for a
 *   TEXT field its zone (u16, + 32768: its collation's or a range's tag);
 *   then its value: as a collection encodes an element of its type, or,
 *   for a record or a collection, u32 length and its encoding.
 *
 * all little-endian. The fields' names are the type's (a composite type's
 * columns, or a table's): a record does not carry them. Two records
 * compare field by field, a NULL equal to a NULL and after any value, as
 * PostgreSQL compares composite values (record_cmp); equal records hash
 * alike. Fields decode without allocating: text borrows the encoding. */

#define MAX_FIELDS 1600

static void put32(unsigned char *p, unsigned long v)
{
    p[0] = (unsigned char)(v & 255UL);
    p[1] = (unsigned char)((v >> 8) & 255UL);
    p[2] = (unsigned char)((v >> 16) & 255UL);
    p[3] = (unsigned char)((v >> 24) & 255UL);
}

static unsigned long get32(const unsigned char *p)
{
    return (unsigned long)p[0] | ((unsigned long)p[1] << 8) | ((unsigned long)p[2] << 16) |
           ((unsigned long)p[3] << 24);
}

/* A field kept as its encoding's bytes. */
static int nested(int type)
{
    return type == DB_RECORD || db_is_collection(type);
}

/* A type a field may have: a column's (or a nested record's). */
static int field_type(int type)
{
    return (type >= DB_INTEGER && type <= DB_LAST_TYPE) || db_is_collection(type);
}

static size_t field_bytes(const db_value_t *v)
{
    if (v->type == DB_NULL) return 1;
    if (nested(v->type)) return 1 + 4 + v->u.basic.text.size;
    return 1 + (v->type == DB_TEXT ? 2 : 0) + 1 + db_element_size(v->type, v);
}

static unsigned char *put_field(unsigned char *p, const db_value_t *v)
{
    unsigned long zone;
    *p++ = (unsigned char)v->type;
    if (v->type == DB_NULL) return p;
    if (nested(v->type)) {
        put32(p, (unsigned long)v->u.basic.text.size);
        if (v->u.basic.text.size) memcpy(p + 4, v->u.basic.text.data, v->u.basic.text.size);
        return p + 4 + v->u.basic.text.size;
    }
    if (v->type == DB_TEXT) {
        zone = (unsigned long)((long)v->zone + 32768L);
        p[0] = (unsigned char)(zone & 255UL);
        p[1] = (unsigned char)((zone >> 8) & 255UL);
        p += 2;
    }
    return db_element_put(p, (int)v->type, v);
}

/* The field at *at (end bounds it): 1 and its value, 0 if malformed. */
static int get_field(const unsigned char **at, const unsigned char *end, db_value_t *out)
{
    const unsigned char *p;
    unsigned long n;
    long zone;
    int type;
    p = *at;
    db_value_clear(out);
    if (p >= end) return 0;
    type = *p++;
    if (type == DB_NULL) {
        *at = p;
        return 1;
    }
    if (!field_type(type)) return 0;
    if (nested(type)) {
        if (end - p < 4) return 0;
        n = get32(p);
        if ((unsigned long)(end - p - 4) < n) return 0;
        out->type = (db_type_t)type;
        out->u.basic.text.data = (const char *)p + 4;
        out->u.basic.text.size = (size_t)n;
        *at = p + 4 + n;
        return 1;
    }
    zone = 0;
    if (type == DB_TEXT) {
        if (end - p < 2) return 0;
        zone = ((long)p[0] | ((long)p[1] << 8)) - 32768L;
        p += 2;
    }
    if (!db_element_get(&p, end, type, out) || out->type == DB_NULL) return 0;
    if (type == DB_TEXT) out->zone = (short)zone;
    *at = p;
    return 1;
}

int db_record_valid(const char *data, size_t size)
{
    const unsigned char *at, *end;
    db_value_t field;
    unsigned long count, i;
    if (size < 4) return 0;
    at = (const unsigned char *)data;
    end = at + size;
    count = get32(at);
    if (count > MAX_FIELDS) return 0;
    at += 4;
    for (i = 0; i < count; i++) {
        if (!get_field(&at, end, &field)) return 0;
        if (field.type == DB_RECORD && !db_record_valid(field.u.basic.text.data, field.u.basic.text.size)) return 0;
        if (db_is_collection(field.type) &&
            !db_collection_valid(field.type, field.u.basic.text.data, field.u.basic.text.size))
            return 0;
    }
    return at == end;
}

size_t db_record_count(const db_value_t *v)
{
    if (v->type != DB_RECORD || v->u.basic.text.size < 4) return 0;
    return (size_t)get32((const unsigned char *)v->u.basic.text.data);
}

int db_record_field(const db_value_t *v, size_t *offset, db_value_t *out)
{
    const unsigned char *at, *end;
    db_value_clear(out);
    if (v->type != DB_RECORD || v->u.basic.text.size < 4) return 0;
    if (*offset == 0) *offset = 4;
    if (*offset >= v->u.basic.text.size) return 0;
    at = (const unsigned char *)v->u.basic.text.data + *offset;
    end = (const unsigned char *)v->u.basic.text.data + v->u.basic.text.size;
    if (!get_field(&at, end, out)) return 0;
    *offset = (size_t)(at - (const unsigned char *)v->u.basic.text.data);
    return 1;
}

/* Encode count fields as a record: in the statement's text arena, or
 * owned (db_alloc) without one. */
db_status_t db_record_pack(db_t *db, db_stmt_t *arena, const db_value_t *fields, size_t count, db_value_t *out)
{
    unsigned char *data, *p;
    size_t size, i, n;
    db_value_clear(out);
    if (count > MAX_FIELDS)
        return db_fail_state(db, "54011", DB_LIMIT, 0, "a record has at most 1600 fields");
    size = 4;
    for (i = 0; i < count; i++) {
        if (fields[i].type != DB_NULL && !field_type(fields[i].type))
            return db_fail(db, DB_TYPE, 0, "a record field has no stored type");
        n = field_bytes(&fields[i]);
        if (n > DB_NONE / 2 - size) return db_fail(db, DB_LIMIT, 0, "record value exceeds host range");
        size += n;
    }
    data = arena ? (unsigned char *)db_text_alloc(arena, size + 1) : (unsigned char *)db_alloc(db, size + 1);
    if (!data) return db_alloc_error(db);
    put32(data, (unsigned long)count);
    p = data + 4;
    for (i = 0; i < count; i++) p = put_field(p, &fields[i]);
    *p = 0;
    out->type = DB_RECORD;
    out->u.basic.text.data = (const char *)data;
    out->u.basic.text.size = size;
    return DB_OK;
}

int db_record_compare(const db_value_t *a, const db_value_t *b)
{
    size_t oa, ob;
    db_value_t x, y;
    int ra, rb, cmp;
    oa = ob = 0;
    for (;;) {
        ra = db_record_field(a, &oa, &x);
        rb = db_record_field(b, &ob, &y);
        if (!ra || !rb) return ra - rb;
        if (x.type == DB_NULL || y.type == DB_NULL) {
            if (x.type != y.type) return x.type == DB_NULL ? 1 : -1;
            continue;
        }
        cmp = db_compare_values(&x, &y);
        if (cmp) return cmp;
    }
}

unsigned long db_record_hash(const db_value_t *v)
{
    size_t offset;
    db_value_t x;
    unsigned long hash;
    hash = (unsigned long)db_record_count(v);
    offset = 0;
    while (db_record_field(v, &offset, &x)) hash = ds_hash_combine32(hash, db_tuple_hash(&x, 1));
    return hash;
}

size_t db_record_size(const db_text_t *view)
{
    if (!view || view->size < 4) return 0;
    return (size_t)get32((const unsigned char *)view->data);
}

int db_record_next(const db_text_t *view, size_t *offset, int *type, int *valid, long *integer, db_text_t *text,
                   char buffer[DB_ELEMENT_BUFFER])
{
    db_value_t record, v;
    *type = DB_NULL;
    *valid = 0;
    *integer = 0;
    text->data = NULL;
    text->size = 0;
    if (!view) return 0;
    db_value_clear(&record);
    record.type = DB_RECORD;
    record.u.basic.text = *view;
    if (!db_record_field(&record, offset, &v)) return 0;
    *type = (int)v.type;
    if (v.type == DB_NULL) return 1;
    *valid = 1;
    if (v.type == DB_INTEGER || v.type == DB_BOOLEAN) *integer = v.u.basic.integer;
    else if (db_is_string(v.type)) *text = v.u.basic.text;
    else {
        text->data = buffer;
        text->size = db_is_any_interval(v.type) ? db_format_interval(&v, buffer) :
                     db_is_temporal(v.type) ? db_format_temporal(&v, buffer) :
                     v.type == DB_DOUBLE ? db_format_double(v.u.real, buffer) : db_format_number(&v, buffer);
        buffer[text->size] = '\0';
    }
    return 1;
}

/* ---- PostgreSQL's text form (record_out) ------------------------------ */

typedef struct writer {
    char *out;
    size_t room, n;
} writer_t;

static void put(writer_t *w, const char *s, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++) {
        if (w->out && w->n < w->room) w->out[w->n] = s[i];
        w->n++;
    }
}

/* A field's text, quoted as record_out quotes it: when it is empty or
 * holds a quote, a backslash, a parenthesis, a comma or a space, in
 * double quotes with its quotes and backslashes doubled. */
static void quoted(writer_t *w, const char *s, size_t n)
{
    size_t i;
    int quote;
    quote = n == 0;
    for (i = 0; !quote && i < n; i++)
        quote = s[i] == '"' || s[i] == '\\' || s[i] == '(' || s[i] == ')' || s[i] == ',' || s[i] == ' ' ||
                s[i] == '\t' || s[i] == '\n' || s[i] == '\r' || s[i] == '\v' || s[i] == '\f';
    if (!quote) {
        put(w, s, n);
        return;
    }
    put(w, "\"", 1);
    for (i = 0; i < n; i++) {
        if (s[i] == '"' || s[i] == '\\') put(w, s + i, 1);
        put(w, s + i, 1);
    }
    put(w, "\"", 1);
}

/* A field's text as its type's output writes it, into a buffer the caller
 * frees (NULL without memory). */
static char *field_text(const db_value_t *v, size_t *size)
{
    static const char hex[] = "0123456789abcdef";
    char buffer[DB_ELEMENT_BUFFER > DB_INTERVAL_TEXT ? DB_ELEMENT_BUFFER : DB_INTERVAL_TEXT], *text;
    const char *from;
    size_t n, i;
    from = buffer;
    switch (v->type) {
    case DB_INTEGER:
        n = (size_t)sprintf(buffer, "%ld", v->u.basic.integer);
        break;
    case DB_BOOLEAN:
        buffer[0] = v->u.basic.integer ? 't' : 'f';
        n = 1;
        break;
    case DB_DOUBLE:
        n = db_format_double(v->u.real, buffer);
        break;
    case DB_BINARY:
        n = 2 + 2 * v->u.basic.text.size;
        text = (char *)malloc(n + 1);
        if (!text) return NULL;
        text[0] = '\\';
        text[1] = 'x';
        for (i = 0; i < v->u.basic.text.size; i++) {
            text[2 + 2 * i] = hex[((const unsigned char *)v->u.basic.text.data)[i] >> 4];
            text[3 + 2 * i] = hex[((const unsigned char *)v->u.basic.text.data)[i] & 15];
        }
        *size = n;
        return text;
    case DB_JSONB:
        n = db_jsonb_view_text(&v->u.basic.text, NULL, 0);
        text = (char *)malloc(n + 1);
        if (!text) return NULL;
        (void)db_jsonb_view_text(&v->u.basic.text, text, n + 1);
        *size = n;
        return text;
    case DB_RECORD:
        n = db_record_pg_text(&v->u.basic.text, NULL, 0);
        text = (char *)malloc(n + 1);
        if (!text) return NULL;
        (void)db_record_pg_text(&v->u.basic.text, text, n);
        *size = n;
        return text;
    case DB_INTERVAL_YM: case DB_INTERVAL_DT: {
        char view[DB_ELEMENT_BUFFER];
        size_t m;
        m = db_format_interval(v, view);
        n = db_interval_pg_text((int)v->type, view, m, buffer);
        break;
    }
    case DB_INTERVAL:
        n = db_format_interval(v, buffer);
        break;
    default:
        if (db_is_collection(v->type)) {
            n = db_array_pg_text((int)v->type, &v->u.basic.text, NULL, 0);
            text = (char *)malloc(n + 1);
            if (!text) return NULL;
            (void)db_array_pg_text((int)v->type, &v->u.basic.text, text, n);
            *size = n;
            return text;
        }
        if (db_is_string(v->type)) {
            /* Text as it is (a CHAR's padding too, as bpchar prints it). */
            from = v->u.basic.text.data;
            n = v->u.basic.text.size;
            break;
        }
        if (db_is_temporal(v->type)) {
            n = db_format_temporal(v, buffer);
            /* +HH:00 as PostgreSQL writes it, +HH. */
            if (db_has_zone(v->type) && n >= 6 && (buffer[n - 6] == '+' || buffer[n - 6] == '-') &&
                buffer[n - 3] == ':' && buffer[n - 2] == '0' && buffer[n - 1] == '0')
                n -= 3;
            break;
        }
        n = db_format_number(v, buffer);
        break;
    }
    text = (char *)malloc(n + 1);
    if (!text) return NULL;
    if (n) memcpy(text, from, n);
    text[n] = '\0';
    *size = n;
    return text;
}

size_t db_record_pg_text(const db_text_t *view, char *out, size_t room)
{
    writer_t w;
    db_value_t record, v;
    size_t offset, n;
    char *text;
    int first;
    w.out = out;
    w.room = room;
    w.n = 0;
    db_value_clear(&record);
    record.type = DB_RECORD;
    if (view) record.u.basic.text = *view;
    put(&w, "(", 1);
    offset = 0;
    first = 1;
    while (db_record_field(&record, &offset, &v)) {
        if (!first) put(&w, ",", 1);
        first = 0;
        if (v.type == DB_NULL) continue;
        text = field_text(&v, &n);
        if (!text) continue;
        quoted(&w, text, n);
        free(text);
    }
    put(&w, ")", 1);
    return w.n;
}

/* ---- assignment and casts --------------------------------------------- */

/* A row type's name as PostgreSQL writes it: with its schema outside
 * public (a temporary table's without). */
static const char *type_name(const char *key)
{
    return strncmp(key, "pg_temp_", 8) ? key : db_bare_name(key);
}

const db_column_t *db_field_next(const db_table_t *shape, size_t *at)
{
    const db_column_t *c;
    while (*at < ds_vec_size((ds_vec_t *)&shape->columns)) {
        c = (const db_column_t *)ds_vec_at((ds_vec_t *)&shape->columns, (*at)++);
        if (!db_hidden_column(c)) return c;
    }
    return NULL;
}

const db_column_t *db_field_at(const db_table_t *shape, size_t i)
{
    const db_column_t *c;
    size_t at;
    at = 0;
    while ((c = db_field_next(shape, &at)) != NULL && i) i--;
    return c;
}

int db_named_row_type(db_t *db, const db_table_t *relation)
{
    db_table_t **entry;
    const char *key;
    key = relation->name;
    entry = key ? (db_table_t **)ds_rh_map_get(&db->catalog, &key) : NULL;
    return entry && *entry == relation;
}

db_table_t *db_row_shape(db_t *db, db_table_t *relation)
{
    db_table_t *shape;
    if (!relation) return NULL;
    if (!db_named_row_type(db, relation)) return relation;
    shape = db_composite_shape(db, relation->name);
    return shape ? shape : relation;
}

size_t db_field_count(const db_table_t *shape)
{
    size_t at, n;
    at = n = 0;
    while (db_field_next(shape, &at)) n++;
    return n;
}

/* A record as the composite type's: as many fields, each as its column
 * takes it (a string as that column reads text, as PostgreSQL reads an
 * unknown literal), in arena's text memory or owned without one. */
static db_status_t coerce(db_t *db, db_stmt_t *arena, const db_table_t *shape, const char *name,
                          const db_value_t *source, db_value_t *out)
{
    db_value_t field, *stored;
    db_column_t c;
    size_t width, count, i, offset, at;
    db_status_t status;
    width = db_field_count(shape);
    count = db_record_count(source);
    if (count != width) {
        char message[120];
        sprintf(message, "cannot cast type record to %.80s", type_name(name));
        return db_fail_detail(db, "42846", DB_TYPE, 0, message,
                              count > width ? "Input has too many columns." : "Input has too few columns.");
    }
    stored = (db_value_t *)db_calloc(db, width + 1, sizeof(*stored));
    if (!stored) return db_alloc_error(db);
    status = DB_OK;
    offset = at = 0;
    for (i = 0; i < width && status == DB_OK; i++) {
        if (!db_record_field(source, &offset, &field)) {
            status = db_fail(db, DB_CORRUPT, 0, "malformed record value");
            break;
        }
        c = *db_field_next(shape, &at);
        c.not_null = c.primary = c.has_default = c.clock_default = 0;
        if (field.type == DB_TEXT && c.type != DB_TEXT)
            status = db_text_input(db, &c, field.u.basic.text.data, field.u.basic.text.size, &stored[i]);
        else status = db_copy_cell(db, &c, &field, &stored[i]);
    }
    if (status == DB_OK) status = db_record_pack(db, arena, stored, width, out);
    for (i = 0; i < width; i++) db_value_release(db, &stored[i]);
    db_free(db, stored);
    return status;
}

db_status_t db_record_assign(db_t *db, const db_column_t *column, const db_value_t *source, db_value_t *target)
{
    db_table_t *shape;
    char *data;
    size_t n;
    db_status_t status;
    db_value_clear(target);
    if (source->type == DB_NULL) return DB_OK;
    if (column->type == DB_TEXT && source->type == DB_RECORD) {
        /* Into a string: the record's text, as PostgreSQL assigns one. */
        db_value_t text;
        n = db_record_pg_text(&source->u.basic.text, NULL, 0);
        data = (char *)db_alloc(db, n + 1);
        if (!data) return db_alloc_error(db);
        (void)db_record_pg_text(&source->u.basic.text, data, n);
        data[n] = '\0';
        db_value_clear(&text);
        text.type = DB_TEXT;
        text.u.basic.text.data = data;
        text.u.basic.text.size = n;
        status = db_copy_cell(db, column, &text, target);
        db_free(db, data);
        return status;
    }
    if (column->type != DB_RECORD || (source->type != DB_RECORD && source->type != DB_TEXT))
        return db_fail(db, DB_TYPE, 0, "assigned value has wrong type");
    if (source->type == DB_TEXT)
        return db_record_literal(db, NULL, column, source->u.basic.text.data, source->u.basic.text.size, target);
    shape = column->domain ? db_composite_shape(db, column->domain) : NULL;
    if (shape) return coerce(db, NULL, shape, column->domain, source, target);
    if (column->domain) return db_fail(db, DB_CORRUPT, 0, "unknown composite type of a column");
    /* A record column of no named type (a query's): the record as it is. */
    n = source->u.basic.text.size;
    data = (char *)db_alloc(db, n + 1);
    if (!data) return db_alloc_error(db);
    memcpy(data, source->u.basic.text.data, n);
    data[n] = '\0';
    target->type = DB_RECORD;
    target->u.basic.text.data = data;
    target->u.basic.text.size = n;
    return DB_OK;
}

db_status_t db_record_fill(db_stmt_t *scratch, const db_column_t *column, const db_value_t *source,
                           db_value_t *target)
{
    db_t *db;
    db_table_t *shape;
    db_value_t field, *stored;
    db_column_t c;
    size_t width, i, offset, at;
    db_status_t status;
    db = scratch->db;
    db_value_clear(target);
    shape = column->domain ? db_composite_shape(db, column->domain) : NULL;
    if (!shape) return db_fail(db, DB_CORRUPT, 0, "unknown composite type of a variable");
    width = db_field_count(shape);
    stored = (db_value_t *)db_calloc(db, width + 1, sizeof(*stored));
    if (!stored) return db_alloc_error(db);
    status = DB_OK;
    offset = at = 0;
    for (i = 0; i < width && status == DB_OK && db_record_field(source, &offset, &field); i++) {
        c = *db_field_next(shape, &at);
        c.not_null = c.primary = c.has_default = c.clock_default = 0;
        if (field.type == DB_TEXT && c.type != DB_TEXT)
            status = db_text_input(db, &c, field.u.basic.text.data, field.u.basic.text.size, &stored[i]);
        else status = db_copy_cell(db, &c, &field, &stored[i]);
        if (status == DB_TYPE && field.type != DB_RECORD) {
            db_clear_error(db);
            status = db_convert_value(scratch, &c, &field, &stored[i]);
        }
    }
    if (status == DB_OK) status = db_record_pack(db, NULL, stored, width, target);
    for (i = 0; i < width; i++) db_value_release(db, &stored[i]);
    db_free(db, stored);
    return status;
}

db_status_t db_record_cast(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *source, db_value_t *out)
{
    const db_table_t *type;
    db_table_t *shape;
    db_column_t column;
    db_status_t status;
    db_value_clear(out);
    if (source->type == DB_NULL) return DB_OK;
    type = ins->value.u.relation;
    shape = db_row_shape(s->db, (db_table_t *)type);
    if (!shape) return db_fail(s->db, DB_CORRUPT, ins->offset, "unknown composite type");
    if (source->type == DB_TEXT) {
        memset(&column, 0, sizeof(column));
        column.type = DB_RECORD;
        column.domain = type->name;
        status = db_record_literal(s->db, s, &column, source->u.basic.text.data, source->u.basic.text.size, out);
    } else if (source->type == DB_RECORD) {
        db_value_t inner;
        size_t offset;
        offset = 0;
        /* A row of one value of a record (a query's one column of the type,
         * as a LANGUAGE sql function's body gives it): that record. */
        if (db_record_count(source) == 1 && db_field_count(shape) != 1 &&
            db_record_field(source, &offset, &inner) && inner.type == DB_RECORD)
            source = &inner;
        status = coerce(s->db, s, shape, type->name, source, out);
    }
    else {
        char message[120];
        sprintf(message, "cannot cast type %.20s to %.63s", db_pg_type_text((int)source->type),
                type_name(type->name));
        status = db_fail_state(s->db, "42846", DB_TYPE, ins->offset, message);
    }
    if (status != DB_OK && !s->db->error.offset) s->db->error.offset = ins->offset;
    return status;
}

db_status_t db_record_text_value(db_stmt_t *s, const db_value_t *record, db_value_t *out)
{
    char *copy;
    size_t n;
    db_value_clear(out);
    n = db_record_pg_text(&record->u.basic.text, NULL, 0);
    copy = (char *)db_text_alloc(s, n + 1);
    if (!copy) return db_alloc_error(s->db);
    (void)db_record_pg_text(&record->u.basic.text, copy, n);
    copy[n] = '\0';
    out->type = DB_TEXT;
    out->u.basic.text.data = copy;
    out->u.basic.text.size = n;
    return DB_OK;
}

/* ---- the operators ----------------------------------------------------- */

db_status_t db_record_type(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, int *out)
{
    if (ins->op == OP_RECORD_FIELD && !ins->value.u.relation) {
        /* A field of no composite type the plan knew (plan.c). */
        char message[200];
        int type;
        type = (int)args[0].u.basic.integer;
        if (type == DB_RECORD)
            sprintf(message, "could not identify column \"%.63s\" in record data type", ins->value.u.basic.text.data);
        else
            sprintf(message, "column notation .%.63s applied to type %.40s, which is not a composite type",
                    ins->value.u.basic.text.data, db_pg_type_text(type));
        return db_fail_state(s->db, type == DB_RECORD ? "42703" : "42809", type == DB_RECORD ? DB_NOT_FOUND : DB_TYPE,
                             ins->offset, message);
    }
    switch (ins->op) {
    case OP_RECORD: case OP_RECORD_CAST: *out = DB_RECORD; break;
    case OP_RECORD_FIELD: *out = (int)ins->value.type; break;
    default: *out = DB_BOOLEAN; break;
    }
    return DB_OK;
}

db_status_t db_record_function(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    size_t offset, i;
    db_value_t field;
    int all, none;
    db_value_clear(out);
    switch (ins->op) {
    case OP_RECORD: {
        db_status_t status;
        status = db_record_pack(s->db, s, args, ins->index, out);
        if (status != DB_OK && !s->db->error.offset) s->db->error.offset = ins->offset;
        return status;
    }
    case OP_RECORD_CAST:
        return db_record_cast(s, ins, args, out);
    case OP_RECORD_FIELD:
        if (args[0].type != DB_RECORD) return DB_OK;
        offset = 0;
        for (i = 0; db_record_field(&args[0], &offset, &field); i++)
            if (i == (size_t)ins->value.zone) {
                *out = field;
                return DB_OK;
            }
        return DB_OK;
    default:
        /* IS NULL: NULL or every field NULL; IS NOT NULL: none NULL. */
        all = none = 1;
        if (args[0].type == DB_NULL) none = 0;
        else if (args[0].type == DB_RECORD) {
            offset = 0;
            while (db_record_field(&args[0], &offset, &field)) {
                if (field.type == DB_NULL) none = 0;
                else all = 0;
            }
        } else all = 0;
        out->type = DB_BOOLEAN;
        out->u.basic.integer = ins->value.u.basic.integer ? all : none;
        return DB_OK;
    }
}
