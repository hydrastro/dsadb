#include "snapshot.h"
#include <dsa/algorithms/hash.h>

#if CHAR_BIT != 8
#error "Snapshot format 1 requires eight-bit bytes"
#endif

#define U32_MAX_VALUE 4294967295UL
#define HEADER_BYTES 16
#define CRC_OFFSET (DB_PAGE_BYTES - 4)
#define PAYLOAD_BYTES (CRC_OFFSET - HEADER_BYTES)

typedef struct snapshot_stream {
    db_t *db;
    ds_pager_t pager;
    unsigned char *page;
    unsigned long number;
    unsigned long pages_seen;
    size_t position;
    size_t used;
    db_status_t status;
} snapshot_stream_t;

static void put32(unsigned char *p, unsigned long n)
{
    size_t i;
    for (i = 0; i < 4; i++) { p[i] = (unsigned char)n; n >>= 8; }
}

static unsigned long get32(const unsigned char *p)
{
    return (unsigned long)p[0] | ((unsigned long)p[1] << 8) |
           ((unsigned long)p[2] << 16) | ((unsigned long)p[3] << 24);
}

db_status_t db_store_error(db_t *db, ds_status_t error)
{
    if (error == DS_ERR_ALLOC) return db_alloc_error(db);
    if (error == DS_ERR_OVERFLOW || error == DS_ERR_RANGE)
        return db_fail(db, DB_LIMIT, 0, "snapshot exceeds storage limits");
    return db_fail(db, DB_IO, 0, "snapshot storage operation failed");
}

static void corrupt(snapshot_stream_t *s)
{
    if (s->status == DB_OK)
        s->status = db_fail(s->db, DB_CORRUPT, 0, "invalid snapshot contents");
}

static void finish_page(snapshot_stream_t *s, int writing)
{
    ds_status_t rc;
    if (s->page == NULL) return;
    if (writing) {
        memcpy(s->page, "DSDB", 4);
        put32(s->page + 4, 1);
        put32(s->page + 8, s->number);
        put32(s->page + 12, (unsigned long)s->position);
        put32(s->page + CRC_OFFSET, ds_crc32(0, s->page, CRC_OFFSET));
    }
    rc = ds_pager_unpin(&s->pager, s->number);
    if (rc != DS_OK) s->status = db_store_error(s->db, rc);
    s->page = NULL;
}

static void write_bytes(snapshot_stream_t *s, const void *input, size_t size)
{
    const unsigned char *p;
    size_t n;
    void *page;
    ds_status_t rc;
    p = (const unsigned char *)input;
    while (size && s->status == DB_OK) {
        if (s->page == NULL) {
            if (ds_pager_page_count(&s->pager) == U32_MAX_VALUE) {
                s->status = db_fail(s->db, DB_LIMIT, 0, "snapshot has too many pages"); return;
            }
            rc = ds_pager_new(&s->pager, &s->number, &page);
            if (rc != DS_OK) { s->status = db_store_error(s->db, rc); return; }
            s->page = (unsigned char *)page;
            s->position = 0;
        }
        n = PAYLOAD_BYTES - s->position;
        if (n > size) n = size;
        memcpy(s->page + HEADER_BYTES + s->position, p, n);
        s->position += n; p += n; size -= n;
        if (s->position == PAYLOAD_BYTES) finish_page(s, 1);
    }
}

static void write_u32(snapshot_stream_t *s, size_t n)
{
    unsigned char buf[4];
    if (n > U32_MAX_VALUE) {
        s->status = db_fail(s->db, DB_LIMIT, 0, "snapshot field exceeds 32 bits"); return;
    }
    put32(buf, (unsigned long)n);
    write_bytes(s, buf, sizeof(buf));
}

static void write_byte(snapshot_stream_t *s, int n)
{
    unsigned char b;
    b = (unsigned char)n;
    write_bytes(s, &b, 1);
}

static void write_name(snapshot_stream_t *s, const char *name)
{
    size_t n;
    n = strlen(name);
    write_byte(s, (int)n);
    write_bytes(s, name, n);
}

static void write_row(snapshot_stream_t *s, const db_value_t *row, size_t width)
{
    size_t i;
    unsigned char buf[4];
    for (i = 0; i < width && s->status == DB_OK; i++) {
        write_byte(s, row[i].type != DB_NULL);
        switch (row[i].type) {
        case DB_INTEGER:
            put32(buf, (unsigned long)row[i].integer);
            write_bytes(s, buf, 4); break;
        case DB_BOOLEAN: write_byte(s, row[i].integer != 0); break;
        case DB_TEXT:
            write_u32(s, row[i].text.size);
            write_bytes(s, row[i].text.data, row[i].text.size); break;
        case DB_NULL: break;
        }
    }
}

static void write_table(snapshot_stream_t *s, db_table_t *table)
{
    size_t i, width;
    db_column_t *col;
    width = ds_vec_size(&table->columns);
    write_name(s, table->name);
    write_byte(s, (int)width);
    for (i = 0; i < width; i++) {
        col = (db_column_t *)ds_vec_at(&table->columns, i);
        write_name(s, col->name);
        write_byte(s, col->type);
        write_byte(s, col->not_null | (col->primary << 1));
    }
    write_u32(s, ds_vec_size(&table->rows));
    for (i = 0; i < ds_vec_size(&table->rows) && s->status == DB_OK; i++)
        write_row(s, *(db_value_t **)ds_vec_at(&table->rows, i), width);
}

db_status_t db_snapshot_encode(db_t *db, ds_page_store_t *store)
{
    snapshot_stream_t s;
    ds_status_t rc;
    size_t cursor;
    const void *key;
    void *value;
    memset(&s, 0, sizeof(s)); s.db = db;
    rc = ds_pager_init(&s.pager, store, 2, NULL, &db->context);
    if (rc != DS_OK) return db_store_error(db, rc);
    write_u32(&s, ds_swiss_map_size(&db->catalog));
    cursor = 0;
    while (s.status == DB_OK && ds_swiss_map_next(&db->catalog, &cursor, &key, &value))
        write_table(&s, *(db_table_t **)value);
    if (s.status == DB_OK) finish_page(&s, 1);
    if (s.status == DB_OK) {
        rc = ds_pager_flush(&s.pager);
        if (rc != DS_OK) s.status = db_store_error(db, rc);
    }
    ds_pager_discard(&s.pager);
    return s.status;
}

static void read_page(snapshot_stream_t *s)
{
    void *page;
    ds_status_t rc;
    unsigned long used;
    size_t i;
    finish_page(s, 0);
    if (s->status != DB_OK) return;
    if (s->pages_seen >= ds_pager_page_count(&s->pager)) { corrupt(s); return; }
    s->number = s->pages_seen++;
    rc = ds_pager_get(&s->pager, s->number, &page);
    if (rc != DS_OK) { s->status = db_store_error(s->db, rc); return; }
    s->page = (unsigned char *)page;
    if (memcmp(s->page, "DSDB", 4) != 0 ||
        get32(s->page + CRC_OFFSET) != ds_crc32(0, s->page, CRC_OFFSET)) {
        corrupt(s); return;
    }
    if (get32(s->page + 4) != 1) {
        s->status = db_fail(s->db, DB_FORMAT, 0, "unsupported snapshot version"); return;
    }
    used = get32(s->page + 12);
    if (get32(s->page + 8) != s->number || used == 0 || used > PAYLOAD_BYTES ||
        (used < PAYLOAD_BYTES && s->pages_seen != ds_pager_page_count(&s->pager))) {
        corrupt(s); return;
    }
    s->position = 0; s->used = (size_t)used;
    for (i = HEADER_BYTES + s->used; i < CRC_OFFSET; i++)
        if (s->page[i] != 0) { corrupt(s); return; }
}

static void read_bytes(snapshot_stream_t *s, void *target, size_t size)
{
    unsigned char *p;
    size_t n;
    p = (unsigned char *)target;
    while (size && s->status == DB_OK) {
        if (s->position == s->used) read_page(s);
        if (s->status != DB_OK) return;
        n = s->used - s->position;
        if (n > size) n = size;
        memcpy(p, s->page + HEADER_BYTES + s->position, n);
        s->position += n; p += n; size -= n;
    }
}

static unsigned long read_u32(snapshot_stream_t *s)
{
    unsigned char b[4];
    read_bytes(s, b, sizeof(b));
    return s->status == DB_OK ? get32(b) : 0;
}

static int read_byte(snapshot_stream_t *s)
{
    unsigned char b;
    b = 0;
    read_bytes(s, &b, 1);
    return b;
}

static void read_name(snapshot_stream_t *s, char name[64])
{
    size_t n;
    n = (size_t)read_byte(s);
    if (n == 0 || n > 63) { corrupt(s); return; }
    read_bytes(s, name, n);
    if (s->status == DB_OK && memchr(name, 0, n) != NULL) corrupt(s);
    name[n] = '\0';
}

static void read_text(snapshot_stream_t *s, db_text_t *text)
{
    unsigned long bytes, available_here, pages_left;
    char *data;
    bytes = read_u32(s);
    if (s->status != DB_OK) return;
    available_here = (unsigned long)(s->used - s->position);
    pages_left = ds_pager_page_count(&s->pager) - s->pages_seen;
    if (bytes > available_here) {
        unsigned long pages_needed;
        /* Round up without multiplying the page count by the page size. */
        pages_needed = 1 + (bytes - available_here - 1) / PAYLOAD_BYTES;
        if (pages_needed > pages_left) { corrupt(s); return; }
    }
    if (bytes >= (size_t)-1) {
        s->status = db_fail(s->db, DB_LIMIT, 0, "text exceeds host limit"); return;
    }
    data = (char *)db_alloc(s->db, (size_t)bytes + 1);
    if (data == NULL) { s->status = db_alloc_error(s->db); return; }
    text->data = data; text->size = (size_t)bytes;
    read_bytes(s, data, text->size);
    data[text->size] = '\0';
}

static void read_row(snapshot_stream_t *s, db_table_t *table)
{
    size_t i, width, pos;
    unsigned long n, key;
    int present;
    db_column_t *col;
    db_value_t *row;
    width = ds_vec_size(&table->columns);
    row = (db_value_t *)db_calloc(s->db, width, sizeof(*row));
    if (row == NULL) { s->status = db_alloc_error(s->db); return; }
    for (i = 0; i < width && s->status == DB_OK; i++) {
        col = (db_column_t *)ds_vec_at(&table->columns, i);
        present = read_byte(s);
        if (present > 1 || (!present && col->not_null)) { corrupt(s); break; }
        if (!present) continue;
        row[i].type = col->type;
        switch (col->type) {
        case DB_INTEGER:
            n = read_u32(s);
            row[i].integer = n <= DB_INTEGER_MAX ? (long)n : -1L - (long)(U32_MAX_VALUE - n);
            break;
        case DB_BOOLEAN:
            row[i].integer = read_byte(s);
            if (row[i].integer > 1) corrupt(s);
            break;
        case DB_TEXT: read_text(s, &row[i].text); break;
        case DB_NULL: corrupt(s); break;
        }
    }
    pos = ds_vec_size(&table->rows);
    if (s->status == DB_OK && ds_vec_push(&table->rows, &row) != DS_OK)
        s->status = db_alloc_error(s->db);
    if (s->status != DB_OK) { db_row_destroy(s->db, row, width); return; }
    if (table->primary != DB_NONE) {
        key = (unsigned long)row[table->primary].integer;
        if (ds_rh_map_contains(&table->index, &key)) { corrupt(s); return; }
        if (ds_rh_map_insert(&table->index, &key, &pos) != DS_OK)
            s->status = db_alloc_error(s->db);
    }
}

static void read_table(snapshot_stream_t *s)
{
    char name[64], names[DB_MAX_COLUMNS][64];
    db_column_t cols[DB_MAX_COLUMNS];
    db_table_t *table;
    unsigned long rows;
    int width, i, j, type, flags, primary;
    read_name(s, name);
    width = read_byte(s);
    if (width < 1 || width > DB_MAX_COLUMNS) { corrupt(s); return; }
    primary = 0;
    for (i = 0; i < width && s->status == DB_OK; i++) {
        read_name(s, names[i]);
        type = read_byte(s); flags = read_byte(s);
        if (s->status != DB_OK) return;
        if (type < DB_INTEGER || type > DB_TEXT || (flags != 0 && flags != 1 && flags != 3) ||
            (flags == 3 && (type != DB_INTEGER || primary))) { corrupt(s); return; }
        for (j = 0; j < i; j++)
            if (strcmp(names[i], names[j]) == 0) { corrupt(s); return; }
        cols[i].name = names[i]; cols[i].type = (db_type_t)type;
        cols[i].not_null = flags & 1; cols[i].primary = flags >> 1;
        if (cols[i].primary) primary = 1;
    }
    rows = read_u32(s);
    if (s->status != DB_OK) return;
    s->status = db_create_table(s->db, name, cols, (size_t)width, &table);
    if (s->status == DB_CONSTRAINT)
        s->status = db_fail(s->db, DB_CORRUPT, 0, "duplicate table in snapshot");
    while (s->status == DB_OK && rows != 0) { read_row(s, table); rows--; }
}

db_status_t db_snapshot_decode(db_t *db, ds_page_store_t *store)
{
    snapshot_stream_t s;
    ds_status_t rc;
    unsigned long tables;
    memset(&s, 0, sizeof(s)); s.db = db;
    rc = ds_pager_init(&s.pager, store, 2, NULL, &db->context);
    if (rc != DS_OK) return db_store_error(db, rc);
    tables = read_u32(&s);
    while (s.status == DB_OK && tables != 0) { read_table(&s); tables--; }
    if (s.position != s.used || s.pages_seen != ds_pager_page_count(&s.pager)) corrupt(&s);
    ds_pager_discard(&s.pager);
    return s.status;
}
