/* Test the Arrow C stream directly, including on builders without Python Arrow. */
#include "db_arrow.h"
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
    printf("Arrow C stream: %lu checks passed\n", checks);
#else
    puts("Arrow C stream requires LP64, skipped");
#endif
    return 0;
}
