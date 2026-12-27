/* Test the Arrow C stream directly, including on builders without Python
 * Arrow: export, then import (db_arrow_import) of one database's streams
 * into another and of arrays made here of the types export never makes. */
#include "db_arrow.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef DB_ARROW
static unsigned long checks;
#define CHECK(test) do { checks++; if (!(test)) { \
    fprintf(stderr, "Arrow stream line %d failed: %s\n", __LINE__, #test); exit(1); } } while (0)

static db_stmt_t *start(db_t *db, const char *sql, size_t chunk, struct ArrowArrayStream *s)
{
    db_stmt_t *st;
    CHECK(db_prepare(db, sql, &st) == DB_OK);
    CHECK(db_execute(st) == DB_OK);
    CHECK(db_arrow_stream(st, chunk, s) == DB_OK);
    return st;
}

static void schema(struct ArrowArrayStream *s)
{
    struct ArrowSchema a;
    CHECK(!s->get_schema(s, &a));
    CHECK(a.release && a.n_children == 3 && !strcmp(a.format, "+s"));
    CHECK(!strcmp(a.children[0]->format, "i"));
    CHECK(!strcmp(a.children[1]->format, "u"));
    CHECK(!strcmp(a.children[2]->format, "+l"));
    a.release(&a);
    CHECK(!a.release);
}

static void verify(const struct ArrowArray *a, int first)
{
    const struct ArrowArray *ids, *texts, *lists;
    const int *offsets;
    const unsigned char *valid;
    char expected[32];
    int i, id;
    CHECK(a->n_children == 3 && a->length > 0);
    ids = a->children[0];
    texts = a->children[1];
    lists = a->children[2];
    CHECK(ids->length == a->length && texts->length == a->length && lists->length == a->length);
    offsets = (const int *)texts->buffers[1];
    valid = (const unsigned char *)texts->buffers[0];
    CHECK(!offsets[0]);
    CHECK(lists->n_children == 1 && lists->children[0]->length == a->length * 2);
    for (i = 0; i < a->length; i++) {
        id = first + i;
        CHECK(((const int *)ids->buffers[1])[i] == id);
        CHECK((!valid || (valid[i / 8] & (1 << (i % 8)))) == (id % 4 != 0));
        sprintf(expected, "item%d", id);
        if (id % 4 == 0) CHECK(offsets[i] == offsets[i + 1]);
        else {
            CHECK((size_t)(offsets[i + 1] - offsets[i]) == strlen(expected));
            CHECK(!memcmp((const char *)texts->buffers[2] + offsets[i], expected, strlen(expected)));
        }
        CHECK(((const int *)lists->buffers[1])[i] == i * 2);
        CHECK(((const int *)lists->children[0]->buffers[1])[2 * i + 1] == id + 7);
    }
}

static void chunks(db_t *db, size_t chunk, int prefetch)
{
    struct ArrowArrayStream s;
    struct ArrowArray a, held;
    db_stmt_t *st;
    int count, need;
    st = start(db, "SELECT value, CASE WHEN value%4=0 THEN NULL ELSE 'item'||CAST(value AS TEXT) END,"
               " ARRAY[value,value+7] FROM generate_series(1,79)", chunk, &s);
    if (prefetch) { schema(&s); schema(&s); }
    memset(&held, 0, sizeof(held));
    count = 0;
    for (;;) {
        CHECK(!s.get_next(&s, &a));
        if (!a.release) break;
        need = chunk && chunk < (size_t)(79 - count) ? (int)chunk : 79 - count;
        if (a.length != need) fprintf(stderr, "requested %lu, actual %ld\n", (unsigned long)chunk, a.length);
        CHECK(a.length == need);
        verify(&a, count + 1);
        count += (int)a.length;
        if (!held.release) {
            held = a;
            schema(&s);
        } else a.release(&a);
    }
    CHECK(count == 79 && !s.get_last_error(&s));
    CHECK(!s.get_next(&s, &a) && !a.release);
    s.release(&s);
    CHECK(!s.release);
    db_finalize(st);
    verify(&held, 1);
    held.release(&held);
}

static void edges(db_t *db)
{
    struct ArrowArrayStream s;
    struct ArrowArray a;
    struct ArrowSchema type;
    db_stmt_t *st;
    int rc;
    st = start(db, "SELECT 1 WHERE FALSE", 1, &s);
    CHECK(!s.get_schema(&s, &type));
    type.release(&type);
    CHECK(!s.get_next(&s, &a) && !a.release);
    s.release(&s);
    db_finalize(st);
    st = start(db, "SELECT value FROM generate_series(1,100)", 1, &s);
    CHECK(!s.get_schema(&s, &type));
    s.release(&s);
    type.release(&type);
    db_finalize(st);
    st = start(db, "SELECT 10/(value-26) FROM generate_series(1,40)", 3, &s);
    do {
        rc = s.get_next(&s, &a);
        if (!rc) {
            CHECK(a.release);
            a.release(&a);
        }
    } while (!rc);
    CHECK(!a.release && s.get_last_error(&s));
    CHECK(s.get_next(&s, &a) && !a.release);
    CHECK(s.get_schema(&s, &type) && !type.release);
    s.release(&s);
    db_finalize(st);
}

/* The first column of each row of a query, as text ("NULL" for NULL),
 * joined by '|'. */
static void texts(db_t *db, const char *sql, const char *want)
{
    db_stmt_t *st;
    const db_batch_t *b;
    static char got[16384], one[16384];
    size_t r, n;
    db_status_t status;
    got[0] = '\0';
    n = 0;
    if (db_prepare(db, sql, &st) != DB_OK || db_execute(st) != DB_OK)
        fprintf(stderr, "%s: %s\n", sql, db_last_error(db) ? db_last_error(db)->message : "?");
    CHECK(db_last_error(db) == NULL || !db_last_error(db)->message[0]);
    while ((status = db_next(st, &b)) == DB_ROW)
        for (r = 0; r < b->row_count; r++) {
            const db_vector_t *v;
            v = &b->columns[0];
            if (!v->valid[r]) strcpy(one, "NULL");
            else if (v->type == DB_INTEGER || v->type == DB_BOOLEAN) sprintf(one, "%ld", v->integers[r]);
            else {
                size_t k;
                k = v->texts[r].size < sizeof(one) - 1 ? v->texts[r].size : sizeof(one) - 1;
                memcpy(one, v->texts[r].data, k);
                one[k] = '\0';
            }
            if (n + strlen(one) + 2 < sizeof(got)) {
                if (n) got[n++] = '|';
                strcpy(got + n, one);
                n += strlen(one);
            }
        }
    CHECK(status == DB_DONE);
    db_finalize(st);
    if (strcmp(got, want)) fprintf(stderr, "%s\n got  %s\n want %s\n", sql, got, want);
    CHECK(!strcmp(got, want));
}

static void run(db_t *db, const char *sql)
{
    db_stmt_t *st;
    int ok;
    ok = db_prepare(db, sql, &st) == DB_OK && db_execute(st) == DB_OK;
    if (!ok) fprintf(stderr, "%.80s: %s\n", sql, db_last_error(db) ? db_last_error(db)->message : "?");
    CHECK(ok);
    db_finalize(st);
}

/* One database's table, by its stream, into another's, chunk rows at a
 * time: each column the same again. */
static void round_trip(size_t chunk)
{
    static const char *columns[] = {"i", "b", "d", "t", "ts", "dt", "tm", "iv", "bo", "ar", "f", "pg", "z"};
    db_config_t config;
    db_t *a, *b;
    db_stmt_t *st;
    struct ArrowArrayStream s;
    size_t i, rows;
    static char sql[512], want[16384];
    db_config_init(&config);
    config.batch_rows = 13;
    CHECK(db_open(&config, &a) == DB_OK);
    CHECK(db_open(&config, &b) == DB_OK);
    run(a, "CREATE TABLE src (k INTEGER PRIMARY KEY, i INTEGER, b BIGINT, d DECIMAL(20,4), t TEXT, ts TIMESTAMP, "
           "dt DATE, tm TIME, iv INTERVAL DAY TO SECOND, bo BOOLEAN, ar INTEGER ARRAY, f DOUBLE PRECISION, "
           "pg pg_catalog.interval, z TIMESTAMP WITH TIME ZONE)");
    strcpy(want, "INSERT INTO src SELECT value, CASE WHEN value % 7 = 0 THEN NULL ELSE value * 1000 - 50000 END, "
           "CAST(value AS BIGINT) * 9000000000000000 / 100, CAST(value AS DECIMAL(20,4)) / 7 - 1000000, "
           "CASE WHEN value % 5 = 0 THEN NULL ELSE 'text ' || CAST(value AS TEXT) END, ");
    strcat(want, "TIMESTAMP '1950-06-01 12:00:00.125' + value * INTERVAL '37' HOUR, DATE '0001-01-01' + value * 3600, "
           "TIME '00:00:00' + value * INTERVAL '2:07.5' MINUTE TO SECOND, ");
    strcat(want, "value * INTERVAL '-7:15.25' MINUTE TO SECOND, value % 3 = 0, ");
    strcat(want, "CASE WHEN value % 4 = 0 THEN NULL ELSE ARRAY[value, NULL, -value] END, value / 8.0, "
           "CAST(CAST(value AS TEXT) || ' mons ' || CAST(value % 9 AS TEXT) || ' days 00:00:01.5' AS ");
    strcat(want, "pg_catalog.interval), TIMESTAMP WITH TIME ZONE '2001-02-03 04:05:06+00:00' + "
           "value * INTERVAL '1' DAY FROM generate_series(1, 100)");
    run(a, want);
    CHECK(db_prepare(a, "SELECT * FROM src", &st) == DB_OK);
    CHECK(db_execute(st) == DB_OK);
    CHECK(db_arrow_stream(st, chunk, &s) == DB_OK);
    CHECK(db_arrow_import(b, "src", &s, DB_ARROW_CREATE, &rows) == DB_OK);
    CHECK(rows == 100 && !s.release);
    db_finalize(st);
    for (i = 0; i < sizeof(columns) / sizeof(columns[0]); i++) {
        db_stmt_t *q;
        const db_batch_t *batch;
        sprintf(sql, "SELECT string_agg(COALESCE(CAST(%s AS TEXT), 'NULL'), ';' ORDER BY k) FROM src", columns[i]);
        CHECK(db_prepare(a, sql, &q) == DB_OK);
        CHECK(db_execute(q) == DB_OK);
        CHECK(db_next(q, &batch) == DB_ROW && batch->columns[0].valid[0]);
        CHECK(batch->columns[0].texts[0].size < sizeof(want));
        memcpy(want, batch->columns[0].texts[0].data, batch->columns[0].texts[0].size);
        want[batch->columns[0].texts[0].size] = '\0';
        db_finalize(q);
        texts(b, sql, want);
    }
    CHECK(db_close(a) == DB_OK);
    CHECK(db_close(b) == DB_OK);
}

/* ---- arrays made here ---- */

typedef struct made {
    struct ArrowSchema top, fields[17], children[2], *field_list[17], *child_list[2], dictionary;
    struct ArrowArray whole, arrays[17], elements[1], *array_list[17], *element_list[1], words;
    const void *buffers[17][4], *element_buffers[2], *whole_buffers[1], *word_buffers[3];
    int given, fail_at;
} made_t;

static void schema_done(struct ArrowSchema *s) { s->release = NULL; }
static void array_done(struct ArrowArray *a) { a->release = NULL; }

static void field(made_t *m, int i, const char *name, const char *format, long nulls, const void *valid,
                  const void *b1, const void *b2)
{
    struct ArrowSchema *f;
    struct ArrowArray *a;
    f = &m->fields[i];
    a = &m->arrays[i];
    memset(f, 0, sizeof(*f));
    memset(a, 0, sizeof(*a));
    f->format = format;
    f->name = name;
    f->flags = ARROW_FLAG_NULLABLE;
    f->release = schema_done;
    a->length = 4;
    a->null_count = nulls;
    m->buffers[i][0] = valid;
    m->buffers[i][1] = b1;
    m->buffers[i][2] = b2;
    a->buffers = m->buffers[i];
    a->n_buffers = format[0] == 'n' ? 0 : b2 ? 3 : 2;
    a->release = array_done;
    m->field_list[i] = f;
    m->array_list[i] = a;
}

static int made_schema(struct ArrowArrayStream *s, struct ArrowSchema *out)
{
    made_t *m;
    m = (made_t *)s->private_data;
    *out = m->top;
    return 0;
}

static int made_next(struct ArrowArrayStream *s, struct ArrowArray *out)
{
    made_t *m;
    m = (made_t *)s->private_data;
    memset(out, 0, sizeof(*out));
    if (m->fail_at && m->given + 1 == m->fail_at) return EIO;
    if (m->given++ < 2) *out = m->whole;
    return 0;
}

static const char *made_error(struct ArrowArrayStream *s)
{
    (void)s;
    return "the stream made here failed";
}

static void made_release(struct ArrowArrayStream *s)
{
    s->release = NULL;
}

static const unsigned char valid3 = 7, valid_odd = 5, struct_valid = 7;
static const signed char i8[4] = {1, -128, 9, 0};
static const unsigned long u64[4] = {18446744073709551615UL, 0, 7, 0};
static const float f32[4] = {0.5f, -2.25f, 1e10f, 0};
static const long large_offsets[5] = {0, 1, 1, 7, 7};
static const char large_data[] = "ah\303\251llo";
static const char fixed[] = "ab\000\001zzqq";
static const short day_time_unused = 0;
static const int date_ms_unused = 0;
static const long date64[4] = {0, 31536000000L, -86400000L, 0};
static const int time_ms[4] = {3723004, 0, 86399999, 0};
static const long stamp_ns[4] = {0, 1500, -1, 0};
static const long seconds[4] = {90061, -1, 0, 0};
static const int months[4] = {14, -1, 0, 0};
static const int day_ms[8] = {1, 500, -2, 0, 0, 0, 0, 0};
static const short list_values[8] = {1, 2, 3, 0, -5, 6, 0, 0};
static const unsigned char list_valid = 0xF7;
static const short dict_index[4] = {1, 0, 1, 0};
static const int dict_offsets[3] = {0, 1, 3};
static const char dict_data[] = "xyy";
static unsigned char views[4][16];
static const long view_sizes[1] = {22};
static const char view_long[] = "this is longer than 12";
static unsigned char wide[4][32];
static const double nan_bits_unused = 0;

static void decimal256(unsigned char out[32], long v)
{
    unsigned long u;
    int k;
    u = (unsigned long)v;
    for (k = 0; k < 32; k++) {
        out[k] = (unsigned char)(k < 8 ? (u >> (8 * k)) & 255 : v < 0 ? 255 : 0);
    }
}

static void view(unsigned char out[16], const char *text, int buffer, int offset)
{
    int n;
    n = (int)strlen(text);
    memset(out, 0, 16);
    memcpy(out, &n, 4);
    if (n <= 12) memcpy(out + 4, text, (size_t)n);
    else {
        memcpy(out + 4, text, 4);
        memcpy(out + 8, &buffer, 4);
        memcpy(out + 12, &offset, 4);
    }
}

static void make(made_t *m, struct ArrowArrayStream *s, int fail_at)
{
    int i;
    memset(m, 0, sizeof(*m));
    (void)day_time_unused;
    (void)date_ms_unused;
    (void)nan_bits_unused;
    field(m, 0, "i8", "c", 1, &valid_odd, i8, NULL);
    field(m, 1, "u64", "L", 0, NULL, u64, NULL);
    field(m, 2, "f32", "f", 0, NULL, f32, NULL);
    field(m, 3, "lu", "U", 0, NULL, large_offsets, large_data);
    view(views[0], "short", 0, 0);
    view(views[1], view_long, 0, 0);
    view(views[2], "", 0, 0);
    field(m, 4, "vu", "vu", 0, NULL, views, view_long);
    m->buffers[4][3] = view_sizes;
    m->arrays[4].n_buffers = 4;
    field(m, 5, "fb", "w:2", 0, NULL, fixed, NULL);
    decimal256(wide[0], 150);
    decimal256(wide[1], -1234);
    decimal256(wide[2], 0);
    field(m, 6, "d256", "d:40,2,256", 0, NULL, wide, NULL);
    field(m, 7, "d64", "tdm", 0, NULL, date64, NULL);
    field(m, 8, "t32", "ttm", 0, NULL, time_ms, NULL);
    field(m, 9, "tsn", "tsn:+05:30", 1, &valid3, stamp_ns, NULL);
    field(m, 10, "dur", "tDs", 0, NULL, seconds, NULL);
    field(m, 11, "mon", "tiM", 0, NULL, months, NULL);
    field(m, 12, "dt", "tiD", 0, NULL, day_ms, NULL);
    /* A fixed-size list of two int16s, its fourth value NULL. */
    field(m, 13, "fl", "+w:2", 0, NULL, NULL, NULL);
    m->arrays[13].n_buffers = 1;
    memset(&m->children[0], 0, sizeof(m->children[0]));
    m->children[0].format = "s";
    m->children[0].name = "item";
    m->children[0].release = schema_done;
    m->child_list[0] = &m->children[0];
    m->fields[13].n_children = 1;
    m->fields[13].children = m->child_list;
    memset(&m->elements[0], 0, sizeof(m->elements[0]));
    m->elements[0].length = 8;
    m->elements[0].null_count = 1;
    m->element_buffers[0] = &list_valid;
    m->element_buffers[1] = list_values;
    m->elements[0].buffers = m->element_buffers;
    m->elements[0].n_buffers = 2;
    m->elements[0].release = array_done;
    m->element_list[0] = &m->elements[0];
    m->arrays[13].n_children = 1;
    m->arrays[13].children = m->element_list;
    /* int16 indexes into a dictionary of strings. */
    field(m, 14, "dict", "s", 0, NULL, dict_index, NULL);
    memset(&m->dictionary, 0, sizeof(m->dictionary));
    m->dictionary.format = "u";
    m->dictionary.release = schema_done;
    m->fields[14].dictionary = &m->dictionary;
    memset(&m->words, 0, sizeof(m->words));
    m->words.length = 2;
    m->word_buffers[0] = NULL;
    m->word_buffers[1] = dict_offsets;
    m->word_buffers[2] = dict_data;
    m->words.buffers = m->word_buffers;
    m->words.n_buffers = 3;
    m->words.release = array_done;
    m->arrays[14].dictionary = &m->words;
    field(m, 15, "nul", "n", 4, NULL, NULL, NULL);
    field(m, 16, "e", "e", 0, NULL, NULL, NULL);
    m->arrays[16].n_buffers = 2;
    memset(&m->top, 0, sizeof(m->top));
    m->top.format = "+s";
    m->top.name = "";
    m->top.n_children = 16;
    m->top.children = m->field_list;
    m->top.release = schema_done;
    memset(&m->whole, 0, sizeof(m->whole));
    m->whole.length = 4;
    m->whole.null_count = 1;
    m->whole_buffers[0] = &struct_valid;
    m->whole.buffers = m->whole_buffers;
    m->whole.n_buffers = 1;
    m->whole.n_children = 16;
    m->whole.children = m->array_list;
    m->whole.release = array_done;
    for (i = 0; i < 16; i++) m->arrays[i].length = 4;
    m->fail_at = fail_at;
    memset(s, 0, sizeof(*s));
    s->get_schema = made_schema;
    s->get_next = made_next;
    s->get_last_error = made_error;
    s->release = made_release;
    s->private_data = m;
}

static void made_arrays(void)
{
    db_config_t config;
    db_t *db;
    made_t m;
    struct ArrowArrayStream s;
    size_t rows;
    const db_error_t *e;
    db_config_init(&config);
    CHECK(db_open(&config, &db) == DB_OK);
    make(&m, &s, 0);
    CHECK(db_arrow_import(db, "made", &s, DB_ARROW_CREATE, &rows) == DB_OK);
    CHECK(rows == 8 && !s.release);
    texts(db, "SELECT CAST(i8 AS TEXT) FROM made", "1|NULL|9|NULL|1|NULL|9|NULL");
    texts(db, "SELECT CAST(u64 AS TEXT) FROM made LIMIT 3", "18446744073709551615|0|7");
    texts(db, "SELECT CAST(f32 AS TEXT) FROM made LIMIT 3", "0.5|-2.25|10000000000");
    texts(db, "SELECT lu FROM made LIMIT 4", "a||h\303\251llo|NULL");
    texts(db, "SELECT vu FROM made LIMIT 4", "short|this is longer than 12||NULL");
    texts(db, "SELECT CAST(octet_length(fb) AS TEXT) || CAST(fb = X'6162' AS TEXT) FROM made LIMIT 2", "2TRUE|2FALSE");
    texts(db, "SELECT CAST(d256 AS TEXT) FROM made LIMIT 3", "1.50|-12.34|0.00");
    texts(db, "SELECT CAST(d64 AS TEXT) FROM made LIMIT 3", "1970-01-01|1971-01-01|1969-12-31");
    texts(db, "SELECT CAST(t32 AS TEXT) FROM made LIMIT 3", "01:02:03.004|00:00:00|23:59:59.999");
    texts(db, "SELECT CAST(tsn AS TEXT) FROM made LIMIT 3",
          "1970-01-01 05:30:00+05:30|1970-01-01 05:30:00.000001+05:30|1970-01-01 05:29:59.999999+05:30");
    texts(db, "SELECT CAST(dur AS TEXT) FROM made LIMIT 3", "1 01:01:01|-00:00:01|00:00:00");
    texts(db, "SELECT CAST(mon AS TEXT) FROM made LIMIT 3", "1-2|-0-1|0-0");
    texts(db, "SELECT CAST(dt AS TEXT) FROM made LIMIT 2", "1 day 00:00:00.5|-2 days");
    texts(db, "SELECT CAST(fl AS TEXT) FROM made LIMIT 3", "{1,2}|{3,NULL}|{-5,6}");
    texts(db, "SELECT dict FROM made LIMIT 4", "yy|x|yy|NULL");
    texts(db, "SELECT COALESCE(nul, 'none') FROM made LIMIT 1", "none");
    texts(db, "SELECT data_type FROM information_schema.columns WHERE table_name = 'made' ORDER BY ordinal_position",
          "smallint|decimal|double precision|text|text|binary large object|decimal|date|time without time zone|"
          "timestamp with time zone|interval|interval|interval|ARRAY|text|text");
    /* A field of a type not read, a failing stream and a NaN: nothing made,
     * every stream released. */
    make(&m, &s, 0);
    m.top.n_children = 17;
    m.whole.n_children = 17;
    m.fields[16].format = "+s";
    CHECK(db_arrow_import(db, "refused", &s, DB_ARROW_CREATE, &rows) == DB_UNSUPPORTED && !s.release && !rows);
    make(&m, &s, 2);
    CHECK(db_arrow_import(db, "failed", &s, DB_ARROW_CREATE, &rows) == DB_IO && !s.release && !rows);
    e = db_last_error(db);
    CHECK(e && strstr(e->message, "the stream made here failed"));
    texts(db, "SELECT CAST(count(*) AS TEXT) FROM information_schema.tables WHERE table_name IN ('refused', 'failed')",
          "0");
    make(&m, &s, 0);
    {
        static float bad[4];
        bad[0] = 1.0f;
        bad[1] = 0.0f;
        bad[1] = bad[1] / bad[1];
        m.buffers[2][1] = bad;
    }
    CHECK(db_arrow_import(db, "made", &s, 0, &rows) == DB_RANGE && !s.release && !rows);
    e = db_last_error(db);
    CHECK(e && strstr(e->message, "Arrow row 2, column f32"));
    texts(db, "SELECT CAST(count(*) AS TEXT) FROM made", "8");
    /* An append names its columns. */
    run(db, "CREATE TABLE some (dur INTERVAL DAY TO SECOND, extra INTEGER DEFAULT 5, dict TEXT, u64 DECIMAL(25,0), "
            "i8 BIGINT, f32 DOUBLE PRECISION, lu TEXT, vu TEXT, fb BLOB, d256 DECIMAL(38,2), d64 DATE, t32 TIME, "
            "tsn TIMESTAMP WITH TIME ZONE, mon INTERVAL YEAR TO MONTH, dt pg_catalog.interval, fl INTEGER ARRAY, "
            "nul TEXT)");
    make(&m, &s, 0);
    CHECK(db_arrow_import(db, "some", &s, 0, &rows) == DB_OK && rows == 8);
    texts(db, "SELECT CAST(extra AS TEXT) || ' ' || CAST(i8 AS TEXT) FROM some LIMIT 1", "5 1");
    CHECK(db_close(db) == DB_OK);
}
#endif

int main(void)
{
#ifdef DB_ARROW
    db_config_t config;
    db_t *db;
    size_t i;
    static const size_t sizes[] = {1, 2, 7, 12, 13, 14, 33, 79, 128, 0};
    db_config_init(&config);
    config.batch_rows = 13;
    CHECK(db_open(&config, &db) == DB_OK);
    for (i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        chunks(db, sizes[i], 1);
        chunks(db, sizes[i], 0);
    }
    edges(db);
    CHECK(db_close(db) == DB_OK);
    for (i = 0; i < 4; i++) round_trip(sizes[i * 2 + 1] == 2 ? 0 : sizes[i * 2 + 1]);
    made_arrays();
    printf("Arrow C stream: %lu checks passed\n", checks);
#else
    puts("Arrow C stream requires LP64, skipped");
#endif
    return 0;
}
