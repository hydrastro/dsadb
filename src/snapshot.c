#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include "snapshot.h"
#include "runs.h"
#include "jsonb.h"
#include "cipher.h"
#include "postings.h"
#include "tail.h"
#include <dsa/algorithms/hash.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif

#if CHAR_BIT != 8
#error "Snapshot format 1 requires eight-bit bytes"
#endif

#define U32_MAX_VALUE 4294967295UL

/* An interval column's qualifier (precision) and seconds precision (scale). */
static int valid_qualifier(int type, int qualifier, int fraction)
{
    int start, end;
    /* PostgreSQL's interval: any qualifier, or none. */
    if (type == DB_INTERVAL && (!qualifier || qualifier == DB_PGI_FULL)) return fraction <= 6;
    if (type == DB_INTERVAL) type = db_interval_class(qualifier);
    start = DB_QUALIFIER_START(qualifier);
    end = DB_QUALIFIER_END(qualifier);
    if (start < DB_FIELD_YEAR || end < start || end > DB_FIELD_SECOND || fraction > 6) return 0;
    if (start == DB_FIELD_YEAR && end > DB_FIELD_MONTH) return 0;
    if (start == DB_FIELD_MONTH && end != DB_FIELD_MONTH) return 0;
    return db_interval_class(qualifier) == type;
}
#define HEADER_BYTES 16
#define CRC_OFFSET (DB_PAGE_BYTES - 4)
#define PAYLOAD_BYTES (CRC_OFFSET - HEADER_BYTES)
/* crc.c's tables for a page's checksum are for this payload. */
typedef char payload_is_crc_page_payload[PAYLOAD_BYTES == CRC_PAGE_PAYLOAD ? 1 : -1];
#define DISK_RANGE_ROWS 256
#define KEY_SIGN 2147483648UL
/* A 64-bit key: a BIGINT with its sign bit flipped (64-bit hosts). */
#define KEY64_SIGN ((KEY_SIGN << 16) << 16)

enum column_flags {
    COLUMN_VARCHAR = 4,
    COLUMN_CHAR = 8,
    COLUMN_PG_TYPE = 12,           /* Both on TEXT: a PostgreSQL type's byte (DB_PG_*) follows. */
    COLUMN_SMALLINT = 16,
    COLUMN_DEFAULT = 32,
    COLUMN_CLOCK_DEFAULT = 64,
    COLUMN_CHECKS = 128,           /* First column only: CHECK sources follow defaults. */
    COLUMN_COLLATED = 128          /* A change log's column only: its collation byte follows. */
};
#define COLUMN_DOMAIN 128          /* In the type byte: a domain name and a byte follow the column. */
#define CHECK_TEXT_LIMIT 1048576UL

typedef struct snapshot_stream {
    db_t *db;
    ds_pager_t pager;
    const char *magic;
    ds_page_store_t *append_store;
    unsigned char *write_buffer;
    unsigned char *page;
    unsigned long number;
    unsigned long pages_seen;
    size_t position;
    size_t used;
    size_t total;                  /* Bytes written (pg_stat_wal). */
    int measure;
    int rebuilding;
    /* Whole images (snapshot files, compactions) keep HNSW graphs. */
    int graphs;
    db_isnap_t *index;
    unsigned long space, entries, secondary_spaces;
    /* The page's format: 2 when segments may start inside it, as a live
     * database's small commits share their last page. */
    unsigned long version;
    db_status_t status;
    int private_reader;
    /* The change stream (stream.c): a segment's bytes as written, and the
     * serial a compaction image gives the store's history (tag 16). */
    ds_vec_t *tee;
    int serial_set;
    unsigned long serial_value;
    /* Opening the store: a segment's bytes as read, for the replication
     * slots' history when it lacks the segment (stream.c). */
    ds_vec_t *read_tee;
    /* Replaying another store's segment: a schema record, or a record of
     * a hidden table (roles, grants), seen; caches built since go. */
    int schema_seen, hidden_seen;
    /* One row's cells as bytes (db_row_encode, db_row_decode): written to
     * a vector, or read from a buffer, instead of pages. */
    ds_vec_t *bytes_out;
    int private_output;
    const unsigned char *bytes_in;
    size_t bytes_size, bytes_at;
    db_row_holder_t held;          /* An evicted row being written (evict.c). */
    unsigned long rows_read;       /* Rows replayed: every 1024 a safe point. */
    /* After an online compaction: the image's records name the tables a
     * paged writer has (it cannot change its catalog); they are read for
     * where the rows are, not made again (db_paged_rebase). */
    int rebasing;
    /* Replaying after the base: a record a durable run cannot stand for. */
    int unrunnable;
    /* A background compaction's image of a paged writer: each table's
     * live slots, as its rows are written (background.c). */
    db_slot_map_t *slot_maps;
    size_t slot_map_count;
    /* Opening the store: the segment renumbered the slots (tag 19). */
    int renumbered;
} snapshot_stream_t;
/* A scan holds a stream (db_disk_scan_t): a reader's memory budget counts
 * its size. A background compaction's shadow replays with the stream as it
 * is, the shadow named by db->paged->replaying (shadow_of). */

/* A replica's segment that renumbers the slots: one record, tag 19, its
 * length, then the record 'R' it applied (stream.c). */
#define RENUMBERING_HEAD 9

/* A transaction is one DSDL segment. Its uncommitted bytes occupy
 * precisely the same page coordinates as the future WAL append. */
typedef struct db_paged_writer {
    ds_page_store_t view, *wal;
    ds_vec_t bytes, undo, checks;
    /* An encrypted store's private file is sealed: seals holds its runs
     * (paged_writer.inc), sealed the furthest offset a write reached. */
    ds_vec_t seals;
    size_t sealed;
    db_keyring_t *keys;
    size_t spilled, records;
    int fd;
    db_paged_spill_stats_t spill_stats;
    unsigned long first;
    size_t prefix;
    unsigned char head[DB_PAGE_BYTES];
    db_paged_write_stats_t stats;
    /* A stack of immutable private pages below the in-memory undo
     * records. undo_end counts payload bytes, including any gaps
     * left when appending after ROLLBACK TO. */
    ds_page_store_t undo_store;
    db_keyring_t *undo_keys;
    ds_vec_t undo_tables;
    db_status_t undo_error;
    int undo_open;
    unsigned long undo_pages, undo_peak_pages;
    size_t undo_memory, undo_end;
} db_paged_writer_t;

static db_status_t pending_append(db_t *db, const unsigned char *p, size_t size);
static void pending_to_log(snapshot_stream_t *s);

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
    if (error == DS_ERR_INVALID) return db_fail(db, DB_CORRUPT, 0, "invalid stored page");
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

/* The live store's tail page (db->delta_tail) keeps, in the bytes past
 * the page, its payload's CRC-32 so far: its page number, how many bytes
 * it covers and the sum. Each commit that adds a few bytes to the page
 * sums those alone. Whatever puts another page in the buffer forgets it
 * (a zero there): a new page, one read back from the store, a paged
 * writer's head page. */
#define TAIL_SUM_MAGIC 0x44535353UL
#define TAIL_SUM(s) ((s)->write_buffer && (s)->page == (s)->write_buffer && \
                     (s)->write_buffer == (s)->db->delta_tail ? (s)->write_buffer + DB_PAGE_BYTES : NULL)

static void finish_page(snapshot_stream_t *s, int writing)
{
    ds_status_t rc;
    if (s->page == NULL) return;
    if (writing) {
        unsigned char *kept;
        unsigned long sum;
        size_t from;
        memcpy(s->page, s->magic, 4);
        put32(s->page + 4, s->version == 2 ? 2 : 1);
        put32(s->page + 8, s->number);
        put32(s->page + 12, (unsigned long)s->position);
        /* The payload's sum (from where the kept one ends), the zeros
         * after it (a reader refuses a page whose are not) without
         * reading them, then the header's before it all. */
        kept = TAIL_SUM(s);
        from = 0;
        sum = 0;
        if (kept && get32(kept) == TAIL_SUM_MAGIC && get32(kept + 4) == s->number &&
            get32(kept + 8) <= s->position) {
            from = get32(kept + 8);
            sum = get32(kept + 12);
        }
        sum = db_crc32(sum, s->page + HEADER_BYTES + from, s->position - from);
        if (kept) {
            put32(kept, TAIL_SUM_MAGIC);
            put32(kept + 4, s->number);
            put32(kept + 8, (unsigned long)s->position);
            put32(kept + 12, sum);
        }
        put32(s->page + CRC_OFFSET, db_crc32_combine(db_crc32(0, s->page, HEADER_BYTES),
                                                     db_crc32_zeros(sum, PAYLOAD_BYTES - s->position),
                                                     PAYLOAD_BYTES));
    }
    /* writing 2: the page stays in the buffer for a write-behind's
     * db_delta_write_tail (live.c). */
    if (s->append_store != NULL && writing == 2) rc = DS_OK;
    else if (s->append_store != NULL)
        rc = ds_page_store_write(s->append_store, s->number, s->page);
    else rc = ds_pager_unpin(&s->pager, s->number);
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
    if (size > DB_NONE - s->total) {
        s->status = db_fail(s->db, DB_LIMIT, 0, "snapshot size overflow");
        return;
    }
    s->total += size;
    if (s->measure) return;
    if (s->tee && size && s->status == DB_OK && ds_vec_append(s->tee, input, size) != DS_OK) {
        s->status = db_alloc_error(s->db);
        return;
    }
    if (s->private_output) {
        if (size && s->status == DB_OK) s->status = pending_append(s->db, p, size);
        return;
    }
    if (s->bytes_out) {
        if (size && s->status == DB_OK && ds_vec_append(s->bytes_out, input, size) != DS_OK)
            s->status = db_alloc_error(s->db);
        return;
    }
    while (size && s->status == DB_OK) {
        if (s->page == NULL) {
            if (s->pages_seen == U32_MAX_VALUE) {
                s->status = db_fail(s->db, DB_LIMIT, 0, "snapshot has too many pages"); return;
            }
            if (s->append_store != NULL) {
                s->number = s->pages_seen;
                memset(s->write_buffer, 0, DB_PAGE_BYTES);
                s->page = s->write_buffer;
                if (TAIL_SUM(s)) put32(s->write_buffer + DB_PAGE_BYTES, 0);
                s->version = 1;
            } else {
                rc = ds_pager_new(&s->pager, &s->number, &page);
                if (rc != DS_OK) { s->status = db_store_error(s->db, rc); return; }
                s->page = (unsigned char *)page;
            }
            s->pages_seen++;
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

/* A UNIQUE key's flags byte: 1 NULLS NOT DISTINCT, 2 a UNIQUE index, 4
 * the primary key, 8 WITHOUT OVERLAPS, 16 DEFERRABLE, 32 INITIALLY
 * DEFERRED, 64 INCLUDE columns (their count and columns follow the
 * key's). An index is none of the others but the first and the last;
 * INITIALLY DEFERRED is DEFERRABLE; a WITHOUT OVERLAPS key is not
 * deferrable. */
static int unique_flags(const db_unique_t *u)
{
    return u->nulls_not_distinct | (u->index << 1) | (u->primary << 2) | (u->overlaps << 3) | (u->deferrable << 4) |
           (u->initially_deferred << 5) | (u->include_count ? DB_UNIQUE_INCLUDE : 0) |
           (u->exclusion ? DB_UNIQUE_EXCLUDE : 0);
}

/* ... and 128 an EXCLUDE constraint, with 8: its operators and its
 * method follow its columns (and INCLUDE columns). */
static int unique_flags_valid(int flags)
{
    return flags >= 0 && flags <= 255 && !((flags & 2) && (flags & 60)) && !((flags & 32) && !(flags & 16)) &&
           !((flags & 8) && (flags & 16)) && !((flags & DB_UNIQUE_EXCLUDE) && ((flags & 5) || !(flags & 8)));
}

static void write_byte(snapshot_stream_t *s, int n);

/* An EXCLUDE constraint's operators, one a column, then its method + 1. */
static void write_exclusion(snapshot_stream_t *s, const db_unique_t *u)
{
    size_t j;
    if (!u->exclusion) return;
    for (j = 0; j < u->count; j++) write_byte(s, u->exclude[j]);
    write_byte(s, u->exclusion);
}

/* A key's INCLUDE columns, after its own: their count, then each. */
static void write_include(snapshot_stream_t *s, const db_unique_t *u)
{
    size_t j;
    if (!u->include_count) return;
    write_byte(s, (int)u->include_count);
    for (j = 0; j < u->include_count; j++) write_byte(s, (int)u->include[j]);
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

/* DOUBLE cells hold IEEE 754 binary64 bits, least significant byte first. */
static int host_little_endian(void)
{
    unsigned long one;
    one = 1;
    return *(unsigned char *)&one == 1;
}

static void double_bytes(double value, unsigned char *out)
{
    unsigned char raw[8];
    int i;
    memcpy(raw, &value, 8);
    for (i = 0; i < 8; i++) out[i] = raw[host_little_endian() ? i : 7 - i];
}

static double bytes_double(const unsigned char *in)
{
    unsigned char raw[8];
    double value;
    int i;
    for (i = 0; i < 8; i++) raw[host_little_endian() ? i : 7 - i] = in[i];
    memcpy(&value, raw, 8);
    return value;
}

static void write_cell(snapshot_stream_t *s, const db_column_t *column, const db_value_t *cell)
{
    unsigned char buf[4];
    write_byte(s, cell->type != DB_NULL);
    if (db_is_collection(cell->type) || cell->type == DB_RECORD) {
        /* A collection's or a record's encoding is portable as it is
         * (collection.c, record.c). */
        write_u32(s, cell->u.basic.text.size);
        write_bytes(s, cell->u.basic.text.data, cell->u.basic.text.size);
        return;
    }
    switch (cell->type) {
    case DB_BIGINT: {
        db_key_t key;
        db_primary_key(cell, &key);
        write_bytes(s,key.bytes,sizeof(key.bytes)); break;
    }
    case DB_DATE: case DB_TIME: case DB_TIMESTAMP: case DB_TIME_TZ: case DB_TIMESTAMP_TZ:
        /* WITH TIME ZONE: the UTC instant, then the displacement in minutes. */
        /* -infinity's day as the last u32 (infinity's is the day after
         * the last). */
        if (db_zoneless(cell->type) != DB_TIME)
            write_u32(s, cell->u.temporal.day < 0 ? (size_t)0xFFFFFFFFUL : (size_t)cell->u.temporal.day);
        if (cell->type != DB_DATE) {
            write_u32(s,(size_t)cell->u.temporal.second);
            write_u32(s,(size_t)cell->u.temporal.microsecond);
        }
        if (db_has_zone(cell->type)) {
            buf[0] = (unsigned char)((cell->zone + 32768) >> 8);
            buf[1] = (unsigned char)((cell->zone + 32768) & 255);
            write_bytes(s, buf, 2);
        }
        break;
    case DB_DECIMAL:
        write_byte(s,cell->u.num.negative);
        /* An unconstrained column's cell: its scale, then 38 digits. */
        if (!column->precision) write_byte(s, cell->u.num.scale);
        write_bytes(s,cell->u.num.pair,column->precision ? (column->precision+1U)/2U : DB_PRECISION/2U); break;
    case DB_INTERVAL_YM: case DB_INTERVAL_DT:
        /* Months below 10^9; seconds below 10^14 with six places. */
        write_byte(s,cell->u.num.negative);
        write_bytes(s,cell->u.num.pair,cell->type == DB_INTERVAL_YM ? 5 : 10); break;
    case DB_INTERVAL: {
        /* PostgreSQL's: months and days (32 bits each), microseconds (64). */
        unsigned char bytes[16];
        put32(bytes, (unsigned long)cell->u.pgi.months);
        put32(bytes + 4, (unsigned long)cell->u.pgi.days);
        put32(bytes + 8, (unsigned long)cell->u.pgi.micros);
        put32(bytes + 12, (unsigned long)((cell->u.pgi.micros >> 16) >> 16));
        write_bytes(s, bytes, 16);
        break;
    }
    case DB_INTEGER:
        put32(buf, (unsigned long)cell->u.basic.integer);
        write_bytes(s, buf, column->smallint ? 2 : 4); break;
    case DB_DOUBLE: {
        unsigned char bytes[8];
        double_bytes(cell->u.real, bytes);
        write_bytes(s, bytes, 8);
        break;
    }
    case DB_BOOLEAN: write_byte(s, cell->u.basic.integer != 0); break;
    case DB_TEXT: case DB_BINARY: case DB_JSONB:
        write_u32(s, cell->u.basic.text.size);
        write_bytes(s, cell->u.basic.text.data, cell->u.basic.text.size); break;
    case DB_NULL: case DB_ARRAY: case DB_MULTISET: case DB_RECORD: break;
    }
}

/* write_cell's bytes for a cell of the common kinds, at out with room
 * bytes: their count, or 0 for a cell write_cell must write (another
 * kind, a field past 32 bits, or no room). */
static size_t cell_bytes(const db_column_t *column, const db_value_t *cell, unsigned char *out, size_t room)
{
    unsigned char buf[4];
    size_t n;
    switch (cell->type) {
    case DB_NULL:
        if (room < 1) return 0;
        out[0] = 0;
        return 1;
    case DB_BOOLEAN:
        if (room < 2) return 0;
        out[0] = 1;
        out[1] = (unsigned char)(cell->u.basic.integer != 0);
        return 2;
    case DB_INTEGER:
        n = column->smallint ? 2 : 4;
        if (room < 1 + n) return 0;
        out[0] = 1;
        put32(buf, (unsigned long)cell->u.basic.integer);
        memcpy(out + 1, buf, n);
        return 1 + n;
    case DB_BIGINT: {
        db_key_t key;
        if (room < 1 + sizeof(key.bytes)) return 0;
        out[0] = 1;
        db_primary_key(cell, &key);
        memcpy(out + 1, key.bytes, sizeof(key.bytes));
        return 1 + sizeof(key.bytes);
    }
    case DB_DOUBLE:
        if (room < 9) return 0;
        out[0] = 1;
        double_bytes(cell->u.real, out + 1);
        return 9;
    case DB_TEXT: case DB_BINARY: case DB_JSONB:
        n = cell->u.basic.text.size;
        if (n > U32_MAX_VALUE || n > room || room - n < 5) return 0;
        out[0] = 1;
        put32(out + 1, (unsigned long)n);
        if (n) memcpy(out + 5, cell->u.basic.text.data, n);
        return 5 + n;
    default:
        return 0;
    }
}

/* A row's cells, the common kinds encoded together so that a short row
 * takes few write_bytes: the same bytes as write_cell's, one by one. */
static void write_row(snapshot_stream_t *s, db_table_t *table, const db_value_t *row)
{
    unsigned char buf[512];
    const db_column_t *column;
    size_t i, at, n;
    at = 0;
    for (i = 0; i < ds_vec_size(&table->columns) && s->status == DB_OK; i++) {
        column = (const db_column_t *)ds_vec_at(&table->columns, i);
        n = cell_bytes(column, &row[i], buf + at, sizeof(buf) - at);
        if (!n && at) {
            write_bytes(s, buf, at);
            at = 0;
            n = cell_bytes(column, &row[i], buf, sizeof(buf));
        }
        if (n) at += n;
        else write_cell(s, column, &row[i]);
    }
    if (at && s->status == DB_OK) write_bytes(s, buf, at);
}

/* A sequence state: type byte, flags (1 SMALLINT, 2 CYCLE, 4 called), then
 * START, INCREMENT, MINVALUE, MAXVALUE and the current value as BIGINT cells. */
static void write_sequence_state(snapshot_stream_t *s, const db_sequence_t *seq)
{
    db_column_t col;
    db_value_t zero;
    const db_value_t *current;
    int called, ascending;
    memset(&col, 0, sizeof(col));
    col.type = DB_BIGINT;
    db_value_clear(&zero);
    zero.type = DB_INTEGER;
    /* An image must not fall behind values already handed out under a
     * WAL reservation: record the reservation instead. */
    current = &seq->current;
    called = seq->called;
    ascending = db_compare_values(&seq->increment, &zero) > 0;
    if (seq->has_reserved && (ascending ? db_compare_values(&seq->reserved, current) > 0 :
                                          db_compare_values(&seq->reserved, current) < 0)) {
        current = &seq->reserved;
        called = 1;
    }
    write_byte(s, seq->type);
    write_byte(s, (seq->smallint ? 1 : 0) | (seq->cycle ? 2 : 0) | (called ? 4 : 0));
    write_cell(s, &col, &seq->start);
    write_cell(s, &col, &seq->increment);
    write_cell(s, &col, &seq->minimum);
    write_cell(s, &col, &seq->maximum);
    write_cell(s, &col, current);
}

/* Width zero then column count zero marks a sequence. */
static void write_sequence(snapshot_stream_t *s, db_table_t *table, const char *name)
{
    write_name(s, name);
    write_byte(s, 0);
    write_byte(s, 0);
    write_sequence_state(s, table->sequence);
}

/* Width zero marks a view: its column names and types, then its query. */
static void write_view(snapshot_stream_t *s, db_table_t *view)
{
    db_column_t *col;
    size_t i;
    write_name(s, view->name);
    write_byte(s, 0);
    write_byte(s, (int)ds_vec_size(&view->columns));
    for (i = 0; i < ds_vec_size(&view->columns); i++) {
        col = (db_column_t *)ds_vec_at(&view->columns, i);
        write_name(s, col->name);
        write_byte(s, col->type);
    }
    write_u32(s, strlen(view->view_text));
    write_bytes(s, view->view_text, strlen(view->view_text));
}

/* The parent's name for a table record. A log record of CREATE replays
 * before the later renames of its transaction, so it names the parent as
 * it was when the child was created. */
/* A foreign key's action byte: ON DELETE, ON UPDATE << 3, MATCH FULL <<
 * 6, and 128 when a second byte follows: INITIALLY DEFERRED, a temporal
 * key (PERIOD) << 1, NOT DEFERRABLE << 2. */
static void write_actions(snapshot_stream_t *s, const db_foreign_key_t *fk)
{
    int more;
    more = fk->deferrable || fk->temporal;
    write_byte(s, fk->on_delete | (fk->on_update << 3) | (fk->match_full << 6) | (more ? 128 : 0));
    if (more) write_byte(s, fk->initially_deferred | (fk->temporal << 1) | (fk->deferrable ? 0 : 4));
}

static const char *parent_name_at(snapshot_stream_t *s, const db_table_t *table, const db_foreign_key_t *fk,
                                  const db_change_t *creation)
{
    const db_change_t *first;
    size_t i, n;
    if (fk->parent == table) return creation ? creation->name : table->name;
    if (!fk->parent) return fk->parent_name;
    if (!creation) return fk->parent->name;
    first = (const db_change_t *)ds_vec_data(&s->db->journal);
    n = ds_vec_size(&s->db->journal);
    for (i = (size_t)(creation - first) + 1; i < n; i++)
        if (first[i].kind == ST_RENAME_TABLE && first[i].table == fk->parent) return first[i].name;
    return fk->parent->name;
}

static int folded(db_t *db, size_t at);

/* The parent's column positions when `entry` was journaled: undo, last
 * first, the renumbering by later DROP COLUMNs of the parent. A parent the
 * transaction created has its columns as they end in its CREATE record,
 * its drops folded into it. */
static void parent_columns_at(snapshot_stream_t *s, const db_foreign_key_t *fk, const db_change_t *entry,
                              size_t *out)
{
    const db_change_t *first;
    size_t i, j, n, start;
    memcpy(out, fk->parent_columns, fk->count * sizeof(*out));
    if (!entry || !fk->parent) return;
    first = (const db_change_t *)ds_vec_data(&s->db->journal);
    n = ds_vec_size(&s->db->journal);
    start = (size_t)(entry - first) + 1;
    for (i = n; i-- > start;) {
        if (first[i].kind != ST_DROP_COLUMN || first[i].table != fk->parent || folded(s->db, i)) continue;
        for (j = 0; j < fk->count; j++) if (out[j] >= first[i].first) out[j]++;
    }
}

/* Columns under a collation other than the default (F690). */
static size_t collated_columns(const db_table_t *table)
{
    size_t i, n;
    for (i = n = 0; i < ds_vec_size(&table->columns); i++)
        n += db_collation_visible(((db_column_t *)ds_vec_at((ds_vec_t *)&table->columns, i))->collation);
    return n;
}

/* A character column's bits: CHAR or VARCHAR, whose length follows, or
 * a PostgreSQL type's, whose byte follows. */
static int character_flags(const db_column_t *col)
{
    if (col->pg_type) return COLUMN_PG_TYPE;
    return col->fixed_char ? COLUMN_CHAR : col->char_limit ? COLUMN_VARCHAR : 0;
}

/* A column's default bits: a stored value, the clock's (or a UUID), or
 * both for a sequence's next value, whose sequence is written after the
 * column's domain, or on a character column for a time-ordered UUID's
 * (uuid_generate_v1mc). */
static int default_flags(const db_column_t *col)
{
    /* An expression default: none here, its text with the table's
     * generated columns' (bit 7 of the column) or in its own record. */
    if (db_expression_default(col)) return 0;
    if (db_sequence_default(col) || db_uuid_time_default(col)) return COLUMN_CLOCK_DEFAULT | COLUMN_DEFAULT;
    return col->clock_default ? COLUMN_CLOCK_DEFAULT : col->has_default ? COLUMN_DEFAULT : 0;
}

/* Whether a table has an index whose structures are not the built-in
 * defaults: only then does the store say what they are (bit 31), and a
 * store without such indexes reads in earlier releases. */
static int tuned_indexes(const db_table_t *t)
{
    size_t i;
    for (i = 0; i < ds_vec_size((ds_vec_t *)&t->indexes); i++)
        if (db_index_options_tuned(&(*(db_index_t **)ds_vec_at((ds_vec_t *)&t->indexes, i))->options)) return 1;
    return 0;
}

static void write_index_options(snapshot_stream_t *s, const db_index_options_t *o, int graph)
{
    write_u32(s, (size_t)o->map);
    write_u32(s, (size_t)o->order);
    /* A vector index's operator class in the high half of the method's
     * byte, and its top bit when the graph's image follows the options. */
    write_byte(s, o->method | (o->metric << 4) | (graph ? 128 : 0));
}

/* A whole table image of a whole-database stream keeps the graph of an
 * HNSW index that has one, unless hnsw_keep_graphs is off. */
static int keeps_graph(snapshot_stream_t *s, const db_table_t *table, const db_index_t *ix, int full_image,
                       const db_change_t *creation)
{
    return s->graphs && full_image && !creation && !table->disk && s->db->settings[DB_SETTING_HNSW_KEEP_GRAPHS] &&
           db_hnsw_keepable(ix);
}

static void emit_bytes(void *context, const unsigned char *bytes, size_t size)
{
    write_bytes((snapshot_stream_t *)context, bytes, size);
}

/* A key suffix has 32 bits: an INTEGER's key, or in a wide index
 * (paged_bigint_keys fit) a BIGINT's when every key of its table fits.
 * A wide table whose keys do not has a descriptor marked UNINDEXED and
 * nothing else in its spaces; like the other tables, it retains its
 * ordinary DSDB range directory. An index with 64-bit keys (on) keeps
 * every BIGINT table's in groups (key64_run). The read and write orders
 * agree. */
#define UNINDEXED U32_MAX_VALUE

static int indexed_bound(const db_value_t *value, int primary, unsigned long *out);
static int disk_wide_fits(const db_table_t *table);

static int wide_table(const db_table_t *table)
{
    return table->primary != DB_NONE &&
           ((db_column_t *)ds_vec_at((ds_vec_t *)&table->columns, table->primary))->type == DB_BIGINT;
}

/* A table whose index keeps 64-bit keys (read from such an index). */
static int key64_table(const db_table_t *table);

static int key64_output(snapshot_stream_t *s, const db_table_t *table)
{
    return s->index && db_isnap_key64(s->index) && wide_table(table);
}

/* A BIGINT (or another integer) as a 64-bit key, order kept. */
static unsigned long key64_of(const db_value_t *value)
{
    db_key_t key;
    if (!db_primary_key(value, &key)) return 0;
    return (get32(key.bytes) | ((get32(key.bytes + 4) << 16) << 16)) ^ KEY64_SIGN;
}

/* The largest key of a table's key space. */
static unsigned long key_ceiling(const db_table_t *table)
{
    return key64_table(table) ? (unsigned long)-1 : U32_MAX_VALUE;
}

static int indexed_table(snapshot_stream_t *s, db_table_t *table)
{
    if (table->primary == DB_NONE ||
        ((db_column_t *)ds_vec_at(&table->columns, table->primary))->type == DB_INTEGER) return 1;
    if (!wide_table(table) || !s->index) return 0;
    if (db_isnap_key64(s->index)) return 1;
    if (s->rebuilding && db_isnap_need_key64(s->index)) {
        s->status = db_fail(s->db, DB_STATE, 0, "the index needs 64-bit keys");
        return 0;
    }
    /* A writer's index turns wide at the first table that needs it: the
     * tables before have the same layout either way, and an image with
     * no such table stays readable by readers that predate the layout. */
    db_isnap_need_wide(s->index);
    return db_isnap_wide(s->index);
}

/* Whether a row's key fits the table's key suffix: every key does with
 * 64-bit keys. */
static int key_fits(const db_table_t *table, const db_value_t *row)
{
    unsigned long key;
    if (table->primary == DB_NONE || row[table->primary].type == DB_INTEGER || key64_table(table)) return 1;
    return indexed_bound(row + table->primary, 1, &key);
}

static unsigned long key32_of(const db_table_t *table, const db_value_t *row)
{
    unsigned long key;
    if (table->primary == DB_NONE) return 0;
    if (row[table->primary].type == DB_INTEGER)
        return ((unsigned long)row[table->primary].u.basic.integer & U32_MAX_VALUE) ^ KEY_SIGN;
    /* A wide table's keys fit (key_fits): the writers make sure. */
    return indexed_bound(row + table->primary, 1, &key) ? key : 0;
}

static unsigned long indexed_key(db_table_t *table, const db_value_t *row)
{
    if (table->primary != DB_NONE && key64_table(table)) return key64_of(row + table->primary);
    return key32_of(table, row);
}

/* The key the index being written gives a row. */
static unsigned long build_key(snapshot_stream_t *s, db_table_t *table, const db_value_t *row)
{
    if (key64_output(s, table)) return key64_of(row + table->primary);
    return key32_of(table, row);
}

/* A stored key as a value of the key column's type. */
static void key_value(const db_table_t *table, unsigned long stored, db_value_t *out)
{
    db_key_t key;
    long k;
    k = key64_table(table) ? (long)(stored ^ KEY64_SIGN) : (long)stored - 2147483647L - 1;
    db_value_clear(out);
    if (wide_table(table)) {
        db_long_key(k, &key);
        db_decode_bigint(&key, out);
        return;
    }
    out->type = DB_INTEGER;
    out->u.basic.integer = k;
}

/* Whether every key of a wide table fits, before its index is written:
 * a resident table's rows, an indexed one's by construction, another's
 * range directory. */
static int wide_keys_fit(snapshot_stream_t *s, db_table_t *table, size_t slots)
{
    const db_value_t *row;
    size_t i;
    int fits;
    if (!wide_table(table) || key64_output(s, table)) return 1;
    if (table->disk) return disk_wide_fits(table);
    fits = 1;
    for (i = 0; i < slots && fits && s->status == DB_OK; i++) {
        row = db_row_peek(s->db, table, db_slot(table, i), &s->held);
        if (s->db->row_fault != DB_OK) s->status = db_row_fault_check(s->db);
        else if (row && !key_fits(table, row)) fits = 0;
    }
    db_row_holder_release(s->db, &s->held);
    return fits;
}

static void index_position(unsigned long *words, size_t position)
{
    words[0] = (unsigned long)(position / PAYLOAD_BYTES);
    words[1] = (unsigned long)(position % PAYLOAD_BYTES);
}

/* DSIX/DSLI v2. Columns are numbered in schema order, independently
 * of catalog iteration order. Two indexes on one column share postings.
 * Retain the base mapping even if later DDL changes the live catalog.
 * kinds: each column's posting kind (below). */
typedef struct secondary_map {
    db_postings_t layout;
    size_t count;
    unsigned char columns[DB_MAX_COLUMNS];
    unsigned char kinds[DB_MAX_COLUMNS];
} secondary_map_t;

/* How a column's values become a posting key's 32-bit code. INTEGER
 * columns have postings in every version with postings; the others need
 * typed postings (versions 6 and 8). A code is a signed 32-bit number
 * (stored with KEY_SIGN flipped, as an INTEGER is): codes never decrease
 * as values increase, and equal values share one, so an equality or a
 * range of values is a code or a range of codes. TEXT and BINARY codes
 * are hashes: equal values share one, but their order is no value's, so
 * they serve equality and IN lists alone. Several values can share a
 * code: the cursor and the executor check every row read, so sharing
 * costs reads, never wrong rows.
 *
 * INTEGER and DATE codes are exact. BIGINT codes are exact within
 * CODE_EXACT, beyond it per power of two the leading CODE_BAND_BITS bits
 * below the first one. A timestamp's code is its second, counted from
 * 2000-01-01 (UTC for TIMESTAMP WITH TIME ZONE), the same way: exact
 * from 1940 to 2059. A DOUBLE's is its sign, exponent and 20 bits of
 * fraction. The codes are part of the format: never change them.
 * POSTING_LEXEMES posts a text index's tsvector once for each of its
 * lexemes, under the lexeme's code (lexeme_column). */
enum {
    POSTING_NONE, POSTING_INTEGER, POSTING_BIGINT, POSTING_DATE, POSTING_TIMESTAMP,
    POSTING_TIMESTAMP_TZ, POSTING_DOUBLE, POSTING_TEXT, POSTING_BINARY, POSTING_LEXEMES
};

#define CODE_EXACT 1879048192L          /* 2^31 - 2^28 */
#define CODE_BAND_BITS 22
#define CODE_MIN (-2147483647L - 1)
#define CODE_MAX 2147483647L
#define CODE_EPOCH_DAY 730119L          /* 2000-01-01 counted from 0001-01-01 */
#define CODE_DAYS 100000000L            /* Days past this share the end codes. */

static int posting_kind(const db_column_t *column, int typed)
{
    if (column->type == DB_INTEGER) return POSTING_INTEGER;
    if (!typed) return POSTING_NONE;
    switch (column->type) {
    case DB_BIGINT: return POSTING_BIGINT;
    case DB_DATE: return POSTING_DATE;
    case DB_TIMESTAMP: return POSTING_TIMESTAMP;
    case DB_TIMESTAMP_TZ: return POSTING_TIMESTAMP_TZ;
    case DB_DOUBLE: return POSTING_DOUBLE;
    /* Bytes equal exactly when the values are: no collation, and no
     * domain (an enumerated type's labels compare by position). */
    case DB_TEXT: return column->collation || column->domain ? POSTING_NONE : POSTING_TEXT;
    case DB_BINARY: return POSTING_BINARY;
    default: return POSTING_NONE;
    }
}

/* A 64-bit integer's code: itself within CODE_EXACT; past it, for each
 * power of two from 2^30 to 2^62, 2^CODE_BAND_BITS codes; below zero
 * the mirror image. */
static long wide_code(long v)
{
    unsigned long u;
    int e;
    if (v < 0) return -1 - wide_code(-1 - v);
    if (v < CODE_EXACT) return v;
    u = (unsigned long)v;
    for (e = 30; e < 62 && (u >> (e + 1)); e++) continue;
    return CODE_EXACT + (long)(e - 30) * (1L << CODE_BAND_BITS) +
           (long)((u >> (e - CODE_BAND_BITS)) & ((1UL << CODE_BAND_BITS) - 1));
}

/* FNV-1a over the bytes, then murmur3's finalizer, in 32 bits. */
static long hash_code(const char *data, size_t size)
{
    const unsigned char *p;
    unsigned long h;
    size_t i;
    p = (const unsigned char *)data;
    h = 2166136261UL;
    for (i = 0; i < size; i++) h = ((h ^ p[i]) * 16777619UL) & U32_MAX_VALUE;
    h ^= h >> 16;
    h = (h * 0x85EBCA6BUL) & U32_MAX_VALUE;
    h ^= h >> 13;
    h = (h * 0xC2B2AE35UL) & U32_MAX_VALUE;
    h ^= h >> 16;
    return (long)h - (long)KEY_SIGN;
}

/* A value's code in a column of the kind: 1 and *code; 2 and *code when
 * the comparison reads the value as a DOUBLE the code may differ from by
 * one (a BIGINT or DECIMAL beside a DOUBLE: widen); 0 when the value has
 * no code there (a query's bound of another type: scan). A stored value
 * always has one. bound: the value is a query's, whose TEXT must not
 * carry a collation. *exact: the code is the value, so x > b is
 * x >= b + 1. An INTEGER's code is itself even past 32 bits: the caller
 * clips. A DATE beside a TIMESTAMP is its midnight, as compared. */
static int posting_code(int kind, const db_value_t *v, int bound, long *code, int *exact)
{
    db_key_t key;
    long day, n;
    int result;
    *exact = kind == POSTING_INTEGER || kind == POSTING_DATE;
    switch (kind) {
    case POSTING_INTEGER:
        if (v->type != DB_INTEGER) return 0;
        *code = v->u.basic.integer;
        return 1;
    case POSTING_BIGINT:
        if (v->type != DB_INTEGER && !db_is_wide(v->type)) return 0;
        if (!db_primary_key(v, &key)) return 0;
        n = (long)(get32(key.bytes) | ((get32(key.bytes + 4) << 16) << 16));
        *code = wide_code(n);
        return 1;
    case POSTING_DATE: case POSTING_TIMESTAMP: case POSTING_TIMESTAMP_TZ:
        if (v->type != (kind == POSTING_DATE ? DB_DATE : kind == POSTING_TIMESTAMP ? DB_TIMESTAMP : DB_TIMESTAMP_TZ) &&
            !(kind == POSTING_TIMESTAMP && v->type == DB_DATE))
            return 0;
        day = v->u.temporal.day - CODE_EPOCH_DAY;
        if (day > CODE_DAYS) day = CODE_DAYS;
        if (day < -CODE_DAYS) day = -CODE_DAYS;
        *code = wide_code(kind == POSTING_DATE ? day : day * 86400L + (v->type == DB_DATE ? 0 : v->u.temporal.second));
        return 1;
    case POSTING_DOUBLE: {
        double x;
        unsigned long bits;
        result = 1;
        if (v->type == DB_DOUBLE) x = v->u.real;
        else if (v->type == DB_INTEGER) x = (double)v->u.basic.integer;
        else if (bound && db_is_wide(v->type)) {
            x = db_to_double(v);
            result = 2;
        } else return 0;
        /* -0.0 equals 0.0: one code. The image's unsigned order is the
         * doubles' order (they are finite); its high half is the code. */
        if (x == 0.0) x = 0.0;
        memcpy(&bits, &x, sizeof(bits));
        bits = bits & ~(~0UL >> 1) ? ~bits : bits | ~(~0UL >> 1);
        *code = (long)(((bits >> 16) >> 16) & U32_MAX_VALUE) - (long)KEY_SIGN;
        return result;
    }
    case POSTING_TEXT:
        if (v->type != DB_TEXT || (bound && v->zone)) return 0;
        *code = hash_code(v->u.basic.text.data, db_text_key_size(v));
        return 1;
    case POSTING_BINARY:
        if (v->type != DB_BINARY) return 0;
        *code = hash_code(v->u.basic.text.data, v->u.basic.text.size);
        return 1;
    default:
        return 0;
    }
}

/* A code's 32-bit key word: unsigned order is the codes' order. */
static unsigned long code_key(long code)
{
    return ((unsigned long)code & U32_MAX_VALUE) ^ KEY_SIGN;
}

/* A stored value's key word. */
static unsigned long stored_key(int kind, const db_value_t *cell)
{
    long code;
    int exact;
    if (!posting_code(kind, cell, 0, &code, &exact)) code = CODE_MIN;
    return code_key(code);
}

/* Lexeme postings. A text index's column whose values a tsvector
 * expression makes (to_tsvector, setweight, strip: their text, which the
 * index's expression keeps, begins with one of them) holds tsvectors in
 * their text form: each is posted once under each lexeme's code, a hash
 * of its bytes as a TEXT value's. Key 0 is a row whose text is no
 * tsvector, which every search reads; a lexeme whose code would be it
 * takes key 1. A search reads the rows of a cover of its query, lexemes
 * one of which every match holds (db_tsquery_cover), and the WHERE
 * decides (db_disk_seek_text). */
#define LEXEME_NONE 0UL

static int tsvector_text(const char *text)
{
    static const char *const makers[] = {"to_tsvector", "setweight", "strip"};
    size_t i, k, n;
    while (*text == ' ' || *text == '(') text++;
    for (i = 0; i < sizeof(makers) / sizeof(makers[0]); i++) {
        n = strlen(makers[i]);
        for (k = 0; k < n && text[k] && (text[k] >= 'A' && text[k] <= 'Z' ? text[k] + 32 : text[k]) == makers[i][k];
             k++) {}
        if (k < n) continue;
        for (; text[k] == ' '; k++) {}
        if (text[k] == '(') return 1;
    }
    return 0;
}

static int lexeme_column(const db_table_t *table, size_t column)
{
    const db_column_t *col;
    const db_index_t *ix;
    const db_generated_t *g;
    size_t i;
    int text_index;
    col = (const db_column_t *)ds_vec_at((ds_vec_t *)&table->columns, column);
    if (col->type != DB_TEXT || col->collation || col->domain) return 0;
    text_index = 0;
    for (i = 0; i < ds_vec_size(&table->indexes) && !text_index; i++) {
        ix = *(db_index_t **)ds_vec_at((ds_vec_t *)&table->indexes, i);
        text_index = ix->count == 1 && ix->columns[0] == column && ix->options.method == DB_METHOD_GIN;
    }
    if (!text_index) return 0;
    for (i = 0; i < ds_vec_size(&table->generated); i++) {
        g = (const db_generated_t *)ds_vec_at((ds_vec_t *)&table->generated, i);
        if (g->column == column) return g->text && tsvector_text(g->text);
    }
    return 0;
}

static unsigned long lexeme_key(const char *lexeme, size_t size)
{
    unsigned long key;
    key = code_key(hash_code(lexeme, size));
    return key == LEXEME_NONE ? 1UL : key;
}

/* A posting column's key words for a stored cell, ascending, each once:
 * the value's one, or a tsvector's lexemes' (none for an empty one). */
struct key_values;

typedef struct cell_keys {
    db_t *db;
    unsigned long *keys, inline_keys[32];
    size_t count, room;
    int failed;
    struct key_values *track;      /* A writer's: the values the keys stand for. */
} cell_keys_t;

static void track_value(struct key_values *t, unsigned long key, const char *bytes, size_t size);

static void add_lexeme(void *user, const char *lexeme, size_t size)
{
    cell_keys_t *c;
    c = (cell_keys_t *)user;
    if (c->failed) return;
    if (c->count == c->room) {
        unsigned long *bigger;
        bigger = (unsigned long *)db_alloc(c->db, 2 * c->room * sizeof(*bigger));
        if (!bigger) {
            c->failed = 1;
            return;
        }
        memcpy(bigger, c->keys, c->count * sizeof(*bigger));
        if (c->keys != c->inline_keys) db_free(c->db, c->keys);
        c->keys = bigger;
        c->room *= 2;
    }
    c->keys[c->count++] = lexeme_key(lexeme, size);
    if (c->track) track_value(c->track, c->keys[c->count - 1], lexeme, size);
}

static int compare_key_words(const void *a, const void *b)
{
    unsigned long x, y;
    x = *(const unsigned long *)a;
    y = *(const unsigned long *)b;
    return (x > y) - (x < y);
}

/* DB_OK, or the allocation's failure (*c released). */
static db_status_t tracked_keys(db_t *db, int kind, const db_value_t *cell, cell_keys_t *c,
                                struct key_values *track)
{
    size_t i, n;
    int parsed;
    c->db = db;
    c->keys = c->inline_keys;
    c->room = sizeof(c->inline_keys) / sizeof(c->inline_keys[0]);
    c->count = 0;
    c->failed = 0;
    c->track = track;
    if (kind != POSTING_LEXEMES) {
        c->keys[c->count++] = stored_key(kind, cell);
        if (track && (kind == POSTING_TEXT || kind == POSTING_BINARY))
            track_value(track, c->keys[0], cell->u.basic.text.data,
                        kind == POSTING_TEXT ? db_text_key_size(cell) : cell->u.basic.text.size);
        return DB_OK;
    }
    parsed = cell->type == DB_TEXT ?
             db_tsvector_lexemes(db, cell->u.basic.text.data, cell->u.basic.text.size, add_lexeme, c) : 0;
    if (parsed < 0 || c->failed) {
        if (c->keys != c->inline_keys) db_free(db, c->keys);
        c->keys = c->inline_keys;
        return db_alloc_error(db);
    }
    if (!parsed) {
        c->count = 0;
        c->keys[c->count++] = LEXEME_NONE;
        return DB_OK;
    }
    qsort(c->keys, c->count, sizeof(*c->keys), compare_key_words);
    for (i = n = 0; i < c->count; i++)
        if (!n || c->keys[i] != c->keys[n - 1]) c->keys[n++] = c->keys[i];
    c->count = n;
    return DB_OK;
}

static db_status_t cell_keys(db_t *db, int kind, const db_value_t *cell, cell_keys_t *c)
{
    return tracked_keys(db, kind, cell, c, NULL);
}

/* ---- exact keys -------------------------------------------------------------
 *
 * A writer with posting lists tells, for each posting column, whether its
 * keys stand for one value each (LIST_EXACT_KEYS, the table's entry at
 * EXACT_KEY): INTEGER and DATE codes are their values; a TEXT, BYTEA or
 * lexeme column's hashes are when no two of its values share one, which
 * the writer sees keeping each key's first value (up to a budget), and a
 * lexeme column holds no row whose text is no tsvector. A search may then
 * count a key's postings rather than read their rows (db_disk_seek_text). */
#define EXACT_KEY (U32_MAX_VALUE - 1)

typedef struct key_values {
    db_t *db;
    unsigned long *keys;           /* Open addressing: key + 1, 0 free. */
    size_t *offsets, *sizes;
    char *bytes;
    size_t count, room, used, capacity, budget;
    int inexact;
} key_values_t;

static void key_values_free(key_values_t *t)
{
    db_free(t->db, t->keys);
    db_free(t->db, t->offsets);
    db_free(t->db, t->sizes);
    db_free(t->db, t->bytes);
    t->keys = NULL;
    t->offsets = t->sizes = NULL;
    t->bytes = NULL;
    t->count = t->room = t->used = t->capacity = 0;
}

static void give_up(key_values_t *t)
{
    t->inexact = 1;
    key_values_free(t);
}

static int key_values_grow(key_values_t *t)
{
    unsigned long *keys;
    size_t *offsets, *sizes, room, i, j;
    db_status_t saved;
    room = t->room ? t->room * 2 : 1024;
    if (room * (sizeof(*keys) + 2 * sizeof(size_t)) + t->capacity > t->budget) return 0;
    saved = t->db->allocation_error;
    keys = (unsigned long *)db_calloc(t->db, room, sizeof(*keys));
    offsets = (size_t *)db_alloc(t->db, room * sizeof(*offsets));
    sizes = (size_t *)db_alloc(t->db, room * sizeof(*sizes));
    if (!keys || !offsets || !sizes) {
        db_free(t->db, keys);
        db_free(t->db, offsets);
        db_free(t->db, sizes);
        t->db->allocation_error = saved;
        db_clear_error(t->db);
        return 0;
    }
    for (i = 0; i < t->room; i++) {
        if (!t->keys[i]) continue;
        for (j = (size_t)((t->keys[i] * 2654435761UL) & (room - 1)); keys[j]; j = (j + 1) & (room - 1)) {}
        keys[j] = t->keys[i];
        offsets[j] = t->offsets[i];
        sizes[j] = t->sizes[i];
    }
    db_free(t->db, t->keys);
    db_free(t->db, t->offsets);
    db_free(t->db, t->sizes);
    t->keys = keys;
    t->offsets = offsets;
    t->sizes = sizes;
    t->room = room;
    return 1;
}

static void track_value(struct key_values *t, unsigned long key, const char *bytes, size_t size)
{
    size_t j;
    if (!t || t->inexact) return;
    if ((t->count + 1) * 2 > t->room && !key_values_grow(t)) { give_up(t); return; }
    for (j = (size_t)(((key + 1) * 2654435761UL) & (t->room - 1)); t->keys[j]; j = (j + 1) & (t->room - 1))
        if (t->keys[j] == key + 1) {
            if (t->sizes[j] != size || (size && memcmp(t->bytes + t->offsets[j], bytes, size))) give_up(t);
            return;
        }
    if (t->used + size > t->capacity) {
        char *grown;
        size_t capacity;
        db_status_t saved;
        capacity = t->capacity ? t->capacity * 2 : 4096;
        while (capacity < t->used + size) capacity *= 2;
        if (capacity + t->room * (sizeof(unsigned long) + 2 * sizeof(size_t)) > t->budget) { give_up(t); return; }
        saved = t->db->allocation_error;
        grown = (char *)db_alloc(t->db, capacity);
        if (!grown) {
            t->db->allocation_error = saved;
            db_clear_error(t->db);
            give_up(t);
            return;
        }
        if (t->used) memcpy(grown, t->bytes, t->used);
        db_free(t->db, t->bytes);
        t->bytes = grown;
        t->capacity = capacity;
    }
    if (size) memcpy(t->bytes + t->used, bytes, size);
    t->keys[j] = key + 1;
    t->offsets[j] = t->used;
    t->sizes[j] = size;
    t->used += size;
    t->count++;
}

static void cell_keys_free(cell_keys_t *c)
{
    if (c->keys != c->inline_keys) db_free(c->db, c->keys);
    c->keys = c->inline_keys;
}

static int index_spaces(snapshot_stream_t *s, db_table_t *table, unsigned long rows,
                        int live, secondary_map_t *map)
{
    size_t i;
    unsigned long base;
    unsigned char selected[DB_MAX_COLUMNS], leading[DB_MAX_COLUMNS];
    db_index_t *ix;
    db_unique_t *u;
    int kind;
    map->count = 0;
    base = live ? 5 : 4;
    s->space += base + s->secondary_spaces;
    s->secondary_spaces = 0;
    if (s->space > U32_MAX_VALUE - (base - 1) || !db_isnap_reserve(s->index, s->space + base)) return 0;
    /* An empty table's columns have postings too, of no rows (no spaces):
     * the rows a paged writer adds then keep their keys in the tail's
     * codes, which secondary probes and UNIQUE checks read. */
    if (!db_isnap_secondary(s->index)) return 1;
    /* selected: a single-column key's column; leading: the first of a
     * composite one's (typed postings only). */
    memset(selected, 0, sizeof(selected));
    memset(leading, 0, sizeof(leading));
    for (i = 0; i < ds_vec_size(&table->indexes); i++) {
        ix = *(db_index_t **)ds_vec_at(&table->indexes, i);
        if (ix->count == 1 && ix->columns[0] < DB_MAX_COLUMNS) selected[ix->columns[0]] = 1;
        else if (ix->count > 1 && ix->columns[0] < DB_MAX_COLUMNS) leading[ix->columns[0]] = 1;
    }
    for (i = 0; i < ds_vec_size(&table->uniques); i++) {
        u = *(db_unique_t **)ds_vec_at(&table->uniques, i);
        if (u->count == 1 && !u->primary && !u->overlaps && u->columns[0] < DB_MAX_COLUMNS)
            selected[u->columns[0]] = 1;
        else if (u->count > 1 && !u->overlaps && u->columns[0] < DB_MAX_COLUMNS) leading[u->columns[0]] = 1;
    }
    for (i = 0; i < ds_vec_size(&table->columns); i++) {
        if ((!selected[i] && !leading[i]) || i == table->primary) continue;
        kind = posting_kind((db_column_t *)ds_vec_at(&table->columns, i), 1);
        if (kind != POSTING_NONE && (kind != POSTING_INTEGER || !selected[i])) {
            /* A writer's index takes typed postings at the first table
             * that has such a column (or an INTEGER leading a composite
             * key): the tables before have the same columns either way,
             * and an image without one stays readable by readers that
             * predate typed postings. */
            db_isnap_need_typed(s->index);
            if (!db_isnap_typed(s->index)) kind = POSTING_NONE;
        }
        if (kind == POSTING_TEXT && lexeme_column(table, i)) {
            /* The same for lexeme postings, at a text index's column. */
            db_isnap_need_lexemes(s->index);
            if (db_isnap_lexemes(s->index)) kind = POSTING_LEXEMES;
        }
        if (kind == POSTING_NONE) continue;
        map->kinds[map->count] = (unsigned char)kind;
        map->columns[map->count++] = (unsigned char)i;
    }
    if (!db_postings_layout(&map->layout, s->space + base, rows, map->count)) return 0;
    s->secondary_spaces = map->count * map->layout.stride;
    return db_isnap_reserve(s->index, s->space + base + s->secondary_spaces);
}

/* Rows of equal encoded size with consecutive IDs and (if present)
 * consecutive keys share two bookmarks. Store the start under the last
 * key, so lower_bound finds the covering run even for a sparse keyspace.
 * Never cross a block boundary. Only one unfinished run is buffered. */
/* A posting as a writer with posting lists keeps it until its table's rows
 * are written: its tree key (namespace above, suffix below), the row's
 * place in the stream, its primary key, its ID above its slot. */
typedef struct posting_record {
    unsigned long key, position, primary, id_slot;
} posting_record_t;

/* The postings of a table being written as lists: sorted runs of the
 * memory buffer, past the first spilled to temporary files. */
typedef struct posting_buffer {
    posting_record_t *records;
    size_t count, room;
    FILE **runs;
    size_t run_count, run_room;
} posting_buffer_t;

typedef struct index_builder {
    unsigned long block[6], run[6], meta[6], last_key;
    int sparse;
    secondary_map_t secondary;
    posting_buffer_t postings;
    struct key_values *values;     /* Per posting column, with lists (exact keys). */
    /* 64-bit keys: runs keep to one high half, a group whose namespaces
     * (forward and reverse) the directory names; the last one used. */
    int key64;
    unsigned long groups, group_hi, group[2];
    int group_known;
} index_builder_t;

static int lexeme_postings(const secondary_map_t *map);

static void start_index(snapshot_stream_t *s, db_table_t *table, unsigned long rows,
                        int sparse, index_builder_t *b)
{
    size_t room;
    memset(b, 0, sizeof(*b));
    b->sparse = sparse;
    b->key64 = key64_output(s, table);
    if (s->status != DB_OK) return;
    if (!index_spaces(s, table, rows, s->append_store != NULL || s->rebuilding, &b->secondary)) {
        s->status = db_fail(s->db, DB_LIMIT, 0, "indexed namespace limit exceeded");
        return;
    }
    if (!b->secondary.count || !db_isnap_lists(s->index)) return;
    {
        /* The values of hash-keyed columns, within an eighth of the memory
         * left among them, for exact keys. */
        size_t i;
        db_status_t saved;
        saved = s->db->allocation_error;
        b->values = (key_values_t *)db_calloc(s->db, b->secondary.count, sizeof(key_values_t));
        if (!b->values) {
            s->db->allocation_error = saved;
            db_clear_error(s->db);
        }
        for (i = 0; b->values && i < b->secondary.count; i++) {
            b->values[i].db = s->db;
            b->values[i].budget = db_memory_room(s->db) / 8 / b->secondary.count;
        }
    }
    if (!rows) return;
    /* Posting lists: a buffer of a quarter of the memory left (at most a
     * million postings), sorted runs spilled past it. Without one each
     * posting is an entry of its own, as lists allow. */
    room = db_memory_room(s->db) / 4 / sizeof(posting_record_t);
    if (room > 1048576) room = 1048576;
    if (room > (size_t)rows * b->secondary.count && !lexeme_postings(&b->secondary))
        room = (size_t)rows * b->secondary.count;
    if (room < 64) return;
    {
        db_status_t saved;
        saved = s->db->allocation_error;
        b->postings.records = (posting_record_t *)db_alloc(s->db, room * sizeof(posting_record_t));
        if (!b->postings.records) {
            s->db->allocation_error = saved;
            db_clear_error(s->db);
            return;
        }
    }
    b->postings.room = room;
}

static int compare_posting_records(const void *a, const void *b)
{
    unsigned long x, y;
    x = ((const posting_record_t *)a)->key;
    y = ((const posting_record_t *)b)->key;
    return (x > y) - (x < y);
}

static void free_postings(posting_buffer_t *p, db_t *db)
{
    size_t i;
    for (i = 0; i < p->run_count; i++) fclose(p->runs[i]);
    db_free(db, p->runs);
    db_free(db, p->records);
    memset(p, 0, sizeof(*p));
}

/* The buffer, sorted, as a run in a temporary file. */
static db_status_t spill_postings(snapshot_stream_t *s, posting_buffer_t *p)
{
    FILE *f;
    if (p->run_count == p->run_room) {
        FILE **grown;
        grown = (FILE **)db_alloc(s->db, (p->run_room * 2 + 8) * sizeof(*grown));
        if (!grown) return db_alloc_error(s->db);
        if (p->run_count) memcpy(grown, p->runs, p->run_count * sizeof(*grown));
        db_free(s->db, p->runs);
        p->runs = grown;
        p->run_room = p->run_room * 2 + 8;
    }
    qsort(p->records, p->count, sizeof(*p->records), compare_posting_records);
    f = tmpfile();
    if (!f) return db_fail(s->db, DB_IO, 0, "a temporary file for postings could not be made");
    if (fwrite(p->records, sizeof(*p->records), p->count, f) != p->count || fflush(f) || fseek(f, 0L, SEEK_SET)) {
        fclose(f);
        return db_fail(s->db, DB_IO, 0, "postings could not be written to a temporary file");
    }
    p->runs[p->run_count++] = f;
    p->count = 0;
    return DB_OK;
}

static void write_postings(snapshot_stream_t *s, index_builder_t *b, const db_value_t *row,
                           unsigned long id, unsigned long at, unsigned long primary, size_t start)
{
    unsigned long v[6], space, key;
    size_t i;
    const db_value_t *cell;
    posting_buffer_t *p;
    index_position(v, start);
    v[2] = id;
    v[3] = at;
    v[4] = primary;
    v[5] = 0;
    p = &b->postings;
    for (i = 0; i < b->secondary.count; i++) {
        cell_keys_t keys;
        size_t k;
        cell = row + b->secondary.columns[i];
        if (cell->type == DB_NULL) continue;
        s->status = tracked_keys(s->db, b->secondary.kinds[i], cell, &keys, b->values ? &b->values[i] : NULL);
        if (s->status == DB_OK && b->values && b->secondary.kinds[i] == POSTING_LEXEMES && keys.count &&
            keys.keys[0] == LEXEME_NONE)
            give_up(&b->values[i]);
        for (k = 0; s->status == DB_OK && k < keys.count; k++) {
            db_posting_key(&b->secondary.layout, i, keys.keys[k], at, &space, &key);
            if (!p->room) {
                b->meta[5]++;
                s->status = db_isnap_put(s->index, space, key, v);
                continue;
            }
            /* With lists: kept, the buffer a sorted run when it is full. */
            if (p->count == p->room) s->status = spill_postings(s, p);
            if (s->status != DB_OK) break;
            p->records[p->count].key = ((space << 16) << 16) | key;
            p->records[p->count].position = (unsigned long)start;
            p->records[p->count].primary = primary;
            p->records[p->count++].id_slot = ((id << 16) << 16) | at;
        }
        cell_keys_free(&keys);
        if (s->status != DB_OK) return;
    }
}

/* ---- posting lists --------------------------------------------------------
 *
 * A writer with posting lists (db_isnap_lists) keeps a table's postings
 * and writes them sorted once its rows are written: a key of one posting
 * in a stripe as one entry, as before; a key of more as entries of up to
 * LIST_POSTINGS each, at their first posting's place, whose words name a
 * list on the index's list pages (db_isnap_list_write): its page, offset,
 * number of postings and bytes, its last slot, and LIST_MARK with flags
 * above it. The list holds each posting's slot, place, ID and primary
 * key as varints, the first's whole and then each one's difference from
 * the one before, as the flags allow: LIST_SLOT_IDS when every ID is its
 * slot plus one (no IDs), LIST_SLOT_KEYS when the primary keys step as
 * the slots do and LIST_SAME_KEYS when they are all the first's (none
 * past the first, as for a table without one). The table's meta word 5
 * counts the entries, not the postings. */
#define LIST_MARK 1UL
#define LIST_SLOT_IDS 1UL
#define LIST_SLOT_KEYS 2UL
#define LIST_SAME_KEYS 4UL
#define LIST_POSTINGS 4096

/* What reading a row costs, in a WHERE instruction's: by its posting
 * (DB_SEEK_ROW_COST), and in a scan (DB_SCAN_ROW_COST). A seek whose
 * postings are more rows than a scan would read for the same scans
 * instead (seek_limit). */
#ifndef DB_SEEK_ROW_COST
#define DB_SEEK_ROW_COST 24
#endif
#ifndef DB_SCAN_ROW_COST
#define DB_SCAN_ROW_COST 6
#endif

static size_t put_varint(unsigned char *out, unsigned long v)
{
    size_t n;
    for (n = 0; v >= 128; n++) {
        out[n] = (unsigned char)(v | 128);
        v >>= 7;
    }
    out[n++] = (unsigned char)v;
    return n;
}

/* A difference modulo 2^64, small when it is small either way. */
static unsigned long zigzag(unsigned long delta)
{
    return (delta & KEY64_SIGN) ? ~(delta << 1) : delta << 1;
}

static unsigned long unzigzag(unsigned long v)
{
    return (v & 1) ? ~(v >> 1) : v >> 1;
}

static unsigned long record_id(const posting_record_t *r)
{
    return (r->id_slot >> 16) >> 16;
}

static unsigned long record_slot(const posting_record_t *r)
{
    return r->id_slot & U32_MAX_VALUE;
}

/* Up to LIST_POSTINGS of one key's postings in a stripe, in slot order:
 * an entry of one, or a list and its entry. */
static void emit_postings(snapshot_stream_t *s, index_builder_t *b, const posting_record_t *r, size_t n)
{
    unsigned char bytes[1024];
    unsigned long v[6], flags, page, offset, at_page, at_offset, total;
    size_t i, used;
    int started;
    bytes[0] = 0;
    b->meta[5]++;
    if (n == 1) {
        index_position(v, (size_t)r->position);
        v[2] = record_id(r);
        v[3] = record_slot(r);
        v[4] = r->primary;
        v[5] = 0;
        s->status = db_isnap_put(s->index, (r->key >> 16) >> 16, r->key & U32_MAX_VALUE, v);
        return;
    }
    flags = LIST_SLOT_IDS | LIST_SLOT_KEYS | LIST_SAME_KEYS;
    for (i = 0; i < n; i++) {
        if (record_id(&r[i]) != record_slot(&r[i]) + 1) flags &= ~LIST_SLOT_IDS;
        if (i && r[i].primary - r[i - 1].primary != record_slot(&r[i]) - record_slot(&r[i - 1]))
            flags &= ~LIST_SLOT_KEYS;
        if (r[i].primary != r->primary) flags &= ~LIST_SAME_KEYS;
    }
    if (flags & LIST_SLOT_KEYS) flags &= ~LIST_SAME_KEYS;
    used = 0;
    total = 0;
    started = 0;
    page = offset = 0;
    for (i = 0; i < n; i++) {
        if (sizeof(bytes) - used < 48) {
            s->status = db_isnap_list_write(s->index, bytes, used, &at_page, &at_offset);
            if (s->status != DB_OK) return;
            if (!started) { page = at_page; offset = at_offset; started = 1; }
            total += used;
            used = 0;
        }
        if (!i) {
            used += put_varint(bytes + used, record_slot(r));
            used += put_varint(bytes + used, r->position);
            if (!(flags & LIST_SLOT_IDS)) used += put_varint(bytes + used, record_id(r));
            used += put_varint(bytes + used, r->primary);
            continue;
        }
        used += put_varint(bytes + used, record_slot(&r[i]) - record_slot(&r[i - 1]));
        used += put_varint(bytes + used, r[i].position - r[i - 1].position);
        if (!(flags & LIST_SLOT_IDS)) used += put_varint(bytes + used, record_id(&r[i]) - record_id(&r[i - 1]));
        if (!(flags & (LIST_SLOT_KEYS | LIST_SAME_KEYS)))
            used += put_varint(bytes + used, zigzag(r[i].primary - r[i - 1].primary));
    }
    s->status = db_isnap_list_write(s->index, bytes, used, &at_page, &at_offset);
    if (s->status != DB_OK) return;
    if (!started) { page = at_page; offset = at_offset; }
    total += used;
    v[0] = page;
    v[1] = offset;
    v[2] = n;
    v[3] = total;
    v[4] = record_slot(&r[n - 1]);
    v[5] = LIST_MARK | (flags << 8);
    s->status = db_isnap_put(s->index, (r->key >> 16) >> 16, r->key & U32_MAX_VALUE, v);
}

/* Sorted postings: each key's in a stripe, the same tree key above the
 * stripe's slot bits (mask), in entries of up to LIST_POSTINGS. */
static void emit_sorted(snapshot_stream_t *s, index_builder_t *b, const posting_record_t *r, size_t n)
{
    unsigned long mask;
    size_t i, j;
    mask = b->secondary.layout.width - 1;
    for (i = 0; i < n && s->status == DB_OK; i = j) {
        for (j = i + 1; j < n && j - i < LIST_POSTINGS && (r[j].key & ~mask) == (r[i].key & ~mask); j++) {}
        emit_postings(s, b, r + i, j - i);
    }
}

/* The next record of each run, for the merge: a few at a time. */
typedef struct run_reader {
    FILE *file;
    posting_record_t records[64];
    size_t at, count;
} run_reader_t;

static int run_fill(run_reader_t *r)
{
    r->count = fread(r->records, sizeof(*r->records), sizeof(r->records) / sizeof(r->records[0]), r->file);
    r->at = 0;
    return r->count != 0;
}

/* The runs merged in key order into the buffer's records, a key's group
 * (up to LIST_POSTINGS) at a time. */
static void merge_runs(snapshot_stream_t *s, index_builder_t *b)
{
    posting_buffer_t *p;
    run_reader_t *readers;
    size_t i, live, best, group;
    unsigned long mask;
    p = &b->postings;
    mask = b->secondary.layout.width - 1;
    readers = (run_reader_t *)db_alloc(s->db, p->run_count * sizeof(*readers));
    if (!readers) { s->status = db_alloc_error(s->db); return; }
    live = 0;
    for (i = 0; i < p->run_count; i++) {
        readers[i].file = p->runs[i];
        if (run_fill(&readers[i])) live++;
        else if (ferror(p->runs[i])) s->status = db_fail(s->db, DB_IO, 0, "postings could not be read back");
    }
    group = 0;
    while (live && s->status == DB_OK) {
        best = p->run_count;
        for (i = 0; i < p->run_count; i++)
            if (readers[i].count && (best == p->run_count ||
                readers[i].records[readers[i].at].key < readers[best].records[readers[best].at].key))
                best = i;
        if (group && (group == LIST_POSTINGS || group == p->room ||
            (p->records[0].key & ~mask) != (readers[best].records[readers[best].at].key & ~mask))) {
            emit_postings(s, b, p->records, group);
            group = 0;
            if (s->status != DB_OK) break;
        }
        p->records[group++] = readers[best].records[readers[best].at++];
        if (readers[best].at == readers[best].count && !run_fill(&readers[best])) {
            if (ferror(readers[best].file)) s->status = db_fail(s->db, DB_IO, 0, "postings could not be read back");
            live--;
        }
    }
    if (group && s->status == DB_OK) emit_postings(s, b, p->records, group);
    db_free(s->db, readers);
}

/* A table's postings once its rows are written: sorted, from the runs
 * when the buffer spilled, then written; an indexed table's exact keys. */
static void flush_postings(snapshot_stream_t *s, index_builder_t *b, int indexed)
{
    posting_buffer_t *p;
    size_t i;
    p = &b->postings;
    if (indexed && s->status == DB_OK && b->secondary.count && db_isnap_lists(s->index)) {
        unsigned long v[6];
        memset(v, 0, sizeof(v));
        for (i = 0; i < b->secondary.count && i < 64; i++) {
            int kind;
            kind = b->secondary.kinds[i];
            if (kind == POSTING_INTEGER || kind == POSTING_DATE ||
                ((kind == POSTING_TEXT || kind == POSTING_BINARY || kind == POSTING_LEXEMES) &&
                 b->values && !b->values[i].inexact))
                v[i / 32] |= 1UL << (i % 32);
        }
        s->status = db_isnap_put(s->index, s->space + 1, EXACT_KEY, v);
    }
    for (i = 0; b->values && i < b->secondary.count; i++) key_values_free(&b->values[i]);
    db_free(s->db, b->values);
    b->values = NULL;
    if (!p->room) return;
    if (s->status == DB_OK && !p->run_count) {
        qsort(p->records, p->count, sizeof(*p->records), compare_posting_records);
        emit_sorted(s, b, p->records, p->count);
    } else if (s->status == DB_OK) {
        if (p->count) s->status = spill_postings(s, p);
        if (s->status == DB_OK) merge_runs(s, b);
    }
    if (s->status == DB_OK) s->status = db_isnap_list_close(s->index);
    else (void)db_isnap_list_close(s->index);
    free_postings(p, s->db);
}

/* A 64-bit key's group: the directory, keyed by the key's high half in
 * the table's key namespaces (3 forward, 4 reverse, complemented), names
 * a namespace for each direction where the group's runs sit under the
 * low half. Groups take namespaces from the top down as rows meet them. */
static void key64_group(snapshot_stream_t *s, index_builder_t *b, unsigned long hi)
{
    unsigned long w[6], found;
    db_status_t status;
    if (b->group_known && b->group_hi == hi) return;
    status = db_isnap_advance(s->index, s->space + 3, hi, &found, w, NULL);
    if (status == DB_OK && found == hi) {
        b->group[0] = w[0];
        b->group[1] = w[1];
    } else if (status == DB_OK || status == DB_DONE) {
        status = db_isnap_subspace(s->index, &b->group[0]);
        if (status == DB_OK) status = db_isnap_subspace(s->index, &b->group[1]);
        memset(w, 0, sizeof(w));
        w[0] = b->group[0];
        w[1] = b->group[1];
        w[2] = hi;
        if (status == DB_OK) status = db_isnap_put(s->index, s->space + 3, hi, w);
        if (status == DB_OK && (s->append_store || s->rebuilding))
            status = db_isnap_put(s->index, s->space + 4, U32_MAX_VALUE - hi, w);
        if (status == DB_OK) b->groups++;
    }
    s->status = status;
    b->group_known = status == DB_OK;
    b->group_hi = hi;
}

/* The number of 64-bit key groups, past the block summaries. */
static void finish_groups(snapshot_stream_t *s, index_builder_t *b)
{
    unsigned long w[6];
    memset(w, 0, sizeof(w));
    w[0] = b->groups;
    s->status = db_isnap_put(s->index, s->space + 1, U32_MAX_VALUE, w);
}

static void finish_run(snapshot_stream_t *s, db_table_t *table, index_builder_t *b)
{
    s->status = db_isnap_put(s->index, s->space + 2, b->meta[2], b->run);
    if (s->status == DB_OK && b->key64) {
        unsigned long reverse[6];
        key64_group(s, b, (b->last_key >> 16) >> 16);
        if (s->status == DB_OK)
            s->status = db_isnap_put(s->index, b->group[0], b->last_key & U32_MAX_VALUE, b->run);
        if (s->status == DB_OK && (s->append_store || s->rebuilding)) {
            memcpy(reverse, b->run, sizeof(reverse));
            reverse[4] = b->last_key;
            s->status = db_isnap_put(s->index, b->group[1], U32_MAX_VALUE - (b->run[4] & U32_MAX_VALUE), reverse);
        }
        if (s->status == DB_OK && b->sparse)
            s->status = db_isnap_put(s->index, s->space, 2 + b->run[3] + (b->meta[2] - b->run[2]), b->run);
        b->meta[0]++;
        return;
    }
    if (s->status == DB_OK && table->primary != DB_NONE)
        s->status = db_isnap_put(s->index, s->space + 3, b->last_key, b->run);
    /* DSA exposes lower_bound. Complementing the first key gives a
     * predecessor search as well. Word 4 stores the run's upper end. */
    if (s->status == DB_OK && (s->append_store || s->rebuilding) && table->primary != DB_NONE) {
        unsigned long reverse[6];
        memcpy(reverse, b->run, sizeof(reverse));
        reverse[4] = b->last_key;
        s->status = db_isnap_put(s->index, s->space + 4, U32_MAX_VALUE - b->run[4], reverse);
    }
    /* WAL edits name physical slots. Dense IDs are slot + 1. For
     * sparse IDs keep the inverse run directory in the live tree. */
    if (s->status == DB_OK && b->sparse)
        s->status = db_isnap_put(s->index, s->space, 2 + b->run[3] + (b->meta[2] - b->run[2]), b->run);
    b->meta[0]++;
}

static void write_index_entry(snapshot_stream_t *s, db_table_t *table,
                              index_builder_t *b, unsigned long id, const db_value_t *row,
                              unsigned long at, size_t start, int last)
{
    unsigned long key, stride;
    key = build_key(s, table, row);
    if (b->secondary.count) {
        write_postings(s, b, row, id, at, key, start);
        if (s->status != DB_OK) return;
    }
    stride = (s->total - start <= U32_MAX_VALUE) ? (unsigned long)(s->total - start) : 0;
    if (!at) {
        b->meta[1] = id;
        b->meta[3] = b->meta[4] = key;
    }
    if (at % DISK_RANGE_ROWS == 0) {
        index_position(b->block, start);
        b->block[2] = id;
        b->block[4] = b->block[5] = key;
    }
    if (at % DISK_RANGE_ROWS == 0 || !stride || stride != b->run[5] ||
        b->meta[2] + 1 != id || (table->primary != DB_NONE && b->last_key + 1 != key) ||
        (b->key64 && ((b->last_key ^ key) >> 16) >> 16)) {
        if (at % DISK_RANGE_ROWS != 0) finish_run(s, table, b);
        if (s->status != DB_OK) return;
        index_position(b->run, start);
        b->run[2] = id;
        b->run[3] = at;
        b->run[4] = key;
        b->run[5] = stride;
    }
    b->block[3] = b->meta[2] = id;
    b->last_key = key;
    if (key < b->block[4]) b->block[4] = key;
    if (key > b->block[5]) b->block[5] = key;
    if (key < b->meta[3]) b->meta[3] = key;
    if (key > b->meta[4]) b->meta[4] = key;
    if (last || (at + 1) % DISK_RANGE_ROWS == 0) {
        finish_run(s, table, b);
        if (s->status == DB_OK)
            s->status = db_isnap_put(s->index, s->space + 1, at / DISK_RANGE_ROWS, b->block);
    }
}

static unsigned long write_paged_rows(snapshot_stream_t *s, db_table_t *table, size_t live,
                                       int explicit_ids, index_builder_t *builder);

/* Whether a later change of the transaction changes or renames columns of
 * the table creation made: folded into its record, which then has the
 * columns as they end (folded). */
static int columns_changed_after(db_t *db, const db_change_t *creation)
{
    const db_change_t *entry;
    size_t i;
    int after;
    after = 0;
    for (i = 0; i < ds_vec_size(&db->journal); i++) {
        entry = (const db_change_t *)ds_vec_at(&db->journal, i);
        if (entry == creation) after = 1;
        else if (after && entry->table == creation->table &&
                 (db_column_edit(entry->kind) || (entry->kind == ST_RENAME_COLUMN && entry->first != DB_NONE)))
            return 1;
    }
    return 0;
}

static void write_table(snapshot_stream_t *s, db_table_t *table, size_t slots, int full_image,
                        db_change_t *creation)
{
    size_t i, width, live, checks, uniques, foreigns, expressions;
    db_column_t *col;
    db_unique_t *u;
    db_foreign_key_t *fk;
    db_check_t *check;
    int explicit_ids, packed, unindexed, extras, original_names;
    unsigned long descriptor[6], at;
    index_builder_t builder;
    size_t start;
    if (table->view_text) { write_view(s, table); return; }
    if (table->sequence) { write_sequence(s, table, creation ? creation->name : table->name); return; }
    width = ds_vec_size(&table->columns);
    /* A snapshot has only final metadata. A journal CREATE predates
     * constraints added by their own records, possibly also rows that
     * conflicted before they were installed and tables or keys that did
     * not yet exist at CREATE time. */
    checks = 0;
    for (i = 0; i < ds_vec_size(&table->checks); i++) {
        check = (db_check_t *)ds_vec_at(&table->checks, i);
        if (!creation || !check->separate_wal) checks++;
    }
    uniques = 0;
    for (i = 0; i < ds_vec_size(&table->uniques); i++) {
        u = *(db_unique_t **)ds_vec_at(&table->uniques, i);
        if (!creation || !u->separate_wal) uniques++;
    }
    foreigns = 0;
    for (i = 0; i < ds_vec_size(&table->foreign_keys); i++) {
        fk = *(db_foreign_key_t **)ds_vec_at(&table->foreign_keys, i);
        if (!creation || !fk->separate_wal) foreigns++;
    }
    expressions = 0;
    for (i = 0; i < width; i++)
        if (db_expression_default((db_column_t *)ds_vec_at(&table->columns, i))) expressions++;
    extras = checks || uniques || table->identity ||
             ds_vec_size(&table->generated) || expressions || foreigns ||
             ds_vec_size(&table->indexes) || table->primary_name || table->period_name ||
             collated_columns(table);
    live = slots ? slots - table->holes : 0;
    if (table->disk) {
        if (!s->db->writer || !s->index || !full_image || creation) {
            s->status = db_fail(s->db, DB_STATE, 0, "cannot serialize a paged table in this mode");
            return;
        }
        live = db_disk_count(table);
    }
    explicit_ids = full_image && table->last_id != live;
    write_name(s, creation ? creation->name : table->name);
    write_byte(s, (int)width | (explicit_ids ? 128 : 0));
    original_names = creation && !columns_changed_after(s->db, creation);
    for (i = 0; i < width; i++) {
        col = (db_column_t *)ds_vec_at(&table->columns, i);
        /* Names of original columns are kept at CREATE, which RENAME COLUMN
         * records follow; a fresh table's expression indexes can append
         * hidden columns before any rows. Column changes folded into it
         * leave the columns as they end. */
        write_name(s, original_names && i < ds_vec_size(&creation->items) ?
                   *(char **)ds_vec_at(&creation->items, i) : col->name);
        write_byte(s, col->type | (col->domain ? COLUMN_DOMAIN : 0));
        write_byte(s, col->not_null | (col->primary << 1) | character_flags(col) |
                   (col->smallint ? COLUMN_SMALLINT : 0) | default_flags(col) |
                   (!i && extras ? COLUMN_CHECKS : 0));
        if (db_base_type(col->type) == DB_DECIMAL || db_is_any_interval(db_base_type(col->type))) {
            write_byte(s,col->precision); write_byte(s,col->scale);
        } else if (db_zoneless(db_base_type(col->type)) == DB_TIME ||
                   db_zoneless(db_base_type(col->type)) == DB_TIMESTAMP) write_byte(s,col->precision);
        if (col->pg_type) write_byte(s, col->pg_type);
        else if (col->char_limit)
            write_u32(s, col->char_limit > 0 ? (size_t)col->char_limit : 0);
        if (db_is_collection(col->type)) write_u32(s, (size_t)col->cardinality);
        if (col->domain) { write_name(s, col->domain); write_byte(s, col->domain_default); }
        if (db_sequence_default(col)) write_name(s, col->sequence);
    }
    for (i = 0; i < width; i++) {
        col = (db_column_t *)ds_vec_at(&table->columns, i);
        if (col->has_default && !col->clock_default) write_cell(s, col, &col->default_value);
    }
    if (extras) {
        size_t j;
        write_u32(s, checks | (uniques << 16) |
                     (table->identity ? 1UL << 24 : 0) |
                     (ds_vec_size(&table->generated) || expressions ? 1UL << 25 : 0) |
                     (foreigns ? 1UL << 26 : 0) |
                     (ds_vec_size(&table->indexes) ? 1UL << 27 : 0) | (table->primary_name ? 1UL << 28 : 0) |
                     (table->period_name ? 1UL << 29 : 0) | (collated_columns(table) ? 1UL << 30 : 0) |
                     (tuned_indexes(table) ? 1UL << 31 : 0));
        for (i = 0; i < ds_vec_size(&table->checks); i++) {
            check = (db_check_t *)ds_vec_at(&table->checks, i);
            if (creation && check->separate_wal) continue;
            write_name(s, check->name);
            write_u32(s, strlen(check->text));
            write_bytes(s, check->text, strlen(check->text));
        }
        for (i = 0; i < ds_vec_size(&table->uniques); i++) {
            u = *(db_unique_t **)ds_vec_at(&table->uniques, i);
            if (creation && u->separate_wal) continue;
            write_name(s, u->name);
            write_byte(s, unique_flags(u));
            write_byte(s, (int)u->count);
            for (j = 0; j < u->count; j++) write_byte(s, (int)u->columns[j]);
            write_include(s, u);
            write_exclusion(s, u);
        }
        if (table->identity) {
            write_byte(s, (int)table->identity_column);
            write_byte(s, table->identity_always);
            write_sequence_state(s, table->identity);
        }
        if (ds_vec_size(&table->generated) || expressions) {
            db_generated_t *g;
            write_byte(s, (int)(ds_vec_size(&table->generated) + expressions));
            for (i = 0; i < ds_vec_size(&table->generated); i++) {
                g = (db_generated_t *)ds_vec_at(&table->generated, i);
                write_byte(s, (int)g->column);
                write_u32(s, strlen(g->text));
                write_bytes(s, g->text, strlen(g->text));
            }
            /* Then the expression defaults' texts, bit 7 on the column. */
            for (i = 0; i < width; i++) {
                col = (db_column_t *)ds_vec_at(&table->columns, i);
                if (!db_expression_default(col)) continue;
                write_byte(s, (int)i | 128);
                write_u32(s, strlen(col->sequence));
                write_bytes(s, col->sequence, strlen(col->sequence));
            }
        }
        if (foreigns) {
            write_byte(s, (int)foreigns);
            for (i = 0; i < ds_vec_size(&table->foreign_keys); i++) {
                size_t positions[DB_MAX_COLUMNS];
                fk = *(db_foreign_key_t **)ds_vec_at(&table->foreign_keys, i);
                if (creation && fk->separate_wal) continue;
                parent_columns_at(s, fk, creation, positions);
                write_name(s, fk->name);
                write_name(s, parent_name_at(s, table, fk, creation));
                write_byte(s, (int)fk->count);
                for (j = 0; j < fk->count; j++) write_byte(s, (int)fk->columns[j]);
                for (j = 0; j < fk->count; j++) write_byte(s, (int)positions[j]);
                write_actions(s, fk);
            }
        }
        if (ds_vec_size(&table->indexes)) {
            db_index_t *ix;
            write_byte(s, (int)ds_vec_size(&table->indexes));
            for (i = 0; i < ds_vec_size(&table->indexes); i++) {
                ix = *(db_index_t **)ds_vec_at(&table->indexes, i);
                write_name(s, ix->name);
                write_byte(s, (int)ix->count);
                for (j = 0; j < ix->count; j++) write_byte(s, (int)ix->columns[j]);
            }
        }
        if (table->primary_name) write_name(s, table->primary_name);
        if (table->period_name) {
            write_name(s, table->period_name);
            write_byte(s, (int)table->period_start);
            write_byte(s, (int)table->period_end);
        }
        if (collated_columns(table)) {
            /* Bit 30: the collated columns, each with its collation. */
            write_byte(s, (int)collated_columns(table));
            for (i = 0; i < width; i++) {
                col = (db_column_t *)ds_vec_at(&table->columns, i);
                /* A range's is its type's, not written. */
                if (!db_collation_visible(col->collation)) continue;
                write_byte(s, (int)i);
                write_byte(s, col->collation);
            }
        }
        if (tuned_indexes(table)) {
            /* Bit 31: each index's structures, in the order of bit 27's,
             * then the graphs the options say follow. */
            db_index_t *ix;
            for (i = 0; i < ds_vec_size(&table->indexes); i++) {
                ix = *(db_index_t **)ds_vec_at(&table->indexes, i);
                write_index_options(s, &ix->options, keeps_graph(s, table, ix, full_image, creation));
            }
            for (i = 0; i < ds_vec_size(&table->indexes) && s->status == DB_OK; i++) {
                ix = *(db_index_t **)ds_vec_at(&table->indexes, i);
                if (keeps_graph(s, table, ix, full_image, creation))
                    s->status = db_hnsw_save(s->db, table, ix, slots, emit_bytes, s);
            }
        }
    }
    write_u32(s, live);
    if (explicit_ids) write_u32(s, table->last_id);
    packed = s->index && indexed_table(s, table);
    unindexed = packed && !wide_keys_fit(s, table, slots);
    at = 0;
    if (packed) {
        index_position(descriptor, s->total);
        start_index(s, table, (unsigned long)live, explicit_ids && s->append_store, &builder);
    }
    if (table->disk) {
        at = write_paged_rows(s, table, live, explicit_ids, packed && !unindexed ? &builder : NULL);
        slots = 0;
    }
    for (i = 0; i < slots && s->status == DB_OK; i++) {
        const db_value_t *row;
        row = db_row_peek(s->db, table, db_slot(table, i), &s->held);
        if (s->db->row_fault != DB_OK) s->status = db_row_fault_check(s->db);
        if (row != NULL && s->status == DB_OK) {
            start = s->total;
            if (explicit_ids) write_u32(s, db_slot(table, i)->id);
            write_row(s, table, row);
            if (packed && !unindexed && s->status == DB_OK) {
                write_index_entry(s, table, &builder, db_slot(table, i)->id, row, at, start, at + 1 == live);
                at++;
            }
        }
    }
    db_row_holder_release(s->db, &s->held);
    if (packed) flush_postings(s, &builder, !unindexed);
    if (packed && unindexed && s->status == DB_OK) {
        descriptor[0] = descriptor[1] = descriptor[2] = descriptor[3] = UNINDEXED;
        descriptor[4] = live;
        descriptor[5] = table->last_id;
        s->status = db_isnap_put(s->index, s->space, 0, descriptor);
    } else if (packed && s->status == DB_OK) {
        index_position(descriptor + 2, s->total);
        descriptor[4] = at;
        descriptor[5] = table->last_id;
        s->status = db_isnap_put(s->index, s->space, 0, descriptor);
        if (s->status == DB_OK) s->status = db_isnap_put(s->index, s->space, 1, builder.meta);
        if (s->status == DB_OK && builder.key64) finish_groups(s, &builder);
    }
}

/* Catalog entries a snapshot or the live store keeps: temporary tables
 * belong to the connection. */
static size_t persistent_tables(db_t *db)
{
    size_t cursor, n;
    const void *key;
    void *value;
    cursor = n = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &value)) n += !(*(db_table_t **)value)->temporary;
    return n;
}

db_status_t db_snapshot_encode(db_t *db, ds_page_store_t *store)
{
    return db_snapshot_layout(db, store, NULL, NULL);
}

/* A dry pass counts payload bytes using the exact same encoders. */
db_status_t db_snapshot_layout(db_t *db, ds_page_store_t *store, db_isnap_t *index,
                               unsigned long *pages)
{
    snapshot_stream_t s;
    ds_status_t rc;
    size_t cursor;
    const void *key;
    void *value;
    memset(&s, 0, sizeof(s)); s.db = db; s.magic = "DSDB";
    s.measure = pages != NULL;
    s.index = index;
    s.graphs = 1;
    if (!s.measure) {
        rc = ds_pager_init(&s.pager, store, 2, NULL, &db->context);
        if (rc != DS_OK) return db_store_error(db, rc);
    }
    write_u32(&s, persistent_tables(db));
    cursor = 0;
    while (s.status == DB_OK && ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        db_table_t *table;
        table = *(db_table_t **)value;
        if (table->temporary) continue;
        write_table(&s, table, ds_vec_size(&table->rows), 1, NULL);
    }
    if (pages) {
        *pages = (unsigned long)(s.total / PAYLOAD_BYTES + (s.total % PAYLOAD_BYTES != 0));
        return s.status;
    }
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
    unsigned long used, misses;
    size_t i;
    if (s->page != NULL && s->used != PAYLOAD_BYTES) { corrupt(s); return; }
    finish_page(s, 0);
    if (s->status != DB_OK) return;
    if (s->pages_seen >= ds_pager_page_count(&s->pager)) { corrupt(s); return; }
    s->number = s->pages_seen++;
    misses = s->pager.misses;
    rc = ds_pager_get(&s->pager, s->number, &page);
    if (s->db->live_index && s->pager.misses != misses) db_live_index_read(s->db);
    if (rc != DS_OK) { s->status = db_store_error(s->db, rc); return; }
    s->page = (unsigned char *)page;
    /* Ordered walks and bulk probes own empty, read-only pagers. Every
     * fill goes through here and validation failure stops the cursor.
     * A hit reuses the same immutable bytes. Eviction or a new statement
     * always requires another checksum on the next fetch. */
    if (memcmp(s->page, s->magic, 4) != 0 ||
        ((!s->private_reader || s->pager.misses != misses) &&
         get32(s->page + CRC_OFFSET) != db_crc32(0, s->page, CRC_OFFSET))) {
        corrupt(s); return;
    }
    /* Format 2 (segments sharing a page) is a live store's alone. */
    s->version = get32(s->page + 4);
    if (s->version != 1 && (s->version != 2 || memcmp(s->magic, "DSDL", 4) != 0)) {
        s->status = db_fail(s->db, DB_FORMAT, 0, "unsupported snapshot version"); return;
    }
    used = get32(s->page + 12);
    if (get32(s->page + 8) != s->number || used == 0 || used > PAYLOAD_BYTES) {
        corrupt(s); return;
    }
    s->position = 0; s->used = (size_t)used;
    for (i = HEADER_BYTES + s->used; i < CRC_OFFSET; i++)
        if (s->page[i] != 0) { corrupt(s); return; }
}

/* Bytes of the current page a read may take at once: none for an
 * in-memory image, a stream that copies what it reads, or a failed one. */
#define PAGE_ROOM(s) ((s)->page && !(s)->bytes_in && !(s)->read_tee && (s)->status == DB_OK ? \
                      (s)->used - (s)->position : 0)

static void read_bytes(snapshot_stream_t *s, void *target, size_t size)
{
    unsigned char *p;
    size_t n;
    p = (unsigned char *)target;
    if (size <= PAGE_ROOM(s)) {
        if (p) memcpy(p, s->page + HEADER_BYTES + s->position, size);
        s->position += size;
        return;
    }
    if (s->bytes_in) {
        if (s->status != DB_OK) return;
        if (size > s->bytes_size - s->bytes_at) { corrupt(s); return; }
        if (p) memcpy(p, s->bytes_in + s->bytes_at, size);
        s->bytes_at += size;
        return;
    }
    while (size && s->status == DB_OK) {
        if (s->position == s->used) read_page(s);
        if (s->status != DB_OK) return;
        n = s->used - s->position;
        if (n > size) n = size;
        if (p) {
            memcpy(p, s->page + HEADER_BYTES + s->position, n);
            p += n;
        }
        if (s->read_tee && ds_vec_append(s->read_tee, s->page + HEADER_BYTES + s->position, n) != DS_OK) {
            s->status = db_alloc_error(s->db);
            return;
        }
        s->position += n;
        size -= n;
    }
}

static unsigned long read_u32(snapshot_stream_t *s)
{
    unsigned char b[4];
    if (PAGE_ROOM(s) >= 4) {
        s->position += 4;
        return get32(s->page + HEADER_BYTES + s->position - 4);
    }
    read_bytes(s, b, sizeof(b));
    return s->status == DB_OK ? get32(b) : 0;
}

static int read_byte(snapshot_stream_t *s)
{
    unsigned char b;
    if (PAGE_ROOM(s)) return s->page[HEADER_BYTES + s->position++];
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
    pages_left = s->bytes_in ? 0 : ds_pager_page_count(&s->pager) - s->pages_seen;
    if (s->bytes_in) {
        if (bytes > s->bytes_size - s->bytes_at) { corrupt(s); return; }
    } else if (bytes > available_here) {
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

static void read_cell(snapshot_stream_t *s, const db_column_t *col, db_value_t *cell)
{
    int present;
    unsigned long n;
    present = read_byte(s);
    if (present > 1 || (!present && col->not_null)) { corrupt(s); return; }
    if (!present) return;
    cell->type = col->type;
    if (db_is_collection(col->type)) {
        read_text(s, &cell->u.basic.text);
        if (s->status == DB_OK && !db_collection_valid(col->type, cell->u.basic.text.data, cell->u.basic.text.size))
            corrupt(s);
        return;
    }
    if (col->type == DB_RECORD) {
        read_text(s, &cell->u.basic.text);
        if (s->status == DB_OK && !db_record_valid(cell->u.basic.text.data, cell->u.basic.text.size)) corrupt(s);
        return;
    }
    switch (col->type) {
    case DB_BIGINT: {
        db_key_t key;
        read_bytes(s,key.bytes,sizeof(key.bytes));
        if (s->status == DB_OK) db_decode_bigint(&key,cell);
        break;
    }
    case DB_DATE: case DB_TIME: case DB_TIMESTAMP: case DB_TIME_TZ: case DB_TIMESTAMP_TZ:
        if (db_zoneless(col->type) != DB_TIME) {
            n = read_u32(s);
            if (n > (unsigned long)DB_DAY_INFINITY && n != 0xFFFFFFFFUL) { corrupt(s); return; }
            cell->u.temporal.day = n == 0xFFFFFFFFUL ? DB_DAY_NEG_INFINITY : (long)n;
        }
        if (col->type != DB_DATE) {
            n = read_u32(s);
            if (n >= 86400UL) { corrupt(s); return; }
            cell->u.temporal.second = (long)n;
            n = read_u32(s);
            if (n >= 1000000UL) { corrupt(s); return; }
            cell->u.temporal.microsecond = (long)n;
            if (col->precision < 6) {
                static const unsigned long quantum[] = {1000000,100000,10000,1000,100,10};
                if (n % quantum[col->precision]) { corrupt(s); return; }
            }
        }
        if (db_has_zone(col->type)) {
            unsigned char zone[2];
            long minutes;
            read_bytes(s, zone, 2);
            minutes = ((long)zone[0] << 8 | zone[1]) - 32768L;
            if (s->status == DB_OK && (minutes < -DB_ZONE_LIMIT || minutes > DB_ZONE_LIMIT)) { corrupt(s); return; }
            cell->zone = (short)minutes;
        }
        break;
    case DB_DECIMAL: {
        size_t j, pairs;
        int nonzero;
        pairs = col->precision ? (col->precision+1U)/2U : DB_PRECISION/2U;
        cell->u.num.scale = col->scale;
        cell->u.num.negative = (unsigned char)read_byte(s);
        if (!col->precision) {
            cell->u.num.scale = (unsigned char)read_byte(s);
            if (cell->u.num.scale > DB_PRECISION) corrupt(s);
        }
        read_bytes(s,cell->u.num.pair,pairs);
        nonzero = 0;
        for (j=0; j<pairs; j++) {
            if (cell->u.num.pair[j] > 99) corrupt(s);
            if (cell->u.num.pair[j]) nonzero = 1;
        }
        if (cell->u.num.negative > 1 || (cell->u.num.negative && !nonzero) ||
            ((col->precision % 2) && cell->u.num.pair[pairs-1] > 9)) corrupt(s);
        break;
    }
    case DB_INTERVAL_YM: case DB_INTERVAL_DT: {
        size_t j, pairs;
        int nonzero;
        pairs = col->type == DB_INTERVAL_YM ? 5 : 10;
        cell->u.num.scale = col->type == DB_INTERVAL_YM ? 0 : 6;
        cell->u.num.negative = (unsigned char)read_byte(s);
        read_bytes(s,cell->u.num.pair,pairs);
        nonzero = 0;
        for (j=0; j<pairs; j++) {
            if (cell->u.num.pair[j] > 99) corrupt(s);
            if (cell->u.num.pair[j]) nonzero = 1;
        }
        if (cell->u.num.negative > 1 || (cell->u.num.negative && !nonzero) ||
            (col->type == DB_INTERVAL_YM && cell->u.num.pair[4] > 9)) corrupt(s);
        break;
    }
    case DB_INTERVAL: {
        unsigned char bytes[16];
        unsigned long low, high;
        read_bytes(s, bytes, 16);
        if (s->status != DB_OK) return;
        /* Signed 32-bit months and days; 64-bit microseconds. */
        low = get32(bytes);
        cell->u.pgi.months = low & 0x80000000UL ? -(long)(0xFFFFFFFFUL - low) - 1 : (long)low;
        low = get32(bytes + 4);
        cell->u.pgi.days = low & 0x80000000UL ? -(long)(0xFFFFFFFFUL - low) - 1 : (long)low;
        low = get32(bytes + 8);
        high = get32(bytes + 12);
        cell->u.pgi.micros = (long)(((high << 16) << 16) | low);
        /* A long narrower than 64 bits keeps less: what it cannot hold is corrupt. */
        if (((unsigned long)((cell->u.pgi.micros >> 16) >> 16) & 0xFFFFFFFFUL) != high) corrupt(s);
        break;
    }
    case DB_INTEGER:
        if (col->smallint) {
            n = (unsigned long)read_byte(s);
            n |= (unsigned long)read_byte(s) << 8;
            cell->u.basic.integer = n <= 32767UL ? (long)n : (long)n - 65536L;
        } else {
            n = read_u32(s);
            cell->u.basic.integer = n <= DB_INTEGER_MAX ? (long)n : -1L - (long)(U32_MAX_VALUE - n);
        }
        break;
    case DB_BOOLEAN:
        cell->u.basic.integer = read_byte(s);
        if (cell->u.basic.integer > 1) corrupt(s);
        break;
    case DB_DOUBLE: {
        unsigned char bytes[8];
        read_bytes(s, bytes, 8);
        if (s->status != DB_OK) break;
        cell->u.real = bytes_double(bytes);
        if (cell->u.real - cell->u.real != 0.0) corrupt(s);
        break;
    }
    case DB_TEXT:
        read_text(s, &cell->u.basic.text);
        if (s->status == DB_OK && col->char_limit) {
            size_t length;
            if (!db_utf8_length(&cell->u.basic.text, &length) ||
                (col->char_limit > 0 && length > (unsigned long)col->char_limit) ||
                (col->fixed_char && length != (unsigned long)col->char_limit))
                corrupt(s);
            cell->u.basic.integer = col->fixed_char;
        }
        break;
    case DB_BINARY:
        read_text(s, &cell->u.basic.text);
        if (s->status == DB_OK && col->char_limit &&
            ((col->char_limit > 0 && cell->u.basic.text.size > (unsigned long)col->char_limit) ||
             (col->fixed_char && cell->u.basic.text.size != (unsigned long)col->char_limit)))
            corrupt(s);
        break;
    case DB_JSONB:
        /* A document is checked before anything navigates it. */
        read_text(s, &cell->u.basic.text);
        if (s->status == DB_OK &&
            !db_jsonb_check((const unsigned char *)cell->u.basic.text.data, cell->u.basic.text.size))
            corrupt(s);
        break;
    case DB_NULL: case DB_ARRAY: case DB_MULTISET: case DB_RECORD: corrupt(s); break;
    }
}

/* Paged open already validated every cell. Walk counted fields without
 * allocating or converting unreferenced values during SQL execution. */
/* A present cell's bytes after its flag: its fixed size, 0 for a length
 * and bytes (strings, documents, collections, records), -1 for no stored
 * type. */
static long cell_size(const db_column_t *col)
{
    switch (db_is_collection(col->type) || col->type == DB_RECORD ? DB_TEXT : col->type) {
    case DB_TEXT: case DB_BINARY: case DB_JSONB: return 0;
    case DB_INTEGER: return col->smallint ? 2 : 4;
    case DB_BOOLEAN: return 1;
    case DB_DECIMAL: return col->precision ? 1 + (col->precision+1L)/2L : 2 + DB_PRECISION/2L;
    case DB_INTERVAL_YM: return 6;
    case DB_INTERVAL_DT: return 11;
    case DB_INTERVAL: return 16;
    case DB_DATE: return 4;
    case DB_TIME: case DB_BIGINT: case DB_DOUBLE: return 8;
    case DB_TIMESTAMP: return 12;
    case DB_TIME_TZ: return 10;
    case DB_TIMESTAMP_TZ: return 14;
    default: return -1;
    }
}

static void skip_cell(snapshot_stream_t *s, const db_column_t *col)
{
    size_t size;
    unsigned long bytes;
    long fixed;
    int present;
    present = read_byte(s);
    if (!present) return;
    if (present != 1) { corrupt(s); return; }
    fixed = cell_size(col);
    if (fixed < 0) { corrupt(s); return; }
    if (fixed) size = (size_t)fixed;
    else {
        bytes = read_u32(s);
        if (bytes > (size_t)-1) { corrupt(s); return; }
        size = (size_t)bytes;
    }
    read_bytes(s, NULL, size);
}

/* A row's cells into row, whose cells are clear: those used decoded,
 * the others passed over. */
/* fill_columns' cells read where they lie in the page, as read_cell and
 * skip_cell read them: absent cells, skipped ones of every stored type,
 * and INTEGER, BOOLEAN and DOUBLE values. It stops at the first other
 * cell, one past the page or one those would refuse, which they read
 * then; the column it stopped at is returned. */
static size_t fill_in_page(snapshot_stream_t *s, const db_column_t *cols, size_t width, const unsigned char *used,
                           db_value_t *row)
{
    const unsigned char *base, *p, *end;
    unsigned long n;
    long fixed;
    size_t i;
    double d;
    if (!PAGE_ROOM(s)) return 0;
    base = s->page + HEADER_BYTES;
    p = base + s->position;
    end = base + s->used;
    for (i = 0; i < width && p < end; i++) {
        const db_column_t *col;
        col = &cols[i];
        if (*p > 1) break;
        if (!*p) {
            if (col->not_null && (!used || used[i])) break;
            p++;
            continue;
        }
        switch (col->type) {
        case DB_INTEGER: fixed = col->smallint ? 2 : 4; break;
        case DB_TEXT: case DB_BINARY: fixed = 0; break;
        case DB_BIGINT: case DB_DOUBLE: fixed = 8; break;
        default: fixed = cell_size(col); break;
        }
        if (fixed < 0) break;
        if (used && !used[i]) {
            if (!fixed) {
                if (end - p < 5) break;
                n = get32(p + 1);
                if (n > (unsigned long)(end - p - 5)) break;
                p += 5 + n;
            } else {
                if (end - p < 1 + fixed) break;
                p += 1 + fixed;
            }
            continue;
        }
        if (!fixed || end - p < 1 + fixed) break;
        if (col->type == DB_INTEGER) {
            if (col->smallint) {
                n = (unsigned long)p[1] | (unsigned long)p[2] << 8;
                row[i].u.basic.integer = n <= 32767UL ? (long)n : (long)n - 65536L;
            } else {
                n = get32(p + 1);
                row[i].u.basic.integer = n <= DB_INTEGER_MAX ? (long)n : -1L - (long)(U32_MAX_VALUE - n);
            }
        } else if (col->type == DB_BOOLEAN) {
            if (p[1] > 1) break;
            row[i].u.basic.integer = p[1];
        } else if (col->type == DB_DOUBLE) {
            d = bytes_double(p + 1);
            if (d - d != 0.0) break;
            row[i].u.real = d;
        } else break;
        row[i].type = col->type;
        p += 1 + fixed;
    }
    s->position = (size_t)(p - base);
    return i;
}

static int fill_columns(snapshot_stream_t *s, db_table_t *table, const unsigned char *used, db_value_t *row)
{
    size_t i, width;
    width = ds_vec_size(&table->columns);
    i = fill_in_page(s, (const db_column_t *)ds_vec_data(&table->columns), width, used, row);
    for (; i < width && s->status == DB_OK; i++) {
        db_column_t *col;
        col = (db_column_t *)ds_vec_at(&table->columns, i);
        if (!used || used[i]) read_cell(s, col, &row[i]);
        else skip_cell(s, col);
    }
    return s->status == DB_OK;
}

static db_value_t *read_columns(snapshot_stream_t *s, db_table_t *table, const unsigned char *used)
{
    size_t width;
    db_value_t *row;
    width = ds_vec_size(&table->columns);
    row = (db_value_t *)db_calloc(s->db, width, sizeof(*row));
    if (!row) { s->status = db_alloc_error(s->db); return NULL; }
    if (!fill_columns(s, table, used, row)) { db_row_destroy(s->db, row, width); return NULL; }
    return row;
}

static db_value_t *read_values(snapshot_stream_t *s, db_table_t *table)
{
    return read_columns(s, table, NULL);
}

/* Pass over a row without decoding it. */
static void skip_values(snapshot_stream_t *s, const db_table_t *table)
{
    size_t i, width;
    width = ds_vec_size(&table->columns);
    for (i = 0; i < width && s->status == DB_OK; i++)
        skip_cell(s, (const db_column_t *)ds_vec_at((ds_vec_t *)&table->columns, i));
}

/* A row's cells as a snapshot stores them, appended to out (evict.c). */
db_status_t db_row_encode(db_t *db, db_table_t *table, const db_value_t *row, ds_vec_t *out)
{
    snapshot_stream_t s;
    memset(&s, 0, sizeof(s));
    s.db = db;
    s.status = DB_OK;
    s.bytes_out = out;
    write_row(&s, table, row);
    return s.status;
}

/* Some of a row's cells as a snapshot stores them, appended to out: the
 * columns at columns[0 .. count - 1], in that order (ledger.c hashes
 * them). */
db_status_t db_cells_encode(db_t *db, const db_table_t *table, const db_value_t *row, const size_t *columns,
                            size_t count, ds_vec_t *out)
{
    snapshot_stream_t s;
    size_t i;
    memset(&s, 0, sizeof(s));
    s.db = db;
    s.status = DB_OK;
    s.bytes_out = out;
    for (i = 0; i < count && s.status == DB_OK; i++)
        write_cell(&s, (const db_column_t *)ds_vec_at((ds_vec_t *)&table->columns, columns[i]), &row[columns[i]]);
    return s.status;
}

/* The row db_row_encode wrote, in exactly size bytes, under the same
 * columns. */
db_status_t db_row_decode(db_t *db, db_table_t *table, const unsigned char *bytes, size_t size,
                          db_value_t **out)
{
    snapshot_stream_t s;
    db_value_t *row;
    memset(&s, 0, sizeof(s));
    s.db = db;
    s.status = DB_OK;
    s.bytes_in = bytes;
    s.bytes_size = size;
    row = read_values(&s, table);
    if (row && s.bytes_at != size) {
        db_row_destroy(db, row, ds_vec_size(&table->columns));
        row = NULL;
        corrupt(&s);
    }
    *out = row;
    return row ? DB_OK : s.status;
}

/* Takes ownership of row on every return path. */
static db_status_t append_stored_row(db_t *db, db_table_t *table, db_value_t *row,
                                     unsigned long id)
{
    size_t pos;
    db_key_t key;
    db_row_slot_t slot;
    pos = ds_vec_size(&table->rows);
    slot.stored = row;
    slot.id = id;
    if (ds_vec_push(&table->rows, &slot) != DS_OK) {
        db_row_destroy(db, row, ds_vec_size(&table->columns));
        return db_alloc_error(db);
    }
    if (table->primary != DB_NONE) {
        if (!db_primary_key(&row[table->primary], &key) || db_keymap_contains(&table->index, &key))
            return db_fail(db, DB_CORRUPT, 0, "invalid or duplicate stored primary key");
        if (db_keymap_insert(&table->index, &key, pos) != DS_OK)
            return db_alloc_error(db);
        db_note_key(db, table, &key);
    }
    if (db_rows_keyed(table)) {
        db_status_t status;
        status = db_unique_insert(db, table, row, pos);
        if (status == DB_CONSTRAINT) return db_fail(db, DB_CORRUPT, 0, "duplicate stored UNIQUE key");
        return status;
    }
    return DB_OK;
}

static void read_row(snapshot_stream_t *s, db_table_t *table, unsigned long id)
{
    db_value_t *row;
    row = read_values(s, table);
    if (row) s->status = append_stored_row(s->db, table, row, id);
    /* A store larger than memory: rows leave as they come (evict.c). */
    if (s->status == DB_OK && !(++s->rows_read & 1023) && s->db->buffer_pool_size) db_cache_maintain(s->db);
}

/* A row into a hole an earlier commit left for it (concurrency.c). */
static void fill_row(snapshot_stream_t *s, db_table_t *table, size_t position)
{
    db_value_t *row;
    db_row_slot_t *slot;
    db_key_t key;
    row = read_values(s, table);
    if (!row) return;
    slot = db_slot(table, position);
    if (slot->stored || !table->holes) {
        db_row_destroy(s->db, row, ds_vec_size(&table->columns));
        corrupt(s);
        return;
    }
    if (table->primary != DB_NONE) {
        if (!db_primary_key(&row[table->primary], &key) || db_keymap_contains(&table->index, &key) ||
            db_keymap_insert(&table->index, &key, position) != DS_OK) {
            db_row_destroy(s->db, row, ds_vec_size(&table->columns));
            s->status = db_fail(s->db, DB_CORRUPT, 0, "invalid or duplicate stored primary key");
            return;
        }
        db_note_key(s->db, table, &key);
    }
    if (db_rows_keyed(table)) {
        s->status = db_unique_insert(s->db, table, row, position);
        if (s->status != DB_OK) {
            if (table->primary != DB_NONE) db_keymap_remove(&table->index, &key, NULL);
            db_row_destroy(s->db, row, ds_vec_size(&table->columns));
            if (s->status == DB_CONSTRAINT) s->status = db_fail(s->db, DB_CORRUPT, 0, "duplicate stored UNIQUE key");
            return;
        }
    }
    slot->stored = row;
    table->holes--;
}

typedef struct snapshot_ids {
    unsigned long previous, maximum;
    int explicit_ids;
} snapshot_ids_t;

static unsigned long next_id(snapshot_stream_t *s, snapshot_ids_t *ids)
{
    unsigned long id;
    id = ids->explicit_ids ? read_u32(s) : ids->previous + 1;
    if (id <= ids->previous || id > ids->maximum) corrupt(s);
    ids->previous = id;
    return id;
}

/* A range describes consecutive base records. Only updated or deleted
 * physical slots require an individual location. Stable row IDs stay in
 * the base range even when the replacement row is elsewhere in the log. */
typedef struct disk_location {
    unsigned long page;
    size_t offset;
} disk_location_t;

typedef struct disk_range {
    disk_location_t start;
    snapshot_ids_t ids;
    db_value_t key_min, key_max;
    unsigned long live_count;
    unsigned long count, first_slot, first_id, last_id;
    size_t estimate;               /* Upper bound of the decoded block's bytes. */
} disk_range_t;

/* Only the post-compaction changes need entries (tail.c: in memory,
 * then on private pages as they grow). The old runs remain immutable.
 * Readers see a version as a bookmark like a point entry, with word 5
 * set to MAX for a WAL row whose ID is implicit. Indexed tables keep
 * their edits in the versions, not in disk->edits. */
typedef struct live_overlay {
    db_tail_t *rows;                /* changed slots, their versions and owned keys */
    ds_rh_map_t blocks;             /* changed base block -> widened bounds and live count */
} live_overlay_t;

typedef struct db_disk_table {
    db_isnap_t *index;
    unsigned long space, meta[6];
    secondary_map_t secondary;
    unsigned long base_slots, base_last;
    int key64;                     /* BIGINT keys of 64 bits in groups (key64_run). */
    unsigned long key_groups;
    unsigned long exact_keys[2];   /* With lists: the posting columns of exact keys (EXACT_KEY). */
    live_overlay_t *tail;
    int explicit_ids;
    size_t start, end;            /* Logical byte interval of indexed rows. */
    ds_vec_t ranges;
    ds_rh_map_t edits;             /* physical slot -> replacement; page MAX means deleted */
    unsigned long slots;
    int ordered_keys;
    struct db_disk_block **blocks; /* Decoded copies by range, or NULL. */
    unsigned char *touched;        /* Ranges a whole-table scan has decoded. */
    size_t estimate;               /* Sum of the ranges' estimates. */
} db_disk_table_t;

/* The words a reader sees: page, offset, row ID, slot, key and MAX. */
static void live_words(const live_version_t *x, unsigned long slot, unsigned long *v)
{
    v[0] = (unsigned long)x->page;
    v[1] = (unsigned long)x->offset;
    v[2] = (unsigned long)x->id;
    v[3] = slot;
    v[4] = x->key;
    v[5] = U32_MAX_VALUE;
}

static int key64_table(const db_table_t *table)
{
    return table->disk && table->disk->key64;
}

/* The replacement of a slot's original row (page MAX: deleted): DB_ROW
 * with *out, DB_DONE when the slot keeps its row, else an error. */
static db_status_t disk_edit(const db_disk_table_t *disk, unsigned long slot, disk_location_t *out)
{
    const disk_location_t *edit;
    live_version_t x;
    db_status_t status;
    if (!disk->index) {
        edit = (const disk_location_t *)ds_rh_map_get(&disk->edits, &slot);
        if (!edit) return DB_DONE;
        *out = *edit;
        return DB_ROW;
    }
    if (!disk->tail) return DB_DONE;
    status = db_tail_find(disk->tail->rows, slot, &x);
    if (status != DB_ROW) return status;
    if (!x.edited) return DB_DONE;
    out->page = (unsigned long)x.page;
    out->offset = (size_t)x.offset;
    return DB_ROW;
}

static unsigned long disk_edit_count(const db_disk_table_t *disk)
{
    if (!disk->index) return (unsigned long)ds_rh_map_size(&disk->edits);
    return disk->tail ? db_tail_edited(disk->tail->rows) : 0;
}

/* The edit of a slot as a pointer: buffer, NULL when none, or NULL with
 * *status set to an error. */
static const disk_location_t *edit_or_none(const db_disk_table_t *disk, unsigned long slot,
                                           disk_location_t *buffer, db_status_t *status)
{
    *status = disk_edit(disk, slot, buffer);
    if (*status == DB_ROW) { *status = DB_OK; return buffer; }
    if (*status == DB_DONE) *status = DB_OK;
    return NULL;
}

/* A decoded block: the live rows of one range with their IDs and physical
 * slots, after edits. Key lookups that select at most two blocks read the
 * copy again instead of decoding pages; a cursor pins the block it reads. */
typedef struct db_disk_block {
    db_table_t *table;
    size_t range, count, bytes, pins;
    int sorted;                    /* Primary keys ascend in slot order. */
    unsigned long *ids, *slots;
    db_value_t **rows;
    struct db_disk_block *older, *newer;
} db_disk_block_t;

/* A block too large for the cache is decoded by each cursor instead. */
static db_disk_block_t oversized_block;


typedef struct reverse_record {
    disk_location_t values;
    unsigned long id;
} reverse_record_t;

/* Only secondary cursors on edited tables allocate this merge state.
 * Keep one base posting and the sorted physical slots of the latest
 * versions. Row images remain with the transaction or WAL. */
typedef struct posting_changes {
    db_status_t state;
    unsigned long base[6];
    size_t at, count;
    unsigned long *slots;
    /* The slots the tail's codes give for the keys sought, not every
     * changed slot: a base posting of another changed slot is passed
     * over, and a slot whose change was rolled back keeps its posting. */
    int coded;
} posting_changes_t;

/* A posting list being read (emit_postings): where its bytes go on, a
 * window of them, the postings left, its stripe's first slot, flags, and
 * the last posting read as six words. */
typedef struct posting_list {
    unsigned long page, offset, bytes, left, base, flags, final;
    unsigned long last[6];
    size_t at, size;
    int head;                      /* Its first posting comes next. */
    unsigned char window[256];
} posting_list_t;

typedef struct db_disk_scan {
    snapshot_stream_t stream;
    size_t range;
    reverse_record_t *reverse;
    unsigned long remaining, slot;
    snapshot_ids_t ids;
    db_value_t *row;
    db_disk_block_t *block;        /* Pinned decoded block being read, or NULL. */
    size_t at, stop;
    int pager_ready;
    int direct, ordered, secondary;
    size_t posting_ordinal;
    posting_changes_t *changes;
    unsigned long posting_key, posting_next, posting_space;
    /* A range or IN list (db_disk_seek_secondary_intervals): its encoded
     * intervals, and the postings of the stripe being read in slot order
     * (six words each); posting_next is then the next stripe's first slot. */
    unsigned long *intervals, *batch;
    size_t interval_count, batch_count, batch_at;
    int ranged;
    /* A row the intervals hold more than once (a tsvector's lexemes):
     * the stripe's rows read are marked, after the batch, once each. */
    int unique_slots;
    size_t bulk_count;
    unsigned long target[6], stop_key;
    db_index_walk_t walk;
    disk_location_t current;
    /* When set, a forward streaming scan passes over the rows of other
     * slots without decoding them (the paged writer's rereads). */
    const unsigned long *wanted;
    size_t wanted_count, wanted_at;
    /* Replacement rows, read beside the base pages (side_stream). */
    snapshot_stream_t *side;
    int side_refused;
    /* The last row's buffer, its cells clear, for the next row when the
     * consumer leaves rows to the cursor (page_own off). */
    db_value_t *spare;
    /* The posting list being read, made when the first is met. */
    posting_list_t *list;
} db_disk_scan_t;

static struct db_paged_shadow *shadow_of(const db_t *db);

static disk_location_t bookmark(snapshot_stream_t *stream)
{
    disk_location_t loc;
    if (stream->bytes_in && shadow_of(stream->db)) {
        /* A copied segment the shadow replays from its bytes, its first one
         * at page number, offset position (db_paged_shadow_segment): where
         * write_bytes put this byte, each page's payload in turn. A reader
         * that has just filled a page is still at its end. */
        size_t at;
        at = stream->position + stream->bytes_at;
        loc.page = stream->number + (unsigned long)(at / PAYLOAD_BYTES);
        loc.offset = at % PAYLOAD_BYTES;
        if (!loc.offset && stream->bytes_at) {
            loc.page--;
            loc.offset = PAYLOAD_BYTES;
        }
        return loc;
    }
    loc.page = stream->number;
    loc.offset = stream->position;
    return loc;
}

static void seek_location(snapshot_stream_t *stream, disk_location_t loc)
{
    if (!stream->page || stream->number != loc.page) {
        finish_page(stream, 0);
        stream->pages_seen = loc.page;
        read_page(stream);
    }
    if (loc.offset > stream->used) corrupt(stream);
    else stream->position = loc.offset;
}

int db_disk_indexed(const db_table_t *table)
{
    return table && table->disk && table->disk->index;
}

/* Whether the tail's codes hold every changed slot's keys. */
static int tail_coded(const db_disk_table_t *disk)
{
    return disk->tail && db_tail_coded(disk->tail->rows);
}

/* Reading the latest row of every changed slot is economical only for
 * sparse tails, unless the tail's codes name the slots with the keys
 * sought. Use the normal scan for large deltas or missing coverage. */
static size_t posting_ordinal(const db_table_t *table, size_t column)
{
    size_t i, n;
    db_disk_table_t *disk;
    if (!db_disk_indexed(table)) return DB_NONE;
    disk = table->disk;
    n = disk->tail ? db_tail_count(disk->tail->rows) : 0;
    if (disk->slots < disk->base_slots || disk->slots - disk->base_slots > n ||
        table->holes > n || disk_edit_count(disk) > n) return DB_NONE;
    if (n && !tail_coded(disk) &&
        (db_tail_spilled(disk->tail->rows) || n > 4096 || (n > 32 && n > disk->slots / 4))) return DB_NONE;
    for (i = 0; i < disk->secondary.count; i++)
        if (disk->secondary.columns[i] == column) return i;
    return DB_NONE;
}

int db_disk_secondary(const db_table_t *table, size_t column)
{
    return posting_ordinal(table, column) != DB_NONE;
}

static size_t base_ranges(db_disk_table_t *disk)
{
    return disk->base_slots / DISK_RANGE_ROWS + (disk->base_slots % DISK_RANGE_ROWS != 0);
}

static size_t disk_ranges(db_disk_table_t *disk)
{
    return base_ranges(disk) + ds_vec_size(&disk->ranges);
}

/* Whether every key of a paged wide table fits 32 bits: an indexed
 * one's do (its writers make sure), another's range directory says. */
static int disk_wide_fits(const db_table_t *table)
{
    const disk_range_t *range;
    unsigned long key;
    size_t i;
    /* A 32-bit index's keys fit by construction; a 64-bit one's need not. */
    if (table->disk->index) return !table->disk->key64;
    for (i = 0; i < ds_vec_size(&table->disk->ranges); i++) {
        range = (const disk_range_t *)ds_vec_at(&table->disk->ranges, i);
        if (range->count && (range->key_min.type == DB_NULL || range->key_max.type == DB_NULL ||
                             !indexed_bound(&range->key_min, 1, &key) || !indexed_bound(&range->key_max, 1, &key)))
            return 0;
    }
    return 1;
}

static size_t logical_position(const unsigned long *v)
{
    return (size_t)v[0] * PAYLOAD_BYTES + v[1];
}

static int valid_record(db_disk_table_t *disk, const unsigned long *v)
{
    return v[1] < PAYLOAD_BYTES && logical_position(v) >= disk->start &&
           logical_position(v) < disk->end;
}

static void index_range(snapshot_stream_t *s, db_table_t *table, unsigned long rows, snapshot_ids_t ids);

/* A map with a lexeme column: its rows' postings have no bound. */
static int lexeme_postings(const secondary_map_t *map)
{
    size_t i;
    for (i = 0; i < map->count; i++)
        if (map->kinds[i] == POSTING_LEXEMES) return 1;
    return 0;
}

static void open_indexed_table(snapshot_stream_t *s, db_table_t *table,
                               unsigned long rows, snapshot_ids_t ids)
{
    unsigned long v[6];
    db_disk_table_t *disk;
    disk_location_t end;
    if (!index_spaces(s, table, rows, s->db->live_index != NULL, &table->disk->secondary)) {
        corrupt(s);
        return;
    }
    s->status = db_isnap_get(s->index, s->space, 0, v);
    if (s->status != DB_OK) return;
    if (wide_table(table) && v[0] == UNINDEXED && v[1] == UNINDEXED && v[2] == UNINDEXED && v[3] == UNINDEXED) {
        /* Its keys did not all fit: the ordinary range directory. */
        if (v[4] != rows || v[5] != ids.maximum) {
            corrupt(s);
            return;
        }
        table->disk->secondary.count = 0;
        s->entries++;
        index_range(s, table, rows, ids);
        return;
    }
    disk = table->disk;
    disk->start = logical_position(v);
    disk->end = logical_position(v + 2);
    if (v[1] >= PAYLOAD_BYTES || v[3] >= PAYLOAD_BYTES ||
        v[4] != rows || v[5] != ids.maximum ||
        disk->start != s->number * PAYLOAD_BYTES + s->position ||
        disk->end < disk->start || (disk->end == disk->start) != (rows == 0)) {
        corrupt(s);
        return;
    }
    disk->index = s->index;
    disk->space = s->space;
    disk->base_slots = disk->slots = rows;
    disk->base_last = ids.maximum;
    disk->ordered_keys = 0;
    disk->explicit_ids = ids.explicit_ids;
    disk->key64 = db_isnap_key64(s->index) && wide_table(table);
    s->status = db_isnap_get(s->index, s->space, 1, disk->meta);
    if (s->status != DB_OK) return;
    disk->exact_keys[0] = disk->exact_keys[1] = 0;
    if (db_isnap_lists(s->index) && disk->secondary.count) {
        unsigned long exact[6];
        s->status = db_isnap_get(s->index, s->space + 1, EXACT_KEY, exact);
        if (s->status != DB_OK) return;
        disk->exact_keys[0] = exact[0];
        disk->exact_keys[1] = exact[1];
        s->entries++;
    }
    if (disk->key64) {
        unsigned long groups[6];
        s->status = db_isnap_get(s->index, s->space + 1, U32_MAX_VALUE, groups);
        if (s->status != DB_OK) return;
        disk->key_groups = groups[0];
        if (disk->key_groups > rows) { corrupt(s); return; }
        /* Each group's directory entry (and its reverse one in a live
         * tree), and the count itself. */
        s->entries += 1 + disk->key_groups * (s->db->live_index ? 2UL : 1UL);
    }
    if (disk->meta[0] < disk_ranges(disk) || disk->meta[0] > rows ||
        (disk->meta[5] > rows * disk->secondary.count && !lexeme_postings(&disk->secondary)) ||
        disk->meta[1] > disk->meta[2] || disk->meta[2] > ids.maximum ||
        (rows && (!disk->meta[1] || disk->meta[1] + rows - 1 > disk->meta[2])) ||
        disk->meta[3] > disk->meta[4]) {
        corrupt(s);
        return;
    }
    s->entries += 2 + disk_ranges(disk) + disk->meta[0] * (table->primary == DB_NONE ? 1UL : 2UL);
    s->entries += disk->meta[5];
    if (s->db->live_index && ids.explicit_ids) s->entries += disk->meta[0];
    if (s->db->live_index && table->primary != DB_NONE) s->entries += disk->meta[0];
    end.page = v[2];
    end.offset = v[3];
    /* An exact end-of-page bookmark may also be the end of the file. */
    if (!end.offset && end.page) { end.page--; end.offset = PAYLOAD_BYTES; }
    seek_location(s, end);
}

static db_status_t indexed_range(db_t *db, db_table_t *table, size_t index,
                                 disk_range_t *range)
{
    unsigned long v[6];
    db_disk_table_t *disk;
    db_status_t status;
    disk = table->disk;
    if (index >= disk_ranges(disk))
        return db_fail(db, DB_CORRUPT, 0, "invalid snapshot block number");
    if (index >= base_ranges(disk)) {
        *range = *(disk_range_t *)ds_vec_at(&disk->ranges, index - base_ranges(disk));
        return DB_OK;
    }
    if (disk->tail) {
        disk_range_t *changed;
        unsigned long block;
        block = (unsigned long)index;
        changed = (disk_range_t *)ds_rh_map_get(&disk->tail->blocks, &block);
        if (changed) { *range = *changed; return DB_OK; }
    }
    status = db_isnap_get(disk->index, disk->space + 1, index, v);
    if (status != DB_OK) return status;
    memset(range, 0, sizeof(*range));
    range->first_slot = index * DISK_RANGE_ROWS;
    range->count = disk->base_slots - range->first_slot;
    if (range->count > DISK_RANGE_ROWS) range->count = DISK_RANGE_ROWS;
    range->live_count = range->count;
    if (!valid_record(disk, v) || !v[2] || v[3] > disk->base_last ||
        v[2] + range->count - 1 > v[3] || v[4] > v[5] ||
        (!disk->explicit_ids && (v[2] != range->first_slot + 1 ||
                                 v[3] != range->first_slot + range->count)))
        return db_fail(db, DB_CORRUPT, 0, "invalid indexed snapshot block");
    range->start.page = v[0];
    range->start.offset = v[1];
    range->first_id = v[2];
    range->last_id = v[3];
    range->ids.explicit_ids = disk->explicit_ids;
    range->ids.maximum = disk->base_last;
    range->ids.previous = v[2] - 1;
    if (table->primary != DB_NONE) {
        key_value(table, v[4], &range->key_min);
        key_value(table, v[5], &range->key_max);
    }
    return DB_OK;
}

static void block_release(db_t *db, db_disk_block_t *b)
{
    size_t i;
    if (b->newer) b->newer->older = b->older; else db->block_newest = b->older;
    if (b->older) b->older->newer = b->newer; else db->block_oldest = b->newer;
    b->table->disk->blocks[b->range] = NULL;
    db->block_bytes -= b->bytes;
    for (i = 0; i < b->count; i++) db_row_destroy(db, b->rows[i], ds_vec_size(&b->table->columns));
    db_free(db, b->rows);
    db_free(db, b->ids);
    db_free(db, b->slots);
    db_free(db, b);
}

/* Release the least recently used unpinned blocks above the limit. */
static void block_trim(db_t *db, size_t limit)
{
    db_disk_block_t *b, *newer;
    for (b = db->block_oldest; b && db->block_bytes > limit; b = newer) {
        newer = b->newer;
        if (!b->pins) block_release(db, b);
    }
}

/* Give unpinned decoded blocks back to the budget until bytes fit. */
void db_release_blocks(db_t *db, size_t bytes)
{
    db_disk_block_t *b, *newer;
    for (b = db->block_oldest; b && bytes > db_memory_room(db); b = newer) {
        newer = b->newer;
        if (!b->pins) block_release(db, b);
    }
}

static void block_unpin(db_t *db, db_disk_scan_t *scan)
{
    if (!scan->block) return;
    scan->block->pins--;
    scan->block = NULL;
    block_trim(db, db->config.memory_limit / 4);
}

int db_live_tail_stats(db_t *db, db_live_tail_stats_t *out)
{
    size_t cursor;
    const void *key;
    void *value;
    db_table_t *table;
    int any;
    memset(out, 0, sizeof(*out));
    if (!db) return 0;
    any = 0;
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        table = *(db_table_t **)value;
        if (!table->disk || !table->disk->tail || !table->disk->tail->rows) continue;
        db_tail_stats(table->disk->tail->rows, out);
        any = 1;
    }
    if (!db->paged) return any;
    out->runs = (unsigned long)db->paged->run_count;
    out->flushes = db->paged->run_flushes;
    out->merges = db->paged->run_merges;
    out->merging = db->paged->merge != NULL;
    out->flushing = db->paged->flush != NULL;
    out->failures = db->paged->run_failures;
    return any || db->paged->run_count || db->paged->run_flushes;
}

static void release_overlay(db_t *db, db_disk_table_t *disk)
{
    if (disk->tail) {
        db_tail_close(disk->tail->rows);
        ds_rh_map_destroy(&disk->tail->blocks);
        db_free(db, disk->tail);
        disk->tail = NULL;
    }
}

void db_disk_drop(db_t *db, db_table_t *table)
{
    size_t i;
    if (!table->disk) return;
    for (i = 0; table->disk->blocks && i < ds_vec_size(&table->disk->ranges); i++)
        if (table->disk->blocks[i] && table->disk->blocks[i] != &oversized_block)
            block_release(db, table->disk->blocks[i]);
    db_free(db, table->disk->blocks);
    db_free(db, table->disk->touched);
    release_overlay(db, table->disk);
    ds_vec_destroy(&table->disk->ranges);
    ds_rh_map_destroy(&table->disk->edits);
    db_free(db, table->disk);
    table->disk = NULL;
}

static db_status_t new_disk_table(db_t *db, db_table_t *table)
{
    ds_rh_map_config_t config;
    table->disk = (db_disk_table_t *)db_calloc(db, 1, sizeof(*table->disk));
    if (!table->disk) return db_alloc_error(db);
    table->disk->ordered_keys = 1;
    ds_vec_init(&table->disk->ranges, sizeof(disk_range_t), &db->context);
    ds_rh_map_config_init(&config);
    config.context = &db->context;
    config.hash = ds_rh_map_hash_ulong;
    config.equal = ds_rh_map_equal_ulong;
    config.key_size = sizeof(unsigned long);
    config.value_size = sizeof(disk_location_t);
    return ds_rh_map_init(&table->disk->edits, &config, 0) == DS_OK ? DB_OK : db_alloc_error(db);
}

static void include_key(disk_range_t *range, const db_value_t *key)
{
    if (range->key_min.type == DB_NULL || db_compare_values(key, &range->key_min) < 0)
        range->key_min = *key;
    if (range->key_max.type == DB_NULL || db_compare_values(key, &range->key_max) > 0)
        range->key_max = *key;
}

static void check_key_order(db_disk_table_t *disk, size_t index)
{
    disk_range_t *left, *right;
    if (!disk->ordered_keys || !index || index >= ds_vec_size(&disk->ranges)) return;
    left = (disk_range_t *)ds_vec_at(&disk->ranges, index-1);
    right = (disk_range_t *)ds_vec_at(&disk->ranges, index);
    if (db_compare_values(&left->key_max, &right->key_min) >= 0)
        disk->ordered_keys = 0;
}

static size_t range_for_slot(db_disk_table_t *disk, unsigned long slot)
{
    size_t lo, hi, mid;
    disk_range_t *range;
    lo = 0;
    hi = ds_vec_size(&disk->ranges);
    while (lo < hi) {
        mid = lo + (hi-lo)/2;
        range = (disk_range_t *)ds_vec_at(&disk->ranges, mid);
        if (slot >= range->first_slot && slot - range->first_slot < range->count) return mid;
        if (slot < range->first_slot) hi = mid;
        else lo = mid + 1;
    }
    return DB_NONE;
}

static db_status_t overlay_map(db_t *db, ds_rh_map_t *map, size_t width)
{
    ds_rh_map_config_t config;
    ds_rh_map_config_init(&config);
    config.context = &db->context;
    config.hash = ds_rh_map_hash_ulong;
    config.equal = ds_rh_map_equal_ulong;
    config.key_size = sizeof(unsigned long);
    config.value_size = width;
    return ds_rh_map_init(map, &config, 0) == DS_OK ? DB_OK : db_alloc_error(db);
}

static db_status_t start_overlay(db_t *db, db_disk_table_t *disk)
{
    db_status_t status;
    live_overlay_t *tail;
    if (disk->tail) return DB_OK;
    tail = (live_overlay_t *)db_calloc(db, 1, sizeof(*tail));
    if (!tail) return db_alloc_error(db);
    disk->tail = tail;
    status = db_tail_open(db, &tail->rows);
    if (status == DB_OK) status = overlay_map(db, &tail->blocks, sizeof(disk_range_t));
    return status;
}

static db_status_t base_slot_id(db_t *db, db_disk_table_t *disk, unsigned long slot, unsigned long *id)
{
    db_status_t status;
    unsigned long last, v[6];
    if (!disk->explicit_ids) { *id = slot + 1; return DB_OK; }
    status = db_isnap_advance(disk->index, disk->space, slot + 2, &last, v, NULL);
    if (status != DB_OK && status != DB_DONE) return status;
    if (status == DB_DONE || !valid_record(disk, v) || !v[2] || v[3] > slot ||
        last - 2 >= disk->base_slots || last - 2 - v[3] >= DISK_RANGE_ROWS ||
        v[2] + (last - 2 - v[3]) > disk->base_last)
        return db_fail(db, DB_CORRUPT, 0, "invalid live slot directory");
    *id = v[2] + (slot - v[3]);
    return DB_OK;
}

/* The posting columns' keys of a version's row, into the tail's codes
 * (tail.h): key << 32 | slot. */
static void note_codes(db_t *db, db_disk_table_t *disk, unsigned long slot, const db_value_t *row)
{
    const db_value_t *cell;
    size_t i;
    if (!disk->secondary.count) return;
    (void)db_tail_codes(disk->tail->rows, disk->secondary.count);
    for (i = 0; db_tail_coded(disk->tail->rows) && i < disk->secondary.count; i++) {
        cell_keys_t keys;
        db_status_t saved;
        size_t k;
        cell = &row[disk->secondary.columns[i]];
        if (cell->type == DB_NULL) continue;
        saved = db->allocation_error;
        if (cell_keys(db, disk->secondary.kinds[i], cell, &keys) != DB_OK) {
            /* No room for a tsvector's codes: the table's are given up,
             * as when the tail refuses one (every changed slot is read). */
            db_clear_error(db);
            db->allocation_error = saved;
            db_tail_drop_codes(disk->tail->rows);
            return;
        }
        for (k = 0; k < keys.count; k++) db_tail_code(disk->tail->rows, i, (keys.keys[k] << 16 << 16) | slot);
        cell_keys_free(&keys);
    }
}

static void flush_before_settle(db_t *db, db_tail_t *rows);

/* Remember the newest row image. A simultaneous key swap can already
 * have reassigned the old key, so remove only a mapping we still own. */
static db_status_t record_version(db_t *db, db_table_t *table, unsigned long slot,
                                   disk_location_t loc, const db_value_t *row,
                                   db_kind_t kind, int new_block)
{
    db_disk_table_t *disk;
    db_tail_t *rows;
    live_version_t prior, x;
    unsigned long id;
    db_status_t status;
    int fresh;
    disk = table->disk;
    rows = disk->tail->rows;
    if (slot > U32_MAX_VALUE || loc.page > U32_MAX_VALUE || loc.offset > U32_MAX_VALUE)
        return db_fail(db, DB_CORRUPT, 0, "live row bookmark out of range");
    status = db_tail_find(rows, slot, &prior);
    if (status != DB_ROW && status != DB_DONE) return status;
    fresh = status == DB_DONE;
    memset(&x, 0, sizeof(x));
    if (!fresh) {
        if (prior.page == (live_u32_t)U32_MAX_VALUE)
            return db_fail(db, DB_CORRUPT, 0, "change after live deletion");
        if (table->primary != DB_NONE) {
            status = db_tail_disown(rows, prior.key, slot);
            if (status != DB_OK) return status;
        }
        x.id = prior.id;
        x.edited = prior.edited;
    } else {
        if (slot < disk->base_slots) {
            status = base_slot_id(db, disk, slot, &id);
            if (status != DB_OK) return status;
        } else id = disk->base_last + (slot - disk->base_slots) + 1;
        if (!id || id > U32_MAX_VALUE) return db_fail(db, DB_CORRUPT, 0, "live row ID out of range");
        x.id = (live_u32_t)id;
    }
    x.page = (live_u32_t)loc.page;
    x.offset = (live_u32_t)loc.offset;
    x.key = row ? indexed_key(table, row) : 0;
    if (kind != ST_INSERT) x.edited = 1;
    status = db_tail_set(rows, slot, &x, fresh ? NULL : &prior);
    if (status == DB_OK && row) note_codes(db, disk, slot, row);
    if (status == DB_OK && row && table->primary != DB_NONE) status = db_tail_own(rows, x.key, slot);
    if (status == DB_OK) {
        flush_before_settle(db, rows);
        status = db_tail_settle(rows, (unsigned long)db->settings[DB_SETTING_PAGED_TAIL_ROWS]);
    }
    if (status != DB_OK) return status;
    db_live_index_change(db, kind, fresh, new_block);
    return DB_OK;
}

static disk_range_t *edit_range(snapshot_stream_t *s, db_table_t *table,
                                unsigned long pos, size_t *index, int *fresh)
{
    db_disk_table_t *disk;
    disk_range_t range, *entry;
    unsigned long block;
    disk = table->disk;
    *fresh = 0;
    if (pos >= disk->base_slots) {
        *index = range_for_slot(disk, pos);
        if (*index == DB_NONE) { corrupt(s); return NULL; }
        return (disk_range_t *)ds_vec_at(&disk->ranges, *index);
    }
    block = pos / DISK_RANGE_ROWS;
    *index = block;
    entry = (disk_range_t *)ds_rh_map_get(&disk->tail->blocks, &block);
    if (entry) return entry;
    s->status = indexed_range(s->db, table, block, &range);
    if (s->status != DB_OK) return NULL;
    if (ds_rh_map_insert(&disk->tail->blocks, &block, &range) != DS_OK) {
        s->status = db_alloc_error(s->db);
        return NULL;
    }
    *fresh = 1;
    return (disk_range_t *)ds_rh_map_get(&disk->tail->blocks, &block);
}

/* Every cell may own a text allocation; the encoded bytes bound the text. */
static size_t block_estimate(const db_table_t *table, const disk_range_t *range,
                             disk_location_t end)
{
    size_t per_row, encoded;
    per_row = ds_vec_size(&table->columns) * (sizeof(db_value_t) + 32) + 96;
    encoded = (size_t)(end.page - range->start.page) * PAYLOAD_BYTES + end.offset - range->start.offset;
    if (range->count > (DB_NONE - encoded) / per_row) return DB_NONE;
    return (size_t)range->count * per_row + encoded;
}

static void index_range(snapshot_stream_t *s, db_table_t *table, unsigned long count,
                        snapshot_ids_t ids)
{
    disk_range_t range;
    db_value_t *row;
    unsigned long i, id;
    disk_location_t loc;
    if (table->disk->index) s->status = start_overlay(s->db, table->disk);
    while (count && s->status == DB_OK) {
        range.start = bookmark(s);
        range.first_slot = table->disk->slots;
        range.ids = ids;
        range.count = count < DISK_RANGE_ROWS ? count : DISK_RANGE_ROWS;
        range.live_count = range.count;
        db_value_clear(&range.key_min);
        db_value_clear(&range.key_max);
        range.first_id = range.last_id = 0;
        for (i = 0; i < range.count; i++) {
            id = next_id(s, &ids);
            if (s->status != DB_OK) return;
            if (!i) range.first_id = id;
            range.last_id = id;
            loc = bookmark(s);
            row = read_values(s, table);
            if (!row) return;
            if (table->primary != DB_NONE) include_key(&range, row + table->primary);
            if (table->disk->index)
                s->status = record_version(s->db, table, range.first_slot + i, loc, row, ST_INSERT, !i);
            db_row_destroy(s->db, row, ds_vec_size(&table->columns));
            if (s->status != DB_OK) return;
        }
        range.estimate = block_estimate(table, &range, bookmark(s));
        table->disk->estimate += range.estimate;
        if (table->disk->estimate < range.estimate) table->disk->estimate = DB_NONE;
        if (ds_vec_push(&table->disk->ranges, &range) != DS_OK) {
            s->status = db_alloc_error(s->db);
            return;
        }
        if (table->primary != DB_NONE)
            check_key_order(table->disk, ds_vec_size(&table->disk->ranges)-1);
        table->disk->slots += range.count;
        count -= range.count;
    }
}

/* Lower bounds compare each block's last ID, upper bounds its first ID.
 * The SQL predicate evaluates the individual rows in both edge blocks. */
size_t db_disk_boundary(db_t *db, db_table_t *table, const db_value_t *bound, int upper, int open)
{
    size_t lo, hi, mid;
    disk_range_t *range, lazy;
    db_value_t id;
    int cmp;
    lo = 0;
    hi = disk_ranges(table->disk);
    if (!bound) return upper ? hi : 0;
    if (bound->type == DB_NULL) return upper ? 0 : hi;
    while (lo < hi) {
        mid = lo + (hi - lo) / 2;
        if (db_disk_indexed(table)) {
            if (indexed_range(db, table, mid, &lazy) != DB_OK) return DB_NONE;
            range = &lazy;
        } else range = (disk_range_t *)ds_vec_at(&table->disk->ranges, mid);
        id = db_row_id_value(upper ? range->first_id : range->last_id);
        cmp = db_compare_values(&id, bound);
        if (cmp < 0 || (!cmp && (upper ? !open : open))) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

/* Which side of the query interval contains the entire block? */
static int key_side(db_stmt_t *s, disk_range_t *range)
{
    int cmp;
    if (s->page_key_lower) {
        cmp = db_compare_values(&range->key_max, &s->page_lo_value);
        if (cmp < 0 || (!cmp && s->page_lo_open)) return -1;
    }
    if (s->page_key_upper) {
        cmp = db_compare_values(&range->key_min, &s->page_hi_value);
        if (cmp > 0 || (!cmp && s->page_hi_open)) return 1;
    }
    return 0;
}

int db_disk_keys_ordered(const db_table_t *table)
{
    return table->disk->ordered_keys;
}

static size_t key_boundary(db_disk_table_t *disk, size_t lo, size_t hi,
                           const db_value_t *key, int upper, int open)
{
    disk_range_t *range;
    size_t mid;
    int cmp;
    while (lo < hi) {
        mid = lo + (hi-lo)/2;
        range = (disk_range_t *)ds_vec_at(&disk->ranges, mid);
        cmp = db_compare_values(upper ? &range->key_min : &range->key_max, key);
        if (cmp < 0 || (!cmp && (upper ? !open : open))) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

/* Ascending, disjoint block intervals admit at most one candidate. */
size_t db_disk_key_block(db_table_t *table, const db_value_t *key)
{
    size_t index, n;
    disk_range_t *range;
    n = ds_vec_size(&table->disk->ranges);
    index = key_boundary(table->disk, 0, n, key, 0, 0);
    if (index == n) return DB_NONE;
    range = (disk_range_t *)ds_vec_at(&table->disk->ranges, index);
    return db_compare_values(&range->key_min, key) <= 0 ? index : DB_NONE;
}

void db_disk_key_window(db_stmt_t *s)
{
    db_disk_table_t *disk;
    if (!s->page_key_lower && !s->page_key_upper) return;
    if ((s->page_key_lower && s->page_lo_value.type == DB_NULL) ||
        (s->page_key_upper && s->page_hi_value.type == DB_NULL) ||
        (s->page_key_lower && s->page_key_upper &&
         db_compare_values(&s->page_lo_value, &s->page_hi_value) > 0)) {
        s->scan_end = s->scan_first;
        return;
    }
    disk = s->table->disk;
    if (!disk->ordered_keys) return;
    if (s->page_key_lower)
        s->scan_first = key_boundary(disk, s->scan_first, s->scan_end,
                                     &s->page_lo_value, 0, s->page_lo_open);
    if (s->page_key_upper)
        s->scan_end = key_boundary(disk, s->scan_first, s->scan_end,
                                   &s->page_hi_value, 1, s->page_hi_open);
}

size_t db_disk_slots(const db_table_t *table)
{
    return (size_t)table->disk->slots;
}

size_t db_disk_count(db_table_t *table)
{
    return (size_t)table->disk->slots - table->holes;
}

/* A deleted edge may hide an explicit, non-consecutive ID inside the
 * encoded block. Let the regular aggregate scan resolve that case. */
int db_disk_edge_id(db_table_t *table, int last, unsigned long *id)
{
    size_t index;
    unsigned long slot;
    disk_range_t *range;
    disk_location_t *edit;
    if (!db_disk_count(table)) { *id = 0; return 1; }
    if (db_disk_indexed(table)) {
        db_disk_table_t *disk;
        disk = table->disk;
        if (!disk->tail) { *id = disk->meta[last ? 2 : 1]; return 1; }
        /* Updates retain their ID. Appended IDs follow the high-water
         * mark, even when the last original row was already deleted. */
        slot = last ? disk->slots - 1 : 0;
        for (;;) {
            live_version_t x;
            db_status_t found;
            found = db_tail_find(disk->tail->rows, slot, &x);
            if (found == DB_DONE) break;
            if (found != DB_ROW) return 0;
            if (x.page != (live_u32_t)U32_MAX_VALUE) { *id = (unsigned long)x.id; return 1; }
            if (last ? !slot : slot + 1 >= disk->slots) return 0;
            if (last) slot--; else slot++;
        }
        if (!disk->explicit_ids) *id = slot + 1;
        else if (!slot) *id = disk->meta[1];
        else if (slot + 1 == disk->base_slots) *id = disk->meta[2];
        else return 0;
        return 1;
    }
    index = last ? ds_vec_size(&table->disk->ranges) - 1 : 0;
    range = (disk_range_t *)ds_vec_at(&table->disk->ranges, index);
    slot = range->first_slot + (last ? range->count - 1 : 0);
    edit = (disk_location_t *)ds_rh_map_get(&table->disk->edits, &slot);
    if (edit && edit->page == U32_MAX_VALUE) return 0;
    *id = last ? range->last_id : range->first_id;
    return 1;
}

void db_add_page_stats(db_page_scan_stats_t *to, const db_page_scan_stats_t *from)
{
    to->ranges += from->ranges;
    to->base_rows += from->base_rows;
    to->replacements += from->replacements;
    to->page_reads += from->page_reads;
}

void db_page_scan_stats(const db_stmt_t *s, db_page_scan_stats_t *out)
{
    size_t i;
    const db_join_t *joins;
    const db_derived_t *d;
    if (!out) return;
    if (!s) { memset(out, 0, sizeof(*out)); return; }
    *out = s->page_stats;
    /* Closed set inputs have already transferred their counters. */
    if (s->compound) for (d = s->sources; d; d = d->next) {
        db_page_scan_stats_t child;
        if (!d->arm_label || !d->query->read_guard) continue;
        db_page_scan_stats(d->query, &child);
        db_add_page_stats(out, &child);
    }
    joins = (const db_join_t *)s->joins.data;
    for (i = 0; i < ds_vec_size(&s->joins); i++) {
        const db_stmt_t *reader;
        reader = joins[i].page_reader;
        if (!reader) continue;
        db_add_page_stats(out, &reader->page_stats);
        if (reader->disk_scan) out->page_reads += reader->disk_scan->stream.pager.misses;
    }
    if (s->disk_scan) out->page_reads += s->disk_scan->stream.pager.misses;
}

void db_disk_close(db_stmt_t *s)
{
    db_disk_scan_t *scan;
    scan = s->disk_scan;
    if (!scan) return;
    block_unpin(s->db, scan);
    db_row_destroy(s->db, scan->row, ds_vec_size(&s->table->columns));
    s->page_stats.page_reads += scan->stream.pager.misses;
    db_free(s->db, scan->spare);
    if (scan->side) {
        s->page_stats.page_reads += scan->side->pager.misses;
        ds_pager_discard(&scan->side->pager);
        db_free(s->db, scan->side);
    }
    ds_pbtree_iter_destroy(&scan->walk.iter);
    db_isnap_bulk_close(s->db, scan->walk.bulk);
    if (scan->pager_ready) ds_pager_discard(&scan->stream.pager);
    db_free(s->db, scan->changes);
    db_free(s->db, scan->reverse);
    db_free(s->db, scan->intervals);
    db_free(s->db, scan->batch);
    db_free(s->db, scan->list);
    db_free(s->db, scan);
    s->disk_scan = NULL;
}

/* Variable-width records have no backward links. Build a directory for
 * one selected block, retaining only an ID and byte location per record. */
static db_status_t index_reverse_block(db_stmt_t *s, db_disk_scan_t *scan)
{
    size_t i, col;
    snapshot_stream_t *stream;
    stream = &scan->stream;
    if (!scan->reverse) {
        scan->reverse = (reverse_record_t *)db_alloc(s->db, DISK_RANGE_ROWS * sizeof(*scan->reverse));
        if (!scan->reverse) return db_alloc_error(s->db);
    }
    for (i = 0; i < scan->remaining && stream->status == DB_OK; i++) {
        scan->reverse[i].id = next_id(stream, &scan->ids);
        scan->reverse[i].values = bookmark(stream);
        for (col = 0; col < ds_vec_size(&s->table->columns) && stream->status == DB_OK; col++)
            skip_cell(stream, (db_column_t *)ds_vec_at(&s->table->columns, col));
    }
    return stream->status;
}

/* A bound's INTEGER value of a key interval's term; 0 for another type
 * (the WHERE then reads the rows), -1 for NULL (no key in the interval). */
static int interval_bound(db_stmt_t *s, const db_expr_t *e, long *out)
{
    db_value_t v;
    if (e->op == OP_PARAM) v = ((db_parameter_t *)ds_vec_at(&s->parameters, e->index))->value;
    else if (e->op == OP_LITERAL) v = e->value;
    else return 0;
    if (v.type == DB_NULL) return -1;
    if (v.type != DB_INTEGER) return 0;
    *out = v.u.basic.integer;
    return 1;
}

/* The INTEGER keys [*lo, *hi] of a WHERE of terms on an INTEGER primary
 * key alone (plan.c's key_interval), its bounds literals or parameters:
 * 1, or 0 when it cannot say (another type, ROW_ID, an outer value). */
static int key_interval_values(db_stmt_t *s, const db_expr_t *e, long *lo, long *hi)
{
    const db_expr_t *col, *bound;
    long a, b;
    int got, op, reversed;
    if (e->op == OP_AND) return key_interval_values(s, e->left, lo, hi) && key_interval_values(s, e->right, lo, hi);
    col = e->left;
    if (e->op == OP_BETWEEN || e->op == OP_BETWEEN_SYMMETRIC) {
        if (col->op != OP_COLUMN || col->index != s->table->primary) return 0;
        got = interval_bound(s, col->next, &a);
        if (got > 0) got = interval_bound(s, col->next->next, &b);
        if (got <= 0) {
            if (got < 0) *lo = 1, *hi = 0;
            return got < 0;
        }
        if (e->op == OP_BETWEEN_SYMMETRIC && a > b) { long t = a; a = b; b = t; }
        if (a > *lo) *lo = a;
        if (b < *hi) *hi = b;
        return 1;
    }
    op = e->op;
    reversed = col->op != OP_COLUMN;
    bound = reversed ? col : e->right;
    if (reversed) col = e->right;
    if (col->op != OP_COLUMN || col->index != s->table->primary) return 0;
    got = interval_bound(s, bound, &a);
    if (got < 0 && op == OP_NOT_DISTINCT) return 0;
    if (got <= 0) {
        if (got < 0) *lo = 1, *hi = 0;
        return got < 0;
    }
    if (reversed) op = op == OP_LT ? OP_GT : op == OP_GT ? OP_LT : op == OP_LE ? OP_GE : op == OP_GE ? OP_LE : op;
    switch (op) {
    case OP_EQ: case OP_NOT_DISTINCT:
        if (a > *lo) *lo = a;
        if (a < *hi) *hi = a;
        return 1;
    case OP_GE: if (a > *lo) *lo = a; return 1;
    case OP_GT: if (a == LONG_MAX) { *lo = 1; *hi = 0; return 1; } if (a + 1 > *lo) *lo = a + 1; return 1;
    case OP_LE: if (a < *hi) *hi = a; return 1;
    case OP_LT: if (a == LONG_MIN) { *lo = 1; *hi = 0; return 1; } if (a - 1 < *hi) *hi = a - 1; return 1;
    default: return 0;
    }
}

static db_status_t count_range(db_stmt_t *s, disk_range_t *range, int *covered)
{
    db_value_t cells[DB_MAX_COLUMNS], result;
    db_status_t status;
    long lo, hi, first, last;
    int end;
    *covered = 0;
    for (end = 0; end < 2; end++) {
        s->left_id = end ? range->last_id : range->first_id;
        if (s->table->primary != DB_NONE)
            cells[s->table->primary] = end ? range->key_max : range->key_min;
        status = db_eval(s, s->predicate, cells, &result);
        if (status != DB_OK) return status;
        if (result.type != DB_BOOLEAN || !result.u.basic.integer) break;
    }
    if (end == 2) {
        s->covered_count += range->live_count;
        *covered = 1;
        return DB_OK;
    }
    /* A block in part: when its live rows' distinct INTEGER keys, all
     * between its ends, are as many as the integers there (so every one),
     * and no row of the table changed, the keys in the interval count
     * without reading them. */
    if (s->table->primary == DB_NONE || range->key_min.type != DB_INTEGER || range->key_max.type != DB_INTEGER ||
        disk_edit_count(s->table->disk) || !range->live_count ||
        (unsigned long)(range->key_max.u.basic.integer - range->key_min.u.basic.integer) != range->live_count - 1)
        return DB_OK;
    lo = LONG_MIN;
    hi = LONG_MAX;
    if (!key_interval_values(s, s->where, &lo, &hi)) return DB_OK;
    first = range->key_min.u.basic.integer > lo ? range->key_min.u.basic.integer : lo;
    last = range->key_max.u.basic.integer < hi ? range->key_max.u.basic.integer : hi;
    if (first <= last) s->covered_count += (unsigned long)(last - first) + 1;
    *covered = 1;
    return DB_OK;
}

/* Long primary-key walks over short runs and batches of random
 * probes can revisit the same pages thousands of times. Use the DSA
 * pager, keeping at most 128 frames and spending at most an eighth
 * of the remaining budget on frame data. Point probes, short walks
 * and long contiguous runs retain the two-frame path. */
static size_t walk_frames(db_stmt_t *s, db_disk_scan_t *scan)
{
    db_disk_table_t *disk;
    size_t frames, pages, count;
    if (!scan->ordered && !scan->bulk_count) return 2;
    count = scan->bulk_count ? scan->bulk_count : s->limit;
    if (count < 64) return 2;
    disk = s->table->disk;
    if (!scan->bulk_count && disk->meta[0] <= disk->base_slots / 4) return 2;
    pages = disk->end / PAYLOAD_BYTES - disk->start / PAYLOAD_BYTES + 1;
    frames = db_memory_room(s->db) / (8 * DB_PAGE_BYTES);
    if (frames > 128) frames = 128;
    if (frames > count / 4) frames = count / 4;
    if (frames > pages + 2) frames = pages + 2;
    return frames > 2 ? frames : 2;
}

static db_status_t scan_pager(db_stmt_t *s, db_disk_scan_t *scan)
{
    size_t frames;
    ds_status_t rc;
    if (scan->pager_ready) return DB_OK;
    frames = walk_frames(s, scan);
    rc = ds_pager_init(&scan->stream.pager, s->db->read_store, frames, NULL, &s->db->context);
    if (rc == DS_ERR_ALLOC && frames > 2)
        rc = ds_pager_init(&scan->stream.pager, s->db->read_store, 2, NULL, &s->db->context);
    if (rc != DS_OK) return db_store_error(s->db, rc);
    scan->pager_ready = 1;
    return DB_OK;
}

/* Whether the cursor reads range index from the block cache: key lookups
 * confined to at most two blocks at once, and forward
 * scans of a whole table that fits the cache from their second read of a
 * block, so one-off queries still decode only the rows they consume. */
static int block_wanted(db_stmt_t *s, int use_slots, size_t index)
{
    db_disk_table_t *disk;
    db_error_t saved_error;
    db_status_t saved_kind;
    disk = s->table->disk;
    if (disk->index || s->page_own || s->id_order < 0) return 0;
    /* An IN list over the primary key reads few blocks, each at its keys,
     * when a block surely fits the cache: a failed attempt decodes twice. */
    if (use_slots)
        return s->probe_list && s->probe_values && s->table->primary != DB_NONE &&
               ((disk_range_t *)ds_vec_at(&disk->ranges, index))->estimate <= s->db->config.memory_limit / 8;
    if (s->page_key_lower || s->page_key_upper)
        return s->table->primary != DB_NONE && s->scan_end - s->scan_first <= 2;
    if (s->lookup || s->lower_id || s->upper_id || disk->estimate > s->db->config.memory_limit / 4)
        return 0;
    if (!disk->touched) {
        saved_error = s->db->error;
        saved_kind = s->db->allocation_error;
        disk->touched = (unsigned char *)db_calloc(s->db, ds_vec_size(&disk->ranges), 1);
        if (!disk->touched) {
            s->db->error = saved_error;
            s->db->allocation_error = saved_kind;
            return 0;
        }
    }
    if (disk->touched[index]) return 1;
    disk->touched[index] = 1;
    return 0;
}

static void block_discard(db_t *db, db_disk_block_t *b, size_t width)
{
    size_t i;
    if (!b) return;
    for (i = 0; i < b->count; i++) db_row_destroy(db, b->rows[i], width);
    db_free(db, b->rows);
    db_free(db, b->ids);
    db_free(db, b->slots);
    db_free(db, b);
}

/* The decoded copy of range index, loading it when absent. *out stays NULL
 * when the copy cannot be kept; the cursor then decodes the pages itself.
 * Running out of memory here is not an error. */
static db_status_t block_load(db_stmt_t *s, db_disk_scan_t *scan, size_t index,
                              db_disk_block_t **out)
{
    db_t *db;
    db_disk_table_t *disk;
    disk_range_t *range;
    db_disk_block_t *b;
    snapshot_stream_t *stream;
    const disk_location_t *edit;
    disk_location_t resume, edit_buffer;
    db_error_t saved_error;
    db_status_t saved_kind, status;
    db_value_t *row;
    snapshot_ids_t ids;
    unsigned long slot, id, i;
    size_t used, limit, width, pk;
    db = s->db;
    disk = s->table->disk;
    stream = &scan->stream;
    width = ds_vec_size(&s->table->columns);
    pk = s->table->primary;
    limit = db->config.memory_limit / 4;
    *out = NULL;
    saved_error = db->error;
    saved_kind = db->allocation_error;
    if (!disk->blocks) {
        disk->blocks = (db_disk_block_t **)db_calloc(db, ds_vec_size(&disk->ranges), sizeof(*disk->blocks));
        if (!disk->blocks) {
            db->error = saved_error;
            db->allocation_error = saved_kind;
            return DB_OK;
        }
    }
    b = disk->blocks[index];
    if (b == &oversized_block) return DB_OK;
    if (b) {
        if (b != db->block_newest) {
            if (b->older) b->older->newer = b->newer; else db->block_oldest = b->newer;
            b->newer->older = b->older;
            b->older = db->block_newest;
            b->newer = NULL;
            db->block_newest->newer = b;
            db->block_newest = b;
        }
        *out = b;
        return DB_OK;
    }
    status = scan_pager(s, scan);
    if (status != DB_OK) return status;
    range = (disk_range_t *)ds_vec_at(&disk->ranges, index);
    used = db->used;
    b = (db_disk_block_t *)db_calloc(db, 1, sizeof(*b));
    if (b) {
        b->rows = (db_value_t **)db_alloc(db, range->count * sizeof(*b->rows));
        b->ids = (unsigned long *)db_alloc(db, range->count * sizeof(*b->ids));
        b->slots = (unsigned long *)db_alloc(db, range->count * sizeof(*b->slots));
    }
    if (!b || !b->rows || !b->ids || !b->slots) {
        block_discard(db, b, width);
        db->error = saved_error;
        db->allocation_error = saved_kind;
        return DB_OK;
    }
    b->table = s->table;
    b->range = index;
    b->sorted = 1;
    seek_location(stream, range->start);
    ids = range->ids;
    slot = range->first_slot;
    for (i = 0; i < range->count && stream->status == DB_OK; i++, slot++) {
        id = next_id(stream, &ids);
        if (stream->status != DB_OK) break;
        row = read_values(stream, s->table);
        if (!row) break;
        s->page_stats.base_rows++;
        edit = edit_or_none(disk, slot, &edit_buffer, &status);
        if (status != DB_OK) {
            db_row_destroy(db, row, width);
            stream->status = status;
            break;
        }
        if (edit) {
            db_row_destroy(db, row, width);
            row = NULL;
            if (edit->page != U32_MAX_VALUE) {
                s->page_stats.replacements++;
                resume = bookmark(stream);
                seek_location(stream, *edit);
                row = read_values(stream, s->table);
                if (!row) break;
                seek_location(stream, resume);
                if (stream->status != DB_OK) { db_row_destroy(db, row, width); break; }
            }
        }
        if (!row) continue;
        if (pk == DB_NONE || (b->count && db_compare_values(&b->rows[b->count - 1][pk], &row[pk]) >= 0))
            b->sorted = 0;
        b->rows[b->count] = row;
        b->ids[b->count] = id;
        b->slots[b->count] = slot;
        b->count++;
        if (db->used - used > limit / 2) {
            block_discard(db, b, width);
            disk->blocks[index] = &oversized_block;
            return DB_OK;
        }
    }
    if (stream->status != DB_OK) {
        status = stream->status;
        block_discard(db, b, width);
        if (status != DB_NOMEM && status != DB_LIMIT) return status;
        db->error = saved_error;
        db->allocation_error = saved_kind;
        stream->status = DB_OK;
        return DB_OK;
    }
    b->bytes = db->used - used;
    b->older = db->block_newest;
    if (db->block_newest) db->block_newest->newer = b; else db->block_oldest = b;
    db->block_newest = b;
    db->block_bytes += b->bytes;
    disk->blocks[index] = b;
    *out = b;
    return DB_OK;
}

/* First position whose key is above bound (after) or at least bound. */
static size_t block_bound(const db_disk_block_t *b, const db_value_t *bound, int after)
{
    size_t lo, hi, mid, pk;
    int cmp;
    pk = b->table->primary;
    lo = 0;
    hi = b->count;
    while (lo < hi) {
        mid = lo + (hi - lo) / 2;
        cmp = db_compare_values(&b->rows[mid][pk], bound);
        if (cmp < 0 || (after && !cmp)) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

/* The rows of a sorted block inside the key window; WHERE still decides.
 * For an IN list the window spans the listed keys the block holds. */
static void block_window(const db_stmt_t *s, db_disk_scan_t *scan)
{
    const db_disk_block_t *b;
    const db_value_t *first, *last;
    size_t i, pk;
    b = scan->block;
    scan->at = 0;
    scan->stop = b->count;
    if (!b->sorted || !b->count) return;
    if (s->probe_list && s->probe_values && !s->scan_fallback) {
        pk = b->table->primary;
        first = last = NULL;
        for (i = 0; i < s->probe_value_count; i++) {
            if (db_compare_values(&s->probe_values[i], &b->rows[0][pk]) < 0) continue;
            if (db_compare_values(&s->probe_values[i], &b->rows[b->count - 1][pk]) > 0) break;
            if (!first) first = &s->probe_values[i];
            last = &s->probe_values[i];
        }
        if (!first) { scan->stop = 0; return; }
        scan->at = block_bound(b, first, 0);
        scan->stop = block_bound(b, last, 1);
        return;
    }
    if (s->page_key_lower) scan->at = block_bound(b, &s->page_lo_value, s->page_lo_open);
    if (s->page_key_upper) scan->stop = block_bound(b, &s->page_hi_value, !s->page_hi_open);
}

/* A table with 64-bit keys: the run covering key. Forward (forward > 0),
 * the first run whose last key is at least key, with *bound its last key
 * and v[4] its first; reverse, the last run whose first key is at most
 * key, with *bound its first key and v[4] its last. Each step reads the
 * directory, then the group's namespace; a group with no run beyond key
 * sends the search to the next group. */
static db_status_t key64_run(db_t *db, db_disk_table_t *disk, int forward, unsigned long key,
                             unsigned long *bound, unsigned long *v)
{
    unsigned long hi, lo, group, low, w[6];
    db_status_t status;
    hi = (key >> 16) >> 16;
    lo = key & U32_MAX_VALUE;
    for (;;) {
        if (DB_INTERRUPTED(db)) return DB_CANCELLED;
        status = db_isnap_advance(disk->index, disk->space + (forward ? 3 : 4), forward ? hi : U32_MAX_VALUE - hi,
                                  &group, w, NULL);
        if (status != DB_OK) return status;
        group = forward ? group : U32_MAX_VALUE - group;
        if (w[2] != group || (forward ? group < hi : group > hi))
            return db_fail(db, DB_CORRUPT, 0, "invalid key group directory");
        status = db_isnap_advance(disk->index, w[forward ? 0 : 1],
                                  group != hi ? 0 : forward ? lo : U32_MAX_VALUE - lo, &low, v, NULL);
        if (status == DB_OK) {
            low = forward ? low : U32_MAX_VALUE - low;
            *bound = ((group << 16) << 16) | low;
            return DB_OK;
        }
        if (status != DB_DONE) return status;
        if (group != hi) return db_fail(db, DB_CORRUPT, 0, "empty key group");
        if (forward ? hi == U32_MAX_VALUE : !hi) return DB_DONE;
        hi = forward ? hi + 1 : hi - 1;
        lo = forward ? 0 : U32_MAX_VALUE;
    }
}

/* Word 5 counts the remaining records in the direction of a scan.
 * Exact lookup and integrity checks use the canonical forward count
 * even when verifying the reverse directory. */
static db_status_t find_base_row(db_t *db, db_table_t *table, int primary,
                                 unsigned long key, int exact, unsigned long *v,
                                 db_index_walk_t *walk)
{
    unsigned long last, first, delta, length;
    db_disk_table_t *disk;
    db_status_t status;
    size_t position;
    disk = table->disk;
    if (primary && disk->key64) {
        status = key64_run(db, disk, primary > 0, key, primary > 0 ? &last : &first, v);
        if (status != DB_OK) return status;
        if (primary < 0) {
            last = v[4];
            v[4] = first;
            if (key > last && exact) return DB_DONE;
            if (key > last) key = last;
        } else first = v[4];
    } else if (primary < 0) {
        status = db_isnap_advance(disk->index, disk->space + 4, U32_MAX_VALUE - key, &first, v, walk);
        if (status != DB_OK) return status;
        first = U32_MAX_VALUE - first;
        last = v[4];
        v[4] = first;
        if (key > last && exact) return DB_DONE;
        if (key > last) key = last;
    } else {
        status = db_isnap_advance(disk->index, disk->space + (primary ? 3 : 2), key, &last, v, walk);
        if (status != DB_OK) return status;
        first = v[primary ? 4 : 2];
    }
    if (first > last || last - first >= DISK_RANGE_ROWS || !valid_record(disk, v))
        return db_fail(db, DB_CORRUPT, 0, "invalid indexed snapshot run");
    length = last - first + 1;
    if (!v[2] || v[2] + length - 1 > disk->base_last || v[3] + length > disk->base_slots ||
        v[3] % DISK_RANGE_ROWS + length > DISK_RANGE_ROWS || (!v[5] && length != 1) ||
        (table->primary != DB_NONE && v[4] > key_ceiling(table) - (length - 1)) ||
        (table->primary == DB_NONE && v[4]) ||
        (!disk->explicit_ids && v[2] != v[3] + 1) ||
        logical_position(v) + length * v[5] > disk->end)
        return db_fail(db, DB_CORRUPT, 0, "invalid indexed snapshot extent");
    if (first > key && exact) return DB_DONE;
    delta = first > key ? 0 : key - first;
    position = logical_position(v) + delta * v[5];
    index_position(v, position);
    v[2] += delta;
    v[3] += delta;
    if (table->primary != DB_NONE) v[4] += delta;
    if (walk) walk->stride = v[5];
    v[5] = primary < 0 && walk ? delta : length - delta - 1;
    return DB_OK;
}

static int compare_slot_numbers(const void *a, const void *b)
{
    unsigned long x, y;
    x = *(const unsigned long *)a;
    y = *(const unsigned long *)b;
    return (x > y) - (x < y);
}

/* Return the exact version, or merge the next unshadowed base key
 * with the next key in the post-compaction changes. Entries superseded
 * by an update or a deletion must never reappear through the old tree. */
static db_status_t find_indexed_run(db_t *db, db_table_t *table, int primary,
                                    unsigned long key, int exact, unsigned long *v,
                                    db_index_walk_t *walk)
{
    db_disk_table_t *disk;
    live_overlay_t *tail;
    live_version_t version, other;
    unsigned long slot, nearest;
    db_status_t status;
    int have;
    disk = table->disk;
    tail = disk->tail;
    if (!tail) return find_base_row(db, table, primary, key, exact, v, walk);
    have = 0;
    slot = 0;
    status = DB_DONE;
    if (primary) {
        status = exact ? db_tail_owner(tail->rows, key, &slot) :
                         db_tail_nearest(tail->rows, key, primary < 0, &nearest, &slot);
        if (status != DB_ROW && status != DB_DONE) return status;
    } else if (key > disk->base_last) {
        if (key > table->last_id) return DB_DONE;
        slot = disk->base_slots + (key - disk->base_last) - 1;
        status = DB_ROW;
    }
    if (status == DB_ROW) {
        status = db_tail_find(tail->rows, slot, &version);
        if (status == DB_DONE) return db_fail(db, DB_CORRUPT, 0, "missing live row version");
        if (status != DB_ROW) return status;
        if (version.page == (live_u32_t)U32_MAX_VALUE) return DB_DONE;
        have = 1;
    }
    for (;;) {
        if (have && (exact || version.key == key)) break;
        status = find_base_row(db, table, primary, key, exact, v, walk);
        if (status == DB_DONE && have) break;
        if (status != DB_OK) return status;
        if (have && (primary < 0 ? version.key >= v[4] : version.key <= v[4])) break;
        status = db_tail_find(tail->rows, v[3], &other);
        if (status == DB_DONE) return DB_OK;
        if (status != DB_ROW) return status;
        if (!primary) {
            slot = v[3];
            version = other;
            have = 1;
            if (version.page == (live_u32_t)U32_MAX_VALUE) return DB_DONE;
            break;
        }
        if (exact || v[4] == (primary < 0 ? 0 : key_ceiling(table))) return DB_DONE;
        if (DB_INTERRUPTED(db)) return DB_CANCELLED;
        key = primary < 0 ? v[4] - 1 : v[4] + 1;
    }
    live_words(&version, slot, v);
    return DB_OK;
}

static db_status_t find_indexed_row(db_t *db, db_table_t *table, int primary,
                                    unsigned long key, int exact, unsigned long *v)
{
    return find_indexed_run(db, table, primary, key, exact, v, NULL);
}

static int indexed_bound(const db_value_t *value, int primary, unsigned long *out)
{
    db_key_t key;
    unsigned long low;
    if (!db_primary_key(value, &key)) return 0;
    low = get32(key.bytes);
    if (get32(key.bytes + 4) != (primary && low >= KEY_SIGN ? U32_MAX_VALUE : 0)) return 0;
    *out = primary ? low ^ KEY_SIGN : low;
    return 1;
}

/* A key or ID bound in the table's stored form: 0 when it has none (not
 * an integer, or a key past the table's 32-bit key suffix). */
static int table_bound(const db_table_t *table, const db_value_t *value, int primary, unsigned long *out)
{
    db_key_t key;
    if (!primary || !key64_table(table)) return indexed_bound(value, primary, out);
    if (!db_primary_key(value, &key)) return 0;
    *out = (get32(key.bytes) | ((get32(key.bytes + 4) << 16) << 16)) ^ KEY64_SIGN;
    return 1;
}

/* Convert a multi-probe key to an ID. Sorting IDs preserves physical
 * order and removes duplicates before fetching any rows. DB_OK asks
 * the caller to use the normal scan for an unrepresentable bound. */
db_status_t db_disk_probe_id(db_stmt_t *s, const db_value_t *value, size_t *id)
{
    unsigned long key, v[6];
    db_status_t status;
    if (value->type == DB_NULL) return DB_DONE;
    if (!table_bound(s->table, value, !s->probe_row_id, &key)) return DB_OK;
    if (s->probe_row_id) {
        if (!key || key > s->table->last_id) return DB_DONE;
        *id = key;
    } else {
        db_isnap_probe(s->table->disk->index, 1);
        status = find_indexed_row(s->db, s->table, 1, key, 1, v);
        if (status == DB_DONE) return DB_DONE;
        if (status != DB_OK) return status;
        *id = v[2];
    }
    return DB_ROW;
}

/* Seek one exact ID or key, or start a primary-key walk inside a run. */
db_status_t db_disk_count_keys(db_stmt_t *s)
{
    db_disk_table_t *disk;
    db_index_walk_t walk;
    unsigned long klo, khi, key, last, first, from, to, v[6];
    long lo, hi;
    db_status_t status;
    disk = s->table->disk;
    if (!s->count_blocks || !disk->index || disk->key64 || wide_table(s->table) || s->table->primary == DB_NONE ||
        ((db_column_t *)ds_vec_at(&s->table->columns, s->table->primary))->type != DB_INTEGER || s->table->holes ||
        disk_edit_count(disk) || disk_ranges(disk) != base_ranges(disk) || s->scan_first >= s->scan_end)
        return DB_OK;
    lo = LONG_MIN;
    hi = LONG_MAX;
    if (!key_interval_values(s, s->where, &lo, &hi)) return DB_OK;
    s->scan_end = s->scan_first;
    if (lo < -2147483647L - 1) lo = -2147483647L - 1;
    if (hi > 2147483647L) hi = 2147483647L;
    if (lo > hi) return DB_OK;
    klo = (unsigned long)(lo + 2147483647L + 1);
    khi = (unsigned long)(hi + 2147483647L + 1);
    db_isnap_probe(disk->index, 1);
    memset(&walk, 0, sizeof(walk));
    for (key = klo;;) {
        if (DB_INTERRUPTED(s->db)) { status = DB_CANCELLED; break; }
        status = db_isnap_advance(disk->index, disk->space + 3, key, &last, v, &walk);
        if (status == DB_DONE) {
            status = DB_OK;
            break;
        }
        if (status != DB_OK) break;
        first = v[4];
        if (first > last || last - first >= DISK_RANGE_ROWS) {
            status = db_fail(s->db, DB_CORRUPT, 0, "invalid indexed snapshot run");
            break;
        }
        if (first > khi) break;
        from = first > klo ? first : klo;
        to = last < khi ? last : khi;
        s->covered_count += to - from + 1;
        if (last >= khi) break;
        key = last + 1;
    }
    ds_pbtree_iter_destroy(&walk.iter);
    return status;
}

db_status_t db_disk_seek_point(db_stmt_t *s, const db_value_t *id)
{
    db_disk_table_t *disk;
    db_disk_scan_t *scan;
    unsigned long low, high, v[6];
    db_index_walk_t walk;
    db_status_t status;
    int primary, ordered;
    if (s->scan_first >= s->scan_end) return DB_OK;
    if (id && id->type == DB_NULL) { s->scan_end = 0; return DB_OK; }
    primary = id == NULL;
    ordered = primary && (!s->page_key_lower || s->page_key_upper != s->page_key_lower);
    low = 0;
    high = key_ceiling(s->table);
    if (ordered) {
        /* Traversing a key directory does not allocate a top-N heap.
         * Large limits and unbounded scans can stream in key order even
         * when the configured sort memory would rule out the heap. */
        if (!s->key_order_plan || !s->limit || s->percent || s->with_ties) return DB_OK;
        if (s->key_order_plan < 0) primary = ordered = -1;
        if (s->page_key_lower) {
            if (!table_bound(s->table, &s->page_lo_value, 1, &low)) return DB_OK;
            if (s->page_lo_open && low == key_ceiling(s->table)) { s->scan_end = 0; return DB_OK; }
            if (s->page_lo_open) low++;
        }
        if (s->page_key_upper) {
            if (!table_bound(s->table, &s->page_hi_value, 1, &high)) return DB_OK;
            if (s->page_hi_open && !high) { s->scan_end = 0; return DB_OK; }
            if (s->page_hi_open) high--;
        }
        if (low > high) { s->scan_end = 0; return DB_OK; }
    } else if (!table_bound(s->table, primary ? &s->page_lo_value : id, primary, &low)) return DB_OK;
    disk = s->table->disk;
    db_isnap_probe(disk->index, primary);
    memset(&walk, 0, sizeof(walk));
    status = find_indexed_run(s->db, s->table, primary, ordered < 0 ? high : low, !ordered, v,
                              ordered ? &walk : NULL);
    if (status == DB_DONE || (status == DB_OK && ordered && (v[4] > high || v[4] < low))) {
        ds_pbtree_iter_destroy(&walk.iter);
        s->scan_end = 0;
        return DB_OK;
    }
    if (status != DB_OK) {
        ds_pbtree_iter_destroy(&walk.iter);
        return status;
    }
    scan = (db_disk_scan_t *)db_calloc(s->db, 1, sizeof(*scan));
    if (!scan) {
        ds_pbtree_iter_destroy(&walk.iter);
        return db_alloc_error(s->db);
    }
    scan->stream.db = s->db;
    scan->stream.magic = s->db->live ? "DSDL" : "DSDB";
    scan->direct = 1;
    scan->ordered = ordered;
    scan->stream.private_reader = ordered != 0;
    scan->walk = walk; /* Transfer the iterator and its copied value. */
    scan->stop_key = ordered < 0 ? low : high;
    if (ordered) s->order_done = 1;
    memcpy(scan->target, v, sizeof(v));
    s->disk_scan = scan;
    return DB_OK;
}

static db_status_t next_indexed_key(db_stmt_t *s, db_disk_scan_t *scan)
{
    db_status_t status;
    live_overlay_t *tail;
    unsigned long *v, slot, key;
    int reverse;
    v = scan->target;
    reverse = scan->ordered < 0;
    if (!scan->ordered || (reverse ? v[4] <= scan->stop_key : v[4] >= scan->stop_key))
        return DB_DONE;
    key = reverse ? v[4] - 1 : v[4] + 1;
    tail = s->table->disk->tail;
    /* A base run has consecutive keys, IDs and slots of equal encoded
     * width. If the adjacent slot is untouched, no other live key can
     * sort between these two rows. A tail record has no such promise. */
    slot = reverse ? v[3] - 1 : v[3] + 1;
    status = DB_DONE;
    if (tail && v[5] && v[5] != U32_MAX_VALUE) {
        live_version_t x;
        status = db_tail_find(tail->rows, slot, &x);
        if (status != DB_ROW && status != DB_DONE) return status;
    }
    if (v[5] && v[5] != U32_MAX_VALUE && status == DB_DONE) {
        size_t position;
        position = logical_position(v);
        index_position(v, reverse ? position - scan->walk.stride : position + scan->walk.stride);
        v[2] = reverse ? v[2] - 1 : v[2] + 1;
        v[3] = slot;
        v[4] = key;
        v[5]--;
    } else {
        status = find_indexed_run(s->db, s->table, reverse ? -1 : 1, key, 0, v, &scan->walk);
        if (status != DB_OK) return status;
        if (reverse ? v[4] < scan->stop_key : v[4] > scan->stop_key) return DB_DONE;
    }
    db_row_destroy(s->db, scan->row, ds_vec_size(&s->table->columns));
    scan->row = NULL;
    return DB_OK;
}

static db_status_t read_indexed_point(db_stmt_t *s, db_disk_scan_t *scan, const db_value_t **out)
{
    snapshot_stream_t *stream;
    db_status_t status;
    unsigned long *v;
    if (DB_INTERRUPTED(s->db)) return DB_CANCELLED;
    if (scan->row) {
        status = next_indexed_key(s, scan);
        if (status != DB_OK) return status;
    }
    status = scan_pager(s, scan);
    if (status != DB_OK) return status;
    stream = &scan->stream;
    v = scan->target;
    scan->current.page = v[0];
    scan->current.offset = v[1];
    seek_location(stream, scan->current);
    if (stream->status != DB_OK) return stream->status;
    scan->ids.explicit_ids = s->table->disk->explicit_ids && v[5] != U32_MAX_VALUE;
    scan->ids.maximum = s->table->last_id;
    scan->ids.previous = v[2] - 1;
    s->left_id = next_id(stream, &scan->ids);
    if (stream->status != DB_OK) return stream->status;
    scan->row = read_values(stream, s->table);
    if (!scan->row) return stream->status;
    if (s->left_id != v[2] || indexed_key(s->table, scan->row) != v[4] ||
        (v[5] != U32_MAX_VALUE && stream->number * PAYLOAD_BYTES + stream->position > s->table->disk->end))
        return db_fail(s->db, DB_CORRUPT, 0, "snapshot index does not match stored row");
    scan->slot = v[3] + 1;
    if (scan->secondary && v[5] == U32_MAX_VALUE) s->page_stats.replacements++;
    else s->page_stats.base_rows++;
    s->page_stats.ranges++;
    *out = scan->row;
    return DB_ROW;
}

/* The column's posting kind in the table's base, POSTING_NONE without. */
static int secondary_kind(const db_table_t *table, size_t column)
{
    size_t i;
    if (!db_disk_indexed(table)) return POSTING_NONE;
    for (i = 0; i < table->disk->secondary.count; i++)
        if (table->disk->secondary.columns[i] == column) return table->disk->secondary.kinds[i];
    return POSTING_NONE;
}

int db_disk_secondary_code(const db_table_t *table, size_t column, const db_value_t *value,
                           long *code, int *exact)
{
    return posting_code(secondary_kind(table, column), value, 1, code, exact);
}

unsigned long db_disk_secondary_key(long code)
{
    return code_key(code);
}

int db_disk_secondary_ordered(const db_table_t *table, size_t column)
{
    int kind;
    kind = secondary_kind(table, column);
    return kind != POSTING_NONE && kind != POSTING_TEXT && kind != POSTING_BINARY && kind != POSTING_LEXEMES;
}

int db_disk_secondary_lexemes(const db_table_t *table, size_t column)
{
    return secondary_kind(table, column) == POSTING_LEXEMES;
}

int db_disk_secondary_column(const db_table_t *table, size_t column)
{
    return secondary_kind(table, column) != POSTING_NONE;
}

/* A cursor over the secondary postings of the statement's column, merged
 * with the live tail's changed slots; NULL (DB_OK) to scan instead.
 * Recheck eligibility on each execution of a prepared statement. On
 * fallback the original WHERE and the regular scan are still intact. */
static db_status_t secondary_open(db_stmt_t *s, db_disk_scan_t **out)
{
    size_t ordinal, n, bytes;
    db_status_t saved;
    posting_changes_t *changes;
    live_overlay_t *tail;
    db_disk_scan_t *scan;
    *out = NULL;
    if (s->disk_scan || s->id_order < 0 || !s->db->settings[DB_SETTING_PAGED_SECONDARY] ||
        db_rls_present(s->db) || s->scan_first >= s->scan_end) return DB_OK;
    ordinal = posting_ordinal(s->table, s->page_secondary_column);
    if (ordinal == DB_NONE) return DB_OK;
    scan = (db_disk_scan_t *)db_calloc(s->db, 1, sizeof(*scan));
    if (!scan) return db_alloc_error(s->db);
    tail = s->table->disk->tail;
    n = tail ? db_tail_count(tail->rows) : 0;
    /* The tail's codes give the changed slots once the keys are known
     * (coded_changes). */
    if (n && tail_coded(s->table->disk)) n = 0;
    if (n) {
        bytes = sizeof(*changes) + n * sizeof(unsigned long);
        saved = s->db->allocation_error;
        changes = bytes <= db_memory_room(s->db) / 4 ?
            (posting_changes_t *)db_calloc(s->db, 1, bytes) : NULL;
        if (!changes) {
            db_free(s->db, scan);
            s->db->allocation_error = saved;
            return DB_OK;
        }
        changes->slots = (unsigned long *)(changes + 1);
        changes->count = db_tail_slots(tail->rows, changes->slots);
        qsort(changes->slots, changes->count, sizeof(unsigned long), compare_slot_numbers);
        scan->changes = changes;
    }
    scan->stream.db = s->db;
    scan->stream.magic = s->db->live ? "DSDL" : "DSDB";
    scan->stream.private_reader = 1;
    scan->secondary = 1;
    scan->posting_ordinal = ordinal;
    *out = scan;
    return DB_OK;
}

/* The changed slots whose versions had a key the scan seeks, from the
 * tail's codes, in slot order: 0 when memory refused them (the scan
 * goes, and the caller reads every row instead). */
static int coded_changes(db_stmt_t *s, db_disk_scan_t *scan)
{
    posting_changes_t *changes;
    unsigned long lo, hi, *slots;
    size_t k, count, capacity, n, intervals;
    db_status_t saved, status;
    if (!tail_coded(s->table->disk)) return 1;
    saved = s->db->allocation_error;
    slots = NULL;
    count = capacity = 0;
    status = DB_OK;
    intervals = scan->ranged ? scan->interval_count : 1;
    for (k = 0; status == DB_OK && k < intervals; k++) {
        lo = scan->ranged ? scan->intervals[2 * k] : scan->posting_key;
        hi = scan->ranged ? scan->intervals[2 * k + 1] : scan->posting_key;
        status = db_tail_code_slots(s->table->disk->tail->rows, scan->posting_ordinal, lo << 16 << 16,
                                    (hi << 16 << 16) | U32_MAX_VALUE, &slots, &count, &capacity);
    }
    changes = status == DB_OK ? (posting_changes_t *)db_calloc(s->db, 1, sizeof(*changes) + (count ? count : 1) *
                                                                sizeof(unsigned long)) : NULL;
    if (!changes) {
        db_free(s->db, slots);
        db_clear_error(s->db);
        s->db->allocation_error = saved;
        return 0;
    }
    changes->slots = (unsigned long *)(changes + 1);
    if (count > 1) qsort(slots, count, sizeof(unsigned long), compare_slot_numbers);
    for (k = n = 0; k < count; k++)
        if (!n || slots[k] != changes->slots[n - 1]) changes->slots[n++] = slots[k];
    db_free(s->db, slots);
    changes->count = n;
    changes->coded = 1;
    scan->changes = changes;
    return 1;
}

static db_status_t count_postings(db_stmt_t *s, db_disk_scan_t *scan, unsigned long key, unsigned long limit,
                                  unsigned long *count);
static int counts_matches(const db_stmt_t *s);
static int equality_alone(const db_stmt_t *s);
static int range_alone(const db_stmt_t *s);
static unsigned long seek_limit(const db_stmt_t *s);
static int list_entry(const db_disk_table_t *disk, const unsigned long *words);
static db_status_t list_corrupt(db_stmt_t *s);
static db_status_t next_posting(db_stmt_t *s, db_disk_scan_t *scan, size_t ordinal, unsigned long encoded,
                                unsigned long *next, unsigned long *v);
static db_status_t read_indexed_point(db_stmt_t *s, db_disk_scan_t *scan, const db_value_t **out);

/* Whether a statement may count a posting column's matches from its
 * postings: COUNT of them alone, its WHERE the condition the postings
 * answer (alone), the column's keys exact (EXACT_KEY), the table
 * unchanged since its base. */
static int counts_postings(const db_stmt_t *s, size_t ordinal, int alone)
{
    const db_disk_table_t *disk;
    disk = s->table->disk;
    return alone && counts_matches(s) && ordinal < 64 && ((disk->exact_keys[ordinal / 32] >> (ordinal % 32)) & 1) &&
           (!disk->tail || !db_tail_count(disk->tail->rows)) && !disk_edit_count(disk) && !s->table->holes &&
           disk->slots == disk->base_slots;
}

/* COUNT of an equality's rows from its key's postings: an exact code is
 * the value's; a hash is one stored value's, whose first row tells
 * whether it is the query's. */
static db_status_t count_value(db_stmt_t *s, db_disk_scan_t *scan, int exact, unsigned long key,
                               const db_value_t *value, unsigned long *count)
{
    unsigned long next, v[6];
    const db_value_t *row, *cell;
    db_status_t status;
    int kind;
    kind = secondary_kind(s->table, s->page_secondary_column);
    if ((kind == POSTING_INTEGER || kind == POSTING_DATE) && !exact) return DB_DONE;
    if (kind != POSTING_INTEGER && kind != POSTING_DATE && kind != POSTING_TEXT && kind != POSTING_BINARY)
        return DB_DONE;
    /* An INTEGER's code is its low 32 bits; a DATE's days past
     * CODE_DAYS share the end codes. */
    if (kind == POSTING_INTEGER && (value->u.basic.integer < CODE_MIN || value->u.basic.integer > CODE_MAX))
        return DB_DONE;
    if (kind == POSTING_DATE && (value->u.temporal.day - CODE_EPOCH_DAY >= CODE_DAYS ||
                                 value->u.temporal.day - CODE_EPOCH_DAY <= -CODE_DAYS))
        return DB_DONE;
    status = count_postings(s, scan, key, (unsigned long)-1, count);
    if (status != DB_OK || !*count || kind == POSTING_INTEGER || kind == POSTING_DATE) return status;
    ds_pbtree_iter_destroy(&scan->walk.iter);
    memset(&scan->walk.iter, 0, sizeof(scan->walk.iter));
    scan->posting_space = (unsigned long)-1;
    next = 0;
    status = next_posting(s, scan, scan->posting_ordinal, key, &next, v);
    if (status == DB_DONE || (status == DB_CORRUPT && s->db->error.code != DB_CORRUPT))
        return db_fail(s->db, DB_CORRUPT, 0, "invalid snapshot secondary posting");
    if (status != DB_ROW) return status;
    scan->stream.db = s->db;
    scan->stream.magic = s->db->live ? "DSDL" : "DSDB";
    memcpy(scan->target, v, sizeof(v));
    status = read_indexed_point(s, scan, &row);
    if (status != DB_ROW) return status;
    cell = row + s->page_secondary_column;
    if (cell->type == DB_NULL || stored_key(kind, cell) != key)
        return db_fail(s->db, DB_CORRUPT, 0, "secondary posting does not match stored row");
    /* The stored value against the query's, as the posting codes read
     * them: a TEXT's bytes without a CHAR's padding, a BYTEA's bytes. */
    if (value->type != cell->type ||
        (kind == POSTING_TEXT ? db_text_key_size(value) != db_text_key_size(cell) ||
                                memcmp(value->u.basic.text.data, cell->u.basic.text.data, db_text_key_size(cell))
                              : value->u.basic.text.size != cell->u.basic.text.size ||
                                memcmp(value->u.basic.text.data, cell->u.basic.text.data, cell->u.basic.text.size)))
        *count = 0;
    return DB_OK;
}

db_status_t db_disk_seek_secondary(db_stmt_t *s, const db_value_t *value)
{
    db_disk_scan_t *scan;
    db_status_t status;
    long code;
    int exact;
    if (db_disk_secondary_code(s->table, s->page_secondary_column, value, &code, &exact) != 1) return DB_OK;
    status = secondary_open(s, &scan);
    if (status != DB_OK || !scan) return status;
    scan->posting_key = code_key(code);
    if (counts_postings(s, scan->posting_ordinal, equality_alone(s))) {
        /* COUNT of the value's rows: its postings' number. */
        unsigned long n;
        s->disk_scan = scan;
        status = count_value(s, scan, exact, scan->posting_key, value, &n);
        if (status != DB_DONE) {
            db_disk_close(s);
            if (status != DB_OK) return status;
            s->covered_count += (size_t)n;
            s->scan_end = s->scan_first;
            return DB_OK;
        }
        db_clear_error(s->db);
        s->disk_scan = NULL;
        ds_pbtree_iter_destroy(&scan->walk.iter);
        memset(&scan->walk.iter, 0, sizeof(scan->walk.iter));
        scan->posting_space = (unsigned long)-1;
    }
    if (db_isnap_lists(s->table->disk->index)) {
        /* Past seek_limit, a scan reads faster. */
        unsigned long n, limit;
        limit = seek_limit(s);
        s->disk_scan = scan;
        status = count_postings(s, scan, scan->posting_key, limit + 1, &n);
        if (status != DB_OK || n > limit) {
            db_disk_close(s);
            return status;
        }
        s->disk_scan = NULL;
        ds_pbtree_iter_destroy(&scan->walk.iter);
        memset(&scan->walk.iter, 0, sizeof(scan->walk.iter));
        scan->posting_space = (unsigned long)-1;
    }
    if (!coded_changes(s, scan)) {
        db_free(s->db, scan);
        return DB_OK;
    }
    s->disk_scan = scan;
    return DB_OK;
}

/* The most postings a seek reads rows by before a scan costs less: the
 * scan tests the WHERE on every row, the seek on the rows its postings
 * name, each read by itself. */
static unsigned long seek_limit(const db_stmt_t *s)
{
    unsigned long rows, test;
    rows = s->table->disk->secondary.layout.rows;
    test = (unsigned long)db_test_cost(s->predicate);
    return rows / (DB_SEEK_ROW_COST + test) * (DB_SCAN_ROW_COST + test);
}

/* The postings within the scan's intervals, their number counted up to
 * past limit: a list counts by its entry's word, unread. */
static db_status_t count_intervals(db_stmt_t *s, db_disk_scan_t *scan, unsigned long limit, unsigned long *count)
{
    const db_postings_t *p;
    unsigned long base, mask, space, key, end_space, end_key, found, found_space, words[6];
    size_t k;
    db_status_t status;
    p = &s->table->disk->secondary.layout;
    mask = p->width - 1;
    *count = 0;
    status = DB_OK;
    for (base = 0; base < p->rows && *count <= limit && status == DB_OK; base += p->width)
        for (k = 0; k < scan->interval_count && *count <= limit && status == DB_OK; k++) {
            db_posting_key(p, scan->posting_ordinal, scan->intervals[2 * k], base, &space, &key);
            db_posting_key(p, scan->posting_ordinal, scan->intervals[2 * k + 1], base + mask, &end_space, &end_key);
            ds_pbtree_iter_destroy(&scan->walk.iter);
            memset(&scan->walk.iter, 0, sizeof(scan->walk.iter));
            while (*count <= limit) {
                if (DB_INTERRUPTED(s->db)) {
                    status = DB_CANCELLED;
                    break;
                }
                status = db_isnap_entry(s->table->disk->index, &scan->walk, space, key, end_space + 1, &found_space,
                                        &found, words);
                if (status != DB_OK) break;
                if (found_space == end_space && found > end_key) {
                    status = DB_DONE;
                    break;
                }
                if (!list_entry(s->table->disk, words)) (*count)++;
                else if (words[2] < 2) {
                    status = list_corrupt(s);
                    break;
                } else *count += words[2];
                if (found != U32_MAX_VALUE) {
                    space = found_space;
                    key = found + 1;
                } else if (found_space < end_space) {
                    space = found_space + 1;
                    key = 0;
                } else {
                    status = DB_DONE;
                    break;
                }
            }
            if (status == DB_DONE) status = DB_OK;
        }
    ds_pbtree_iter_destroy(&scan->walk.iter);
    memset(&scan->walk.iter, 0, sizeof(scan->walk.iter));
    scan->posting_space = (unsigned long)-1;
    return status;
}

/* Whether the intervals' postings are the rows their condition holds
 * for: an INTEGER's codes are its values; a DATE's are, but for the end
 * codes that the days past CODE_DAYS share, which no end may reach. */
static int exact_intervals(const db_stmt_t *s, const db_disk_scan_t *scan)
{
    size_t k;
    long code;
    int kind;
    kind = secondary_kind(s->table, s->page_secondary_column);
    if (kind == POSTING_INTEGER) return 1;
    if (kind != POSTING_DATE) return 0;
    for (k = 0; k < 2 * scan->interval_count; k++) {
        code = (long)(scan->intervals[k] ^ KEY_SIGN);
        if (code >= (long)KEY_SIGN) code -= (long)KEY_SIGN * 2;
        if (code != CODE_MIN && code != CODE_MAX && (code >= CODE_DAYS - 1 || code <= 1 - CODE_DAYS)) return 0;
    }
    return 1;
}

/* A range or an IN list: each stripe's postings within the intervals,
 * gathered (at most a stripe's width of them) and read in slot order. A
 * budget too small for a stripe's postings scans instead. */
db_status_t db_disk_seek_secondary_intervals(db_stmt_t *s, const unsigned long *pairs, size_t count)
{
    db_disk_scan_t *scan;
    db_status_t status, saved;
    size_t bytes;
    unsigned long width;
    width = s->table->disk->secondary.layout.width;
    bytes = (size_t)(width ? width : 1) * 6 * sizeof(unsigned long);
    if (db_disk_secondary_lexemes(s->table, s->page_secondary_column)) bytes += ((size_t)width + 7) / 8;
    if (bytes > db_memory_room(s->db) / 4) return DB_OK;
    status = secondary_open(s, &scan);
    if (status != DB_OK || !scan) return status;
    saved = s->db->allocation_error;
    scan->unique_slots = db_disk_secondary_lexemes(s->table, s->page_secondary_column);
    scan->batch = (unsigned long *)db_alloc(s->db, bytes);
    scan->intervals = (unsigned long *)db_alloc(s->db, (count ? count : 1) * 2 * sizeof(unsigned long));
    if (!scan->batch || !scan->intervals) {
        /* No room after all: the scan reads every row instead. */
        db_free(s->db, scan->batch);
        db_free(s->db, scan->intervals);
        db_free(s->db, scan->changes);
        db_free(s->db, scan);
        s->db->allocation_error = saved;
        return DB_OK;
    }
    if (count) memcpy(scan->intervals, pairs, count * 2 * sizeof(unsigned long));
    scan->interval_count = count;
    scan->ranged = 1;
    if (!coded_changes(s, scan)) {
        db_free(s->db, scan->batch);
        db_free(s->db, scan->intervals);
        db_free(s->db, scan);
        return DB_OK;
    }
    s->disk_scan = scan;
    if (db_isnap_lists(s->table->disk->index)) {
        /* Lists count the intervals' postings by their entries: COUNT of
         * exact ones is that; past seek_limit, a scan reads faster. */
        unsigned long n, limit;
        int exact;
        exact = counts_postings(s, scan->posting_ordinal, range_alone(s)) && exact_intervals(s, scan);
        limit = exact ? (unsigned long)-1 : seek_limit(s);
        status = count_intervals(s, scan, limit, &n);
        if (status != DB_OK || exact || n > limit) db_disk_close(s);
        if (status != DB_OK) return status;
        if (exact) {
            s->covered_count += (size_t)n;
            s->scan_end = s->scan_first;
        }
    }
    return DB_OK;
}

/* ---- reading posting lists --------------------------------------------- */

static int list_entry(const db_disk_table_t *disk, const unsigned long *words)
{
    return words[5] != 0 && db_isnap_lists(disk->index);
}

static db_status_t list_corrupt(db_stmt_t *s)
{
    return db_fail(s->db, DB_CORRUPT, 0, "invalid snapshot posting list");
}

static db_status_t list_varint(db_stmt_t *s, db_disk_scan_t *scan, posting_list_t *l, unsigned long *out)
{
    unsigned long v;
    unsigned shift;
    db_status_t status;
    v = 0;
    for (shift = 0; shift < 64; shift += 7) {
        unsigned char c;
        if (l->at == l->size) {
            size_t n;
            if (!l->bytes) return list_corrupt(s);
            n = l->bytes < sizeof(l->window) ? (size_t)l->bytes : sizeof(l->window);
            status = db_isnap_list_read(s->table->disk->index, &scan->walk, &l->page, &l->offset, l->window, n);
            if (status != DB_OK) return status;
            l->bytes -= n;
            l->at = 0;
            l->size = n;
        }
        c = l->window[l->at++];
        v |= (unsigned long)(c & 127) << shift;
        if (!(c & 128)) {
            *out = v;
            return DB_OK;
        }
    }
    return list_corrupt(s);
}

/* The list an entry names, whose first posting is at slot first. */
static db_status_t list_open(db_stmt_t *s, db_disk_scan_t *scan, const unsigned long *words, unsigned long first)
{
    const db_postings_t *p;
    posting_list_t *l;
    p = &s->table->disk->secondary.layout;
    if (!scan->list) {
        scan->list = (posting_list_t *)db_alloc(s->db, sizeof(*scan->list));
        if (!scan->list) return db_alloc_error(s->db);
    }
    l = scan->list;
    if ((words[5] & 255) != LIST_MARK || words[2] < 2 || words[2] > LIST_POSTINGS || !words[3] ||
        words[4] >= p->rows || first > words[4] || (first & ~(p->width - 1)) != (words[4] & ~(p->width - 1)))
        return list_corrupt(s);
    l->page = words[0];
    l->offset = words[1];
    l->left = words[2];
    l->bytes = words[3];
    l->final = words[4];
    l->flags = words[5] >> 8;
    l->base = first & ~(p->width - 1);
    l->at = l->size = 0;
    l->head = 1;
    memset(l->last, 0, sizeof(l->last));
    l->last[3] = first;
    return DB_OK;
}

/* The list's next posting as six words in v; DB_DONE after its last, whose
 * slot the entry names and after which no byte is left. */
static db_status_t list_next(db_stmt_t *s, db_disk_scan_t *scan, unsigned long *v)
{
    posting_list_t *l;
    unsigned long first[4], delta, step;
    db_status_t status;
    l = scan->list;
    if (!l || !l->left) return DB_DONE;
    if (l->head) {
        l->head = 0;
        status = list_varint(s, scan, l, &first[0]);
        if (status == DB_OK) status = list_varint(s, scan, l, &first[1]);
        if (status == DB_OK && !(l->flags & LIST_SLOT_IDS)) status = list_varint(s, scan, l, &first[2]);
        else first[2] = first[0] + 1;
        if (status == DB_OK) status = list_varint(s, scan, l, &first[3]);
        if (status != DB_OK) return status;
        if (first[0] != l->last[3]) return list_corrupt(s);
        index_position(l->last, (size_t)first[1]);
        l->last[2] = first[2];
        l->last[3] = first[0];
        l->last[4] = first[3];
        l->last[5] = 0;
    } else {
        unsigned long position;
        position = l->last[0] * PAYLOAD_BYTES + l->last[1];
        status = list_varint(s, scan, l, &step);
        if (status != DB_OK) return status;
        if (!step || l->last[3] + step < l->last[3]) return list_corrupt(s);
        l->last[3] += step;
        status = list_varint(s, scan, l, &delta);
        if (status != DB_OK) return status;
        if (!delta) return list_corrupt(s);
        index_position(l->last, (size_t)(position + delta));
        if (!(l->flags & LIST_SLOT_IDS)) {
            status = list_varint(s, scan, l, &delta);
            if (status != DB_OK) return status;
            if (!delta) return list_corrupt(s);
            l->last[2] += delta;
        } else l->last[2] = l->last[3] + 1;
        if (l->flags & LIST_SLOT_KEYS) l->last[4] += step;
        else if (!(l->flags & LIST_SAME_KEYS)) {
            status = list_varint(s, scan, l, &delta);
            if (status != DB_OK) return status;
            l->last[4] += unzigzag(delta);
        }
    }
    if ((l->last[3] & ~(s->table->disk->secondary.layout.width - 1)) != l->base ||
        l->last[3] >= s->table->disk->secondary.layout.rows || l->last[3] > l->final)
        return list_corrupt(s);
    l->left--;
    if (!l->left && (l->last[3] != l->final || l->bytes || l->at != l->size)) return list_corrupt(s);
    memcpy(v, l->last, sizeof(l->last));
    return DB_ROW;
}

static db_status_t posting_lower(void *arg, unsigned long space, unsigned long key,
                                 unsigned long *found, unsigned long *words)
{
    db_stmt_t *s;
    db_disk_scan_t *scan;
    s = (db_stmt_t *)arg;
    if (DB_INTERRUPTED(s->db)) return DB_CANCELLED;
    scan = s->disk_scan;
    /* The next stripe can be thousands of unrelated values away. Seek
     * from the root there, keeping the iterator only for duplicates. */
    if (scan->posting_space != space) {
        ds_pbtree_iter_destroy(&scan->walk.iter);
        memset(&scan->walk.iter, 0, sizeof(scan->walk.iter));
        scan->posting_space = space;
    }
    return db_isnap_advance(s->table->disk->index, space, key, found, words, &scan->walk);
}

/* The key's next base posting from slot *next on, as db_posting_next
 * finds it, a list's postings in turn (the scan's list). */
static db_status_t next_posting(db_stmt_t *s, db_disk_scan_t *scan, size_t ordinal, unsigned long encoded,
                                unsigned long *next, unsigned long *v)
{
    const db_disk_table_t *disk;
    const db_postings_t *p;
    unsigned long space, key, found, mask, slot, words[6];
    db_status_t status;
    disk = s->table->disk;
    if (!db_isnap_lists(disk->index))
        return db_posting_next(&disk->secondary.layout, ordinal, encoded, next, posting_lower, s, v);
    if (scan->list && scan->list->left) {
        status = list_next(s, scan, v);
        if (status == DB_ROW) *next = v[3] + 1;
        return status;
    }
    p = &disk->secondary.layout;
    mask = p->width - 1;
    while (*next < p->rows) {
        db_posting_key(p, ordinal, encoded, *next, &space, &key);
        status = posting_lower(s, space, key, &found, words);
        if (status != DB_OK && status != DB_DONE) return status;
        if (status == DB_OK && found < key) return DB_CORRUPT;
        if (status == DB_OK && (found & ~mask) == (key & ~mask)) {
            slot = (*next & ~mask) + (found & mask);
            if (list_entry(disk, words)) {
                status = list_open(s, scan, words, slot);
                if (status == DB_OK) status = list_next(s, scan, v);
                if (status == DB_ROW) *next = v[3] + 1;
                return status == DB_DONE ? list_corrupt(s) : status;
            }
            if (slot >= p->rows || words[3] != slot) return DB_CORRUPT;
            memcpy(v, words, sizeof(words));
            *next = slot + 1;
            return DB_ROW;
        }
        *next = (*next & ~mask) + p->width;
    }
    return DB_DONE;
}

static int compare_posting_slots(const void *a, const void *b)
{
    unsigned long x, y;
    x = ((const unsigned long *)a)[3];
    y = ((const unsigned long *)b)[3];
    return (x > y) - (x < y);
}

/* The next stripe's postings within the intervals, in slot order. */
static db_status_t stripe_postings(db_stmt_t *s, db_disk_scan_t *scan)
{
    const db_postings_t *p;
    unsigned long base, last, mask, space, key, end_space, end_key, found, words[6], slot;
    unsigned char *seen;
    size_t k;
    db_status_t status;
    p = &s->table->disk->secondary.layout;
    mask = p->width - 1;
    base = scan->posting_next & ~mask;
    last = base + mask;
    scan->posting_next = base + p->width;
    scan->batch_count = scan->batch_at = 0;
    seen = scan->unique_slots ? (unsigned char *)(scan->batch + 6 * p->width) : NULL;
    if (seen) memset(seen, 0, ((size_t)p->width + 7) / 8);
    for (k = 0; k < scan->interval_count; k++) {
        unsigned long found_space;
        db_posting_key(p, scan->posting_ordinal, scan->intervals[2 * k], base, &space, &key);
        db_posting_key(p, scan->posting_ordinal, scan->intervals[2 * k + 1], last, &end_space, &end_key);
        /* The next interval can be far ahead: seek from the root, as for
         * the next stripe; within one, the iterator steps on, over the
         * namespaces without postings too (a wide interval spans up to
         * the stripe's width of them). */
        ds_pbtree_iter_destroy(&scan->walk.iter);
        memset(&scan->walk.iter, 0, sizeof(scan->walk.iter));
        scan->posting_space = (unsigned long)-1;
        for (;;) {
            if (DB_INTERRUPTED(s->db)) return DB_CANCELLED;
            status = db_isnap_entry(s->table->disk->index, &scan->walk, space, key, end_space + 1, &found_space,
                                    &found, words);
            if (status == DB_DONE) break;
            if (status != DB_OK) return status;
            if (found_space == end_space && found > end_key) break;
            space = found_space;
            slot = base + (found & mask);
            if (list_entry(s->table->disk, words)) {
                /* A list: its postings, all of this stripe. */
                unsigned long v[6];
                status = list_open(s, scan, words, slot);
                while (status == DB_OK && (status = list_next(s, scan, v)) == DB_ROW) {
                    if (seen && (seen[(v[3] & mask) / 8] & (1U << ((v[3] & mask) % 8)))) {}
                    else if (scan->batch_count >= p->width) status = list_corrupt(s);
                    else {
                        if (seen) seen[(v[3] & mask) / 8] |= (unsigned char)(1U << ((v[3] & mask) % 8));
                        memcpy(scan->batch + 6 * scan->batch_count++, v, sizeof(v));
                    }
                    if (status == DB_ROW) status = DB_OK;
                }
                if (status != DB_DONE) return status;
            } else if (slot >= p->rows || words[3] != slot)
                return db_fail(s->db, DB_CORRUPT, 0, "invalid snapshot secondary posting");
            else if (seen && (seen[(found & mask) / 8] & (1U << ((found & mask) % 8)))) {}
            else if (scan->batch_count >= p->width)
                return db_fail(s->db, DB_CORRUPT, 0, "invalid snapshot secondary posting");
            else {
                if (seen) seen[(found & mask) / 8] |= (unsigned char)(1U << ((found & mask) % 8));
                memcpy(scan->batch + 6 * scan->batch_count++, words, sizeof(words));
            }
            if (found == U32_MAX_VALUE) {
                if (space >= end_space) break;
                space++;
                key = 0;
            } else key = found + 1;
        }
    }
    if (scan->batch_count > 1)
        qsort(scan->batch, scan->batch_count, 6 * sizeof(unsigned long), compare_posting_slots);
    return DB_OK;
}

static db_status_t base_posting(db_stmt_t *s, db_disk_scan_t *scan, unsigned long *v)
{
    db_disk_table_t *disk;
    db_status_t status;
    disk = s->table->disk;
    if (scan->ranged) {
        while (scan->batch_at >= scan->batch_count) {
            if (scan->posting_next >= disk->secondary.layout.rows) return DB_DONE;
            status = stripe_postings(s, scan);
            if (status != DB_OK) return status;
        }
        memcpy(v, scan->batch + 6 * scan->batch_at++, 6 * sizeof(unsigned long));
        status = DB_ROW;
    } else
        status = next_posting(s, scan, scan->posting_ordinal, scan->posting_key, &scan->posting_next, v);
    if (status == DB_CORRUPT && s->db->error.code != DB_CORRUPT)
        return db_fail(s->db, status, 0, "invalid snapshot secondary posting");
    if (status != DB_ROW) return status;
    if (!valid_record(disk, v) || !v[2] || v[2] > disk->base_last || v[5] ||
        (!disk->explicit_ids && v[2] != v[3] + 1))
        return db_fail(s->db, DB_CORRUPT, 0, "invalid snapshot secondary location");
    return DB_ROW;
}

/* Merge in slot order so LIMIT and OFFSET also see the right row.
 * A replacement shadows its old posting even when the new key differs,
 * becomes NULL, or disappears. Appends have no base posting at all. */
static db_status_t merged_posting(db_stmt_t *s, db_disk_scan_t *scan)
{
    db_disk_table_t *disk;
    posting_changes_t *c;
    live_version_t x;
    db_status_t status;
    unsigned long slot;
    c = scan->changes;
    if (!c) return base_posting(s, scan, scan->target);
    disk = s->table->disk;
    for (;;) {
        if (DB_INTERRUPTED(s->db)) return DB_CANCELLED;
        if (c->state == DB_OK) c->state = base_posting(s, scan, c->base);
        if (c->state != DB_ROW && c->state != DB_DONE) return c->state;
        if (c->state == DB_ROW && (c->at == c->count || c->base[3] < c->slots[c->at])) {
            /* Another changed slot's posting is stale: its version is
             * listed when its key is sought. */
            if (c->coded && disk->tail) {
                status = db_tail_find(disk->tail->rows, c->base[3], &x);
                if (status != DB_ROW && status != DB_DONE) return status;
                if (status == DB_ROW) {
                    c->state = DB_OK;
                    continue;
                }
            }
            memcpy(scan->target, c->base, sizeof(c->base));
            c->state = DB_OK;
            return DB_ROW;
        }
        if (c->at == c->count) return DB_DONE;
        slot = c->slots[c->at++];
        status = db_tail_find(disk->tail->rows, slot, &x);
        if (status != DB_ROW && status != DB_DONE) return status;
        /* Listed by an earlier version: rolled back since, so its base
         * posting, if any, stands. */
        if (c->coded && status == DB_DONE) continue;
        if (c->state == DB_ROW && slot == c->base[3]) c->state = DB_OK;
        if (status == DB_DONE || slot >= disk->slots || !x.id || (unsigned long)x.id > s->table->last_id)
            return db_fail(s->db, DB_CORRUPT, 0, "invalid secondary row version");
        if (x.page == (live_u32_t)U32_MAX_VALUE) continue;
        live_words(&x, slot, scan->target);
        return DB_ROW;
    }
}

/* The row's key is the cursor's: its value, or within an interval. */
static int secondary_match(const db_disk_scan_t *scan, unsigned long key)
{
    size_t low, high, mid;
    if (!scan->ranged) return key == scan->posting_key;
    low = 0;
    high = scan->interval_count;
    while (low < high) {
        mid = low + (high - low) / 2;
        if (scan->intervals[2 * mid + 1] < key) low = mid + 1;
        else high = mid;
    }
    return low < scan->interval_count && scan->intervals[2 * low] <= key;
}

static db_status_t next_secondary(db_stmt_t *s, db_disk_scan_t *scan, const db_value_t **out)
{
    db_status_t status;
    const db_value_t *cell;
    cell_keys_t keys;
    size_t k;
    int kind, matched;
    kind = s->table->disk->secondary.kinds[scan->posting_ordinal];
    for (;;) {
        status = merged_posting(s, scan);
        if (status != DB_ROW) return status;
        db_row_destroy(s->db, scan->row, ds_vec_size(&s->table->columns));
        scan->row = NULL;
        status = read_indexed_point(s, scan, out);
        if (status != DB_ROW) return status;
        cell = *out + s->page_secondary_column;
        matched = 0;
        if (cell->type != DB_NULL) {
            /* A tsvector's row matches through any of its lexemes. */
            status = cell_keys(s->db, kind, cell, &keys);
            if (status != DB_OK) return status;
            for (k = 0; !matched && k < keys.count; k++) matched = secondary_match(scan, keys.keys[k]);
            cell_keys_free(&keys);
        }
        if (matched) return DB_ROW;
        if (scan->target[5] != U32_MAX_VALUE)
            return db_fail(s->db, DB_CORRUPT, 0, "secondary posting does not match stored row");
    }
}

/* At most limit of the key's base postings: their number (choosing the
 * rarest lexeme a search needs). */
static db_status_t count_postings(db_stmt_t *s, db_disk_scan_t *scan, unsigned long key, unsigned long limit,
                                  unsigned long *count)
{
    unsigned long next, words[6];
    db_status_t status;
    *count = 0;
    next = 0;
    ds_pbtree_iter_destroy(&scan->walk.iter);
    memset(&scan->walk.iter, 0, sizeof(scan->walk.iter));
    scan->posting_space = (unsigned long)-1;
    if (db_isnap_lists(s->table->disk->index)) {
        /* A list counts its postings by its entry's word, unread. */
        const db_postings_t *p;
        unsigned long space, suffix, found, mask, slot;
        p = &s->table->disk->secondary.layout;
        mask = p->width - 1;
        while (*count < limit && next < p->rows) {
            db_posting_key(p, scan->posting_ordinal, key, next, &space, &suffix);
            status = posting_lower(s, space, suffix, &found, words);
            if (status != DB_OK && status != DB_DONE) return status;
            if (status == DB_OK && (found < suffix || (found & ~mask) != (suffix & ~mask))) status = DB_DONE;
            if (status == DB_DONE) {
                next = (next & ~mask) + p->width;
                continue;
            }
            slot = (next & ~mask) + (found & mask);
            if (list_entry(s->table->disk, words)) {
                if (words[4] < slot || words[4] >= p->rows || (words[4] & ~mask) != (slot & ~mask) || words[2] < 2)
                    return list_corrupt(s);
                *count += words[2];
                next = words[4] + 1;
            } else {
                if (slot >= p->rows || words[3] != slot)
                    return db_fail(s->db, DB_CORRUPT, 0, "invalid snapshot secondary posting");
                (*count)++;
                next = slot + 1;
            }
        }
        if (*count > limit) *count = limit;
        return DB_OK;
    }
    while (*count < limit) {
        status = db_posting_next(&s->table->disk->secondary.layout, scan->posting_ordinal, key, &next,
                                 posting_lower, s, words);
        if (status == DB_DONE) break;
        if (status == DB_CORRUPT) return db_fail(s->db, status, 0, "invalid snapshot secondary posting");
        if (status != DB_ROW) return status;
        (*count)++;
    }
    return DB_OK;
}

/* A text search's cover (db_tsquery_cover): its lexemes' keys, and a
 * cursor counting their postings (to choose the cover). */
typedef struct text_cover {
    db_stmt_t *s;
    db_disk_scan_t *scan;
    unsigned long keys[16], limit;
    size_t count;
    db_status_t status;
} text_cover_t;

static unsigned long lexeme_postings_count(void *user, const char *lexeme, size_t size)
{
    text_cover_t *c;
    unsigned long n;
    c = (text_cover_t *)user;
    if (c->status != DB_OK) return c->limit;
    c->status = count_postings(c->s, c->scan, lexeme_key(lexeme, size), c->limit, &n);
    return c->status == DB_OK ? n : c->limit;
}

static void cover_lexeme(void *user, const char *lexeme, size_t size)
{
    text_cover_t *c;
    unsigned long key;
    size_t i;
    c = (text_cover_t *)user;
    key = lexeme_key(lexeme, size);
    for (i = 0; i < c->count; i++)
        if (c->keys[i] == key) return;
    if (c->count < sizeof(c->keys) / sizeof(c->keys[0])) c->keys[c->count++] = key;
}

/* A statement that counts the rows a text search matches, and nothing
 * else: COUNT(*) (or of ROW_ID() or a NOT NULL column) with the search
 * its whole WHERE, over one table, without groups. */
/* A bound a seek reads: a literal or a parameter. */
static int seek_bound(const db_expr_t *e)
{
    return e && (e->op == OP_LITERAL || e->op == OP_PARAM);
}

/* The WHERE's conjuncts bounding the posting column: 1 when each is one
 * (*lower and *upper count their ends), 0 when one is something else. */
static int range_terms(const db_stmt_t *s, const db_expr_t *e, int *lower, int *upper, int *list)
{
    const db_expr_t *column, *bound, *item;
    int op;
    if (e->op == OP_AND) return range_terms(s, e->left, lower, upper, list) &&
                                range_terms(s, e->right, lower, upper, list);
    if (e->op == OP_BETWEEN) {
        column = e->left;
        if (!column || column->op != OP_COLUMN || column->index != s->page_secondary_column ||
            !seek_bound(column->next) || !seek_bound(column->next->next) || column->next->next->next)
            return 0;
        (*lower)++;
        (*upper)++;
        return 1;
    }
    if (e->op == OP_IN) {
        column = e->left;
        if (!column || column->op != OP_COLUMN || column->index != s->page_secondary_column) return 0;
        for (item = column->next; item; item = item->next)
            if (!seek_bound(item)) return 0;
        (*list)++;
        return 1;
    }
    if (e->op < OP_LT || e->op > OP_GE || !e->left || !e->right) return 0;
    op = e->op;
    column = e->left;
    bound = e->right;
    if (column->op != OP_COLUMN) {
        column = e->right;
        bound = e->left;
        op = op == OP_LT ? OP_GT : op == OP_LE ? OP_GE : op == OP_GT ? OP_LT : OP_LE;
    }
    if (column->op != OP_COLUMN || column->index != s->page_secondary_column || !seek_bound(bound)) return 0;
    if (op == OP_LT || op == OP_LE) (*upper)++;
    else (*lower)++;
    return 1;
}

/* WHERE a range or an IN list of the posting column alone, which its
 * intervals are: an end each at most (secondary_end keeps the first). */
static int range_alone(const db_stmt_t *s)
{
    int lower, upper, list;
    lower = upper = list = 0;
    return s->where && range_terms(s, s->where, &lower, &upper, &list) && lower <= 1 && upper <= 1 &&
           (!list || (list == 1 && !lower && !upper));
}

/* WHERE col = bound alone, col the posting column: its bound is the
 * one the seek read (secondary_term). */
static int equality_alone(const db_stmt_t *s)
{
    const db_expr_t *column, *bound;
    if (s->where->op != OP_EQ || !s->where->left || !s->where->right) return 0;
    column = s->where->left;
    bound = s->where->right;
    if (column->op != OP_COLUMN) {
        column = s->where->right;
        bound = s->where->left;
    }
    return column->op == OP_COLUMN && column->index == s->page_secondary_column &&
           (bound->op == OP_LITERAL || bound->op == OP_PARAM);
}

static int counts_matches(const db_stmt_t *s)
{
    const db_aggregate_t *agg;
    const db_instruction_t *ins;
    if (s->kind != ST_SELECT || !s->where || ds_vec_size(&s->joins) ||
        ds_vec_size(&s->groups) || ds_vec_size(&s->aggregates) != 1 || s->compound || s->distinct)
        return 0;
    agg = (const db_aggregate_t *)ds_vec_at((ds_vec_t *)&s->aggregates, 0);
    if (agg->kind != AGG_COUNT || agg->filter || agg->distinct || agg->ordered) return 0;
    if (!agg->argument) return 1;
    if (ds_vec_size(&agg->argument->code) != 1) return 0;
    ins = (const db_instruction_t *)ds_vec_data((ds_vec_t *)&agg->argument->code);
    if (ins->op == OP_ROW_ID) return 1;
    return ins->op == OP_COLUMN && ((const db_column_t *)ds_vec_at((ds_vec_t *)&s->table->columns,
                                                                     ins->index))->not_null;
}

/* A query's one lexeme, copied when it fits. */
typedef struct query_lexeme {
    char text[256];
    size_t size;
    int found;
} query_lexeme_t;

static void one_lexeme(void *user, const char *lexeme, size_t size)
{
    query_lexeme_t *q;
    q = (query_lexeme_t *)user;
    if (size > sizeof(q->text)) return;
    memcpy(q->text, lexeme, size);
    q->size = size;
    q->found = 1;
}

static void same_lexeme(void *user, const char *lexeme, size_t size)
{
    query_lexeme_t *q;
    q = (query_lexeme_t *)user;
    if (size == q->size && !memcmp(lexeme, q->text, size)) q->found = 2;
}

/* The count of one lexeme's rows from its postings, when the column's keys
 * are exact: the key's postings are then one stored lexeme's, and the
 * first's row tells whether it is the query's (or the rows hold no other
 * lexeme of its key). DB_DONE: count by reading the rows. */
static db_status_t count_lexeme(db_stmt_t *s, db_disk_scan_t *scan, size_t ordinal, const db_value_t *query,
                                unsigned long *count)
{
    query_lexeme_t q;
    unsigned long key, next, v[6];
    const db_value_t *row, *cell;
    db_status_t status;
    memset(&q, 0, sizeof(q));
    if (!db_tsquery_lexeme(s, query, one_lexeme, &q) || !q.found) return DB_DONE;
    key = lexeme_key(q.text, q.size);
    status = count_postings(s, scan, key, (unsigned long)-1, count);
    if (status != DB_OK || !*count) return status;
    ds_pbtree_iter_destroy(&scan->walk.iter);
    memset(&scan->walk.iter, 0, sizeof(scan->walk.iter));
    scan->posting_space = (unsigned long)-1;
    next = 0;
    status = next_posting(s, scan, ordinal, key, &next, v);
    if (status == DB_DONE || (status == DB_CORRUPT && s->db->error.code != DB_CORRUPT))
        return db_fail(s->db, DB_CORRUPT, 0, "invalid snapshot secondary posting");
    if (status != DB_ROW) return status;
    scan->stream.db = s->db;
    scan->stream.magic = s->db->live ? "DSDL" : "DSDB";
    memcpy(scan->target, v, sizeof(v));
    status = read_indexed_point(s, scan, &row);
    if (status != DB_ROW) return status;
    cell = row + s->page_secondary_column;
    q.found = 1;
    if (cell->type == DB_TEXT) {
        int parsed;
        parsed = db_tsvector_lexemes(s->db, cell->u.basic.text.data, cell->u.basic.text.size, same_lexeme, &q);
        if (parsed < 0) return db_alloc_error(s->db);
        if (parsed > 0) cell = NULL;
    }
    if (cell) return db_fail(s->db, DB_CORRUPT, 0, "secondary posting does not match stored row");
    if (q.found != 2) *count = 0;
    return DB_OK;
}

/* A text search on a column of lexeme postings: the rows of a cover of
 * its query (lexemes one of which every match holds, of the fewest base
 * postings), and those whose text is no tsvector, merged with the
 * changed slots; the WHERE decides. Nothing for a query of no lexemes,
 * which matches no row. A scan when the query has no cover (a NOT, a
 * prefix), or when its cover's rows are a quarter of the table's. */
db_status_t db_disk_seek_text(db_stmt_t *s, const db_value_t *query)
{
    text_cover_t c;
    unsigned long pairs[2 * 17], rows;
    size_t i, ordinal;
    db_status_t status;
    int found;
    if (s->disk_scan || query->type == DB_NULL || !db_disk_secondary_lexemes(s->table, s->page_secondary_column))
        return DB_OK;
    ordinal = posting_ordinal(s->table, s->page_secondary_column);
    if (ordinal == DB_NONE) return DB_OK;
    memset(&c, 0, sizeof(c));
    c.s = s;
    c.limit = s->table->disk->secondary.layout.rows / 4 + 1;
    c.scan = (db_disk_scan_t *)db_calloc(s->db, 1, sizeof(*c.scan));
    if (!c.scan) return db_alloc_error(s->db);
    c.scan->posting_ordinal = ordinal;
    s->disk_scan = c.scan;
    if (counts_postings(s, ordinal, s->where == s->page_secondary)) {
        /* COUNT of one lexeme's rows, its keys exact: its postings'
         * number (their entries' words for lists), one row read. */
        unsigned long n;
        status = count_lexeme(s, c.scan, ordinal, query, &n);
        if (status != DB_DONE) {
            db_disk_close(s);
            if (status != DB_OK) return status;
            s->covered_count += (size_t)n;
            s->scan_end = s->scan_first;
            return DB_OK;
        }
        db_clear_error(s->db);
    }
    found = db_tsquery_cover(s, query, lexeme_postings_count, cover_lexeme, &c, &rows);
    ds_pbtree_iter_destroy(&c.scan->walk.iter);
    s->disk_scan = NULL;
    db_free(s->db, c.scan->list);
    db_free(s->db, c.scan);
    status = c.status;
    if (status != DB_OK) return status;
    if (found == 2) return db_disk_seek_secondary_intervals(s, pairs, 0);
    /* Too many rows: reading the pages costs less than reading them one
     * by one. */
    if (!found || !c.count || rows >= c.limit) return DB_OK;
    qsort(c.keys, c.count, sizeof(c.keys[0]), compare_key_words);
    pairs[0] = pairs[1] = LEXEME_NONE;
    for (i = 0; i < c.count; i++) pairs[2 * i + 2] = pairs[2 * i + 3] = c.keys[i];
    return db_disk_seek_secondary_intervals(s, pairs, c.count + 1);
}

/* One pager for the caller's entire array. A miss does not decode a row
 * or allocate a cursor. The caller closes the cursor on every exit. */
db_status_t db_disk_point_cell(db_stmt_t *s, long key, const db_kv_visibility_t *visibility,
                               size_t count, const db_value_t **out)
{
    db_disk_scan_t *scan;
    db_status_t status;
    const db_value_t *row;
    unsigned long encoded, v[6];
    int primary;
    *out = NULL;
    primary = !s->lookup_row_id;
    if (!primary && (key <= 0 || (unsigned long)key > s->table->last_id)) return DB_OK;
    encoded = !primary ? (unsigned long)key : key64_table(s->table) ? (unsigned long)key ^ KEY64_SIGN :
              ((unsigned long)key & U32_MAX_VALUE) ^ KEY_SIGN;
    db_isnap_probe(s->table->disk->index, primary);
    scan = s->disk_scan;
    status = find_indexed_run(s->db, s->table, primary, encoded, 1, v,
                              scan && scan->walk.bulk ? &scan->walk : NULL);
    if (status == DB_DONE) return DB_OK;
    if (status != DB_OK) return status;
    if (!scan) {
        scan = (db_disk_scan_t *)db_calloc(s->db, 1, sizeof(*scan));
        if (!scan) return db_alloc_error(s->db);
        scan->stream.db = s->db;
        scan->stream.magic = s->db->live ? "DSDL" : "DSDB";
        scan->bulk_count = count;
        scan->walk.bulk = db_isnap_bulk_open(s->table->disk->index, count);
        scan->stream.private_reader = count > 1;
        s->disk_scan = scan;
    }
    db_row_destroy(s->db, scan->row, ds_vec_size(&s->table->columns));
    scan->row = NULL;
    memcpy(scan->target, v, sizeof(v));
    status = read_indexed_point(s, scan, &row);
    if (status != DB_ROW) return status;
    if (visibility && !db_kv_visible_row(row, visibility)) return DB_OK;
    *out = row + ((db_projection_t *)ds_vec_at(&s->projections, 0))->expr->index;
    return DB_OK;
}

static db_status_t next_indexed_id(db_stmt_t *s, db_disk_scan_t *scan, const db_value_t **out)
{
    size_t i;
    db_status_t status;
    while (s->id_order < 0 ? scan->range > 0 : scan->range < s->probe_count) {
        if (DB_INTERRUPTED(s->db)) return DB_CANCELLED;
        i = s->id_order < 0 ? --scan->range : scan->range++;
        db_isnap_probe(s->table->disk->index, 0);
        status = find_indexed_row(s->db, s->table, 0, s->probe_slots[i], 1, scan->target);
        if (status == DB_DONE && s->probe_row_id) continue;
        if (status == DB_DONE) return db_fail(s->db, DB_CORRUPT, 0, "missing indexed row ID");
        if (status != DB_OK) return status;
        db_row_destroy(s->db, scan->row, ds_vec_size(&s->table->columns));
        scan->row = NULL;
        return read_indexed_point(s, scan, out);
    }
    return DB_DONE;
}

/* A scan reads replacement rows through a second stream with pages of its
 * own: a changed slot's row lies in the log, often beside the previous
 * one's, so the base page and the log page both stay loaded instead of
 * being fetched and checksummed again for every changed row (a full scan
 * of a million rows, half of them updated, took 2.3 s, now 0.4 s). Its
 * two page frames are optional: short of memory the scan seeks its own
 * stream to the row and back, as before. */
#define SIDE_STREAM_ROOM (64UL * 1024UL)

static snapshot_stream_t *side_stream(db_stmt_t *s, db_disk_scan_t *scan)
{
    snapshot_stream_t *side;
    db_status_t saved;
    if (scan->side || scan->side_refused) return scan->side;
    scan->side_refused = 1;
    if (db_memory_room(s->db) < SIDE_STREAM_ROOM) return NULL;
    saved = s->db->allocation_error;
    side = (snapshot_stream_t *)db_calloc(s->db, 1, sizeof(*side));
    if (side && ds_pager_init(&side->pager, s->db->read_store, 2, NULL, &s->db->context) != DS_OK) {
        db_free(s->db, side);
        side = NULL;
    }
    if (!side) {
        s->db->allocation_error = saved;
        return NULL;
    }
    side->db = s->db;
    side->magic = scan->stream.magic;
    side->private_reader = scan->stream.private_reader;
    scan->side_refused = 0;
    scan->side = side;
    return side;
}

/* The cursor's last row: kept as the next row's buffer unless the
 * consumer owns its rows. */
static void recycle_row(db_stmt_t *s, db_disk_scan_t *scan, size_t width)
{
    size_t i;
    if (!scan->row) return;
    if (s->page_own || scan->spare) db_row_destroy(s->db, scan->row, width);
    else {
        /* The strings freed, then every cell cleared at once. */
        for (i = 0; i < width; i++)
            if (db_is_string(scan->row[i].type)) db_free(s->db, (void *)scan->row[i].u.basic.text.data);
        memset(scan->row, 0, width * sizeof(*scan->row));
        scan->spare = scan->row;
    }
    scan->row = NULL;
}

static db_value_t *decode_row(db_stmt_t *s, db_disk_scan_t *scan, snapshot_stream_t *stream)
{
    db_value_t *row;
    row = scan->spare;
    scan->spare = NULL;
    if (!row) return read_columns(stream, s->table, s->page_columns);
    if (fill_columns(stream, s->table, s->page_columns, row)) return row;
    db_row_destroy(s->db, row, ds_vec_size(&s->table->columns));
    return NULL;
}

/* Whether the cursor visits probed slots or keys rather than ranges.
 * scan_fallback: a DOUBLE key several integer keys round to reads every
 * block, the WHERE deciding. */
static int disk_use_slots(const db_stmt_t *s)
{
    const db_disk_table_t *disk;
    disk = s->table->disk;
    if (s->scan_fallback) return 0;
    if (disk->index) return s->range_active && (s->probe_list || s->probe_query);
    return s->probe_list || s->range_active;
}

/* The statement's cursor, made on first use. */
static db_disk_scan_t *disk_scan_start(db_stmt_t *s)
{
    db_disk_scan_t *scan;
    int use_slots;
    if (s->disk_scan) return s->disk_scan;
    use_slots = disk_use_slots(s);
    scan = (db_disk_scan_t *)db_calloc(s->db, 1, sizeof(*scan));
    if (!scan) return NULL;
    if (s->id_order < 0) scan->range = use_slots ? s->probe_count : s->scan_end;
    else scan->range = use_slots ? 0 : s->scan_first;
    scan->stream.db = s->db;
    scan->stream.magic = s->db->live ? "DSDL" : "DSDB";
    s->disk_scan = scan;
    return scan;
}

db_status_t db_disk_next(db_stmt_t *s, const db_value_t **out)
{
    db_disk_table_t *disk;
    db_disk_scan_t *scan;
    disk_range_t *range, lazy;
    const disk_location_t *edit;
    disk_location_t resume, edit_buffer;
    snapshot_stream_t *stream, *side;
    db_status_t status;
    unsigned long physical;
    size_t width;
    int use_slots;
    disk = s->table->disk;
    use_slots = disk_use_slots(s);
    scan = disk_scan_start(s);
    if (!scan) return db_alloc_error(s->db);
    stream = &scan->stream;
    width = ds_vec_size(&s->table->columns);
    if (scan->secondary) return next_secondary(s, scan, out);
    if (scan->direct) return read_indexed_point(s, scan, out);
    if (disk->index && use_slots) return next_indexed_id(s, scan, out);
    for (;;) {
        if (DB_INTERRUPTED(s->db)) return DB_CANCELLED;
        recycle_row(s, scan, width);
        if (scan->block) {
            if (scan->at < scan->stop) {
                size_t at;
                at = scan->at++;
                s->left_id = scan->block->ids[at];
                scan->slot = scan->block->slots[at] + 1;
                *out = scan->block->rows[at];
                return DB_ROW;
            }
            block_unpin(s->db, scan);
        }
        if (!scan->remaining) {
            size_t index;
            if (s->id_order < 0) {
                if (scan->range <= (use_slots ? 0 : s->scan_first)) return DB_DONE;
                index = --scan->range;
                if (use_slots) index = s->probe_slots[index];
            } else if (use_slots) {
                if (scan->range >= s->probe_count) return DB_DONE;
                index = s->probe_slots[scan->range++];
            } else {
                if (scan->range >= s->scan_end) return DB_DONE;
                index = scan->range++;
            }
            if (disk->index) {
                status = indexed_range(s->db, s->table, index, &lazy);
                if (status != DB_OK) return status;
                range = &lazy;
            } else range = (disk_range_t *)ds_vec_at(&disk->ranges, index);
            /* Blocks in key order: once the top-N set is complete below
             * this block's keys, the scan is over. */
            if (!use_slots && s->id_order >= 0 && disk->ordered_keys && range->live_count &&
                !disk_edit_count(disk) && db_top_n_settled(s, &range->key_min)) return DB_DONE;
            if (index < s->scan_first || index >= s->scan_end || !range->live_count ||
                key_side(s, range)) continue;
            if (s->count_blocks) {
                int covered;
                status = count_range(s, range, &covered);
                if (status != DB_OK) return status;
                if (covered) continue;
            }
            if (!s->where && !s->grouped && !s->distinct && !ds_vec_size(&s->joins) &&
                !ds_vec_size(&s->order) && !s->windowed &&
                s->matched < s->offset && range->live_count <= s->offset - s->matched) {
                s->matched += range->live_count;
                continue;
            }
            if (block_wanted(s, use_slots, index)) {
                db_disk_block_t *block;
                status = block_load(s, scan, index, &block);
                if (status != DB_OK) return status;
                if (block) {
                    s->page_stats.ranges++;
                    block->pins++;
                    scan->block = block;
                    block_window(s, scan);
                    continue;
                }
            }
            status = scan_pager(s, scan);
            if (status != DB_OK) return status;
            seek_location(stream, range->start);
            scan->slot = range->first_slot;
            s->page_stats.ranges++;
            scan->remaining = range->count;
            scan->ids = range->ids;
            if (s->id_order < 0) {
                status = index_reverse_block(s, scan);
                if (status != DB_OK) return status;
            }
        }
        if (s->id_order < 0) {
            reverse_record_t *record;
            scan->remaining--;
            physical = scan->slot + scan->remaining;
            record = &scan->reverse[scan->remaining];
            s->left_id = record->id;
            edit = edit_or_none(disk, physical, &edit_buffer, &status);
            if (status != DB_OK) return status;
            if (edit && edit->page == U32_MAX_VALUE) continue;
            side = stream;
            if (edit) {
                s->page_stats.replacements++;
                if (side_stream(s, scan)) side = scan->side;
            }
            seek_location(side, edit ? *edit : record->values);
            if (side->status != DB_OK) return side->status;
            scan->row = decode_row(s, scan, side);
            if (!scan->row) return side->status;
            s->page_stats.base_rows++;
            break;
        }
        scan->current = bookmark(stream);
        s->left_id = next_id(stream, &scan->ids);
        if (stream->status != DB_OK) return stream->status;
        physical = scan->slot;
        if (scan->wanted) {
            while (scan->wanted_at < scan->wanted_count && scan->wanted[scan->wanted_at] < physical)
                scan->wanted_at++;
            if (scan->wanted_at == scan->wanted_count) return DB_DONE;
        }
        /* A replaced or deleted base row is passed over, not decoded. */
        edit = edit_or_none(disk, physical, &edit_buffer, &status);
        if (status != DB_OK) return status;
        if (!edit && (!scan->wanted || scan->wanted[scan->wanted_at] == physical)) {
            scan->row = decode_row(s, scan, stream);
            if (!scan->row) return stream->status;
        } else skip_values(stream, s->table);
        if (stream->status != DB_OK) return stream->status;
        scan->remaining--;
        s->page_stats.base_rows++;
        scan->slot++;
        if (scan->wanted && scan->wanted[scan->wanted_at] != physical) continue;
        if (!edit) break;
        if (edit->page == U32_MAX_VALUE) continue;
        s->page_stats.replacements++;
        side = side_stream(s, scan);
        if (side) {
            seek_location(side, *edit);
            scan->row = decode_row(s, scan, side);
            if (!scan->row) return side->status;
            break;
        }
        resume = bookmark(stream);
        seek_location(stream, *edit);
        scan->row = decode_row(s, scan, stream);
        if (!scan->row) return stream->status;
        seek_location(stream, resume);
        if (stream->status != DB_OK) return stream->status;
        break;
    }
    *out = scan->row;
    return DB_ROW;
}

static void table_scan(db_stmt_t *scan, db_t *db, db_table_t *table)
{
    memset(scan, 0, sizeof(*scan));
    scan->db = db;
    scan->table = table;
    scan->scan_end = disk_ranges(table->disk);
}

/* Offline rewrite. Input is pinned to the checkpointed data file,
 * output goes to a private WAL batch and a different B+ tree. Visible
 * rows are packed in slot order while sparse ROW_IDs survive unchanged. */
static unsigned long write_paged_rows(snapshot_stream_t *s, db_table_t *table, size_t live,
                                       int explicit_ids, index_builder_t *builder)
{
    db_stmt_t scan;
    const db_value_t *row;
    unsigned long at, previous;
    size_t start;
    db_status_t status;
    db_slot_map_t *map;
    unsigned long slot, last_slot;
    map = s->slot_maps ? (db_slot_map_t *)db_slot_map_find(s->slot_maps, s->slot_map_count, table->name) : NULL;
    last_slot = 0;
    table_scan(&scan, s->db, table);
    memset(scan.page_columns, 1, ds_vec_size(&table->columns));
    scan.page_own = 1;
    previous = at = 0;
    while (s->status == DB_OK) {
        status = db_disk_next(&scan, &row);
        if (status == DB_DONE) break;
        if (status != DB_ROW) { s->status = status; break; }
        if (at >= live || scan.left_id <= previous || scan.left_id > table->last_id ||
            (!explicit_ids && scan.left_id != at + 1)) {
            s->status = db_fail(s->db, DB_CORRUPT, 0, "invalid row order during compaction");
            break;
        }
        if (map) {
            /* The scan has passed the row's slot. */
            slot = scan.disk_scan ? scan.disk_scan->slot - 1 : 0;
            if (!scan.disk_scan || !scan.disk_scan->slot || slot >= map->slots || (at && slot <= last_slot)) {
                s->status = db_fail(s->db, DB_CORRUPT, 0, "invalid slot order during compaction");
                break;
            }
            map->bits[slot >> 3] |= (unsigned char)(1U << (slot & 7));
            map->live++;
            last_slot = slot;
        }
        previous = scan.left_id;
        start = s->total;
        if (explicit_ids) write_u32(s, previous);
        write_row(s, table, row);
        if (s->status == DB_OK && builder)
            write_index_entry(s, table, builder, previous, row, at, start, at + 1 == live);
        at++;
    }
    db_disk_close(&scan);
    if (s->status == DB_OK && at != live)
        s->status = db_fail(s->db, DB_CORRUPT, 0, "compaction row count mismatch");
    return at;
}

static int better_edge(const db_value_t *candidate, const db_value_t *best, int last)
{
    int cmp;
    if (best->type == DB_NULL) return 1;
    cmp = db_compare_values(candidate, best);
    return last ? cmp > 0 : cmp < 0;
}

/* Zone bounds remain conservative after edits. Decode the most promising
 * block first, then inspect other live blocks only if their bound can win. */
db_status_t db_disk_key_extreme(db_stmt_t *s, int last, db_value_t *out)
{
    db_stmt_t scan;
    disk_range_t *ranges, *range;
    const db_value_t *row, *bound;
    db_value_t best_bound;
    size_t i, n, first, block, pk;
    db_status_t status;
    if (db_disk_indexed(s->table) && s->table->disk->tail) {
        unsigned long v[6];
        db_value_clear(out);
        if (!db_disk_count(s->table)) return DB_OK;
        db_isnap_probe(s->table->disk->index, 1);
        status = find_indexed_row(s->db, s->table, last ? -1 : 1, last ? key_ceiling(s->table) : 0, 0, v);
        if (status == DB_DONE) return db_fail(s->db, DB_CORRUPT, 0, "missing live key extremum");
        if (status != DB_OK) return status;
        key_value(s->table, v[4], out);
        return DB_OK;
    }
    if (db_disk_indexed(s->table)) {
        db_value_clear(out);
        if (s->table->disk->slots) key_value(s->table, s->table->disk->meta[last ? 4 : 3], out);
        return DB_OK;
    }
    ranges = (disk_range_t *)ds_vec_data(&s->table->disk->ranges);
    n = disk_ranges(s->table->disk);
    pk = s->table->primary;
    db_value_clear(out);
    db_value_clear(&best_bound);
    first = DB_NONE;
    for (i = 0; i < n; i++) {
        range = &ranges[i];
        if (!range->live_count) continue;
        bound = last ? &range->key_max : &range->key_min;
        if (better_edge(bound, &best_bound, last)) {
            first = i;
            best_bound = *bound;
        }
    }
    if (first == DB_NONE) return DB_OK;
    /* Visit first, then each other block once. */
    for (i = 0; i < n; i++) {
        block = i == 0 ? first : (i <= first ? i-1 : i);
        range = &ranges[block];
        bound = last ? &range->key_max : &range->key_min;
        if (!range->live_count || !better_edge(bound, out, last)) continue;
        table_scan(&scan, s->db, s->table);
        scan.scan_first = block;
        scan.scan_end = block + 1;
        scan.page_columns[pk] = 1;
        while ((status = db_disk_next(&scan, &row)) == DB_ROW) {
            if (better_edge(&row[pk], out, last)) *out = row[pk];
            if (db_compare_values(out, &best_bound) == 0) break;
        }
        db_disk_close(&scan);
        db_add_page_stats(&s->page_stats, &scan.page_stats);
        if (status == DB_ROW) return DB_OK;
        if (status != DB_DONE) return status;
    }
    return DB_OK;
}

static void join_scan(db_stmt_t *scan, db_stmt_t *s, db_join_t *join, size_t block)
{
    table_scan(scan, s->db, join->table);
    if (block != DB_NONE) {
        scan->scan_first = block;
        scan->scan_end = block + 1;
    }
    memcpy(scan->page_columns, join->page_columns, join->width);
}

db_status_t db_disk_join_next(db_stmt_t *s, db_join_t *join, size_t block,
                              const db_value_t **row, size_t *slot)
{
    db_status_t status;
    db_stmt_t *scan;
    scan = join->page_reader;
    if (!scan) {
        scan = (db_stmt_t *)db_alloc(s->db, sizeof(*scan));
        if (!scan) return db_alloc_error(s->db);
        join_scan(scan, s, join, block);
        join->page_reader = scan;
        join->stream_scans++;
    }
    status = db_disk_next(scan, row);
    if (status == DB_ROW) {
        join->current_id = scan->left_id;
        /* Forward scans advance the physical ordinal before returning a row. */
        *slot = (size_t)(scan->disk_scan->slot - 1);
    }
    return status;
}

void db_disk_join_close(db_stmt_t *s, db_join_t *join)
{
    db_stmt_t *scan;
    scan = join->page_reader;
    if (!scan) return;
    db_disk_close(scan);
    db_add_page_stats(&s->page_stats, &scan->page_stats);
    db_free(s->db, scan);
    join->page_reader = NULL;
}

/* Retain the columns the join needs, including keys needed for probing.
 * Transfer decoded rows from the cursor. The catalog stays page-backed. */
db_status_t db_disk_join_rows(db_stmt_t *s, db_join_t *join, size_t block)
{
    db_table_t *copy;
    db_stmt_t scan;
    const db_value_t *row;
    db_status_t status;
    if (join->paged_rows && join->cached_block == block) return DB_OK;
    db_table_destroy(s->db, join->paged_rows);
    join->paged_rows = NULL;
    status = db_make_table(s->db, join->table->name,
                (const db_column_t *)ds_vec_data(&join->table->columns), join->width, &copy);
    if (status != DB_OK) return status;
    join_scan(&scan, s, join, block);
    scan.page_own = 1;
    if (copy->primary != DB_NONE) scan.page_columns[copy->primary] = 1;
    while ((status = db_disk_next(&scan, &row)) == DB_ROW) {
        status = append_stored_row(s->db, copy, scan.disk_scan->row, scan.left_id);
        scan.disk_scan->row = NULL;
        if (status != DB_OK) break;
    }
    db_disk_close(&scan);
    db_add_page_stats(&s->page_stats, &scan.page_stats);
    if (status != DB_DONE) { db_table_destroy(s->db, copy); return status; }
    copy->last_id = join->table->last_id;
    join->cached_block = block;
    join->paged_rows = copy;
    return DB_OK;
}

/* A primary-key probe of a paged join input through the block cache:
 * DB_ROW with the row, DB_DONE when the block lacks the key, DB_OK when
 * the cache cannot keep the block and the caller must copy it instead.
 * The probe keeps its block pinned until the next block or the end. */
db_status_t db_disk_probe(db_stmt_t *s, db_join_t *join, size_t block, const db_value_t *key,
                          const db_value_t **row, size_t *slot)
{
    db_stmt_t *probe;
    db_disk_scan_t *scan;
    db_disk_block_t *b;
    size_t at, pk;
    db_status_t status;
    probe = join->probe_scan;
    if (!probe) {
        probe = (db_stmt_t *)db_alloc(s->db, sizeof(*probe));
        if (!probe) return db_alloc_error(s->db);
        table_scan(probe, s->db, join->table);
        join->probe_scan = probe;
    }
    scan = probe->disk_scan;
    if (!scan) {
        scan = (db_disk_scan_t *)db_calloc(s->db, 1, sizeof(*scan));
        if (!scan) return db_alloc_error(s->db);
        scan->stream.db = s->db;
        scan->stream.magic = s->db->live ? "DSDL" : "DSDB";
        probe->disk_scan = scan;
    }
    if (db_disk_indexed(join->table)) {
        unsigned long code;
        if (!table_bound(join->table, key, 1, &code)) return DB_OK;
        db_isnap_probe(join->table->disk->index, 1);
        status = find_indexed_row(s->db, join->table, 1, code, 1, scan->target);
        if (status != DB_OK) return status;
        db_row_destroy(s->db, scan->row, join->width);
        scan->row = NULL;
        status = read_indexed_point(probe, scan, row);
        if (status != DB_ROW) return status;
        join->current_id = probe->left_id;
        *slot = scan->slot - 1;
        db_add_page_stats(&s->page_stats, &probe->page_stats);
        memset(&probe->page_stats, 0, sizeof(probe->page_stats));
        return DB_ROW;
    }
    if (!scan->block || scan->block->range != block) {
        block_unpin(s->db, scan);
        /* A block that might not fit is copied by the caller instead of
         * being decoded twice. */
        if (((disk_range_t *)ds_vec_at(&join->table->disk->ranges, block))->estimate >
            s->db->config.memory_limit / 8) return DB_OK;
        status = block_load(probe, scan, block, &b);
        db_add_page_stats(&s->page_stats, &probe->page_stats);
        memset(&probe->page_stats, 0, sizeof(probe->page_stats));
        if (status != DB_OK) return status;
        if (!b) return DB_OK;
        b->pins++;
        scan->block = b;
    }
    b = scan->block;
    pk = join->table->primary;
    if (b->sorted) {
        at = block_bound(b, key, 0);
        if (at == b->count || db_compare_values(&b->rows[at][pk], key) != 0) return DB_DONE;
    } else {
        for (at = 0; at < b->count && db_compare_values(&b->rows[at][pk], key) != 0; at++) ;
        if (at == b->count) return DB_DONE;
    }
    *row = b->rows[at];
    *slot = b->slots[at];
    join->current_id = b->ids[at];
    return DB_ROW;
}

void db_disk_probe_close(db_stmt_t *s, db_join_t *join)
{
    if (!join->probe_scan) return;
    db_disk_close(join->probe_scan);
    db_add_page_stats(&s->page_stats, &join->probe_scan->page_stats);
    db_free(s->db, join->probe_scan);
    join->probe_scan = NULL;
}

/* A resident copy of the statement's paged table: its live rows with the
 * columns the statement reads, for an automatic index over them. */
db_status_t db_disk_copy_rows(db_stmt_t *s, db_table_t **out)
{
    db_table_t *copy;
    db_stmt_t scan;
    const db_value_t *row;
    db_status_t status;
    *out = NULL;
    status = db_make_table(s->db, s->table->name, (const db_column_t *)ds_vec_data(&s->table->columns),
                           ds_vec_size(&s->table->columns), &copy);
    if (status != DB_OK) return status;
    table_scan(&scan, s->db, s->table);
    memcpy(scan.page_columns, s->page_columns, ds_vec_size(&s->table->columns));
    scan.page_own = 1;
    if (copy->primary != DB_NONE) scan.page_columns[copy->primary] = 1;
    while ((status = db_disk_next(&scan, &row)) == DB_ROW) {
        status = append_stored_row(s->db, copy, scan.disk_scan->row, scan.left_id);
        scan.disk_scan->row = NULL;
        if (status != DB_OK) break;
    }
    db_disk_close(&scan);
    db_add_page_stats(&s->page_stats, &scan.page_stats);
    if (status != DB_DONE) { db_table_destroy(s->db, copy); return status; }
    copy->last_id = s->table->last_id;
    *out = copy;
    return DB_OK;
}

/* Validate the current logical image, including edits and cross-block keys.
 * A primary-key set is scoped to one table and charged to the DB budget. */
/* Follow the authoritative row stream across block boundaries. Every
 * live row must agree with both point maps and its block summary. No
 * table-sized in-memory set of keys is needed for an indexed table. */
/* A posting's share of the digest that compares a table's rows with its
 * posting lists: its tree key and words, mixed. */
static unsigned long posting_mix(unsigned long tree_key, const unsigned long *v)
{
    unsigned long h, m, k;
    size_t i;
    m = ((0xBF58476DUL << 16) << 16) | 0x1CE4E5B9UL;
    h = tree_key ^ (((0x9E3779B9UL << 16) << 16) | 0x7F4A7C15UL);
    for (i = 0; i <= 5; i++) {
        k = i == 5 ? 0 : i == 0 ? v[0] * PAYLOAD_BYTES + v[1] : v[i];
        if (i == 1) continue;
        h ^= k + (((0x632BE59BUL << 16) << 16) | 0xD9B4E019UL) + (h << 6) + (h >> 2);
        h *= m;
        h ^= (h >> 16) >> 15;
    }
    return h;
}

/* A table's postings with lists, walked: their number and digest beside
 * those of its rows (check_indexed_row), and its entries' (meta word 5). */
static db_status_t check_posting_lists(db_stmt_t *s, const unsigned long *rows_digest, unsigned long *entries)
{
    db_disk_table_t *disk;
    db_disk_scan_t *scan;
    db_index_walk_t walk;
    const db_postings_t *p;
    unsigned long space, key, end, words[6], v[6], mask, digest[2];
    db_status_t status;
    disk = s->table->disk;
    scan = s->disk_scan;
    p = &disk->secondary.layout;
    mask = p->width - 1;
    memset(&walk, 0, sizeof(walk));
    digest[0] = digest[1] = 0;
    *entries = 0;
    space = p->first;
    key = 0;
    end = p->first + disk->secondary.count * p->stride;
    for (;;) {
        unsigned long found_space, found_key, tree_key;
        status = db_isnap_entry(disk->index, &walk, space, key, end, &found_space, &found_key, words);
        if (status == DB_DONE) break;
        if (status != DB_OK) goto done;
        (*entries)++;
        tree_key = ((found_space << 16) << 16) | found_key;
        if (list_entry(disk, words)) {
            unsigned long first;
            first = words[4] & ~mask;
            first |= found_key & mask;
            status = list_open(s, scan, words, first);
            while (status == DB_OK && (status = list_next(s, scan, v)) == DB_ROW) {
                digest[0]++;
                digest[1] += posting_mix((tree_key & ~mask) | (v[3] & mask), v);
                status = DB_OK;
            }
            if (status != DB_DONE) goto done;
        } else {
            digest[0]++;
            digest[1] += posting_mix(tree_key, words);
        }
        if (found_key == U32_MAX_VALUE) {
            space = found_space + 1;
            key = 0;
        } else {
            space = found_space;
            key = found_key + 1;
        }
    }
    status = DB_OK;
    if (digest[0] != rows_digest[0] || digest[1] != rows_digest[1])
        status = db_fail(s->db, DB_CORRUPT, 0, "snapshot secondary posting mismatch");
done:
    ds_pbtree_iter_destroy(&walk.iter);
    return status;
}

static db_status_t check_indexed_row(db_stmt_t *s, const db_value_t *row, size_t count,
                                     size_t *expected, unsigned long *block, unsigned long *meta,
                                     unsigned long *digest)
{
    db_disk_table_t *disk;
    db_disk_scan_t *scan;
    db_status_t status;
    unsigned long v[6], pk[6], key;
    disk = s->table->disk;
    scan = s->disk_scan;
    key = indexed_key(s->table, row);
    status = find_indexed_row(s->db, s->table, 0, s->left_id, 1, v);
    if (status == DB_DONE) return db_fail(s->db, DB_CORRUPT, 0, "missing row-ID entry");
    if (status != DB_OK) return status;
    if (s->db->live_index && disk->explicit_ids) {
        unsigned long stored_id;
        status = base_slot_id(s->db, disk, count, &stored_id);
        if (status != DB_OK) return status;
        if (stored_id != s->left_id) return db_fail(s->db, DB_CORRUPT, 0, "live slot directory mismatch");
    }
    if (scan->current.page * PAYLOAD_BYTES + scan->current.offset != *expected ||
        !valid_record(disk, v) || logical_position(v) != *expected || v[2] != s->left_id ||
        v[3] != count || v[4] != key)
        return db_fail(s->db, DB_CORRUPT, 0, "snapshot row-ID index mismatch");
    if (s->table->primary != DB_NONE) {
        status = find_indexed_row(s->db, s->table, 1, key, 1, pk);
        if (status == DB_DONE) return db_fail(s->db, DB_CORRUPT, 0, "missing primary-key entry");
        if (status != DB_OK) return status;
        if (memcmp(v, pk, sizeof(v)))
            return db_fail(s->db, DB_CORRUPT, 0, "snapshot primary-key index mismatch");
        if (s->db->live_index) {
            status = find_base_row(s->db, s->table, -1, key, 1, pk, NULL);
            if (status != DB_OK && status != DB_DONE) return status;
            if (status == DB_DONE || memcmp(v, pk, sizeof(v)))
                return db_fail(s->db, DB_CORRUPT, 0, "reverse primary-key index mismatch");
        }
    }
    if (disk->secondary.count) {
        size_t i;
        const db_value_t *cell;
        unsigned long space, suffix, posting[6];
        for (i = 0; i < disk->secondary.count; i++) {
            cell_keys_t keys;
            size_t k;
            cell = row + disk->secondary.columns[i];
            if (cell->type == DB_NULL) continue;
            status = cell_keys(s->db, disk->secondary.kinds[i], cell, &keys);
            for (k = 0; status == DB_OK && k < keys.count; k++) {
                db_posting_key(&disk->secondary.layout, i, keys.keys[k], count, &space, &suffix);
                if (db_isnap_lists(disk->index)) {
                    /* Lists: the rows' postings go into a digest that the
                     * walk of the lists meets (check_posting_lists). */
                    digest[0]++;
                    digest[1] += posting_mix(((space << 16) << 16) | suffix, v);
                    continue;
                }
                status = db_isnap_get(disk->index, space, suffix, posting);
                if (status == DB_OK && (memcmp(v, posting, 5 * sizeof(*v)) || posting[5]))
                    status = db_fail(s->db, DB_CORRUPT, 0, "snapshot secondary posting mismatch");
                meta[5]++;
            }
            cell_keys_free(&keys);
            if (status != DB_OK) return status;
        }
    }
    if (!v[5]) meta[0]++;
    if (!count) { meta[1] = s->left_id; meta[3] = meta[4] = key; }
    meta[2] = s->left_id;
    if (key < meta[3]) meta[3] = key;
    if (key > meta[4]) meta[4] = key;
    *expected = scan->stream.number * PAYLOAD_BYTES + scan->stream.position;
    if (count % DISK_RANGE_ROWS == 0) {
        memcpy(block, v, sizeof(v));
        block[5] = key;
    }
    block[3] = s->left_id;
    if (key < block[4]) block[4] = key;
    if (key > block[5]) block[5] = key;
    if ((count + 1) % DISK_RANGE_ROWS == 0 || count + 1 == disk->slots) {
        status = db_isnap_get(disk->index, disk->space + 1, count / DISK_RANGE_ROWS, v);
        if (status != DB_OK) return status;
        if (memcmp(v, block, sizeof(v)))
            return db_fail(s->db, DB_CORRUPT, 0, "snapshot block summary mismatch");
    }
    return DB_OK;
}

/* Verify the old tree even for rows hidden by later edits, then
 * independently walk the merged table and check its two point maps. */
static db_status_t check_live_base(db_t *db, db_table_t *table)
{
    db_disk_table_t disk;
    db_table_t base;
    db_status_t status;
    base = *table;
    disk = *table->disk;
    base.disk = &disk;
    base.holes = 0;
    base.last_id = disk.base_last;
    disk.slots = disk.base_slots;
    disk.tail = NULL;
    ds_vec_init(&disk.ranges, sizeof(disk_range_t), &db->context);
    status = overlay_map(db, &disk.edits, sizeof(disk_location_t));
    if (status != DB_OK) return status;
    status = db_disk_check(db, &base);
    ds_rh_map_destroy(&disk.edits);
    ds_vec_destroy(&disk.ranges);
    return status;
}

static db_status_t check_live_row(db_stmt_t *s, const db_value_t *row)
{
    unsigned long v[6], pk[6], key, pos;
    const disk_location_t *edit;
    disk_location_t current, edit_buffer;
    db_status_t status;
    key = indexed_key(s->table, row);
    pos = s->disk_scan->slot - 1;
    edit = edit_or_none(s->table->disk, pos, &edit_buffer, &status);
    if (status != DB_OK) return status;
    current = edit ? *edit : s->disk_scan->current;
    status = find_indexed_row(s->db, s->table, 0, s->left_id, 1, v);
    if (status == DB_DONE) return db_fail(s->db, DB_CORRUPT, 0, "missing live row ID");
    if (status != DB_OK) return status;
    if (v[2] != s->left_id || v[3] != pos || v[4] != key ||
        logical_position(v) != current.page * PAYLOAD_BYTES + current.offset)
        return db_fail(s->db, DB_CORRUPT, 0, "live row location mismatch");
    if (s->table->primary != DB_NONE) {
        status = find_indexed_row(s->db, s->table, 1, key, 1, pk);
        if (status == DB_DONE) return db_fail(s->db, DB_CORRUPT, 0, "missing live primary key");
        if (status != DB_OK) return status;
        if (memcmp(v, pk, sizeof(v)))
            return db_fail(s->db, DB_CORRUPT, 0, "live primary-key mismatch");
    }
    return DB_OK;
}

db_status_t db_disk_check(db_t *db, db_table_t *table)
{
    db_stmt_t scan;
    ds_rh_map_config_t config;
    ds_rh_map_t keys;
    db_key_t key;
    db_status_t status;
    const db_value_t *row;
    unsigned long previous;
    size_t count, previous_range, expected;
    unsigned long indexed_block[6], meta[6] = {0}, digest[2] = {0, 0};
    disk_range_t *range;
    if (table->disk->tail) {
        status = check_live_base(db, table);
        if (status != DB_OK) return status;
    }
    expected = table->disk->start;
    if (table->holes > table->disk->slots)
        return db_fail(db, DB_CORRUPT, 0, "invalid page-backed deleted row count");
    table_scan(&scan, db, table);
    memset(scan.page_columns, 1, ds_vec_size(&table->columns));
    db_key_config(db, &config);
    if (ds_rh_map_init(&keys, &config, 0) != DS_OK) return db_alloc_error(db);
    count = 0;
    previous = 0;
    previous_range = DB_NONE;
    while ((status = db_disk_next(&scan, &row)) == DB_ROW) {
        if (scan.left_id <= previous || scan.left_id > table->last_id) {
            status = db_fail(db, DB_CORRUPT, 0, "invalid page-backed row ID");
            break;
        }
        previous = scan.left_id;
        if (db_disk_indexed(table)) {
            status = table->disk->tail ? check_live_row(&scan, row) :
                     check_indexed_row(&scan, row, count, &expected, indexed_block, meta, digest);
            if (status != DB_OK) break;
        } else if (table->primary != DB_NONE) {
            if (table->disk->ordered_keys) {
                size_t block;
                block = scan.disk_scan->range - 1;
                range = (disk_range_t *)ds_vec_at(&table->disk->ranges, block);
                if (db_compare_values(&row[table->primary], &range->key_min) < 0 ||
                    db_compare_values(&row[table->primary], &range->key_max) > 0) {
                    status = db_fail(db, DB_CORRUPT, 0, "primary key outside its block interval");
                    break;
                }
                if (block != previous_range) ds_rh_map_clear(&keys);
                previous_range = block;
            }
            if (!db_primary_key(&row[table->primary], &key) || ds_rh_map_contains(&keys, &key)) {
                status = db_fail(db, DB_CORRUPT, 0, "invalid or duplicate stored primary key");
                break;
            }
            if (ds_rh_map_insert(&keys, &key, &count) != DS_OK) {
                status = db_alloc_error(db);
                break;
            }
        }
        count++;
    }
    ds_rh_map_destroy(&keys);
    if (status == DB_DONE && db_disk_indexed(table) && !table->disk->tail && table->disk->secondary.count &&
        db_isnap_lists(table->disk->index)) {
        status = check_posting_lists(&scan, digest, &meta[5]);
        if (status == DB_OK) status = DB_DONE;
    }
    db_disk_close(&scan);
    if (status != DB_DONE) return status;
    if (db_disk_indexed(table) && !table->disk->tail && memcmp(table->disk->meta, meta, sizeof(meta)))
        return db_fail(db, DB_CORRUPT, 0, "snapshot table summary mismatch");
    if (db_disk_indexed(table) && !table->disk->tail && expected != table->disk->end)
        return db_fail(db, DB_CORRUPT, 0, "snapshot table extent mismatch");
    if (count != db_disk_count(table))
        return db_fail(db, DB_CORRUPT, 0, "page-backed live row count mismatch");
    return DB_OK;
}

/* Keep only schemas, the two pager frames and the current decoded row. */
static void visit_rows(snapshot_stream_t *s, db_table_t *table, unsigned long rows,
                       db_snapshot_visitor_t *visitor, snapshot_ids_t *ids)
{
    db_snapshot_column_t columns[DB_MAX_COLUMNS];
    db_vector_t vectors[DB_MAX_COLUMNS];
    unsigned char valid[DB_MAX_COLUMNS];
    db_text_t texts[DB_MAX_COLUMNS];
    char formatted[DB_MAX_COLUMNS][DB_VALUE_TEXT];
    long integers[DB_MAX_COLUMNS];
    db_column_t *col;
    db_value_t *row;
    db_batch_t batch;
    size_t i, width;
    unsigned long id;
    int selected;
    width = ds_vec_size(&table->columns);
    selected = !visitor->name || strcmp(visitor->name, table->name) == 0;
    if (selected) {
        visitor->found = 1;
        for (i = 0; i < width; i++) {
            col = (db_column_t *)ds_vec_at(&table->columns, i);
            columns[i].name = col->name;
            columns[i].type = vectors[i].type = col->type;
            columns[i].primary = col->primary;
            columns[i].not_null = col->not_null;
            columns[i].smallint = col->smallint;
            columns[i].fixed_char = col->fixed_char;
            columns[i].has_default = col->has_default;
            columns[i].char_limit = col->char_limit;
            columns[i].precision = col->precision;
            columns[i].scale = col->scale;
            vectors[i].valid = &valid[i];
            vectors[i].reals = NULL;
            if (col->type == DB_INTEGER || col->type == DB_BOOLEAN) {
                vectors[i].integers = &integers[i];
                vectors[i].texts = NULL;
            } else {
                vectors[i].texts = &texts[i];
                vectors[i].integers = NULL;
                texts[i].data = formatted[i];
            }
        }
        if (visitor->table)
            s->status = visitor->table(visitor->user, table->name, width, columns, rows);
    }
    batch.row_count = 1;
    batch.column_count = width;
    batch.columns = vectors;
    while (s->status == DB_OK && rows != 0) {
        id = next_id(s, ids);
        if (s->status != DB_OK) return;
        row = read_values(s, table);
        if (!row) return;
        if (selected && visitor->row) {
            for (i = 0; i < width; i++) db_store_vector_value(NULL, &vectors[i], 0, &row[i]);
            s->status = visitor->row(visitor->user, id, &batch);
        }
        db_row_destroy(s->db, row, width);
        rows--;
    }
}

typedef struct stored_foreign {
    char name[64], parent[64];
    size_t count;
    size_t columns[DB_MAX_COLUMNS], parent_columns[DB_MAX_COLUMNS];
    int flags, deferral;
} stored_foreign_t;

/* The action byte; bit 7 announces a second byte (bit 0 INITIALLY
 * DEFERRED, bit 1 a temporal key, bit 2 NOT DEFERRABLE). Returns the
 * actions, sets deferral to DEFERRABLE | INITIALLY DEFERRED << 1 |
 * PERIOD << 2. */
static int read_actions(snapshot_stream_t *s, int *deferral)
{
    int flags, extra;
    *deferral = 0;
    flags = read_byte(s);
    if (s->status != DB_OK) return 0;
    if (flags & 128) {
        extra = read_byte(s);
        if (s->status == DB_OK && (extra > 7 || (extra & 5) == 5)) corrupt(s);
        *deferral = (extra & 4 ? 0 : 1) | ((extra & 1) << 1) | ((extra & 2) << 1);
        flags &= 127;
    }
    if (s->status == DB_OK && ((flags & 7) > REF_SET_DEFAULT || ((flags >> 3) & 7) > REF_SET_DEFAULT)) corrupt(s);
    return flags;
}

/* Bit 26 of the constraint word: foreign keys, after the generated columns. */
static size_t read_foreign_keys(snapshot_stream_t *s, stored_foreign_t *keys, int width)
{
    size_t count, i, j;
    count = (size_t)read_byte(s);
    if (s->status != DB_OK) return 0;
    if (!count || count > DB_MAX_FOREIGN_KEYS) { corrupt(s); return 0; }
    for (i = 0; i < count && s->status == DB_OK; i++) {
        read_name(s, keys[i].name);
        read_name(s, keys[i].parent);
        keys[i].count = (size_t)read_byte(s);
        if (s->status != DB_OK) break;
        if (!keys[i].count || keys[i].count > (size_t)width) { corrupt(s); break; }
        for (j = 0; j < keys[i].count; j++) {
            keys[i].columns[j] = (size_t)read_byte(s);
            if (keys[i].columns[j] >= (size_t)width) corrupt(s);
        }
        for (j = 0; j < keys[i].count; j++) keys[i].parent_columns[j] = (size_t)read_byte(s);
        keys[i].flags = read_actions(s, &keys[i].deferral);
        for (j = 0; s->status == DB_OK && j < i; j++)
            if (!strcmp(keys[i].name, keys[j].name)) corrupt(s);
    }
    return s->status == DB_OK ? count : 0;
}

typedef struct stored_unique {
    char name[64];
    int nulls_not_distinct, index, primary, overlaps, deferral;
    size_t count, columns[DB_MAX_COLUMNS];
    size_t include_count, include[DB_MAX_COLUMNS];
    /* EXCLUDE: the operators, then the method + 1 (exclude[count]). */
    unsigned char exclude[DB_MAX_COLUMNS + 1];
    int exclusion;
} stored_unique_t;

/* An EXCLUDE constraint's operators and method when its flags say so,
 * into exclude (count + 1 bytes); 0 for another key. */
static int read_exclusion(snapshot_stream_t *s, int flags, size_t count, unsigned char *exclude)
{
    size_t j;
    if (!(flags & DB_UNIQUE_EXCLUDE)) return 0;
    for (j = 0; j <= count && s->status == DB_OK; j++) {
        exclude[j] = (unsigned char)read_byte(s);
        if (j < count ? exclude[j] < DB_EXCLUDE_EQ || exclude[j] > DB_EXCLUDE_ADJACENT :
            !exclude[j] || exclude[j] > DB_METHODS)
            corrupt(s);
    }
    return s->status == DB_OK ? exclude[count] : 0;
}

/* The INCLUDE columns after a key's own, when its flags say so: at least
 * one, each a column of the table (they may repeat). */
static size_t read_include(snapshot_stream_t *s, int flags, size_t width, size_t *include)
{
    size_t count, j;
    if (!(flags & DB_UNIQUE_INCLUDE)) return 0;
    count = (size_t)read_byte(s);
    if (s->status == DB_OK && (!count || count > DB_MAX_COLUMNS)) corrupt(s);
    for (j = 0; s->status == DB_OK && j < count; j++) {
        include[j] = (size_t)read_byte(s);
        if (include[j] >= width) corrupt(s);
    }
    return s->status == DB_OK ? count : 0;
}

typedef struct stored_index {
    char name[64];
    size_t count, columns[DB_MAX_COLUMNS];
    db_index_options_t options;
    int graph;                        /* Its HNSW graph's image follows the options. */
    struct db_index_vector *image;    /* That image, read back. */
} stored_index_t;

/* An index's structures (bit 31; tag 13's tuned indexes): ones CREATE
 * INDEX could have made, or the store is corrupt; with graph, whether an
 * HNSW graph's image follows (a table image's only). */
static void read_index_options(snapshot_stream_t *s, db_index_options_t *o, int *graph)
{
    o->map = (long)read_u32(s);
    o->order = (long)read_u32(s);
    o->method = read_byte(s);
    if (s->status == DB_OK && (o->method & 128) && !graph) corrupt(s);
    if (graph) *graph = (o->method & 128) != 0;
    o->metric = (o->method >> 4) & 7;
    o->method &= 15;
    if (s->status == DB_OK && !db_index_options_valid(o)) corrupt(s);
}

static int take_bytes(void *context, unsigned char *bytes, size_t size)
{
    snapshot_stream_t *s;
    s = (snapshot_stream_t *)context;
    read_bytes(s, bytes, size);
    return s->status == DB_OK;
}

/* A graph's image: read back to be put on its index once the rows are
 * in (keep), or passed over. */
static void read_graph(snapshot_stream_t *s, stored_index_t *index, int keep)
{
    unsigned long high, low;
    size_t size;
    high = read_u32(s);
    low = read_u32(s);
    if (s->status != DB_OK) return;
    size = (size_t)low;
    if (high) {
        if (sizeof(size_t) <= 4) { corrupt(s); return; }
        size += ((size_t)high << 16) << 16;
    }
    if (keep) {
        s->status = db_hnsw_load(s->db, take_bytes, s, size, &index->image);
        return;
    }
    while (size && s->status == DB_OK) {
        unsigned char skipped[256];
        size_t n;
        n = size < sizeof(skipped) ? size : sizeof(skipped);
        read_bytes(s, skipped, n);
        size -= n;
    }
}

static void drop_images(stored_index_t *indexes, size_t count)
{
    size_t k;
    for (k = 0; k < count; k++) {
        db_hnsw_discard(indexes[k].image);
        indexes[k].image = NULL;
    }
}

/* Bit 27 of the constraint word: secondary indexes, after the foreign keys. */
static size_t read_indexes(snapshot_stream_t *s, stored_index_t *indexes, int width)
{
    size_t count, i, j, k;
    count = (size_t)read_byte(s);
    if (s->status != DB_OK) return 0;
    if (!count || count > DB_MAX_INDEXES) { corrupt(s); return 0; }
    for (i = 0; i < count; i++) {
        indexes[i].graph = 0;
        indexes[i].image = NULL;
    }
    for (i = 0; i < count && s->status == DB_OK; i++) {
        memset(&indexes[i].options, 0, sizeof(indexes[i].options));
        read_name(s, indexes[i].name);
        indexes[i].count = (size_t)read_byte(s);
        if (s->status != DB_OK) break;
        if (indexes[i].count > (size_t)width) { corrupt(s); break; }
        for (j = 0; j < indexes[i].count && s->status == DB_OK; j++) {
            indexes[i].columns[j] = (size_t)read_byte(s);
            if (indexes[i].columns[j] >= (size_t)width) corrupt(s);
            for (k = 0; k < j; k++) if (indexes[i].columns[k] == indexes[i].columns[j]) corrupt(s);
        }
        for (j = 0; s->status == DB_OK && j < i; j++)
            if (!strcmp(indexes[i].name, indexes[j].name)) corrupt(s);
    }
    return s->status == DB_OK ? count : 0;
}

/* Names and sources of CHECK constraints, then UNIQUE definitions; the
 * caller frees the sources. The count word holds both counts. */
static size_t read_checks(snapshot_stream_t *s, db_check_t *checks, char names[][64],
                          stored_unique_t *uniques, size_t *unique_count, int *has_identity, int width)
{
    unsigned long word, count, size, i, j, k;
    int flags;
    word = read_u32(s);
    if (s->status != DB_OK) return 0;
    count = word & 0xFFFFUL;
    *unique_count = (size_t)((word >> 16) & 0xFFUL);
    *has_identity = (int)(word >> 24);
    if ((!count && !*unique_count && !*has_identity) || count > DB_MAX_CHECKS ||
        *unique_count > DB_MAX_UNIQUES || *has_identity > 255 || ((*has_identity & 128) && !(*has_identity & 8))) {
        corrupt(s); return 0;
    }
    for (i = 0; i < count; i++) {
        read_name(s, names[i]);
        size = read_u32(s);
        if (s->status != DB_OK) return i;
        if (!size || size > CHECK_TEXT_LIMIT) { corrupt(s); return i; }
        for (j = 0; j < i; j++)
            if (!strcmp(names[i], names[j])) { corrupt(s); return i; }
        checks[i].name = names[i];
        checks[i].separate_wal = 0;
        checks[i].text = (char *)db_alloc(s->db, size + 1);
        if (!checks[i].text) { s->status = db_alloc_error(s->db); return i; }
        read_bytes(s, checks[i].text, size);
        checks[i].text[size] = '\0';
        if (s->status != DB_OK) return i + 1;
        if (memchr(checks[i].text, 0, size)) { corrupt(s); return i + 1; }
        /* A subquery's CHECK is checked as statements end (F671). */
        if (db_check_subquery(checks[i].text)) s->db->has_assertions = 1;
    }
    for (i = 0; i < *unique_count && s->status == DB_OK; i++) {
        read_name(s, uniques[i].name);
        uniques[i].nulls_not_distinct = read_byte(s);
        uniques[i].count = (size_t)read_byte(s);
        if (s->status != DB_OK) break;
        /* 1 NULLS NOT DISTINCT, 2 an index, 4 the primary key, 8 WITHOUT
         * OVERLAPS, 16 DEFERRABLE, 32 INITIALLY DEFERRED. */
        if (!unique_flags_valid(uniques[i].nulls_not_distinct) || !uniques[i].count ||
            uniques[i].count > (size_t)width) {
            corrupt(s); break;
        }
        flags = uniques[i].nulls_not_distinct;
        uniques[i].deferral = (flags >> 4) & 3;
        uniques[i].overlaps = (flags >> 3) & 1;
        uniques[i].primary = (flags >> 2) & 1;
        uniques[i].index = (flags >> 1) & 1;
        uniques[i].nulls_not_distinct &= 1;
        for (j = 0; j < uniques[i].count && s->status == DB_OK; j++) {
            uniques[i].columns[j] = (size_t)read_byte(s);
            if (uniques[i].columns[j] >= (size_t)width) corrupt(s);
            for (k = 0; k < j; k++) if (uniques[i].columns[k] == uniques[i].columns[j]) corrupt(s);
        }
        uniques[i].include_count = read_include(s, flags, (size_t)width, uniques[i].include);
        uniques[i].exclusion = read_exclusion(s, flags, uniques[i].count, uniques[i].exclude);
    }
    return count;
}

static void read_sequence_state(snapshot_stream_t *s, db_sequence_t *seq)
{
    db_column_t col;
    int type, flags;
    memset(&col, 0, sizeof(col));
    memset(seq, 0, sizeof(*seq));
    col.type = DB_BIGINT;
    col.not_null = 1;
    type = read_byte(s);
    flags = read_byte(s);
    if (s->status != DB_OK) return;
    if (flags > 7) { corrupt(s); return; }
    seq->type = (db_type_t)type;
    seq->smallint = flags & 1;
    seq->cycle = (flags & 2) != 0;
    seq->called = (flags & 4) != 0;
    read_cell(s, &col, &seq->start);
    read_cell(s, &col, &seq->increment);
    read_cell(s, &col, &seq->minimum);
    read_cell(s, &col, &seq->maximum);
    read_cell(s, &col, &seq->current);
    if (s->status == DB_OK && !db_sequence_valid(s->db, seq)) corrupt(s);
}

/* The identity entry after the UNIQUE entries: column, ALWAYS, state. */
static void read_identity(snapshot_stream_t *s, int width, size_t *column, int *always, db_sequence_t *seq)
{
    *column = (size_t)read_byte(s);
    *always = read_byte(s);
    if (s->status != DB_OK) return;
    if (*column >= (size_t)width || *always > 1) { corrupt(s); return; }
    read_sequence_state(s, seq);
}

/* After a column's type parameters: its domain's name and whether its
 * default is the domain's (0 or 1, then the column has a default). */
static void read_domain(snapshot_stream_t *s, db_column_t *col)
{
    int inherited;
    read_name(s, col->domain);
    inherited = read_byte(s);
    if (s->status == DB_OK && (inherited > 1 || (inherited && !col->has_default))) corrupt(s);
    col->domain_default = inherited == 1;
}

static void read_view(snapshot_stream_t *s, const char *name)
{
    char names[DB_MAX_COLUMNS][64];
    db_column_t cols[DB_MAX_COLUMNS];
    db_table_t *view = NULL;
    unsigned long size;
    int width, i, j;
    char *text;
    memset(cols, 0, sizeof(cols));
    width = read_byte(s);
    if (s->status != DB_OK) return;
    if (width == 0) {
        db_sequence_def_t def;
        db_sequence_t state;
        read_sequence_state(s, &state);
        if (s->status != DB_OK || s->rebasing) return;
        memset(&def, 0, sizeof(def));
        def.has_type = 1;
        def.type = DB_BIGINT;
        s->status = db_create_sequence(s->db, name, &def, &view);
        if (s->status == DB_OK) *view->sequence = state;
        else if (s->status == DB_CONSTRAINT) s->status = db_fail(s->db, DB_CORRUPT, 0, "duplicate table in snapshot");
        return;
    }
    if (width < 1 || width > DB_MAX_COLUMNS) { corrupt(s); return; }
    for (i = 0; i < width && s->status == DB_OK; i++) {
        read_name(s, names[i]);
        cols[i].type = (db_type_t)read_byte(s);
        if (cols[i].type != DB_NULL && !db_valid_column_type(cols[i].type)) { corrupt(s); return; }
        for (j = 0; j < i; j++)
            if (!strcmp(names[i], names[j])) { corrupt(s); return; }
        cols[i].name = names[i];
    }
    size = read_u32(s);
    if (s->status != DB_OK) return;
    if (!size || size > CHECK_TEXT_LIMIT) { corrupt(s); return; }
    text = (char *)db_alloc(s->db, size + 1);
    if (!text) { s->status = db_alloc_error(s->db); return; }
    read_bytes(s, text, size);
    text[size] = '\0';
    if (s->status == DB_OK && memchr(text, 0, size)) corrupt(s);
    if (s->rebasing) { db_free(s->db, text); return; }
    if (s->status == DB_OK) s->status = db_create_table(s->db, name, cols, (size_t)width, NULL, 0, &view);
    if (s->status == DB_OK) {
        view->view_text = text;
        text = NULL;
        if (db_is_trigger(view)) s->db->has_triggers = 1;
        if (db_is_function(view) && db_routine_name_length(view->name) != strlen(view->name)) s->db->overloads = 1;
        if (db_is_assertion(view)) {
            const char *condition;
            size_t length;
            int deferrable, deferred;
            s->db->has_assertions = 1;
            if (db_assertion_parse(view->view_text, &deferrable, &deferred, &condition, &length) != DB_OK) corrupt(s);
        }
        if (db_is_domain(view)) {
            s->status = db_domain_load(s->db, view);
            if (s->status == DB_SYNTAX || s->status == DB_TYPE || s->status == DB_RANGE || s->status == DB_LIMIT)
                s->status = db_fail(s->db, DB_CORRUPT, 0, "invalid stored domain");
        }
    }
    else if (s->status == DB_CONSTRAINT) s->status = db_fail(s->db, DB_CORRUPT, 0, "duplicate table in snapshot");
    db_free(s->db, text);
}

/* Reconstruct positions directly from the original encoding. Re-encoding
 * the current catalog could reorder objects or include post-base edits.
 * Keep just one decoded row and one unfinished index run in memory. */
static void rebuild_table(snapshot_stream_t *s, db_table_t *table,
                          unsigned long rows, snapshot_ids_t ids)
{
    index_builder_t builder;
    unsigned long at, id, descriptor[6];
    size_t start;
    db_value_t *row;
    int packed, unindexed;
    packed = indexed_table(s, table);
    unindexed = 0;
    if (packed && wide_table(table) && !key64_output(s, table)) {
        /* A first pass over the rows: do all the keys fit? */
        disk_location_t first;
        snapshot_ids_t again;
        first = bookmark(s);
        again = ids;
        for (at = 0; at < rows && s->status == DB_OK && !unindexed; at++) {
            (void)next_id(s, &again);
            if (s->status != DB_OK) return;
            row = read_values(s, table);
            if (!row) return;
            unindexed = !key_fits(table, row);
            db_row_destroy(s->db, row, ds_vec_size(&table->columns));
        }
        if (s->status != DB_OK) return;
        seek_location(s, first);
    }
    s->total = s->number * PAYLOAD_BYTES + s->position;
    if (packed) {
        index_position(descriptor, s->total);
        start_index(s, table, rows, ids.explicit_ids, &builder);
    }
    for (at = 0; at < rows && s->status == DB_OK; at++) {
        start = s->total;
        id = next_id(s, &ids);
        if (s->status != DB_OK) break;
        row = read_values(s, table);
        if (!row) {
            if (packed) {
                size_t i;
                free_postings(&builder.postings, s->db);
                for (i = 0; builder.values && i < builder.secondary.count; i++) key_values_free(&builder.values[i]);
                db_free(s->db, builder.values);
            }
            return;
        }
        s->total = s->number * PAYLOAD_BYTES + s->position;
        if (packed && !unindexed && s->status == DB_OK)
            write_index_entry(s, table, &builder, id, row, at, start, at + 1 == rows);
        db_row_destroy(s->db, row, ds_vec_size(&table->columns));
    }
    if (packed) flush_postings(s, &builder, !unindexed);
    if (packed && unindexed && s->status == DB_OK) {
        descriptor[0] = descriptor[1] = descriptor[2] = descriptor[3] = UNINDEXED;
        descriptor[4] = rows;
        descriptor[5] = ids.maximum;
        s->status = db_isnap_put(s->index, s->space, 0, descriptor);
    } else if (packed && s->status == DB_OK) {
        index_position(descriptor + 2, s->total);
        descriptor[4] = rows;
        descriptor[5] = ids.maximum;
        s->status = db_isnap_put(s->index, s->space, 0, descriptor);
        if (s->status == DB_OK) s->status = db_isnap_put(s->index, s->space, 1, builder.meta);
        if (s->status == DB_OK && builder.key64) finish_groups(s, &builder);
    }
}

static db_table_t **stream_table(snapshot_stream_t *s, const char *name);

/* The table a writer has, its rows now the image's: found through the new
 * index, with no tail and no edits (db_paged_rebase). */
static void rebase_table(snapshot_stream_t *s, const char *name, int width, unsigned long rows,
                         snapshot_ids_t ids)
{
    db_table_t **found, *table;
    found = stream_table(s, name);
    /* 2: a background compaction's image, of the table as it was; the
     * commits since follow it, their IDs after its last one. A shadow's
     * copy has no pages yet. */
    if (!found || (*found)->temporary || (!(*found)->disk && !shadow_of(s->db)) || (*found)->view_text ||
        (*found)->sequence ||
        (int)ds_vec_size(&(*found)->columns) != width ||
        (s->rebasing == 2 ? ids.maximum > (*found)->last_id : ids.maximum != (*found)->last_id)) {
        corrupt(s);
        return;
    }
    table = *found;
    db_disk_drop(s->db, table);
    table->holes = 0;
    table->write_serial++;
    table->last_id = ids.maximum;
    s->status = new_disk_table(s->db, table);
    if (s->status == DB_OK && s->index && indexed_table(s, table)) open_indexed_table(s, table, rows, ids);
    else if (s->status == DB_OK) index_range(s, table, rows, ids);
}

static void read_table(snapshot_stream_t *s, db_snapshot_visitor_t *visitor)
{
    char name[64], names[DB_MAX_COLUMNS][64], check_names[DB_MAX_CHECKS][64], primary_name[64], period_name[64];
    char domains[DB_MAX_COLUMNS][64], sequences[DB_MAX_COLUMNS][64];
    db_column_t cols[DB_MAX_COLUMNS];
    db_check_t checks[DB_MAX_CHECKS];
    stored_unique_t uniques[DB_MAX_UNIQUES];
    size_t unique_count, identity_column;
    db_table_t *table = NULL;
    unsigned long rows, id;
    snapshot_ids_t ids;
    db_sequence_t identity;
    db_generated_t generated[DB_MAX_COLUMNS];
    stored_foreign_t foreign[DB_MAX_FOREIGN_KEYS];
    stored_index_t indexes[DB_MAX_INDEXES];
    int width, i, j, type, flags, primary, has_checks, has_identity, identity_always;
    size_t check_count, generated_count, generated_loaded, foreign_count, index_count, k, period_start, period_end;
    memset(cols, 0, sizeof(cols));
    period_start = period_end = 0;
    has_checks = 0; check_count = 0; unique_count = 0; has_identity = 0;
    identity_column = 0; identity_always = 0; generated_count = generated_loaded = 0; foreign_count = 0;
    index_count = 0;
    read_name(s, name);
    width = read_byte(s);
    if (s->status == DB_OK && width == 0) { read_view(s, name); return; }
    ids.explicit_ids = (width & 128) != 0;
    width &= 127;
    if (width < 1 || width > DB_MAX_COLUMNS) { corrupt(s); return; }
    primary = 0;
    for (i = 0; i < width && s->status == DB_OK; i++) {
        read_name(s, names[i]);
        type = read_byte(s); flags = read_byte(s);
        if (s->status != DB_OK) return;
        cols[i].domain = (type & COLUMN_DOMAIN) ? domains[i] : NULL;
        type &= ~COLUMN_DOMAIN;
        if (!i) {
            has_checks = (flags & COLUMN_CHECKS) != 0;
            flags &= ~COLUMN_CHECKS;
        }
        cols[i].clock_default = (flags & COLUMN_CLOCK_DEFAULT) != 0;
        if (cols[i].clock_default && (flags & COLUMN_DEFAULT) && type == DB_TEXT) {
            /* Both on text: a time-ordered UUID's. */
            cols[i].clock_default = 3;
        } else if (cols[i].clock_default && (flags & COLUMN_DEFAULT)) {
            /* Both: a sequence default, whose sequence follows. */
            if (!db_is_numeric(type)) { corrupt(s); return; }
            cols[i].clock_default = 2;
        } else if (cols[i].clock_default && !db_is_temporal(type) && type != DB_TEXT) {
            corrupt(s); return;
        }
        cols[i].has_default = cols[i].clock_default || (flags & COLUMN_DEFAULT) != 0;
        flags &= ~(COLUMN_CLOCK_DEFAULT | COLUMN_DEFAULT);
        cols[i].smallint = (flags & COLUMN_SMALLINT) != 0;
        if (cols[i].smallint && db_base_type(type) != DB_INTEGER) { corrupt(s); return; }
        flags &= ~COLUMN_SMALLINT;
        cols[i].char_limit = 0;
        cols[i].pg_type = 0;
        if ((flags & COLUMN_PG_TYPE) == COLUMN_PG_TYPE) {
            /* The PostgreSQL type's byte comes where a length would. */
            cols[i].pg_type = (unsigned char)read_byte(s);
            if (db_base_type(type) != DB_TEXT || !cols[i].pg_type || cols[i].pg_type >= DB_PG_TYPES) {
                corrupt(s); return;
            }
            /* A range compares under its type's collation. */
            if (db_pg_ranged(cols[i].pg_type)) cols[i].collation = db_range_collation(cols[i].pg_type);
            flags &= ~COLUMN_PG_TYPE;
        }
        cols[i].fixed_char = (flags & COLUMN_CHAR) != 0;
        if (flags & (COLUMN_CHAR | COLUMN_VARCHAR)) {
            unsigned long limit;
            if ((db_base_type(type) != DB_TEXT && db_base_type(type) != DB_BINARY) ||
                (cols[i].fixed_char && (flags & COLUMN_VARCHAR))) { corrupt(s); return; }
            limit = read_u32(s);
            if (limit > DB_INTEGER_MAX || (cols[i].fixed_char && !limit)) { corrupt(s); return; }
            cols[i].char_limit = limit ? (long)limit : -1;
            flags &= ~(COLUMN_CHAR | COLUMN_VARCHAR);
        }
        cols[i].precision = cols[i].scale = 0;
        if (!db_valid_column_type(type)) { corrupt(s); return; }
        if (db_zoneless(db_base_type(type)) == DB_TIME || db_zoneless(db_base_type(type)) == DB_TIMESTAMP) {
            cols[i].precision = (unsigned char)read_byte(s);
            if (cols[i].precision > 6) { corrupt(s); return; }
        }
        if (db_base_type(type) == DB_DECIMAL) {
            cols[i].precision = (unsigned char)read_byte(s);
            cols[i].scale = (unsigned char)read_byte(s);
            /* Precision 0: unconstrained NUMERIC (scale 0 then). */
            if (cols[i].precision > DB_PRECISION || cols[i].scale > cols[i].precision) { corrupt(s); return; }
        }
        if (db_is_any_interval(db_base_type(type))) {
            cols[i].precision = (unsigned char)read_byte(s);
            cols[i].scale = (unsigned char)read_byte(s);
            if (!valid_qualifier(db_base_type(type), cols[i].precision, cols[i].scale)) { corrupt(s); return; }
        }
        if (db_is_collection(type)) {
            unsigned long cardinality;
            cardinality = read_u32(s);
            if (cardinality > (unsigned long)DB_MAX_CARDINALITY) { corrupt(s); return; }
            cols[i].cardinality = (long)cardinality;
        }
        if (cols[i].domain) read_domain(s, &cols[i]);
        if (db_sequence_default(&cols[i])) {
            read_name(s, sequences[i]);
            cols[i].sequence = sequences[i];
        }
        if (!db_valid_column_type(type) || (flags != 0 && flags != 1 && flags != 3) ||
            (flags == 3 && ((type != DB_INTEGER && type != DB_BIGINT) || primary))) { corrupt(s); return; }
        for (j = 0; j < i; j++)
            if (strcmp(names[i], names[j]) == 0) { corrupt(s); return; }
        cols[i].name = names[i]; cols[i].type = (db_type_t)type;
        cols[i].not_null = flags & 1; cols[i].primary = flags >> 1;
        if (cols[i].primary) primary = 1;
    }
    for (i = 0; i < width && s->status == DB_OK; i++)
        if (cols[i].has_default && !cols[i].clock_default) read_cell(s, &cols[i], &cols[i].default_value);
    if (has_checks && s->status == DB_OK)
        check_count = read_checks(s, checks, check_names, uniques, &unique_count, &has_identity, width);
    /* Bit 24: an identity entry; bit 25: generated column entries. */
    if ((has_identity & 1) && s->status == DB_OK) {
        read_identity(s, width, &identity_column, &identity_always, &identity);
        if (s->status == DB_OK && (cols[identity_column].type != identity.type ||
                                   cols[identity_column].smallint != identity.smallint)) corrupt(s);
    }
    if ((has_identity & 2) && s->status == DB_OK) {
        generated_count = (size_t)read_byte(s);
        if (!generated_count || generated_count > (size_t)width) corrupt(s);
        for (k = 0; s->status == DB_OK && k < generated_count; k++) {
            unsigned long size;
            size_t column;
            /* Bit 7: an expression default's text, after the generated columns. */
            generated[k].column = (size_t)read_byte(s);
            column = generated[k].column & 127;
            size = read_u32(s);
            if (s->status != DB_OK) break;
            if (column >= (size_t)width || (k && generated[k].column <= generated[k-1].column) ||
                !size || size > CHECK_TEXT_LIMIT || (column == generated[k].column && cols[column].primary) ||
                (column != generated[k].column && cols[column].has_default) ||
                (has_identity & 1 && column == identity_column)) { corrupt(s); break; }
            generated[k].text = (char *)db_alloc(s->db, size + 1);
            if (!generated[k].text) { s->status = db_alloc_error(s->db); break; }
            generated_loaded = k + 1;
            read_bytes(s, generated[k].text, size);
            generated[k].text[size] = '\0';
            if (s->status == DB_OK && memchr(generated[k].text, 0, size)) corrupt(s);
        }
    }
    if ((has_identity & 4) && s->status == DB_OK) foreign_count = read_foreign_keys(s, foreign, width);
    if ((has_identity & 8) && s->status == DB_OK) index_count = read_indexes(s, indexes, width);
    /* Bit 28: the INTEGER primary key's declared name. */
    if ((has_identity & 16) && s->status == DB_OK) {
        read_name(s, primary_name);
        if (!primary) corrupt(s);
    }
    /* Bit 29: the application-time period, its name and columns. */
    if ((has_identity & 32) && s->status == DB_OK) {
        read_name(s, period_name);
        period_start = (size_t)read_byte(s);
        period_end = (size_t)read_byte(s);
        if (s->status == DB_OK && (period_start >= (size_t)width || period_end >= (size_t)width ||
            period_start == period_end || !cols[period_start].not_null || !cols[period_end].not_null ||
            (cols[period_start].type != DB_DATE && cols[period_start].type != DB_TIMESTAMP) ||
            cols[period_start].type != cols[period_end].type ||
            cols[period_start].precision != cols[period_end].precision)) corrupt(s);
        for (i = 0; s->status == DB_OK && i < width; i++) if (!strcmp(names[i], period_name)) corrupt(s);
    }
    /* Bit 30: collated columns, in increasing order. */
    if ((has_identity & 64) && s->status == DB_OK) {
        size_t n, column, last;
        int collation;
        n = (size_t)read_byte(s);
        if (!n || n > (size_t)width) corrupt(s);
        for (k = 0, last = 0; s->status == DB_OK && k < n; k++) {
            column = (size_t)read_byte(s);
            collation = read_byte(s);
            if (s->status != DB_OK) break;
            if (column >= (size_t)width || (k && column <= last) || collation <= 0 ||
                collation >= DB_COLLATIONS || db_base_type(cols[column].type) != DB_TEXT) { corrupt(s); break; }
            cols[column].collation = collation;
            last = column;
        }
    }
    /* Bit 31: the indexes' structures, then the graphs they say follow:
     * kept when this read loads the rows, else passed over. */
    for (k = 0; (has_identity & 128) && s->status == DB_OK && k < index_count; k++)
        read_index_options(s, &indexes[k].options, &indexes[k].graph);
    for (k = 0; s->status == DB_OK && k < index_count; k++)
        if (indexes[k].graph) read_graph(s, &indexes[k], !s->rebuilding && !s->db->read_store && !visitor);
    for (k = 0; s->status == DB_OK && k < unique_count; k++) {
        if (uniques[k].overlaps && !uniques[k].exclusion && !(has_identity & 32)) corrupt(s);
        if (!uniques[k].primary) continue;
        if (primary++) corrupt(s);
        for (j = 0; j < (int)uniques[k].count; j++)
            if (!cols[uniques[k].columns[j]].not_null) corrupt(s);
    }
    rows = read_u32(s);
    ids.previous = 0;
    ids.maximum = ids.explicit_ids ? read_u32(s) : rows;
    if (rows > ids.maximum) corrupt(s);
    if (s->rebasing) {
        for (k = 0; k < generated_loaded; k++) db_free(s->db, generated[k].text);
        for (i = 0; i < width; i++) db_value_release(s->db, &cols[i].default_value);
        while (check_count) db_free(s->db, checks[--check_count].text);
        drop_images(indexes, index_count);
        if (s->status == DB_OK) rebase_table(s, name, width, rows, ids);
        return;
    }
    for (k = 0; s->status == DB_OK && k < generated_loaded; k++) {
        size_t column, j2;
        if (!(generated[k].column & 128)) continue;
        column = generated[k].column & 127;
        /* No column is generated and has a default. */
        for (j2 = 0; j2 < k; j2++) if (generated[j2].column == column) corrupt(s);
        cols[column].has_default = 1;
        cols[column].clock_default = 4;
        cols[column].sequence = generated[k].text;
    }
    if (s->status == DB_OK)
        s->status = db_create_table(s->db, name, cols, (size_t)width, checks, check_count, &table);
    for (i = 0; s->status == DB_OK && i < (int)unique_count; i++) {
        s->status = db_unique_add_including(s->db, table, uniques[i].name, uniques[i].columns, uniques[i].count,
                                            uniques[i].include, uniques[i].include_count,
                                            uniques[i].nulls_not_distinct | (uniques[i].index << 1) |
                                            (uniques[i].primary << 2) | (uniques[i].overlaps << 3) |
                                            (uniques[i].deferral << 4));
        if (s->status == DB_OK && uniques[i].exclusion)
            db_unique_exclusion(*(db_unique_t **)ds_vec_at(&table->uniques, ds_vec_size(&table->uniques) - 1),
                                uniques[i].exclude, uniques[i].exclusion);
    }
    if (s->status == DB_OK && (has_identity & 16)) {
        table->primary_name = db_copy(s->db, primary_name, strlen(primary_name));
        if (!table->primary_name) s->status = db_alloc_error(s->db);
    }
    if (s->status == DB_OK && (has_identity & 32)) {
        table->period_name = db_copy(s->db, period_name, strlen(period_name));
        if (!table->period_name) s->status = db_alloc_error(s->db);
        table->period_start = period_start;
        table->period_end = period_end;
    }
    for (k = 0; s->status == DB_OK && k < index_count; k++) {
        db_index_t *ix;
        s->status = db_index_new(s->db, table, indexes[k].name, indexes[k].columns, indexes[k].count,
                                 &indexes[k].options, &ix);
        if (s->status == DB_OK && ds_vec_push(&table->indexes, &ix) != DS_OK) {
            db_index_free(s->db, ix);
            s->status = db_alloc_error(s->db);
        }
    }
    if (s->status == DB_OK && (has_identity & 1)) {
        table->identity = db_sequence_copy(s->db, &identity);
        if (!table->identity) s->status = db_alloc_error(s->db);
        table->identity_column = identity_column;
        table->identity_always = identity_always;
    }
    for (k = 0; s->status == DB_OK && k < generated_loaded; k++) {
        if (generated[k].column & 128) continue;
        if (ds_vec_push(&table->generated, &generated[k]) != DS_OK) s->status = db_alloc_error(s->db);
        else generated[k].text = NULL;
    }
    for (k = 0; s->status == DB_OK && k < foreign_count; k++)
        s->status = db_foreign_key_load(s->db, table, foreign[k].name, foreign[k].parent, foreign[k].columns,
                                        foreign[k].parent_columns, foreign[k].count, foreign[k].flags & 7,
                                        (foreign[k].flags >> 3) & 7, (foreign[k].flags >> 6) & 1,
                                        foreign[k].deferral);
    for (k = 0; k < generated_loaded; k++) db_free(s->db, generated[k].text);
    for (i = 0; i < width; i++) db_value_release(s->db, &cols[i].default_value);
    while (check_count) db_free(s->db, checks[--check_count].text);
    if (s->status == DB_CONSTRAINT)
        s->status = db_fail(s->db, DB_CORRUPT, 0, "duplicate table in snapshot");
    if (s->status != DB_OK) {
        drop_images(indexes, index_count);
        return;
    }
    table->last_id = ids.maximum;
    if (s->rebuilding) { rebuild_table(s, table, rows, ids); return; }
    if (s->db->read_store) {
        s->status = new_disk_table(s->db, table);
        if (s->status == DB_OK && s->index && indexed_table(s, table))
            open_indexed_table(s, table, rows, ids);
        else if (s->status == DB_OK) index_range(s, table, rows, ids);
        return;
    }
    if (visitor != NULL) { visit_rows(s, table, rows, visitor, &ids); return; }
    while (s->status == DB_OK && rows != 0) {
        id = next_id(s, &ids);
        if (s->status == DB_OK) read_row(s, table, id);
        rows--;
    }
    /* The graphs go on their indexes, made in bit 27's order. */
    for (k = 0; k < index_count; k++) {
        if (!indexes[k].image) continue;
        if (s->status == DB_OK && k < ds_vec_size(&table->indexes))
            db_hnsw_attach(s->db, table, *(db_index_t **)ds_vec_at(&table->indexes, k), indexes[k].image);
        else db_hnsw_discard(indexes[k].image);
        indexes[k].image = NULL;
    }
}

/* A compacted generation always starts with its serial marker, followed
 * by exactly one table definition per persistent object. Stop at the
 * segment boundary even when a later commit shares the last page. */
db_status_t db_scan_compacted(db_t *db, ds_page_store_t *wal, db_isnap_t *index,
                              unsigned long *serial, unsigned long *pages, unsigned long *used)
{
    snapshot_stream_t s;
    ds_status_t rc;
    unsigned long records, high, low;
    int tag;
    memset(&s, 0, sizeof(s));
    s.db = db;
    s.magic = "DSDL";
    s.index = index;
    s.rebuilding = 1;
    rc = ds_pager_init(&s.pager, wal, 2, NULL, &db->context);
    if (rc != DS_OK) return db_store_error(db, rc);
    if (!ds_pager_page_count(&s.pager)) s.status = db_fail(db, DB_STATE, 0, "no compacted generation");
    records = read_u32(&s);
    tag = read_byte(&s);
    if (s.status == DB_OK && !records) corrupt(&s);
    if (s.status == DB_OK && tag != 16)
        s.status = db_fail(db, DB_STATE, 0, "no compacted generation");
    if (s.status == DB_OK) {
        high = read_u32(&s);
        low = read_u32(&s);
        *serial = ((high << 16) << 16) | low;
        while (s.status == DB_OK && --records) {
            tag = read_byte(&s);
            if (s.status == DB_OK && tag != 1) corrupt(&s);
            if (s.status == DB_OK) read_table(&s, NULL);
        }
    }
    *pages = s.pages_seen;
    *used = (unsigned long)s.position;
    finish_page(&s, 0);
    ds_pager_discard(&s.pager);
    return s.status;
}

db_status_t db_snapshot_read(db_t *db, ds_page_store_t *store, db_snapshot_visitor_t *visitor)
{
    snapshot_stream_t s;
    ds_status_t rc;
    unsigned long tables;
    memset(&s, 0, sizeof(s)); s.db = db; s.magic = "DSDB";
    rc = ds_pager_init(&s.pager, store, 2, NULL, &db->context);
    if (rc != DS_OK) return db_store_error(db, rc);
    s.index = db_isnap_reader(db);
    tables = read_u32(&s);
    while (s.status == DB_OK && tables != 0) { read_table(&s, visitor); tables--; }
    if (s.status == DB_OK && s.index) {
        db_indexed_stats_t stats;
        db_indexed_stats(db, &stats);
        if (stats.entries != s.entries) corrupt(&s);
    }
    if (s.position != s.used || s.pages_seen != ds_pager_page_count(&s.pager)) corrupt(&s);
    if (s.status == DB_OK) s.status = db_resolve_references(db);
    if (s.status == DB_OK) s.status = db_domain_refresh(db);
    ds_pager_discard(&s.pager);
    return s.status;
}

db_status_t db_snapshot_decode(db_t *db, ds_page_store_t *store)
{
    return db_snapshot_read(db, store, NULL);
}

/* One column definition in the layout of a table record. */
static void write_column_def(snapshot_stream_t *s, const db_column_t *col, const char *name)
{
    write_name(s, name);
    write_byte(s, col->type | (col->domain ? COLUMN_DOMAIN : 0));
    write_byte(s, col->not_null | (col->primary << 1) | character_flags(col) |
               (col->smallint ? COLUMN_SMALLINT : 0) | default_flags(col) |
               (db_collation_visible(col->collation) ? COLUMN_COLLATED : 0));
    if (db_collation_visible(col->collation)) write_byte(s, col->collation);
    if (db_base_type(col->type) == DB_DECIMAL || db_is_any_interval(db_base_type(col->type))) {
        write_byte(s, col->precision); write_byte(s, col->scale);
    } else if (db_zoneless(db_base_type(col->type)) == DB_TIME ||
               db_zoneless(db_base_type(col->type)) == DB_TIMESTAMP) write_byte(s, col->precision);
    if (col->pg_type) write_byte(s, col->pg_type);
    else if (col->char_limit) write_u32(s, col->char_limit > 0 ? (size_t)col->char_limit : 0);
    if (db_is_collection(col->type)) write_u32(s, (size_t)col->cardinality);
    if (col->domain) { write_name(s, col->domain); write_byte(s, col->domain_default); }
    if (db_sequence_default(col)) write_name(s, col->sequence);
}

static void read_column_def(snapshot_stream_t *s, db_column_t *col, char name[64], char domain[64],
                            char sequence[64])
{
    int type, flags;
    unsigned long limit;
    memset(col, 0, sizeof(*col));
    read_name(s, name);
    type = read_byte(s); flags = read_byte(s);
    if (s->status != DB_OK) return;
    if (type & COLUMN_DOMAIN) col->domain = domain;
    type &= ~COLUMN_DOMAIN;
    if (!db_valid_column_type(type) || (flags & 2)) { corrupt(s); return; }
    col->name = name;
    col->type = (db_type_t)type;
    col->not_null = flags & 1;
    col->smallint = (flags & COLUMN_SMALLINT) != 0;
    col->clock_default = (flags & COLUMN_CLOCK_DEFAULT) != 0;
    col->has_default = col->clock_default || (flags & COLUMN_DEFAULT) != 0;
    if (col->clock_default && (flags & COLUMN_DEFAULT) && col->type == DB_TEXT) col->clock_default = 3;
    else if (col->clock_default && (flags & COLUMN_DEFAULT)) {
        /* Both: a sequence default, whose sequence follows. */
        if (!db_is_numeric(col->type)) { corrupt(s); return; }
        col->clock_default = 2;
    }
    col->fixed_char = (flags & COLUMN_CHAR) != 0;
    type = db_base_type(type);
    if (flags & COLUMN_COLLATED) {
        col->collation = read_byte(s);
        if (s->status != DB_OK) return;
        if (col->collation <= 0 || col->collation >= DB_COLLATIONS || type != DB_TEXT) { corrupt(s); return; }
    }
    if ((col->smallint && type != DB_INTEGER) ||
        (col->clock_default == 1 && !db_is_temporal(col->type) && col->type != DB_TEXT)) {
        corrupt(s); return;
    }
    if (type == DB_DECIMAL) {
        col->precision = (unsigned char)read_byte(s);
        col->scale = (unsigned char)read_byte(s);
        if (col->precision > DB_PRECISION || col->scale > col->precision) corrupt(s);
    } else if (db_is_any_interval(type)) {
        col->precision = (unsigned char)read_byte(s);
        col->scale = (unsigned char)read_byte(s);
        if (!valid_qualifier(type, col->precision, col->scale)) corrupt(s);
    } else if (db_zoneless(type) == DB_TIME || db_zoneless(type) == DB_TIMESTAMP) {
        col->precision = (unsigned char)read_byte(s);
        if (col->precision > 6) corrupt(s);
    }
    if ((flags & COLUMN_PG_TYPE) == COLUMN_PG_TYPE) {
        col->fixed_char = 0;
        col->pg_type = (unsigned char)read_byte(s);
        if (type != DB_TEXT || !col->pg_type || col->pg_type >= DB_PG_TYPES) { corrupt(s); return; }
        if (db_pg_ranged(col->pg_type)) col->collation = db_range_collation(col->pg_type);
    } else if (flags & (COLUMN_CHAR | COLUMN_VARCHAR)) {
        if (type != DB_TEXT && type != DB_BINARY) { corrupt(s); return; }
        limit = read_u32(s);
        if (limit > DB_INTEGER_MAX || (col->fixed_char && !limit)) { corrupt(s); return; }
        col->char_limit = limit ? (long)limit : -1;
    }
    if (db_is_collection(col->type)) {
        limit = read_u32(s);
        if (limit > (unsigned long)DB_MAX_CARDINALITY) { corrupt(s); return; }
        col->cardinality = (long)limit;
    }
    if (col->domain) read_domain(s, col);
    if (db_sequence_default(col)) {
        read_name(s, sequence);
        col->sequence = sequence;
    }
}

/* Tags 9 to 11: ADD COLUMN with the value existing rows received from a
 * clock default, DROP COLUMN, and ALTER COLUMN with its action; SET
 * DEFAULT to a sequence's next value is action 7, with the sequence. */
static void write_column_change(snapshot_stream_t *s, db_change_t *entry)
{
    db_column_change_t *c;
    db_column_t *col;
    c = entry->shape;
    /* The column as the change left it (catalog.c). */
    col = c->has_after ? &c->after : (db_column_t *)ds_vec_at(&entry->table->columns, c->index);
    /* Tag 15: ADD COLUMN with a generation expression, after tag 9's parts;
     * tag 21: with an expression default, the value existing rows got and
     * the expression's text. */
    write_byte(s, entry->kind == ST_ADD_COLUMN ? (c->action == 7 ? 15 : db_expression_default(&c->column) ? 21 : 9) :
                  entry->kind == ST_DROP_COLUMN ? 10 : 11);
    write_name(s, entry->name);
    if (entry->kind == ST_ADD_COLUMN && db_expression_default(&c->column)) {
        write_column_def(s, &c->column, c->column.name);
        write_cell(s, &c->column, &c->fill);
        write_u32(s, strlen(c->column.sequence));
        write_bytes(s, c->column.sequence, strlen(c->column.sequence));
    } else if (entry->kind == ST_ADD_COLUMN) {
        write_column_def(s, &c->column, c->column.name);
        if (c->column.clock_default) write_cell(s, &c->column, &c->fill);
        else if (c->column.has_default) write_cell(s, &c->column, &c->column.default_value);
        if (c->action == 7) {
            const char *text;
            text = c->generated_text ? c->generated_text :
                   ((db_generated_t *)ds_vec_at(&entry->table->generated, c->generated_at))->text;
            write_u32(s, strlen(text));
            write_bytes(s, text, strlen(text));
        }
    } else if (entry->kind == ST_DROP_COLUMN) write_name(s, c->column.name);
    else {
        write_name(s, c->column.name);
        if (c->action == 1 && db_sequence_default(col)) {
            write_byte(s, 7);
            write_name(s, col->sequence);
            return;
        }
        write_byte(s, c->action);
        if (c->action == 1) {
            /* 4: an expression default, its text. */
            write_byte(s, col->clock_default);
            if (!col->clock_default) write_cell(s, col, &col->default_value);
            else if (db_expression_default(col)) {
                write_u32(s, strlen(col->sequence));
                write_bytes(s, col->sequence, strlen(col->sequence));
            }
        } else if (c->action == 5) write_column_def(s, col, col->name);
    }
}

/* An expression default's text (tags 11 and 21), allocated. */
static char *read_default_text(snapshot_stream_t *s)
{
    unsigned long size;
    char *text;
    size = read_u32(s);
    if (s->status == DB_OK && (!size || size > CHECK_TEXT_LIMIT)) corrupt(s);
    if (s->status != DB_OK) return NULL;
    text = (char *)db_alloc(s->db, size + 1);
    if (!text) { s->status = db_alloc_error(s->db); return NULL; }
    read_bytes(s, text, size);
    text[size] = '\0';
    if (s->status == DB_OK && memchr(text, 0, size)) corrupt(s);
    if (s->status != DB_OK) { db_free(s->db, text); return NULL; }
    return text;
}

/* Tag 22: RENAME CONSTRAINT (db_replay_constraint_rename). */
static void read_constraint_rename(snapshot_stream_t *s)
{
    char table[64], old[64], replacement[64];
    db_table_t **found;
    const char *key;
    int kind;
    read_name(s, table);
    kind = read_byte(s);
    read_name(s, old);
    read_name(s, replacement);
    if (s->status != DB_OK) return;
    key = table;
    found = (db_table_t **)ds_rh_map_get(&s->db->catalog, &key);
    if (!found || (*found)->view_text || (*found)->sequence || kind > DB_CONSTRAINT_KEY ||
        kind == DB_CONSTRAINT_IDENTITY) { corrupt(s); return; }
    s->status = db_replay_constraint_rename(s->db, *found, kind, old, replacement);
}

static void read_column_change(snapshot_stream_t *s, int tag)
{
    char table[64], column[64], domain[64], sequence[64], *generated, *expression;
    db_column_t def, *target;
    db_change_t change;
    db_value_t fill;
    db_table_t **found, *layout_table;
    db_disk_table_t *layout_disk;
    const char *key;
    size_t i;
    int action;
    layout_table = NULL;
    layout_disk = NULL;
    memset(&change, 0, sizeof(change));
    memset(&def, 0, sizeof(def));
    db_value_clear(&fill);
    generated = expression = NULL;
    change.kind = tag == 9 || tag == 15 || tag == 21 ? ST_ADD_COLUMN : tag == 10 ? ST_DROP_COLUMN : ST_ALTER_COLUMN;
    action = 0;
    read_name(s, table);
    if (tag == 21) {
        /* ADD COLUMN with an expression default: the rows' value, the text. */
        read_column_def(s, &def, column, domain, sequence);
        if (s->status == DB_OK && def.has_default) corrupt(s);
        if (s->status == DB_OK) read_cell(s, &def, &fill);
        if (s->status == DB_OK) expression = read_default_text(s);
        if (s->status == DB_OK) {
            def.has_default = 1;
            def.clock_default = 4;
            def.sequence = expression;
        }
    } else if (tag == 9 || tag == 15) {
        read_column_def(s, &def, column, domain, sequence);
        if (s->status == DB_OK && def.has_default)
            read_cell(s, &def, def.clock_default ? &fill : &def.default_value);
        if (s->status == DB_OK && tag == 15) {
            unsigned long size;
            size = read_u32(s);
            if (s->status == DB_OK && (!size || size > CHECK_TEXT_LIMIT)) corrupt(s);
            if (s->status == DB_OK) {
                generated = (char *)db_alloc(s->db, size + 1);
                if (!generated) s->status = db_alloc_error(s->db);
                else {
                    read_bytes(s, generated, size);
                    generated[size] = '\0';
                    if (s->status == DB_OK && memchr(generated, 0, size)) corrupt(s);
                }
            }
        }
    } else {
        read_name(s, column);
        def.name = column;
        if (tag == 11) {
            action = read_byte(s);
            if (s->status == DB_OK && (action < 1 || action > 7)) corrupt(s);
            if (s->status == DB_OK && action == 7) {
                /* SET DEFAULT NEXT VALUE FOR the sequence. */
                read_name(s, sequence);
                def.has_default = 1;
                def.clock_default = 2;
                def.sequence = sequence;
                action = 1;
            } else
            if (s->status == DB_OK && action == 5) {
                /* SET DATA TYPE: the column as it became. */
                char name[64];
                read_column_def(s, &def, name, domain, sequence);
                def.name = column;
                if (s->status == DB_OK && (strcmp(name, column) || def.domain)) corrupt(s);
            }
        }
        if (s->status == DB_OK && action == 1 && !def.clock_default) {
            key = table;
            found = (db_table_t **)ds_rh_map_get(&s->db->catalog, &key);
            target = NULL;
            for (i = 0; found && i < ds_vec_size(&(*found)->columns); i++) {
                db_column_t *candidate;
                candidate = (db_column_t *)ds_vec_at(&(*found)->columns, i);
                if (!strcmp(candidate->name, column)) target = candidate;
            }
            if (!target) corrupt(s);
            else {
                def.type = target->type;
                def.clock_default = read_byte(s);
                if (s->status == DB_OK && def.clock_default > 1 && def.clock_default != 4) corrupt(s);
                if (!def.clock_default) read_cell(s, target, &def.default_value);
                else if (s->status == DB_OK && def.clock_default == 4) {
                    expression = read_default_text(s);
                    def.sequence = expression;
                }
            }
        }
    }
    if (s->status == DB_OK && s->db->read_store) {
        key = table;
        found = (db_table_t **)ds_rh_map_get(&s->db->catalog, &key);
        if (found && (*found)->disk) {
            /* The old pages encode the old row width/types. In
             * particular, CREATE INDEX on an expression or a partial
             * UNIQUE index adds a generated hidden column (tag 15).
             * We cannot skip the record or reuse the old decoder. */
            size_t width;
            width = ds_vec_size(&(*found)->columns);
            target = NULL;
            for (i = 0; i < width; i++) {
                db_column_t *candidate;
                candidate = (db_column_t *)ds_vec_at(&(*found)->columns, i);
                if (!strcmp(candidate->name, column)) {
                    target = candidate;
                    break;
                }
            }
            if (change.kind == ST_ADD_COLUMN ? target != NULL || width == DB_MAX_COLUMNS : target == NULL)
                corrupt(s);
            else if ((change.kind == ST_ALTER_COLUMN && target &&
                      (action == 2 || (action == 1 && (!def.clock_default || db_expression_default(&def)))) &&
                      (!target->clock_default || db_expression_default(target)) && !target->domain) ||
                     (change.kind != ST_ALTER_COLUMN && !(*found)->disk->slots &&
                      !(*found)->disk->base_slots && !(*found)->holes && !ds_vec_size(&(*found)->rows))) {
                /* A literal DEFAULT affects future writes, not stored
                 * cell decoding. An ADD or DROP needs zero physical
                 * slots, including deleted ones. Reuse resident schema
                 * validation without replacing the paged storage or
                 * its row-ID high water. */
                layout_table = *found;
                layout_disk = layout_table->disk;
                layout_table->disk = NULL;
            } else
                s->status = db_fail(s->db, DB_UNSUPPORTED, 0,
                                    "paged replay needs a compacted row layout; run resident VACUUM (INDEXED)");
        }
    }
    if (s->status == DB_OK)
        s->status = db_alter_columns(s->db, &change, table, column, &def, action,
                                     fill.type != DB_NULL ? &fill : NULL);
    if (s->status == DB_OK && generated) {
        /* Validate generated expressions normally. The builder prepares
         * a synthetic UPDATE to compile rules, not to change anything.
         * For an empty replayed table it never evaluates on a row. */
        if (layout_table) s->db->paged_layout_rules++;
        s->status = db_add_generated(s->db, &change, generated);
        if (layout_table) s->db->paged_layout_rules--;
        if (s->status != DB_OK) {
            db_undo_columns(s->db, &change);
            db_finish_columns(s->db, &change, 0);
        }
    }
    if (layout_table) {
        layout_table->disk = layout_disk;
        if (s->status == DB_OK && change.kind != ST_ALTER_COLUMN)
            s->db->paged_layout_changed = 1;
    }
    db_free(s->db, generated);
    db_free(s->db, expression);
    if (s->status == DB_OK) db_release_change(s->db, &change, 1);
    else if (s->status == DB_NOT_FOUND || s->status == DB_CONSTRAINT || s->status == DB_STATE)
        s->status = db_fail(s->db, DB_CORRUPT, 0, "invalid stored column change");
    db_value_release(s->db, &def.default_value);
    db_value_release(s->db, &fill);
}

/* One SQL commit occupies a page-aligned segment. The caller issues the
 * sole WAL sync only after all of these writes succeed. */
/* Tags 13 (ADD CONSTRAINT) and 14 (DROP CONSTRAINT): the table, the kind
 * and name, then for ADD the definition as when it was added. */
static void write_constraint_change(snapshot_stream_t *s, db_change_t *entry)
{
    size_t j, positions[DB_MAX_COLUMNS];
    int add;
    add = entry->kind == ST_ADD_CONSTRAINT;
    write_byte(s, add ? 13 : 14);
    write_name(s, entry->name);
    if (entry->constraint == DB_CONSTRAINT_KEY) {
        /* The table's own INTEGER key, as the primary UNIQUE that replay
         * makes the key again (constraint.c): its name, then for ADD its
         * flags, width and column. */
        write_byte(s, DB_CONSTRAINT_UNIQUE);
        write_name(s, add ? entry->new_name : entry->old_name);
        if (!add) return;
        write_byte(s, 4);
        write_byte(s, 1);
        write_byte(s, (int)entry->first);
        return;
    }
    /* An index added with structures other than the defaults says so
     * (DB_CONSTRAINT_TUNED), and gives them after its columns. */
    write_byte(s, entry->constraint | (add && entry->constraint == DB_CONSTRAINT_INDEX &&
                                       db_index_options_tuned(&(*(db_index_t **)ds_vec_at(&entry->items, 0))->options) ?
                                       DB_CONSTRAINT_TUNED : 0));
    if (entry->constraint == DB_CONSTRAINT_IDENTITY) {
        /* ADD GENERATED ... AS IDENTITY: the column, ALWAYS, the state;
         * DROP IDENTITY: the column. */
        if (!add) {
            write_name(s, entry->old_name);
            return;
        }
        write_name(s, ((db_column_t *)ds_vec_at(&entry->table->columns, entry->first))->name);
        write_byte(s, entry->table->identity_always);
        write_sequence_state(s, entry->table->identity);
        return;
    }
    if (entry->constraint == DB_CONSTRAINT_CHECK) {
        db_check_t *check;
        check = (db_check_t *)ds_vec_at(&entry->items, 0);
        write_name(s, check->name);
        if (!add) return;
        write_u32(s, strlen(check->text));
        write_bytes(s, check->text, strlen(check->text));
    } else if (entry->constraint == DB_CONSTRAINT_UNIQUE) {
        db_unique_t *u;
        u = *(db_unique_t **)ds_vec_at(&entry->items, 0);
        write_name(s, u->name);
        if (!add) return;
        write_byte(s, unique_flags(u));
        write_byte(s, (int)u->count);
        for (j = 0; j < u->count; j++) write_byte(s, (int)u->columns[j]);
        write_include(s, u);
        write_exclusion(s, u);
    } else if (entry->constraint == DB_CONSTRAINT_INDEX) {
        db_index_t *ix;
        ix = *(db_index_t **)ds_vec_at(&entry->items, 0);
        write_name(s, ix->name);
        if (!add) return;
        write_byte(s, (int)ix->count);
        for (j = 0; j < ix->count; j++) write_byte(s, (int)ix->columns[j]);
        if (db_index_options_tuned(&ix->options)) write_index_options(s, &ix->options, 0);
    } else {
        db_foreign_key_t *fk;
        fk = *(db_foreign_key_t **)ds_vec_at(&entry->items, 0);
        write_name(s, fk->name);
        if (!add) return;
        write_name(s, parent_name_at(s, entry->table, fk, entry));
        write_byte(s, (int)fk->count);
        for (j = 0; j < fk->count; j++) write_byte(s, (int)fk->columns[j]);
        parent_columns_at(s, fk, entry, positions);
        for (j = 0; j < fk->count; j++) write_byte(s, (int)positions[j]);
        write_actions(s, fk);
    }
}

/* A plain index made or dropped on a table created in the same
 * transaction: the CREATE TABLE record, written now, already says so. */
/* A change the live store records: not one to a temporary table. */
int db_persistent_change(const db_change_t *change)
{
    return !change->table || !change->table->temporary;
}

static int appended_expression_column(const db_change_t *entry)
{
    const db_column_change_t *shape;
    if (entry->kind != ST_ADD_COLUMN || !entry->shape) return 0;
    shape = entry->shape;
    return shape->action == 7 && !strncmp(shape->column.name, ".ix", 3);
}

/* What the CREATE of a table the transaction created holds as it ends
 * (write_table): its key and identity, and a dropped constraint that was
 * in the CREATE rather than added by a record of its own. */
static int in_creation(const db_change_t *entry)
{
    ds_vec_t *items;
    if (entry->kind == ST_ADD_CONSTRAINT)
        return entry->constraint == DB_CONSTRAINT_KEY || entry->constraint == DB_CONSTRAINT_IDENTITY;
    if (entry->kind != ST_DROP_CONSTRAINT) return 0;
    items = (ds_vec_t *)&entry->items;
    if (entry->constraint == DB_CONSTRAINT_KEY || entry->constraint == DB_CONSTRAINT_IDENTITY) return 1;
    if (!ds_vec_size(items)) return 0;
    switch (entry->constraint) {
    case DB_CONSTRAINT_CHECK: return !((db_check_t *)ds_vec_at(items, 0))->separate_wal;
    case DB_CONSTRAINT_UNIQUE: return !(*(db_unique_t **)ds_vec_at(items, 0))->separate_wal;
    case DB_CONSTRAINT_FOREIGN: return !(*(db_foreign_key_t **)ds_vec_at(items, 0))->separate_wal;
    default: return 0;
    }
}

static int added_unique_expression_index(const db_change_t *entry)
{
    db_unique_t *u;
    if (entry->kind != ST_ADD_CONSTRAINT || entry->constraint != DB_CONSTRAINT_UNIQUE ||
        !ds_vec_size((ds_vec_t *)&entry->items)) return 0;
    u = *(db_unique_t **)ds_vec_at((ds_vec_t *)&entry->items, 0);
    return u->index && !u->separate_wal;
}

/* The object a constraint change adds or drops; NULL for none. */
static const void *changed_constraint(const db_change_t *entry)
{
    const ds_vec_t *items;
    items = &entry->items;
    if ((entry->kind != ST_ADD_CONSTRAINT && entry->kind != ST_DROP_CONSTRAINT) || !ds_vec_size((ds_vec_t *)items))
        return NULL;
    switch (entry->constraint) {
    case DB_CONSTRAINT_CHECK: return ((const db_check_t *)ds_vec_at((ds_vec_t *)items, 0))->text;
    case DB_CONSTRAINT_UNIQUE: case DB_CONSTRAINT_FOREIGN: return *(void **)ds_vec_at((ds_vec_t *)items, 0);
    default: return NULL;
    }
}

/* A constraint the transaction added to a table it created, then dropped
 * (as DROP COLUMN does with the column's): neither record is written, as
 * the CREATE holds the table as it ends and the added constraint's
 * column places are no longer the table's. */
static int added_and_dropped(db_t *db, size_t at)
{
    const db_change_t *entry, *other;
    const void *object;
    size_t i, n;
    entry = (const db_change_t *)ds_vec_at(&db->journal, at);
    object = changed_constraint(entry);
    if (!object) return 0;
    n = ds_vec_size(&db->journal);
    for (i = 0; i < n; i++) {
        other = (const db_change_t *)ds_vec_at(&db->journal, i);
        if (i < at && other->kind == ST_CREATE && other->table == entry->table) break;
    }
    if (i == n) return 0;
    for (i = entry->kind == ST_ADD_CONSTRAINT ? at + 1 : 0; i < (entry->kind == ST_ADD_CONSTRAINT ? n : at); i++) {
        other = (const db_change_t *)ds_vec_at(&db->journal, i);
        if (other->kind != entry->kind && other->table == entry->table && other->constraint == entry->constraint &&
            changed_constraint(other) == object)
            return 1;
    }
    return 0;
}

static int folded(db_t *db, size_t at)
{
    db_change_t *entry, *other;
    size_t i;
    entry = (db_change_t *)ds_vec_at(&db->journal, at);
    if (!db_persistent_change(entry)) return 1;
    if (added_and_dropped(db, at)) return 1;
    /* A table the transaction created is written with its columns as it
     * ends (write_table): their changes and renames are in it. */
    if (!((entry->kind == ST_ADD_CONSTRAINT || entry->kind == ST_DROP_CONSTRAINT) &&
          entry->constraint == DB_CONSTRAINT_INDEX) && !db_column_edit(entry->kind) &&
        !(entry->kind == ST_RENAME_COLUMN && entry->first != DB_NONE) && !in_creation(entry) &&
        !appended_expression_column(entry) && !added_unique_expression_index(entry)) return 0;
    for (i = 0; i < at; i++) {
        other = (db_change_t *)ds_vec_at(&db->journal, i);
        if (other->kind == ST_CREATE && other->table == entry->table) return 1;
    }
    return 0;
}

/* A slot as the live store numbers it: the table's own, or after a
 * background compaction as its image numbered them (background.c). */
static unsigned long store_slot(snapshot_stream_t *s, const db_table_t *table, unsigned long slot)
{
    unsigned long out;
    if (!table->store_slots) return slot;
    if (!db_slot_map_renumber(table->store_slots, slot, &out)) {
        corrupt(s);
        return slot;
    }
    return out;
}

/* The commit's row changes in logical form, while a publication exists
 * (logical.c), and the spans of places its messages take (1, or more:
 * db_logical_record_spans). */
static db_status_t logical_changes(db_t *db, unsigned char **changes, size_t *size, size_t *spans)
{
    db_status_t status;
    *changes = NULL;
    *size = 0;
    *spans = 1;
    if (!db_logical_wanted(db)) return DB_OK;
    status = db_logical_encode(db, changes, size);
    if (status == DB_OK && *changes) *spans = db_logical_record_spans(*changes, *size);
    return status;
}

/* changes: the commit's logical record (logical_changes), written first
 * and freed here; spans past one, a record of their count after it. */
static void write_changes(snapshot_stream_t *s, unsigned char *changes, size_t size, size_t spans)
{
    db_t *db;
    db_change_t *entry;
    db_table_t *table;
    size_t i, j, records;
    db = s->db;
    for (i = records = 0; i < ds_vec_size(&db->journal); i++) records += !folded(db, i);
    write_u32(s, records + (changes != NULL) + (changes != NULL && spans > 1));
    if (changes) {
        write_byte(s, 18);
        write_u32(s, size);
        write_bytes(s, changes, size);
        db_free(db, changes);
        if (spans > 1) {
            /* The spans the commit takes: the empty serials before it
             * hold the rest of its messages' places (db_logical_spans). */
            write_byte(s, 20);
            write_u32(s, spans);
        }
    }
    for (i = 0; i < ds_vec_size(&db->journal) && s->status == DB_OK; i++) {
        if (folded(db, i)) continue;
        entry = (db_change_t *)ds_vec_at(&db->journal, i);
        table = entry->table;
        /* What a later rewrite saves (db_maybe_compact). */
        db->logged_changes += entry->kind == ST_CREATE ? 1 : entry->count ? entry->count : 1;
        if (entry->kind == ST_CREATE) {
            write_byte(s, 1);
            write_table(s, table, entry->count, entry->full_table_image,
                        entry->full_table_image ? NULL : entry);
        } else if (entry->kind == ST_INSERT) {
            write_byte(s, 2);
            write_name(s, entry->name);
            write_u32(s, store_slot(s, table, entry->first));
            write_u32(s, entry->count);
            for (j = 0; j < entry->count && s->status == DB_OK; j++)
                write_row(s, table, *(db_value_t **)ds_vec_at(&entry->items, j));
        } else if (db_column_edit(entry->kind)) {
            write_column_change(s, entry);
        } else if (entry->kind == ST_TRUNCATE) {
            write_byte(s, 8);
            write_name(s, entry->name);
            write_byte(s, entry->restart_identity);
        } else if (entry->kind == ST_ADD_CONSTRAINT || entry->kind == ST_DROP_CONSTRAINT) {
            write_constraint_change(s, entry);
        } else if (entry->kind == ST_ALTER_SEQUENCE) {
            write_byte(s, 12);
            write_name(s, entry->name);
            write_byte(s, table->sequence ? 0 : 1 + table->identity_always);
            write_sequence_state(s, table->sequence ? table->sequence : table->identity);
        } else if (entry->kind == ST_RENAME_COLUMN && entry->first == DB_NONE) {
            /* Tag 22: a constraint's or index's rename, its kind and the
             * old and new names (the key's own new name twice). */
            write_byte(s, 22);
            write_name(s, entry->name);
            write_byte(s, entry->constraint);
            write_name(s, entry->old_name ? entry->old_name : entry->new_name);
            write_name(s, entry->new_name);
        } else if (db_schema_edit(entry->kind)) {
            write_byte(s, entry->kind == ST_DROP ? 5 : entry->kind == ST_RENAME_TABLE ? 6 : 7);
            write_name(s, entry->name);
            if (entry->kind == ST_RENAME_COLUMN) write_name(s, entry->old_name);
            if (entry->kind != ST_DROP) write_name(s, entry->new_name);
        } else {
            db_edit_t *edit;
            write_byte(s, entry->kind == ST_UPDATE ? 3 : 4);
            write_name(s, entry->name);
            write_u32(s, entry->count);
            for (j = 0; j < entry->count && s->status == DB_OK; j++) {
                edit = (db_edit_t *)ds_vec_at(&entry->items, j);
                write_u32(s, store_slot(s, table, edit->position));
                if (entry->kind == ST_UPDATE) write_row(s, table, edit->after);
            }
        }
    }
}

/* The store's pages as its next segment counts them: with one more, the
 * tail page a write-behind keeps in the buffer, when that one is new. */
static unsigned long store_pages(db_t *db, ds_page_store_t *wal)
{
    unsigned long pages;
    pages = ds_page_store_count(wal);
    if (db_write_behind_owed(db) && db->delta_tail_valid && db->delta_tail_number + 1 > pages)
        pages = db->delta_tail_number + 1;
    return pages;
}

/* The tail page a write-behind left in the buffer, to the store. */
db_status_t db_delta_write_tail(db_t *db, ds_page_store_t *wal)
{
    ds_status_t rc;
    if (!db->delta_tail || !db->delta_tail_valid)
        return db_fail(db, DB_CORRUPT, 0, "the log's last page, owed, is gone");
    rc = ds_page_store_write(wal, db->delta_tail_number, db->delta_tail);
    return rc == DS_OK ? DB_OK : db_store_error(db, rc);
}

/* The page buffer of a live store's segments, kept between commits. */
static unsigned char *tail_buffer(db_t *db)
{
    if (!db->delta_tail) {
        /* The page, then its payload's kept sum (finish_page). */
        db->delta_tail = (unsigned char *)db_alloc(db, DB_PAGE_BYTES + 16);
        if (db->delta_tail) put32(db->delta_tail + DB_PAGE_BYTES, 0);
    }
    return db->delta_tail;
}

/* A segment continues the store's last page while it has room: a small
 * commit then adds its bytes rather than a page, which keeps the file
 * and the pages a checkpoint copies home in proportion to the data.
 * Any page that cannot be read back as a segment page starts anew. */
static void resume_tail(snapshot_stream_t *s)
{
    unsigned char *b;
    unsigned long last, used, version;
    if (s->pages_seen == 0) return;
    last = s->pages_seen - 1;
    b = s->write_buffer;
    /* The buffer still holds the page the last segment wrote. */
    if (!s->db->delta_tail_valid || s->db->delta_tail_number != last) {
        if (b == s->db->delta_tail) put32(b + DB_PAGE_BYTES, 0);
        if (ds_page_store_read(s->append_store, last, b) != DS_OK) return;
        if (memcmp(b, s->magic, 4) != 0 || get32(b + CRC_OFFSET) != db_crc32(0, b, CRC_OFFSET)) return;
    }
    version = get32(b + 4);
    used = get32(b + 12);
    if ((version != 1 && version != 2) || get32(b + 8) != last || used == 0 || used + 64 > PAYLOAD_BYTES) {
        /* Not continued: a page a write-behind owes, whose newest bytes are
         * only here, goes to the store before the next one takes the
         * buffer. */
        if (b == s->db->delta_tail && db_write_behind_owed(s->db) && s->db->delta_tail_valid &&
            s->db->delta_tail_number == last) {
            ds_status_t rc;
            rc = ds_page_store_write(s->append_store, last, b);
            if (rc != DS_OK) s->status = db_store_error(s->db, rc);
        }
        return;
    }
    s->page = b;
    s->number = last;
    s->position = (size_t)used;
    s->version = 2;
}

/* An empty segment that holds a span of places (tag 20, 0): one of those
 * before a commit whose messages take more than one (db_logical_spans). */
static db_status_t write_filler(db_t *db, ds_page_store_t *wal)
{
    snapshot_stream_t s;
    memset(&s, 0, sizeof(s));
    s.db = db; s.magic = "DSDL"; s.append_store = wal;
    s.pages_seen = store_pages(db, wal);
    s.write_buffer = tail_buffer(db);
    if (s.write_buffer == NULL) return db_alloc_error(db);
    resume_tail(&s);
    db->delta_tail_valid = 0;
    s.tee = db_stream_tee(db);
    write_u32(&s, 1);
    write_byte(&s, 20);
    write_u32(&s, 0);
    if (s.status == DB_OK) finish_page(&s, 1);
    if (s.status == DB_OK) {
        db->delta_tail_valid = 1;
        db->delta_tail_number = s.number;
    }
    if (s.status == DB_OK) s.status = db_stream_written(db, 'S');
    if (s.status == DB_OK) db_stat_wal_write(db, (double)s.total);
    return s.status;
}

db_status_t db_delta_fillers(db_t *db, ds_page_store_t *wal, size_t count)
{
    db_status_t status;
    status = DB_OK;
    while (status == DB_OK && count--) status = write_filler(db, wal);
    return status;
}

static db_status_t write_image_or_commit(db_t *db, ds_page_store_t *wal, int compact, db_isnap_t *index,
                                         db_slot_map_t *maps, size_t map_count, unsigned char *changes,
                                         size_t changes_size, size_t spans, int defer);

static db_status_t write_segment(db_t *db, ds_page_store_t *wal, int compact, db_isnap_t *index,
                                 db_slot_map_t *maps, size_t map_count, int defer)
{
    unsigned char *changes;
    size_t changes_size, spans;
    unsigned long before;
    db_status_t status;
    changes = NULL;
    changes_size = 0;
    spans = 1;
    if (compact) return write_image_or_commit(db, wal, compact, index, maps, map_count, NULL, 0, 1, 0);
    /* A commit whose messages need more places than one span's: the
     * empty segments that hold the rest go first. A write that fails
     * gives their serials back, as the log discards their frames. */
    before = db->stream_serial;
    status = logical_changes(db, &changes, &changes_size, &spans);
    if (status == DB_OK && spans > 1) status = db_delta_fillers(db, wal, spans - 1);
    if (status != DB_OK) {
        db_free(db, changes);
        db_stream_unwritten(db, before);
        return status;
    }
    status = write_image_or_commit(db, wal, 0, index, maps, map_count, changes, changes_size, spans, defer);
    if (status != DB_OK) db_stream_unwritten(db, before);
    return status;
}

static db_status_t write_image_or_commit(db_t *db, ds_page_store_t *wal, int compact, db_isnap_t *index,
                                         db_slot_map_t *maps, size_t map_count, unsigned char *changes,
                                         size_t changes_size, size_t spans, int defer)
{
    snapshot_stream_t s;
    db_table_t *table;
    size_t cursor;
    const void *key;
    void *value;
    ds_status_t rc;
    int staged;
    /* 2: an online compaction's image, in another generation's pages;
     * the live log's last page and the stream are told nothing yet. 3: a
     * background compaction's, of the store as of its last segment. */
    staged = compact >= 2;
    memset(&s, 0, sizeof(s));
    s.db = db; s.magic = "DSDL"; s.append_store = wal;
    s.slot_maps = maps;
    s.slot_map_count = map_count;
    s.pages_seen = compact ? 0 : store_pages(db, wal);
    s.write_buffer = tail_buffer(db);
    if (s.write_buffer == NULL) {
        db_free(db, changes);
        return db_alloc_error(db);
    }
    if (!compact) resume_tail(&s);
    db->delta_tail_valid = 0;
    if (!compact) s.tee = db_stream_tee(db);
    if (compact) {
        unsigned long next;
        s.index = index;
        s.graphs = 1;
        cursor = 0;
        /* The image is the history's next segment: its serial (tag 16)
         * keeps the count of what came before. A background compaction's
         * stands for the segments it has: the commits since follow it,
         * then the compaction's own marker (background.c). */
        next = db->stream_serial + (compact == 3 ? 0UL : 1UL);
        write_u32(&s, persistent_tables(db) + 1);
        write_byte(&s, 16);
        write_u32(&s, (size_t)((next >> 16) >> 16));
        write_u32(&s, (size_t)(next & 0xFFFFFFFFUL));
        while (s.status == DB_OK && ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
            table = *(db_table_t **)value;
            if (table->temporary) continue;
            write_byte(&s, 1);
            write_table(&s, table, ds_vec_size(&table->rows), 1, NULL);
        }
    } else write_changes(&s, changes, changes_size, spans);
    if (s.status == DB_OK) finish_page(&s, defer ? 2 : 1);
    if (compact && s.status == DB_OK) {
        rc = ds_page_store_truncate(wal, s.pages_seen);
        if (rc != DS_OK) return db_store_error(db, rc);
    }
    if (s.status == DB_OK && s.pages_seen && !staged) {
        db->delta_tail_valid = 1;
        db->delta_tail_number = s.number;
    }
    if (s.status == DB_OK && !staged) s.status = db_stream_written(db, compact ? 'P' : 'S');
    if (s.status == DB_OK) db_stat_wal_write(db, (double)s.total);
    return s.status;
}

/* A segment of its own: one sequence state (tag 12), outside any commit. */
db_status_t db_sequence_log(db_t *db, ds_page_store_t *wal, const db_table_t *owner, const db_sequence_t *seq)
{
    snapshot_stream_t s;
    memset(&s, 0, sizeof(s));
    s.db = db; s.magic = "DSDL"; s.append_store = wal;
    s.pages_seen = ds_page_store_count(wal);
    s.write_buffer = tail_buffer(db);
    if (s.write_buffer == NULL) return db_alloc_error(db);
    resume_tail(&s);
    db->delta_tail_valid = 0;
    s.tee = db_stream_tee(db);
    write_u32(&s, 1);
    write_byte(&s, 12);
    write_name(&s, owner->name);
    write_byte(&s, owner->sequence ? 0 : 1 + owner->identity_always);
    write_sequence_state(&s, seq);
    if (s.status == DB_OK) finish_page(&s, 1);
    if (s.status == DB_OK) {
        db->delta_tail_valid = 1;
        db->delta_tail_number = s.number;
    }
    if (s.status == DB_OK) s.status = db_stream_written(db, 'S');
    if (s.status == DB_OK) db_stat_wal_write(db, (double)s.total);
    return s.status;
}

/* A replica's (or a recovery's) segment: the bytes another store wrote,
 * appended as this store's next segment. */
static db_status_t write_raw(db_t *db, ds_page_store_t *wal, const unsigned char *bytes, size_t size, int kind)
{
    snapshot_stream_t s;
    memset(&s, 0, sizeof(s));
    s.db = db; s.magic = "DSDL"; s.append_store = wal;
    s.pages_seen = ds_page_store_count(wal);
    s.write_buffer = tail_buffer(db);
    if (s.write_buffer == NULL) return db_alloc_error(db);
    if (db->writer) {
        db_paged_writer_t *w;
        w = db->writer;
        if (s.pages_seen != w->first + (w->prefix != 0))
            return db_fail(db, DB_CORRUPT, 0, "paged transaction lost its append position");
        if (w->prefix) {
            /* The writer's head page in the buffer: the kept sum of the
             * page that was there goes (finish_page). */
            memcpy(s.write_buffer, w->head, DB_PAGE_BYTES);
            put32(s.write_buffer + DB_PAGE_BYTES, 0);
            s.page = s.write_buffer;
            s.number = w->first;
            s.position = w->prefix;
            s.version = 2;
        }
    } else resume_tail(&s);
    db->delta_tail_valid = 0;
    s.tee = db_stream_tee(db);
    if (db->writer) pending_to_log(&s);
    else write_bytes(&s, bytes, size);
    if (s.status == DB_OK) finish_page(&s, 1);
    if (s.status == DB_OK) {
        db->delta_tail_valid = 1;
        db->delta_tail_number = s.number;
    }
    if (s.status == DB_OK && kind == 'R' && s.tee && ds_vec_size(s.tee) >= RENUMBERING_HEAD) {
        /* The stream's record is the renumbering, not the segment around it. */
        unsigned char *data;
        size_t n;
        data = (unsigned char *)ds_vec_data(s.tee);
        n = ds_vec_size(s.tee) - RENUMBERING_HEAD;
        memmove(data, data + RENUMBERING_HEAD, n);
        (void)ds_vec_resize(s.tee, n, NULL);
    }
    if (s.status == DB_OK) s.status = db_stream_written(db, kind);
    if (s.status == DB_OK) db_stat_wal_write(db, (double)s.total);
    return s.status;
}

db_status_t db_delta_write_raw(db_t *db, ds_page_store_t *wal, const unsigned char *bytes, size_t size)
{
    return write_raw(db, wal, bytes, size, 'S');
}

db_status_t db_delta_write_renumbering(db_t *db, ds_page_store_t *wal, const unsigned char *record, size_t size)
{
    unsigned char *segment;
    db_status_t status;
    if (db->writer) return db_fail(db, DB_STATE, 0, "a paged writer cannot record a renumbering");
    if (size > U32_MAX_VALUE - RENUMBERING_HEAD) return db_fail(db, DB_LIMIT, 0, "a renumbering too large");
    segment = (unsigned char *)db_alloc(db, size + RENUMBERING_HEAD);
    if (!segment) return db_alloc_error(db);
    put32(segment, 1);
    segment[4] = 19;
    put32(segment + 5, (unsigned long)size);
    if (size) memcpy(segment + RENUMBERING_HEAD, record, size);
    status = write_raw(db, wal, segment, size + RENUMBERING_HEAD, 'R');
    db_free(db, segment);
    return status;
}

/* A replica's record of its primary's background compaction (tag 19): the
 * rows take the slots the primary's store gives them (db_renumber_rows). */
static void read_renumbering(snapshot_stream_t *s)
{
    unsigned long size;
    unsigned char *bytes;
    size = read_u32(s);
    if (s->status != DB_OK) return;
    if (size < 4) {
        corrupt(s);
        return;
    }
    bytes = (unsigned char *)db_alloc(s->db, (size_t)size);
    if (!bytes) {
        s->status = db_alloc_error(s->db);
        return;
    }
    read_bytes(s, bytes, (size_t)size);
    if (s->status == DB_OK) s->status = db_renumber_rows(s->db, bytes, (size_t)size, 1);
    db_free(s->db, bytes);
    s->renumbered = 1;
}

static void read_sequence_change(snapshot_stream_t *s)
{
    char name[64];
    const char *key;
    db_table_t **found;
    db_sequence_t state, *target;
    int kind;
    read_name(s, name);
    kind = read_byte(s);
    read_sequence_state(s, &state);
    if (s->status != DB_OK) return;
    key = name;
    found = (db_table_t **)ds_rh_map_get(&s->db->catalog, &key);
    /* Kind 0 is a sequence; 1 and 2 an identity column (BY DEFAULT, ALWAYS). */
    target = !found ? NULL : kind == 0 ? (*found)->sequence : kind <= 2 ? (*found)->identity : NULL;
    if (!target || target->type != state.type || target->smallint != state.smallint) { corrupt(s); return; }
    *target = state;
    if (kind) (*found)->identity_always = kind == 2;
}

db_status_t db_delta_write(db_t *db, ds_page_store_t *wal, int defer)
{
    return write_segment(db, wal, 0, NULL, NULL, 0, defer);
}

db_status_t db_delta_compact(db_t *db, ds_page_store_t *wal, db_isnap_t *index)
{
    return write_segment(db, wal, 1, index, NULL, 0, 0);
}

db_status_t db_delta_compact_staged(db_t *db, ds_page_store_t *store, db_isnap_t *index)
{
    return write_segment(db, store, 2, index, NULL, 0, 0);
}

db_status_t db_delta_compact_background(db_t *db, ds_page_store_t *store, struct db_isnap *index,
                                        db_slot_map_t *maps, size_t count)
{
    return write_segment(db, store, 3, index, maps, count, 0);
}

/* After an online compaction published the writer's committed state as a
 * new generation (indexed_snapshot.c): every table's rows are its base's,
 * found through its index (db->live_index), and the change tails go. The
 * image is read as an opening reads its first segment. */
db_status_t db_paged_rebase(db_t *db)
{
    snapshot_stream_t s;
    unsigned long records;
    ds_status_t rc;
    int tag;
    memset(&s, 0, sizeof(s));
    s.db = db; s.magic = "DSDL"; s.index = db->live_index; s.rebasing = 1;
    rc = ds_pager_init(&s.pager, db->read_store, 2, NULL, &db->context);
    if (rc != DS_OK) return db_store_error(db, rc);
    records = read_u32(&s);
    if (!records) corrupt(&s);
    while (records != 0 && s.status == DB_OK) {
        tag = read_byte(&s);
        if (tag == 16) {
            unsigned long high, low;
            high = read_u32(&s);
            low = read_u32(&s);
            s.serial_set = 1;
            s.serial_value = ((high << 16) << 16) | low;
        } else if (tag == 1) read_table(&s, NULL);
        else corrupt(&s);
        records--;
    }
    if (s.status == DB_OK && (!s.serial_set || s.serial_value != db->stream_serial)) corrupt(&s);
    if (s.status == DB_OK) s.status = db_live_index_base(db, s.serial_value, s.entries, s.pages_seen, s.position);
    ds_pager_discard(&s.pager);
    return s.status;
}

static void read_insert(snapshot_stream_t *s)
{
    char name[64];
    db_table_t **found;
    unsigned long first, count;
    read_name(s, name);
    first = read_u32(s); count = read_u32(s);
    if (s->status != DB_OK) return;
    found = stream_table(s, name);
    if (found == NULL || !count || ((*found)->disk && first != (*found)->disk->slots)) {
        corrupt(s); return;
    }
    s->db->logged_changes += count;
    (*found)->write_serial++;
    if (name[0] == '.') s->hidden_seen = 1;
    if (!(*found)->disk || !(*found)->disk->index) s->unrunnable = 1;
    if (!(*found)->disk && first != ds_vec_size(&(*found)->rows)) {
        /* Transactions that overlapped (concurrency.c): the slots of one
         * still open when another committed were holes in between, their
         * ids given in slot order; its own commit fills them later. */
        db_table_t *t;
        size_t size;
        t = *found;
        size = ds_vec_size(&t->rows);
        if (first < size) {
            if (count > size - first) { corrupt(s); return; }
            while (count != 0 && s->status == DB_OK) {
                fill_row(s, t, (size_t)first++);
                count--;
            }
            return;
        }
        if (first - size > DB_ROW_ID_MAX - t->last_id - count) { corrupt(s); return; }
        while (size < first) {
            db_row_slot_t hole;
            hole.stored = NULL;
            hole.id = ++t->last_id;
            if (ds_vec_push(&t->rows, &hole) != DS_OK) { s->status = db_alloc_error(s->db); return; }
            t->holes++;
            size++;
        }
    }
    if (count > DB_ROW_ID_MAX - (*found)->last_id) { corrupt(s); return; }
    if ((*found)->disk) {
        snapshot_ids_t ids;
        ids.previous = (*found)->last_id;
        ids.maximum = ids.previous + count;
        ids.explicit_ids = 0;
        index_range(s, *found, count, ids);
        (*found)->last_id = ids.maximum;
        return;
    }
    while (count != 0 && s->status == DB_OK) {
        read_row(s, *found, ++(*found)->last_id);
        count--;
    }
}

static void index_edits(snapshot_stream_t *s, db_table_t *table, db_kind_t kind, unsigned long count)
{
    disk_location_t loc, buffer;
    const disk_location_t *prior;
    unsigned long pos, previous;
    db_value_t *row;
    size_t index;
    disk_range_t *range;
    ds_status_t rc;
    int fresh;
    previous = U32_MAX_VALUE;
    if (table->disk->index) s->status = start_overlay(s->db, table->disk);
    while (count-- && s->status == DB_OK) {
        pos = read_u32(s);
        if (s->status != DB_OK) break;
        prior = edit_or_none(table->disk, pos, &buffer, &s->status);
        if (s->status != DB_OK) return;
        if (pos >= table->disk->slots || (previous != U32_MAX_VALUE && pos <= previous) ||
            (prior && prior->page == U32_MAX_VALUE)) { corrupt(s); return; }
        range = edit_range(s, table, pos, &index, &fresh);
        if (!range) return;
        previous = pos;
        loc = bookmark(s);
        if (kind == ST_UPDATE) {
            row = read_values(s, table);
            if (!row) return;
            if (table->primary != DB_NONE) {
                include_key(range, row + table->primary);
                check_key_order(table->disk, index);
                check_key_order(table->disk, index+1);
            }
            if (table->disk->index)
                s->status = record_version(s->db, table, pos, loc, row, kind, fresh);
            db_row_destroy(s->db, row, ds_vec_size(&table->columns));
        } else {
            loc.page = U32_MAX_VALUE;
            table->holes++;
            range->live_count--;
            if (table->disk->index)
                s->status = record_version(s->db, table, pos, loc, NULL, kind, fresh);
        }
        if (s->status != DB_OK || table->disk->index) continue;
        rc = ds_rh_map_put(&table->disk->edits, &pos, &loc);
        if (rc != DS_OK && rc != DS_EXISTS) s->status = db_alloc_error(s->db);
    }
}

static void read_edits(snapshot_stream_t *s, db_kind_t kind)
{
    db_change_t change;
    db_edit_t edit, *last;
    unsigned long count, pos;
    db_table_t **found;
    char name[64];
    memset(&change, 0, sizeof(change));
    read_name(s, name); count = read_u32(s);
    if (s->status != DB_OK) return;
    found = stream_table(s, name);
    if (!count || !found) { corrupt(s); return; }
    s->db->logged_changes += count;
    (*found)->write_serial++;
    if (name[0] == '.') s->hidden_seen = 1;
    if (!(*found)->disk || !(*found)->disk->index) s->unrunnable = 1;
    if ((*found)->disk) { index_edits(s, *found, kind, count); return; }
    if (count > ds_vec_size(&(*found)->rows)) { corrupt(s); return; }
    change.kind = kind; change.table = *found;
    ds_vec_init(&change.items, sizeof(edit), &s->db->context);
    while (count != 0 && s->status == DB_OK) {
        pos = read_u32(s);
        last = (db_edit_t *)ds_vec_back(&change.items);
        if (pos >= ds_vec_size(&change.table->rows) || (last != NULL && pos <= last->position)) {
            corrupt(s); break;
        }
        edit.position = (size_t)pos;
        /* The row it replaces, back in memory if it was evicted. */
        if (db_row_load(s->db, change.table, db_slot(change.table, edit.position), &edit.before) != DB_OK) {
            s->status = s->db->error.code;
            break;
        }
        edit.after = NULL;
        if (edit.before == NULL) { corrupt(s); break; }
        if (ds_vec_push(&change.items, &edit) != DS_OK) { s->status = db_alloc_error(s->db); break; }
        last = (db_edit_t *)ds_vec_back(&change.items);
        if (kind == ST_UPDATE && s->status == DB_OK) last->after = read_values(s, change.table);
        count--;
    }
    if (s->status == DB_OK) s->status = db_apply_edits(s->db, &change, 0);
    db_release_change(s->db, &change, s->status == DB_OK);
    if (s->status == DB_CONSTRAINT)
        s->status = db_fail(s->db, DB_CORRUPT, 0, "invalid primary key in stored update");
}

static void read_schema_edit(snapshot_stream_t *s, int tag)
{
    char name[64], old_column[64], replacement[64];
    db_change_t change;
    memset(&change, 0, sizeof(change));
    change.kind = tag == 5 ? ST_DROP : tag == 6 ? ST_RENAME_TABLE : ST_RENAME_COLUMN;
    read_name(s, name);
    if (tag == 7) read_name(s, old_column);
    if (tag != 5) read_name(s, replacement);
    if (s->status != DB_OK) return;
    s->status = db_edit_schema(s->db, &change, name, tag == 7 ? old_column : NULL,
                               tag == 5 ? NULL : replacement);
    if (s->status == DB_OK) db_release_change(s->db, &change, 1);
    else if (s->status == DB_NOT_FOUND || s->status == DB_CONSTRAINT)
        s->status = db_fail(s->db, DB_CORRUPT, 0, "invalid stored schema change");
}

static void read_truncate(snapshot_stream_t *s)
{
    char name[64];
    const char *key;
    db_table_t **found;
    db_change_t change;
    read_name(s, name);
    memset(&change, 0, sizeof(change));
    change.kind = ST_TRUNCATE;
    change.restart_identity = read_byte(s);
    if (s->status != DB_OK) return;
    key = name;
    found = (db_table_t **)ds_rh_map_get(&s->db->catalog, &key);
    if (!found || change.restart_identity > 1) { corrupt(s); return; }
    change.table = *found;
    change.table->write_serial++;
    if (change.table->disk) {
        db_disk_drop(s->db, change.table);
        change.table->holes = 0;
        if (change.restart_identity) change.table->last_id = 0;
        s->status = new_disk_table(s->db, change.table);
        return;
    }
    s->status = db_truncate_table(s->db, &change);
    if (s->status == DB_OK) db_release_change(s->db, &change, 1);
}

static void read_constraint_change(snapshot_stream_t *s, int tag)
{
    char table[64], name[64], parent[64];
    const char *key;
    db_table_t **found;
    size_t columns[DB_MAX_COLUMNS], parent_columns[DB_MAX_COLUMNS], count, width, j, k;
    unsigned long size;
    unsigned char exclude[DB_MAX_COLUMNS + 1];
    char *text;
    int kind, flags, tuned, excluded;
    db_index_options_t options;
    text = NULL;
    count = 0;
    flags = 0;
    excluded = 0;
    parent[0] = '\0';
    memset(&options, 0, sizeof(options));
    read_name(s, table);
    kind = read_byte(s);
    tuned = tag == 13 && kind == (DB_CONSTRAINT_INDEX | DB_CONSTRAINT_TUNED);
    if (tuned) kind = DB_CONSTRAINT_INDEX;
    read_name(s, name);
    if (s->status != DB_OK) return;
    key = table;
    found = (db_table_t **)ds_rh_map_get(&s->db->catalog, &key);
    if (!found || (*found)->view_text || (*found)->sequence || kind > DB_CONSTRAINT_IDENTITY) { corrupt(s); return; }
    if (kind == DB_CONSTRAINT_IDENTITY && tag == 14) {
        /* DROP IDENTITY of the named column. */
        db_table_t *t;
        t = *found;
        for (j = 0; j < ds_vec_size(&t->columns); j++)
            if (!strcmp(((db_column_t *)ds_vec_at(&t->columns, j))->name, name)) break;
        if (!t->identity || t->identity_column != j) { corrupt(s); return; }
        db_sequence_range_drop(s->db, t);
        db_free(s->db, t->identity);
        t->identity = NULL;
        t->identity_column = 0;
        t->identity_always = 0;
        t->version = ++s->db->layout_epoch;
        return;
    }
    if (kind == DB_CONSTRAINT_IDENTITY) {
        db_table_t *t;
        db_sequence_t identity;
        int always;
        t = *found;
        always = read_byte(s);
        read_sequence_state(s, &identity);
        if (s->status != DB_OK) return;
        for (j = 0; j < ds_vec_size(&t->columns); j++)
            if (!strcmp(((db_column_t *)ds_vec_at(&t->columns, j))->name, name)) break;
        if (tag != 13 || t->identity || always > 1 || j == ds_vec_size(&t->columns)) { corrupt(s); return; }
        t->identity = db_sequence_copy(s->db, &identity);
        if (!t->identity) { s->status = db_alloc_error(s->db); return; }
        t->identity_column = j;
        t->identity_always = always;
        t->version = ++s->db->layout_epoch;
        return;
    }
    if (tag == 14) {
        s->status = db_replay_drop_constraint(s->db, *found, kind, name);
        return;
    }
    width = ds_vec_size(&(*found)->columns);
    if (kind == DB_CONSTRAINT_CHECK) {
        size = read_u32(s);
        if (s->status != DB_OK) return;
        if (!size || size > CHECK_TEXT_LIMIT) { corrupt(s); return; }
        text = (char *)db_alloc(s->db, size + 1);
        if (!text) { s->status = db_alloc_error(s->db); return; }
        read_bytes(s, text, size);
        text[size] = '\0';
        if (s->status == DB_OK && memchr(text, 0, size)) corrupt(s);
    } else {
        if (kind == DB_CONSTRAINT_FOREIGN) read_name(s, parent);
        else if (kind == DB_CONSTRAINT_UNIQUE) flags = read_byte(s);
        count = (size_t)read_byte(s);
        if (s->status == DB_OK &&
            (!count || count > width || (kind == DB_CONSTRAINT_UNIQUE && !unique_flags_valid(flags))))
            corrupt(s);
        for (j = 0; s->status == DB_OK && j < count; j++) {
            columns[j] = (size_t)read_byte(s);
            if (columns[j] >= width) corrupt(s);
            for (k = 0; k < j; k++) if (columns[k] == columns[j]) corrupt(s);
        }
        if (kind == DB_CONSTRAINT_FOREIGN) {
            int deferral;
            for (j = 0; j < count; j++) parent_columns[j] = (size_t)read_byte(s);
            flags = read_actions(s, &deferral);
            flags |= deferral << 8;
        }
        /* A key's INCLUDE columns go as the parent columns, their count
         * in the flags from bit 8 (db_replay_constraint). */
        if (kind == DB_CONSTRAINT_UNIQUE && s->status == DB_OK) {
            flags |= (int)read_include(s, flags, width, parent_columns) << 8;
            excluded = read_exclusion(s, flags, count, exclude);
        }
        if (tuned) read_index_options(s, &options, NULL);
    }
    if (s->status == DB_OK)
        s->status = db_replay_constraint(s->db, *found, kind, name, text, parent, columns, parent_columns,
                                         count, flags, &options, excluded ? exclude : NULL);
    db_free(s->db, text);
}

/* counting: the store's own history, whose segments the change stream
 * numbers; otherwise a segment shipped from another store. */

/* ---- Durable runs (runs.c): a table's state, adoption, flush, merge ---- */

#define STATE_VERSION 1UL
#define RUN_ROWS_MIN 4096UL

static db_status_t state_word(ds_vec_t *v, unsigned long w, db_t *db)
{
    unsigned char b[8];
    size_t at;
    put32(b, (size_t)(w & 0xFFFFFFFFUL));
    put32(b + 4, (size_t)((w >> 16) >> 16));
    at = ds_vec_size(v);
    if (ds_vec_resize(v, at + 8, NULL) != DS_OK) return db_alloc_error(db);
    memcpy((unsigned char *)ds_vec_data(v) + at, b, 8);
    return DB_OK;
}

/* A stored key, or 0 with no flag, for a range's bound. */
static db_status_t state_key(ds_vec_t *v, db_table_t *table, const db_value_t *key, db_t *db)
{
    unsigned long stored;
    db_status_t status;
    if (key->type == DB_NULL) return state_word(v, 0, db);
    if (key64_table(table)) stored = key64_of(key);
    else if (key->type == DB_INTEGER) stored = ((unsigned long)key->u.basic.integer & U32_MAX_VALUE) ^ KEY_SIGN;
    else if (!indexed_bound(key, 1, &stored)) return db_fail(db, DB_STATE, 0, "a range bound does not fit its key");
    status = state_word(v, 1, db);
    return status == DB_OK ? state_word(v, stored, db) : status;
}

static db_status_t state_range(ds_vec_t *v, db_table_t *table, const disk_range_t *r, db_t *db)
{
    db_status_t status;
    status = state_word(v, r->start.page, db);
    if (status == DB_OK) status = state_word(v, (unsigned long)r->start.offset, db);
    if (status == DB_OK) status = state_word(v, r->ids.previous, db);
    if (status == DB_OK) status = state_word(v, r->ids.maximum, db);
    if (status == DB_OK) status = state_word(v, (unsigned long)r->ids.explicit_ids, db);
    if (status == DB_OK) status = state_word(v, r->live_count, db);
    if (status == DB_OK) status = state_word(v, r->count, db);
    if (status == DB_OK) status = state_word(v, r->first_slot, db);
    if (status == DB_OK) status = state_word(v, r->first_id, db);
    if (status == DB_OK) status = state_word(v, r->last_id, db);
    if (status == DB_OK) status = state_word(v, (unsigned long)r->estimate, db);
    if (status == DB_OK) status = state_key(v, table, &r->key_min, db);
    if (status == DB_OK) status = state_key(v, table, &r->key_max, db);
    return status;
}

/* What the segments since the base made of a table besides its tail: its
 * slots and IDs, its appended ranges and its changed base blocks. */
static db_status_t table_state(db_t *db, db_table_t *table, ds_vec_t *out)
{
    db_disk_table_t *disk;
    const void *key;
    void *value;
    size_t i, cursor;
    db_status_t status;
    disk = table->disk;
    status = state_word(out, STATE_VERSION, db);
    if (status == DB_OK) status = state_word(out, disk->slots, db);
    if (status == DB_OK) status = state_word(out, table->last_id, db);
    if (status == DB_OK) status = state_word(out, (unsigned long)table->holes, db);
    if (status == DB_OK) status = state_word(out, (unsigned long)disk->estimate, db);
    if (status == DB_OK) status = state_word(out, (unsigned long)disk->ordered_keys, db);
    if (status == DB_OK) status = state_word(out, (unsigned long)ds_vec_size(&disk->ranges), db);
    for (i = 0; status == DB_OK && i < ds_vec_size(&disk->ranges); i++)
        status = state_range(out, table, (const disk_range_t *)ds_vec_at(&disk->ranges, i), db);
    if (status == DB_OK)
        status = state_word(out, disk->tail ? (unsigned long)ds_rh_map_size(&disk->tail->blocks) : 0, db);
    cursor = 0;
    while (status == DB_OK && disk->tail && ds_rh_map_next(&disk->tail->blocks, &cursor, &key, &value)) {
        status = state_word(out, *(const unsigned long *)key, db);
        if (status == DB_OK) status = state_range(out, table, (const disk_range_t *)value, db);
    }
    return status;
}

typedef struct state_reader {
    const unsigned char *at, *end;
    int ok;
} state_reader_t;

static unsigned long read_state_word(state_reader_t *r)
{
    unsigned long v;
    if (!r->ok || r->end - r->at < 8) { r->ok = 0; return 0; }
    v = get32(r->at) | ((get32(r->at + 4) << 16) << 16);
    r->at += 8;
    return v;
}

static void read_state_key(state_reader_t *r, db_table_t *table, db_value_t *key)
{
    db_value_clear(key);
    if (!read_state_word(r)) return;
    key_value(table, read_state_word(r), key);
}

static void read_state_range(state_reader_t *r, db_table_t *table, disk_range_t *range)
{
    memset(range, 0, sizeof(*range));
    range->start.page = read_state_word(r);
    range->start.offset = (size_t)read_state_word(r);
    range->ids.previous = read_state_word(r);
    range->ids.maximum = read_state_word(r);
    range->ids.explicit_ids = read_state_word(r) != 0;
    range->live_count = read_state_word(r);
    range->count = read_state_word(r);
    range->first_slot = read_state_word(r);
    range->first_id = read_state_word(r);
    range->last_id = read_state_word(r);
    range->estimate = (size_t)read_state_word(r);
    read_state_key(r, table, &range->key_min);
    read_state_key(r, table, &range->key_max);
    if (range->count > DISK_RANGE_ROWS || range->live_count > range->count) r->ok = 0;
}

static db_status_t load_table_state(db_t *db, db_table_t *table, const unsigned char *bytes, size_t size)
{
    db_disk_table_t *disk;
    state_reader_t r;
    disk_range_t range;
    unsigned long n, i, block;
    db_status_t status;
    disk = table->disk;
    r.at = bytes;
    r.end = bytes + size;
    r.ok = 1;
    if (read_state_word(&r) != STATE_VERSION) return db_fail(db, DB_CORRUPT, 0, "invalid run table state");
    disk->slots = read_state_word(&r);
    table->last_id = read_state_word(&r);
    table->holes = (size_t)read_state_word(&r);
    disk->estimate = (size_t)read_state_word(&r);
    disk->ordered_keys = read_state_word(&r) != 0;
    n = read_state_word(&r);
    if (!r.ok || disk->slots < disk->base_slots || table->last_id < disk->base_last ||
        n > (disk->slots - disk->base_slots) / 1 + 1) return db_fail(db, DB_CORRUPT, 0, "invalid run table state");
    status = start_overlay(db, disk);
    ds_vec_clear(&disk->ranges);
    for (i = 0; status == DB_OK && r.ok && i < n; i++) {
        read_state_range(&r, table, &range);
        if (r.ok && ds_vec_push(&disk->ranges, &range) != DS_OK) status = db_alloc_error(db);
    }
    n = read_state_word(&r);
    for (i = 0; status == DB_OK && r.ok && i < n; i++) {
        block = read_state_word(&r);
        read_state_range(&r, table, &range);
        if (r.ok && (block >= base_ranges(disk) || ds_rh_map_put(&disk->tail->blocks, &block, &range) != DS_OK))
            status = block >= base_ranges(disk) ? db_fail(db, DB_CORRUPT, 0, "invalid run block") : db_alloc_error(db);
    }
    if (status == DB_OK && (!r.ok || r.at != r.end)) status = db_fail(db, DB_CORRUPT, 0, "invalid run table state");
    table->write_serial++;
    return status;
}

db_paged_state_t *db_paged_state_of(db_t *db)
{
    if (!db->paged) db->paged = (db_paged_state_t *)db_calloc(db, 1, sizeof(db_paged_state_t));
    return db->paged;
}

static void merge_abandon(db_t *db);

static void release_runs(db_t *db)
{
    size_t k;
    if (!db->paged) return;
    merge_abandon(db);
    for (k = 0; k < db->paged->run_count; k++) db_run_release(db->paged->runs[k]);
    db_free(db, db->paged->runs);
    db_free(db, db->paged->run_ids);
    db->paged->runs = NULL;
    db->paged->run_ids = NULL;
    db->paged->run_count = 0;
}

void db_paged_runs_close(db_t *db)
{
    release_runs(db);
}

int db_paged_tails_empty(db_t *db)
{
    size_t cursor;
    const void *key;
    void *value;
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        db_table_t *table;
        table = *(db_table_t **)value;
        if (table->disk && table->disk->tail && db_tail_private_count(table->disk->tail->rows)) return 0;
    }
    return 1;
}

int db_paged_tails_in_memory(db_t *db)
{
    size_t cursor;
    const void *key;
    void *value;
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        db_table_t *table;
        table = *(db_table_t **)value;
        if (table->disk && table->disk->tail && db_tail_on_pages(table->disk->tail->rows)) return 0;
    }
    return 1;
}

static void flush_discard(db_t *db, int thaw);

void db_paged_state_free(db_t *db)
{
    /* A flush still in the background (not finished at the close) goes:
     * the tails go too. */
    flush_discard(db, 0);
    release_runs(db);
    if (db->paged) db_store_maps_free(db);
    db_free(db, db->paged);
    db->paged = NULL;
}

static int run_table(db_table_t *table)
{
    return !table->temporary && table->disk && table->disk->index;
}

/* After the base: the manifest's runs (live.c opened them with the files).
 * A table takes its state from the newest run that has it, reads every run
 * that has it, and the replay goes on after the newest run. Runs that do
 * not open or do not fit the store are passed over, all of them: the
 * segments they would have spared are replayed. */
static db_status_t adopt_runs(db_t *db, snapshot_stream_t *s)
{
    db_run_t **runs;
    const db_run_head_t *head, *newest;
    db_live_index_stats_t stats;
    db_error_t saved;
    unsigned long *ids;
    int *fds;
    size_t n, k, cursor;
    const void *key;
    void *value;
    db_status_t status;
    long at;
    disk_location_t end;
    n = db_live_take_runs(db, &fds, &ids);
    if (!n) return DB_OK;
    (void)db_live_index_stats(db, &stats);
    runs = (db_run_t **)db_calloc(db, n, sizeof(*runs));
    saved = db->error;
    status = runs ? DB_OK : DB_NOMEM;
    for (k = 0; k < n; k++) {
        if (status == DB_OK) {
            status = db_run_open(db, fds[k], &runs[k]);
            fds[k] = -1;
        } else (void)close(fds[k]);
        if (status != DB_OK) continue;
        head = db_run_head(runs[k]);
        if (head->generation != db_live_generation(db) || strncmp(head->instance, db->instance, 16) ||
            head->id != ids[k] || head->serial <= db->stream_serial ||
            (k && head->serial <= db_run_head(runs[k - 1])->serial) ||
            head->end_page >= ds_pager_page_count(&s->pager) || head->end_offset > PAYLOAD_BYTES ||
            head->stats[0] != stats.base_serial || head->stats[5] != stats.base_pages)
            status = DB_CORRUPT;
    }
    db_free(db, fds);
    /* Their bitmaps and filters past an eighth of the memory budget: the
     * segments replay instead, as a tail moving to pages takes less. */
    if (status == DB_OK) {
        size_t bytes;
        for (k = 0, bytes = 0; k < n; k++) bytes += db_run_bytes(runs[k]);
        if (bytes > db->config.memory_limit / 8) status = DB_LIMIT;
    }
    if (status != DB_OK) {
        for (k = 0; runs && k < n; k++) db_run_release(runs[k]);
        db_free(db, runs);
        db_free(db, ids);
        db->error = saved;
        return DB_OK;
    }
    newest = db_run_head(runs[n - 1]);
    cursor = 0;
    while (status == DB_OK && ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        db_table_t *table;
        unsigned char *bytes;
        size_t size, j;
        table = *(db_table_t **)value;
        if (!run_table(table)) continue;
        for (j = n; j-- > 0;)
            if (db_run_find(runs[j], table->name) >= 0) break;
        if (j == (size_t)-1) continue;
        status = db_run_read_state(runs[j], (size_t)db_run_find(runs[j], table->name), &bytes, &size);
        if (status == DB_OK) status = load_table_state(db, table, bytes, size);
        db_free(db, bytes);
        for (j = 0; status == DB_OK && j < n; j++) {
            at = db_run_find(runs[j], table->name);
            if (at >= 0) status = db_tail_add_run(table->disk->tail->rows, runs[j], (size_t)at);
        }
    }
    if (status != DB_OK) {
        for (k = 0; k < n; k++) db_run_release(runs[k]);
        db_free(db, runs);
        db_free(db, ids);
        return status;
    }
    if (!db_paged_state_of(db)) {
        for (k = 0; k < n; k++) db_run_release(runs[k]);
        db_free(db, runs);
        db_free(db, ids);
        return db_alloc_error(db);
    }
    db->paged->runs = runs;
    db->paged->run_ids = ids;
    db->paged->run_count = n;
    db->stream_serial = newest->serial;
    db->logged_changes = newest->logged;
    memset(&stats, 0, sizeof(stats));
    stats.base_serial = newest->stats[0];
    stats.tail_segments = newest->stats[1];
    stats.inserts = newest->stats[2];
    stats.updates = newest->stats[3];
    stats.deletes = newest->stats[4];
    stats.base_pages = newest->stats[5];
    stats.changed_slots = newest->stats[6];
    stats.changed_blocks = newest->stats[7];
    db_live_index_restore(db, &stats);
    end.page = newest->end_page;
    end.offset = (size_t)newest->end_offset;
    seek_location(s, end);
    return s->status;
}

/* A committed stream's end: the last page and the bytes it uses. */
static db_status_t store_end(db_t *db, ds_page_store_t *store, unsigned long *page, unsigned long *offset)
{
    unsigned char b[DB_PAGE_BYTES];
    unsigned long count;
    ds_status_t rc;
    count = store ? ds_page_store_count(store) : 0;
    if (!count) return db_fail(db, DB_CORRUPT, 0, "missing indexed store");
    rc = ds_page_store_read(store, count - 1, b);
    if (rc != DS_OK) return db_store_error(db, rc);
    if (memcmp(b, "DSDL", 4) || get32(b + 8) != count - 1 || get32(b + 12) > PAYLOAD_BYTES)
        return db_fail(db, DB_CORRUPT, 0, "invalid last live page");
    *page = count - 1;
    *offset = get32(b + 12);
    return DB_OK;
}

static db_status_t stream_end(db_t *db, unsigned long *page, unsigned long *offset)
{
    return store_end(db, db->writer->wal, page, offset);
}

db_status_t db_live_stream_end(db_t *db, unsigned long *page, unsigned long *offset)
{
    db_status_t status;
    /* What a write-behind owes goes first: the store ends after it. */
    status = db_write_behind_flush(db);
    if (status != DB_OK) return status;
    return store_end(db, db_live_wal(db), page, offset);
}

static void run_head(db_t *db, unsigned long id, db_run_head_t *head)
{
    db_live_index_stats_t stats;
    memset(head, 0, sizeof(*head));
    head->id = id;
    head->generation = db_live_generation(db);
    head->serial = db->stream_serial;
    head->logged = db->logged_changes;
    (void)db_live_index_stats(db, &stats);
    head->stats[0] = stats.base_serial;
    head->stats[1] = stats.tail_segments;
    head->stats[2] = stats.inserts;
    head->stats[3] = stats.updates;
    head->stats[4] = stats.deletes;
    head->stats[5] = stats.base_pages;
    head->stats[6] = stats.changed_slots;
    head->stats[7] = stats.changed_blocks;
    memcpy(head->instance, db_store_instance(db), 16);
    head->instance[16] = '\0';
}

/* A run just written: opened again for reading, then named by the
 * manifest in place of the store's runs from the from-th, count of them
 * (none: after them all). */
static db_status_t publish_run(db_t *db, unsigned long id, size_t from, size_t count, db_run_t **out)
{
    unsigned long *ids;
    db_run_t **runs;
    db_status_t status;
    size_t n;
    int fd;
    *out = NULL;
    fd = db_live_run_open(db, id);
    if (fd < 0) return db_fail(db, DB_IO, 0, "cannot open a run just written");
    status = db_run_open(db, fd, out);
    if (status != DB_OK) return status;
    n = db->paged->run_count - count + 1;
    ids = (unsigned long *)db_alloc(db, n * sizeof(unsigned long));
    runs = (db_run_t **)db_alloc(db, n * sizeof(db_run_t *));
    if (!ids || !runs) status = db_alloc_error(db);
    if (status == DB_OK) {
        size_t k, at;
        for (k = 0, at = 0; k < db->paged->run_count; k++) {
            if (k == from) { ids[at] = id; runs[at++] = *out; }
            if (k >= from && k < from + count) continue;
            ids[at] = db->paged->run_ids[k];
            runs[at++] = db->paged->runs[k];
        }
        if (from == db->paged->run_count) { ids[at] = id; runs[at++] = *out; }
        status = db_live_runs_publish(db, ids, n);
        if (status == DB_OK) db_live_run_crash_point(db, count ? 4 : 2);
    }
    if (status != DB_OK) {
        db_free(db, ids);
        db_free(db, runs);
        db_run_release(*out);
        *out = NULL;
        return status;
    }
    {
        size_t k;
        for (k = from; k < from + count; k++) {
            db_live_run_remove(db, db->paged->run_ids[k]);
            db_run_release(db->paged->runs[k]);
        }
    }
    db_free(db, db->paged->run_ids);
    db_free(db, db->paged->runs);
    db->paged->run_ids = ids;
    db->paged->runs = runs;
    db->paged->run_count = n;
    return DB_OK;
}

/* A merge of runs (runs.c), done a step at a time after commits: runs
 * from-th to from + count - 1 of the store's list (contiguous in age, so
 * that newer still shadows older) into one new run, a table at a time,
 * each table's versions, owners and code sets in order, then its newest
 * state. Its inputs are immutable and held; flushes meanwhile add runs
 * after them, and the merged run takes their place. */
typedef struct run_merge {
    size_t from, count, tables, table, set, sets;
    unsigned long id;
    db_run_writer_t *w;
    db_run_t **inputs;
    char (*names)[64];
    db_run_cursor_t *cursors;
    int kind, coded, started;
} run_merge_t;

static void merge_free(db_t *db, run_merge_t *m)
{
    size_t j;
    if (!m) return;
    for (j = 0; m->inputs && j < m->count; j++) db_run_release(m->inputs[j]);
    db_free(db, m->inputs);
    db_free(db, m->names);
    db_free(db, m->cursors);
    db_free(db, m);
}

/* A merge stopped short: its file goes (a compaction or a close). */
static void merge_abandon(db_t *db)
{
    run_merge_t *m;
    if (!db->paged || !db->paged->merge) return;
    m = (run_merge_t *)db->paged->merge;
    db->paged->merge = NULL;
    db_run_close_writer(m->w);
    if (db->live) db_live_run_remove(db, m->id);
    merge_free(db, m);
}

static db_status_t merge_begin(db_t *db, size_t from, size_t count)
{
    run_merge_t *m;
    const void *key;
    void *value;
    size_t cursor, j;
    db_status_t status;
    int fd;
    m = (run_merge_t *)db_calloc(db, 1, sizeof(*m));
    if (!m) return db_alloc_error(db);
    m->from = from;
    m->count = count;
    m->inputs = (db_run_t **)db_calloc(db, count, sizeof(db_run_t *));
    m->cursors = (db_run_cursor_t *)db_calloc(db, count, sizeof(db_run_cursor_t));
    m->names = (char (*)[64])db_calloc(db, ds_rh_map_size(&db->catalog) + 1, 64);
    if (!m->inputs || !m->cursors || !m->names) { merge_free(db, m); return db_alloc_error(db); }
    for (j = 0; j < count; j++) {
        m->inputs[j] = db->paged->runs[from + j];
        db_run_hold(m->inputs[j]);
    }
    /* The tables any input has, in catalog order. */
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        db_table_t *table;
        table = *(db_table_t **)value;
        if (!run_table(table)) continue;
        for (j = 0; j < count; j++)
            if (db_run_find(m->inputs[j], table->name) >= 0) break;
        if (j < count) strcpy(m->names[m->tables++], table->name);
    }
    fd = db_live_run_create(db, &m->id);
    if (fd < 0) { merge_free(db, m); return db_fail(db, DB_IO, 0, "cannot create a run file"); }
    status = db_run_create(db, fd, &m->w);
    if (status != DB_OK) { db_live_run_remove(db, m->id); merge_free(db, m); return status; }
    db->paged->merge = m;
    return DB_OK;
}

/* The current table's cursors on the current kind (and code set). */
static db_status_t merge_cursors(run_merge_t *m)
{
    db_status_t status;
    size_t j;
    long here;
    status = DB_OK;
    for (j = 0; status == DB_OK && j < m->count; j++) {
        memset(&m->cursors[j], 0, sizeof(m->cursors[j]));
        here = db_run_find(m->inputs[j], m->names[m->table]);
        if (here >= 0) status = db_run_cursor_start(&m->cursors[j], m->inputs[j], (size_t)here, m->kind, m->set);
    }
    return status;
}

static db_status_t merge_table_start(db_t *db, run_merge_t *m)
{
    unsigned long owners;
    db_status_t status;
    size_t j;
    long here;
    (void)db;
    m->coded = 1;
    m->sets = 0;
    owners = 0;
    for (j = 0; j < m->count; j++) {
        here = db_run_find(m->inputs[j], m->names[m->table]);
        if (here < 0) continue;
        m->coded = m->coded && db_run_coded(m->inputs[j], (size_t)here);
        if (db_run_code_sets(m->inputs[j], (size_t)here) > m->sets) m->sets = db_run_code_sets(m->inputs[j], (size_t)here);
        owners += db_run_owners(m->inputs[j], (size_t)here);
    }
    status = db_run_table(m->w, m->names[m->table], m->sets, m->coded);
    if (status != DB_OK) return status;
    db_run_owners_hint(m->w, owners);
    m->kind = DB_RUN_VERSIONS;
    m->set = 0;
    m->started = 1;
    return merge_cursors(m);
}

/* After the current kind: the next with entries to merge, or the state. */
static db_status_t merge_next_kind(run_merge_t *m)
{
    if (m->kind == DB_RUN_CODES && m->set + 1 < m->sets) m->set++;
    else if (m->kind == DB_RUN_VERSIONS) m->kind = DB_RUN_OWNERS;
    else if (m->kind == DB_RUN_OWNERS && m->coded && m->sets) { m->kind = DB_RUN_CODES; m->set = 0; }
    else { m->kind = DB_RUN_CODES + 1; return DB_OK; }
    return merge_cursors(m);
}

/* The newest state of the current table among the inputs. */
static db_status_t merge_state(db_t *db, run_merge_t *m)
{
    unsigned char *bytes;
    db_status_t status;
    size_t j, size;
    long here;
    for (j = m->count; j-- > 0;) {
        here = db_run_find(m->inputs[j], m->names[m->table]);
        if (here < 0) continue;
        status = db_run_read_state(m->inputs[j], (size_t)here, &bytes, &size);
        if (status == DB_OK) status = db_run_state(m->w, bytes, size);
        db_free(db, bytes);
        return status;
    }
    return db_fail(db, DB_STATE, 0, "a merged table without a state");
}

/* The merged run published in its inputs' place; the tails read it. */
static db_status_t merge_finish(db_t *db, run_merge_t *m)
{
    const void *key;
    void *value;
    db_run_head_t head;
    db_run_t *merged;
    db_status_t status;
    size_t cursor, j;
    long at;
    for (j = 0; j < m->count; j++)
        if (db->paged->runs[m->from + j] != m->inputs[j]) return db_fail(db, DB_STATE, 0, "a merge lost its runs");
    head = *db_run_head(m->inputs[m->count - 1]);
    head.id = m->id;
    status = db_run_finish(m->w, &head);
    if (status == DB_OK) db_live_run_crash_point(db, 3);
    db_run_close_writer(m->w);
    m->w = NULL;
    if (status == DB_OK) status = publish_run(db, m->id, m->from, m->count, &merged);
    if (status != DB_OK) return status;
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        db_table_t *table;
        db_tail_t *tail;
        table = *(db_table_t **)value;
        if (!run_table(table) || !table->disk->tail) continue;
        tail = table->disk->tail->rows;
        db_tail_drop_runs(tail);
        for (j = 0; status == DB_OK && j < db->paged->run_count; j++) {
            at = db_run_find(db->paged->runs[j], table->name);
            if (at >= 0 && db_tail_add_run(tail, db->paged->runs[j], (size_t)at) != DB_OK) {
                db_tail_fail(tail, DB_NOMEM);
                status = db->error.code;
            }
        }
    }
    db->paged->run_merges++;
    return status;
}

/* Up to budget entries of the merge in progress; finished, it is published. */
static db_status_t merge_step(db_t *db, unsigned long budget)
{
    run_merge_t *m;
    db_status_t status;
    live_version_t x;
    size_t j, best;
    unsigned long least;
    m = (run_merge_t *)db->paged->merge;
    status = DB_OK;
    while (status == DB_OK && m->table < m->tables) {
        if (!m->started) {
            status = merge_table_start(db, m);
            continue;
        }
        if (m->kind > DB_RUN_CODES) {
            status = merge_state(db, m);
            m->table++;
            m->started = 0;
            continue;
        }
        if (!budget) return DB_OK;
        /* The smallest key; at a tie, the newest run's entry. */
        best = m->count;
        least = 0;
        for (j = 0; j < m->count; j++)
            if (m->cursors[j].valid && (best == m->count || m->cursors[j].key <= least)) {
                if (best == m->count || m->cursors[j].key < least || j > best) best = j;
                least = m->cursors[j].key;
            }
        if (best == m->count) {
            status = merge_next_kind(m);
            continue;
        }
        if (m->kind == DB_RUN_VERSIONS) {
            db_run_cursor_version(&m->cursors[best], &x);
            status = db_run_version(m->w, least, &x);
        } else if (m->kind == DB_RUN_OWNERS) status = db_run_owner(m->w, least, m->cursors[best].words[0]);
        else status = db_run_code(m->w, m->set, least);
        for (j = 0; status == DB_OK && j < m->count; j++)
            if (m->cursors[j].valid && m->cursors[j].key == least) status = db_run_cursor_next(&m->cursors[j]);
        budget--;
    }
    if (status == DB_OK) {
        db->paged->merge = NULL;
        status = merge_finish(db, m);
        if (status != DB_OK) db_live_run_remove(db, m->id);
        merge_free(db, m);
        return status;
    }
    merge_abandon(db);
    return status;
}

/* After a commit: the merge in progress takes budget entries (all of them
 * once runs pile up past paged_run_limit); then, when four newest runs are
 * of like size (the largest at most four times the smallest), they begin
 * to merge, so runs grow by fours and an entry is written again once a
 * size; past paged_run_limit runs, all of them do. */
static db_status_t settle_runs(db_t *db, unsigned long budget)
{
    db_status_t status;
    unsigned long least, most, size, limit;
    size_t k, n;
    limit = (unsigned long)db->settings[DB_SETTING_PAGED_RUN_LIMIT];
    status = DB_OK;
    while (status == DB_OK) {
        n = db->paged->run_count;
        if (db->paged->merge) {
            if (n > limit) budget = (unsigned long)-1;
            status = merge_step(db, budget);
            if (status != DB_OK || db->paged->merge) return status;
            budget = 0;
            continue;
        }
        /* None begins while a flush works in the background: the merge's
         * run would take a number after the flush's and a place before
         * it, and the manifest lists numbers in order (live.c). */
        if (db->paged->flush) break;
        if (n > limit) status = merge_begin(db, 0, n);
        else {
            if (n < 4) break;
            least = most = db_run_size(db->paged->runs[n - 1]);
            for (k = n - 4; k < n - 1; k++) {
                size = db_run_size(db->paged->runs[k]);
                if (size < least) least = size;
                if (size > most) most = size;
            }
            if (most > 4 * (least ? least : 1)) break;
            status = merge_begin(db, n - 4, 4);
        }
        if (status != DB_OK) break;
        status = merge_step(db, n > limit ? (unsigned long)-1 : budget);
        if (status != DB_OK || db->paged->merge) return status;
        budget = 0;
    }
    return status;
}

/* ---- a flush in the background ------------------------------------------- */

/* With paged_flush_background on, the commit whose changes fill the tails
 * forks: the child writes their run, as the flush below does, syncs it,
 * says so through a pipe and exits; the writer freezes the tails' changes
 * so far (db_tail_freeze), goes on committing into new ones, and after a
 * later commit, once the child is done, has the manifest name the run and
 * gives the tails the run in place of their frozen changes. The commit
 * pays for the fork, not the run. A child that fails or dies, or a schema
 * change meanwhile, gives the run up: its file goes and the frozen changes
 * come back into the tails. Should they fill again first, the next commit
 * waits for the child; a forced flush, a checkpoint, a compaction and a
 * close finish it first. */
#define FLUSH_MAGIC "DSRF"

typedef struct flush_report {
    char magic[4];
    int status;
} flush_report_t;

typedef struct run_flush {
    pid_t pid;
    int fd;                         /* The pipe from the child, until read. */
    unsigned long id;               /* The run's file. */
    unsigned long ddl;              /* The schema's serial at the fork. */
    flush_report_t report;
    size_t got;
} run_flush_t;

static db_status_t run_end(db_t *db, unsigned long id, db_run_head_t *head);
static db_status_t write_run(db_t *db, int fd, const db_run_head_t *head);

static void flush_sleep_ms(long ms)
{
    struct timespec t;
    t.tv_sec = ms / 1000;
    t.tv_nsec = (ms % 1000) * 1000000L;
    while (nanosleep(&t, &t) != 0 && errno == EINTR) {}
}

/* The child: the run of the tails as the fork left them, synced, its word
 * and out. It never touches the store's other files. */
static void flush_child(db_t *db, int fd, const db_run_head_t *head, int out, pid_t parent)
{
    flush_report_t r;
    const char *test;
    db_status_t status;
    size_t done;
    (void)signal(SIGINT, SIG_DFL);
    (void)signal(SIGTERM, SIG_DFL);
    (void)signal(SIGHUP, SIG_DFL);
    (void)signal(SIGPIPE, SIG_DFL);
#ifdef __linux__
    (void)prctl(PR_SET_PDEATHSIG, SIGKILL);
#endif
    if (getppid() != parent) _exit(1);
    /* What the child allocates is its own: a budget of its own on top of
     * what it shares with the writer. */
    db->config.memory_limit = db->config.memory_limit > DB_NONE - db->used ? DB_NONE :
                              db->config.memory_limit + db->used;
    memset(&r, 0, sizeof(r));
    memcpy(r.magic, FLUSH_MAGIC, 4);
    /* Tests: a child that dies, fails or takes its time. */
    test = getenv("DSADB_TEST_FLUSH_CHILD");
    if (test && !strcmp(test, "die")) _exit(1);
    if (test && !strncmp(test, "delay:", 6)) flush_sleep_ms(atol(test + 6));
    status = test && !strcmp(test, "fail") ? db_fail(db, DB_IO, 0, "the test's child failed") : write_run(db, fd, head);
    r.status = (int)status;
    for (done = 0; done < sizeof(r);) {
        ssize_t n;
        n = write(out, (const char *)&r + done, sizeof(r) - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        done += (size_t)n;
    }
    _exit(status == DB_OK ? 0 : 1);
}

static int flushes_in_memory(db_t *db)
{
    return db_paged_tails_in_memory(db) && !db_background_running(db);
}

/* The fork, then the tails' changes so far frozen. Not DB_OK: flush at
 * once instead. */
static db_status_t flush_start(db_t *db)
{
    run_flush_t *f;
    db_run_head_t head;
    const void *key;
    void *value;
    size_t cursor;
    unsigned long id;
    int fds[2], fd;
    pid_t pid, parent;
    if (!flushes_in_memory(db)) return DB_STATE;
    f = (run_flush_t *)db_calloc(db, 1, sizeof(*f));
    if (!f) return db_alloc_error(db);
    fd = db_live_run_create(db, &id);
    if (fd < 0) {
        db_free(db, f);
        return db_fail(db, DB_IO, 0, "cannot create a run file");
    }
    /* The run's end in the log, read here: the child reads no file. */
    if (run_end(db, id, &head) != DB_OK) {
        (void)close(fd);
        db_live_run_remove(db, id);
        db_free(db, f);
        return db->error.code;
    }
    if (pipe(fds) != 0) {
        (void)close(fd);
        db_live_run_remove(db, id);
        db_free(db, f);
        return db_fail(db, DB_IO, 0, "cannot make a flush's pipe");
    }
    (void)fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(fds[1], F_SETFD, FD_CLOEXEC);
    parent = getpid();
    pid = fork();
    if (pid == 0) {
        (void)close(fds[0]);
        flush_child(db, fd, &head, fds[1], parent);
    }
    (void)close(fds[1]);
    (void)close(fd);
    if (pid < 0) {
        (void)close(fds[0]);
        db_live_run_remove(db, id);
        db_free(db, f);
        return db_fail(db, DB_IO, 0, "cannot fork a flush");
    }
    (void)fcntl(fds[0], F_SETFL, fcntl(fds[0], F_GETFL) | O_NONBLOCK);
    f->pid = pid;
    f->fd = fds[0];
    f->id = id;
    f->ddl = db->ddl_serial;
    /* The changes the child writes stand still; a tail that cannot freeze
     * keeps them all, and takes no part of the run. */
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        db_table_t *table;
        table = *(db_table_t **)value;
        if (!run_table(table) || !table->disk->tail || !db_tail_private_count(table->disk->tail->rows)) continue;
        if (db_tail_freeze(table->disk->tail->rows) != DB_OK) db_clear_error(db);
    }
    db->paged->flush = f;
    return DB_OK;
}

/* The child's word: 1 once it came (or the pipe closed), 0 while it works. */
static int flush_heard(run_flush_t *f, int wait)
{
    ssize_t n;
    if (f->fd < 0) return 1;
    if (wait) (void)fcntl(f->fd, F_SETFL, fcntl(f->fd, F_GETFL) & ~O_NONBLOCK);
    while (f->got < sizeof(f->report)) {
        n = read(f->fd, (char *)&f->report + f->got, sizeof(f->report) - f->got);
        if (n > 0) {
            f->got += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 0;
        break;
    }
    (void)close(f->fd);
    f->fd = -1;
    return 1;
}

static void flush_reap(run_flush_t *f)
{
    int status;
    pid_t got;
    if (f->pid <= 0) return;
    do { got = waitpid(f->pid, &status, 0); } while (got < 0 && errno == EINTR);
    f->pid = -1;
}

/* The tails' frozen changes back where they were (a run given up); a
 * tail without the memory keeps them frozen for its next run. */
static void tails_thaw(db_t *db)
{
    db_error_t saved;
    const void *key;
    void *value;
    size_t cursor;
    saved = db->error;
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        db_table_t *table;
        table = *(db_table_t **)value;
        if (table->disk && table->disk->tail) (void)db_tail_thaw(table->disk->tail->rows);
    }
    db->error = saved;
}

/* A flush in the background, once its child is done (when wait, waiting
 * for it): the run named and the tails' frozen changes given its place,
 * or given up. */
static db_status_t flush_settle(db_t *db, int wait)
{
    run_flush_t *f;
    db_run_t *run;
    db_status_t status;
    const void *key;
    void *value;
    size_t cursor;
    long at;
    f = (run_flush_t *)db->paged->flush;
    if (!f || !flush_heard(f, wait)) return DB_OK;
    flush_reap(f);
    db->paged->flush = NULL;
    status = DB_OK;
    if (f->got == sizeof(f->report) && !memcmp(f->report.magic, FLUSH_MAGIC, 4) && f->report.status == DB_OK &&
        db->ddl_serial == f->ddl && !db->paged->runs_blocked) {
        db_live_run_crash_point(db, 1);
        status = publish_run(db, f->id, db->paged->run_count, 0, &run);
        if (status == DB_OK) {
            cursor = 0;
            while (ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
                db_table_t *table;
                db_tail_t *tail;
                table = *(db_table_t **)value;
                if (!run_table(table) || !table->disk->tail) continue;
                tail = table->disk->tail->rows;
                if (!db_tail_frozen(tail)) continue;
                at = db_run_find(run, table->name);
                status = at < 0 ? db_tail_thaw(tail) : db_tail_frozen_done(tail, run, (size_t)at);
                if (status != DB_OK) db_clear_error(db);
            }
            db->paged->run_flushes++;
            db_free(db, f);
            return DB_OK;
        }
    }
    /* Given up: the file goes, and the frozen changes come back (or stay
     * frozen for the next run, which takes them too). */
    tails_thaw(db);
    db_live_run_remove(db, f->id);
    db->paged->run_failures++;
    db_free(db, f);
    return status;
}

/* A frozen tail due to move to its pages (a large transaction): the
 * flush's end first, after its child, so that it can; frozen still (no
 * run took the changes), they come back into level 0. */
static void flush_before_settle(db_t *db, db_tail_t *rows)
{
    db_error_t saved;
    if (!db_tail_frozen(rows) ||
        !db_tail_settle_due(rows, (unsigned long)db->settings[DB_SETTING_PAGED_TAIL_ROWS], 0))
        return;
    saved = db->error;
    if (db->paged && db->paged->flush) (void)flush_settle(db, 1);
    (void)db_tail_thaw(rows);
    db->error = saved;
}

/* The child stopped and its file gone; the tails thawed when thaw. */
static void flush_discard(db_t *db, int thaw)
{
    run_flush_t *f;
    if (!db->paged || !(f = (run_flush_t *)db->paged->flush)) return;
    if (f->pid > 0) (void)kill(f->pid, SIGKILL);
    if (f->fd >= 0) (void)close(f->fd);
    f->fd = -1;
    flush_reap(f);
    db->paged->flush = NULL;
    if (thaw) tails_thaw(db);
    if (db->live) db_live_run_remove(db, f->id);
    db_free(db, f);
}

void db_paged_flush_finish(db_t *db)
{
    db_error_t saved;
    if (!db->paged || !db->paged->flush) return;
    if (db->uncertain) {
        flush_discard(db, 1);
        return;
    }
    saved = db->error;
    (void)flush_settle(db, 1);
    db->error = saved;
}

/* The run's head: its id, and where in the log the commits it holds end. */
static db_status_t run_end(db_t *db, unsigned long id, db_run_head_t *head)
{
    run_head(db, id, head);
    return stream_end(db, &head->end_page, &head->end_offset);
}

/* The tails' changes as the run head names, its file open at fd, synced:
 * a flush's before the manifest names it. */
static db_status_t write_run(db_t *db, int fd, const db_run_head_t *head)
{
    db_run_writer_t *w;
    ds_vec_t state;
    const void *key;
    void *value;
    size_t cursor;
    db_status_t status;
    status = db_run_create(db, fd, &w);
    if (status != DB_OK) return status;
    ds_vec_init(&state, 1, &db->context);
    cursor = 0;
    while (status == DB_OK && ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        db_table_t *table;
        db_tail_t *tail;
        table = *(db_table_t **)value;
        if (!run_table(table) || !table->disk->tail) continue;
        tail = table->disk->tail->rows;
        if (!db_tail_private_count(tail)) continue;
        status = db_run_table(w, table->name, db_tail_code_set_count(tail), db_tail_coded(tail));
        if (status == DB_OK) status = db_tail_export(tail, w);
        ds_vec_clear(&state);
        if (status == DB_OK) status = table_state(db, table, &state);
        if (status == DB_OK) status = db_run_state(w, (const unsigned char *)ds_vec_data(&state), ds_vec_size(&state));
    }
    ds_vec_destroy(&state);
    if (status == DB_OK) status = db_run_finish(w, head);
    db_run_close_writer(w);
    return status;
}

/* Merges, once a run landed since they were last looked for (here, or
 * by a flush's end elsewhere), or while one is spread over commits; none
 * begins while a flush works in the background (settle_runs). */
static db_status_t runs_settle(db_t *db, unsigned long budget)
{
    if (db->paged->merge) return settle_runs(db, budget);
    if (db->paged->run_flushes == db->paged->runs_checked || db->paged->flush) return DB_OK;
    db->paged->runs_checked = db->paged->run_flushes;
    return settle_runs(db, budget);
}

/* After a commit (paged_writer.inc): once the tails' changed slots pass
 * paged_run_rows, they go to a new run; past paged_run_limit runs, the
 * runs merge. A failure keeps the changes in the tails (the commit stands). */
db_status_t db_paged_runs_flush(db_t *db, int force, unsigned long changed)
{
    db_run_t *run;
    const void *key;
    void *value;
    size_t cursor;
    db_run_head_t head;
    unsigned long total, limit, id, pace, budget;
    db_status_t status;
    int fd, due, background;
    long at;
    if (!db->writer || !db->live_index || (!force && !db->settings[DB_SETTING_PAGED_RUNS])) return DB_OK;
    if (!db_paged_state_of(db)) return db_alloc_error(db);
    background = !force && db->settings[DB_SETTING_PAGED_FLUSH_BACKGROUND];
    limit = (unsigned long)db->settings[DB_SETTING_PAGED_RUN_ROWS];
    if (!limit) {
        limit = (unsigned long)db->settings[DB_SETTING_PAGED_TAIL_ROWS];
        if (!limit) limit = (unsigned long)(db->config.memory_limit / 4 / 146);
        /* In the background the frozen changes and the new ones share
         * what the tails keep: each takes half, before a tail would move
         * to its pages (which a flush in the background cannot take). */
        if (background) limit /= 2;
    }
    if (limit < RUN_ROWS_MIN) limit = RUN_ROWS_MIN;
    /* A merge in progress goes on at paged_merge_pace entries a changed
     * slot (at least 4096 a commit); zero merges at once. */
    pace = (unsigned long)db->settings[DB_SETTING_PAGED_MERGE_PACE];
    budget = pace ? (changed > ((unsigned long)-1 - RUN_ROWS_MIN) / pace ? (unsigned long)-1 :
                     pace * changed + RUN_ROWS_MIN) : (unsigned long)-1;
    total = 0;
    due = 0;
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        db_table_t *table;
        table = *(db_table_t **)value;
        if (!run_table(table) || !table->disk->tail) continue;
        total += db_tail_fresh_count(table->disk->tail->rows);
        if (background &&
            db_tail_settle_due(table->disk->tail->rows, (unsigned long)db->settings[DB_SETTING_PAGED_TAIL_ROWS], 1))
            due = 1;
    }
    /* A flush in the background: its end once its child is done, waited
     * for when forced, or when the tails filled again meanwhile (half way
     * to their pages: not while frozen). */
    if (db->paged->flush && flush_settle(db, force || due || total >= limit) != DB_OK) db_clear_error(db);
    if (db->paged->runs_blocked) return DB_OK;
    if (db->paged->flush || !total || (!force && !due && total < limit)) return runs_settle(db, budget);
    /* In the background: the merges a landed run calls for begin first,
     * so that the child's run takes a later number than theirs. */
    if (background && flushes_in_memory(db)) {
        status = runs_settle(db, budget);
        if (flush_start(db) != DB_OK) db_clear_error(db);
        else return status;
    }
    fd = db_live_run_create(db, &id);
    if (fd < 0) return db_fail(db, DB_IO, 0, "cannot create a run file");
    status = run_end(db, id, &head);
    if (status == DB_OK) status = write_run(db, fd, &head);
    if (status == DB_OK) db_live_run_crash_point(db, 1);
    if (status == DB_OK) status = publish_run(db, id, db->paged->run_count, 0, &run);
    if (status != DB_OK) {
        db_live_run_remove(db, id);
        return status;
    }
    /* The tails read the run and let their changes go. */
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        db_table_t *table;
        db_tail_t *tail;
        table = *(db_table_t **)value;
        if (!run_table(table) || !table->disk->tail) continue;
        tail = table->disk->tail->rows;
        at = db_run_find(run, table->name);
        if (at < 0 || !db_tail_private_count(tail)) continue;
        if (db_tail_add_run(tail, run, (size_t)at) == DB_OK) db_tail_clear_private(tail);
    }
    db->paged->run_flushes++;
    return runs_settle(db, budget);
}

static db_status_t replay_store_from(db_t *db, ds_page_store_t *wal, int counting, int rebasing);

static db_status_t replay_store(db_t *db, ds_page_store_t *wal, int counting)
{
    return replay_store_from(db, wal, counting, 0);
}

/* A paged writer after a background compaction published its generation:
 * the image's tables rebased (their rows are its base), then the commits
 * copied after it replayed onto them, as an opening does (background.c). */
db_status_t db_paged_rebase_replay(db_t *db)
{
    db->logged_changes = 0;
    return replay_store_from(db, db->read_store, 1, 2);
}

static db_status_t replay_store_from(db_t *db, ds_page_store_t *wal, int counting, int rebasing)
{
    snapshot_stream_t s;
    unsigned long records;
    ds_status_t rc;
    int tag, image;
    ds_vec_t heal;
    memset(&s, 0, sizeof(s)); s.db = db; s.magic = "DSDL";
    s.rebasing = rebasing;
    rc = ds_pager_init(&s.pager, wal, 2, NULL, &db->context);
    if (rc != DS_OK) return db_store_error(db, rc);
    if (counting && db->read_store) s.index = db->live_index;
    ds_vec_init(&heal, 1, &db->context);
    while (s.status == DB_OK && (s.pages_seen < ds_pager_page_count(&s.pager) || s.position != s.used)) {
        /* The slots' history lacks this segment: its bytes as read. */
        image = 0;
        s.renumbered = 0;
        s.read_tee = NULL;
        if (counting && db_retention_wants(db, db->stream_serial + 1)) {
            ds_vec_clear(&heal);
            s.read_tee = &heal;
        }
        records = read_u32(&s);
        if (!records) corrupt(&s);
        while (records != 0 && s.status == DB_OK) {
            tag = read_byte(&s);
            if (tag == 16) {
                /* A compaction's image: a marker in the history. */
                s.read_tee = NULL;
                image = 1;
            }
            if (tag != 2 && tag != 3 && tag != 4 && tag != 12 && tag != 16 && tag != 17 && tag != 18 && tag != 20)
                s.schema_seen = 1;
            /* A background compaction's marker (tag 16 after its copied
             * commits) holds a serial, which a run's head restores. */
            if (!s.index && tag != 2 && tag != 3 && tag != 4 && tag != 16) s.unrunnable = 1;
            if (tag == 1) read_table(&s, NULL);
            else if (tag == 2) read_insert(&s);
            else if (tag == 3 || tag == 4) read_edits(&s, tag == 3 ? ST_UPDATE : ST_DELETE);
            else if (tag >= 5 && tag <= 7) read_schema_edit(&s, tag);
            else if (tag == 8) read_truncate(&s);
            else if ((tag >= 9 && tag <= 11) || tag == 15 || tag == 21) read_column_change(&s, tag);
            else if (tag == 12) read_sequence_change(&s);
            else if (tag == 13 || tag == 14) read_constraint_change(&s, tag);
            else if (tag == 22) read_constraint_rename(&s);
            else if (tag == 16) {
                unsigned long high, low;
                high = read_u32(&s);
                low = read_u32(&s);
                s.serial_set = 1;
                s.serial_value = ((high << 16) << 16) | low;
            } else if (tag == 18) {
                /* Logical replication's copy of the commit (logical.c). */
                unsigned long length;
                length = read_u32(&s);
                read_bytes(&s, NULL, length);
            } else if (tag == 17) {
                /* A prepared transaction's commit (twophase.c): its marker,
                 * so a store opening knows its prepared file is done. */
                unsigned long high, low;
                high = read_u32(&s);
                low = read_u32(&s);
                if (s.status == DB_OK && counting) s.status = db_prepared_marker(db, high, low);
            } else if (tag == 19) {
                read_renumbering(&s);
            } else if (tag == 20) {
                /* The spans of places a commit takes, or an empty segment
                 * holding one of them (db_logical_spans): nothing to do. */
                (void)read_u32(&s);
            } else corrupt(&s);
            records--;
        }
        if (s.status == DB_OK && counting) {
            int based;
            based = s.index != NULL;
            if (s.index) {
                if (!s.serial_set) { corrupt(&s); break; }
                s.status = db_live_index_base(db, s.serial_value, s.entries, s.pages_seen, s.position);
                if (s.status != DB_OK) break;
                s.index = NULL;
            } else if (db->live_index) db_live_index_segment(db);
            /* Only the first segment is the image a rebase reads. */
            s.rebasing = 0;
            db->stream_serial = s.serial_set ? s.serial_value : db->stream_serial + 1;
            /* The runs spare the segments they cover (paged_runs). */
            if (based && db->read_store) {
                s.status = adopt_runs(db, &s);
                if (s.status != DB_OK) break;
            }
            s.serial_set = 0;
            if (s.renumbered && s.read_tee && ds_vec_size(&heal) >= RENUMBERING_HEAD &&
                db_retention_wants(db, db->stream_serial))
                /* A replica's renumbering: the record it applied. */
                db_retention_heal(db, 'R', db->stream_serial, (const unsigned char *)ds_vec_data(&heal) +
                                  RENUMBERING_HEAD, ds_vec_size(&heal) - RENUMBERING_HEAD);
            else if ((s.read_tee || image) && db_retention_wants(db, db->stream_serial))
                db_retention_heal(db, image ? 'P' : 'S', db->stream_serial, image ? NULL : ds_vec_data(&heal),
                                  ds_vec_size(&heal));
            s.read_tee = NULL;
            if (db->rewind_to && db->stream_serial >= db->rewind_to) {
                /* Rewinding: the store ends with this segment. */
                if (db->stream_serial > db->rewind_to) {
                    char message[200];
                    sprintf(message, "the store was compacted after serial %lu (its history here begins at %lu): "
                            "make it anew from a base backup", db->rewind_to, db->stream_serial);
                    s.status = db_fail(db, DB_STATE, 0, message);
                    break;
                }
                db->rewind_page = s.number;
                db->rewind_used = s.position;
                db->rewind_cut = 1;
                if (s.status == DB_OK) s.status = db_resolve_references(db);
                if (s.status == DB_OK) s.status = db_domain_refresh(db);
                break;
            }
        }
        /* A compacted segment may list a child before its parent, or a
         * column before its domain. */
        if (s.status == DB_OK) s.status = db_resolve_references(db);
        if (s.status == DB_OK) s.status = db_domain_refresh(db);
        /* The next segment may start in this page only in format 2. */
        if (s.status == DB_OK && s.position != s.used) {
            if (s.version != 2) corrupt(&s);
            continue;
        }
        finish_page(&s, 0);
        s.position = s.used = 0;
    }
    ds_pager_discard(&s.pager);
    ds_vec_destroy(&heal);
    /* A run would stand for segments it cannot (paged_runs). */
    if (s.unrunnable && db->live_index && db_live_paged_writer(db) && db_paged_state_of(db))
        db->paged->runs_blocked = 1;
    if (!counting && (s.schema_seen || s.hidden_seen)) {
        /* Statements prepared on a replica before the change prepare
         * again; roles and grants are read anew. */
        db->ddl_serial++;
        db->resolution_serial++;
        if (s.hidden_seen || s.schema_seen) db_auth_changed(db);
    }
    return s.status;
}

db_status_t db_delta_replay(db_t *db, ds_page_store_t *wal)
{
    return replay_store(db, wal, 1);
}

db_status_t db_delta_capture(db_t *db, unsigned char **out, size_t *size)
{
    ds_page_store_t mem;
    snapshot_stream_t s;
    ds_vec_t tee;
    unsigned char *page;
    unsigned long logged;
    db_status_t status;
    *out = NULL;
    *size = 0;
    if (ds_page_store_memory(&mem, DB_PAGE_BYTES, &db->context) != DS_OK) return db_alloc_error(db);
    page = (unsigned char *)db_alloc(db, DB_PAGE_BYTES);
    if (!page) {
        ds_page_store_close(&mem);
        return db_alloc_error(db);
    }
    ds_vec_init(&tee, 1, &db->context);
    logged = db->logged_changes;
    memset(&s, 0, sizeof(s));
    s.db = db; s.magic = "DSDL"; s.append_store = &mem; s.write_buffer = page; s.tee = &tee;
    {
        unsigned char *changes;
        size_t changes_size, spans;
        s.status = logical_changes(db, &changes, &changes_size, &spans);
        if (s.status == DB_OK) write_changes(&s, changes, changes_size, spans);
    }
    if (s.status == DB_OK) finish_page(&s, 1);
    db->logged_changes = logged;
    status = s.status;
    if (status == DB_OK && ds_vec_size(&tee)) {
        *out = (unsigned char *)db_alloc(db, ds_vec_size(&tee));
        if (!*out) status = db_alloc_error(db);
        else {
            memcpy(*out, ds_vec_data(&tee), ds_vec_size(&tee));
            *size = ds_vec_size(&tee);
        }
    }
    ds_vec_destroy(&tee);
    db_free(db, page);
    ds_page_store_close(&mem);
    return status;
}

/* The store cut back to the end of the segment a rewound replay stopped
 * at (db->rewind_page, db->rewind_used): that page keeps the bytes before
 * the cut, the pages after it go. One page write and a truncation of the
 * log-backed store, durable together at its next sync. */
db_status_t db_delta_cut(db_t *db, ds_page_store_t *wal)
{
    unsigned char *b;
    ds_status_t rc;
    unsigned long page;
    size_t used;
    page = db->rewind_page;
    used = db->rewind_used;
    if (used > PAYLOAD_BYTES) return db_fail(db, DB_CORRUPT, 0, "the rewind's cut is past its page");
    b = (unsigned char *)db_alloc(db, DB_PAGE_BYTES);
    if (!b) return db_alloc_error(db);
    rc = ds_page_store_read(wal, page, b);
    if (rc != DS_OK) {
        db_free(db, b);
        return db_store_error(db, rc);
    }
    if (memcmp(b, "DSDL", 4) != 0 || get32(b + 8) != page || get32(b + CRC_OFFSET) != db_crc32(0, b, CRC_OFFSET)) {
        db_free(db, b);
        return db_fail(db, DB_CORRUPT, 0, "the rewind's last page is damaged");
    }
    if (used != get32(b + 12) && get32(b + 4) != 2) {
        db_free(db, b);
        return db_fail(db, DB_CORRUPT, 0, "the rewind's cut is inside a format 1 page");
    }
    put32(b + 12, (unsigned long)used);
    memset(b + HEADER_BYTES + used, 0, PAYLOAD_BYTES - used);
    put32(b + CRC_OFFSET, db_crc32(0, b, CRC_OFFSET));
    rc = ds_page_store_write(wal, page, b);
    db_free(db, b);
    if (rc == DS_OK && ds_page_store_count(wal) > page + 1) rc = ds_page_store_truncate(wal, page + 1);
    if (rc != DS_OK) return db_store_error(db, rc);
    db->delta_tail_valid = 0;
    return DB_OK;
}

/* A shipped segment's records applied to the tables, as opening a store
 * replays its own: through a memory store holding just that segment. */
db_status_t db_delta_replay_bytes(db_t *db, const unsigned char *bytes, size_t size)
{
    ds_page_store_t mem;
    snapshot_stream_t s;
    unsigned char *page;
    db_status_t status;
    if (ds_page_store_memory(&mem, DB_PAGE_BYTES, &db->context) != DS_OK) return db_alloc_error(db);
    page = (unsigned char *)db_alloc(db, DB_PAGE_BYTES);
    if (!page) {
        ds_page_store_close(&mem);
        return db_alloc_error(db);
    }
    memset(&s, 0, sizeof(s));
    s.db = db; s.magic = "DSDL"; s.append_store = &mem; s.write_buffer = page;
    write_bytes(&s, bytes, size);
    if (s.status == DB_OK) finish_page(&s, 1);
    status = s.status;
    if (status == DB_OK) status = replay_store(db, &mem, 0);
    db_free(db, page);
    ds_page_store_close(&mem);
    return status;
}

/* ---- A background compaction's copy of the commits since its image ---- */

struct db_translation {
    db_t *db;
    ds_page_store_t *out;
    unsigned long page, offset;         /* The store's next segment. */
    const db_slot_map_t *maps;
    size_t count;
    /* The next generation's last page while it has room for the next
     * segment (as resume_tail goes on with the store's). */
    unsigned char *buffer;
    unsigned long pages, last;
    size_t used;
    int resumable;
    ds_vec_t bytes, slots;              /* A segment as read; its slots. */
    unsigned long segments, changes;
    int stuck;                          /* A record that cannot be renumbered. */
    struct db_paged_shadow *shadow;     /* Replays each segment written (or NULL). */
};

static void segment_slot(snapshot_stream_t *in, ds_vec_t *slots, db_table_t *table, int first, int *stuck)
{
    db_segment_slot_t x;
    x.offset = in->bytes_in ? in->bytes_at : ds_vec_size(in->read_tee);
    x.table = table;
    x.first = first;
    if (ds_vec_push(slots, &x) != DS_OK) *stuck = -1;
}

/* One segment's records, read (from pages with read_tee keeping its bytes,
 * or from bytes), with where its slots are: inserts' first slots, updates'
 * and deletes' slots. *stuck for a record other than those, a sequence's
 * state, a prepared commit's marker or logical replication's copy. */
static unsigned long segment_records(snapshot_stream_t *in, ds_vec_t *slots, int *stuck)
{
    db_t *db;
    unsigned long records, count, i, changes;
    char name[64];
    const char *key;
    db_table_t **found;
    db_column_t big;
    int tag;
    db = in->db;
    changes = 0;
    records = read_u32(in);
    if (!records) corrupt(in);
    while (records-- && in->status == DB_OK && !*stuck) {
        tag = read_byte(in);
        if (in->status != DB_OK) break;
        if (tag == 2 || tag == 3 || tag == 4) {
            read_name(in, name);
            if (in->status != DB_OK) break;
            key = name;
            found = (db_table_t **)ds_rh_map_get(&db->catalog, &key);
            if (!found) { *stuck = 1; break; }
            if (tag == 2) {
                segment_slot(in, slots, *found, 1, stuck);
                (void)read_u32(in);
                count = read_u32(in);
                for (i = 0; i < count && in->status == DB_OK; i++) skip_values(in, *found);
            } else {
                count = read_u32(in);
                for (i = 0; i < count && in->status == DB_OK && !*stuck; i++) {
                    segment_slot(in, slots, *found, 0, stuck);
                    (void)read_u32(in);
                    if (tag == 3) skip_values(in, *found);
                }
            }
            changes += count;
        } else if (tag == 12) {
            /* A sequence's state: as it is. */
            read_name(in, name);
            (void)read_byte(in);
            (void)read_byte(in);
            (void)read_byte(in);
            memset(&big, 0, sizeof(big));
            big.type = DB_BIGINT;
            big.not_null = 1;
            for (i = 0; i < 5 && in->status == DB_OK; i++) skip_cell(in, &big);
        } else if (tag == 17) {
            (void)read_u32(in);
            (void)read_u32(in);
        } else if (tag == 18) {
            count = read_u32(in);
            if (in->status == DB_OK) read_bytes(in, NULL, (size_t)count);
        } else if (tag == 20) {
            (void)read_u32(in);
        } else *stuck = 1;
    }
    return changes;
}

db_status_t db_segment_slots(db_t *db, const unsigned char *bytes, size_t size, ds_vec_t *slots)
{
    snapshot_stream_t in;
    int stuck;
    memset(&in, 0, sizeof(in));
    in.db = db; in.magic = "DSDL";
    in.bytes_in = bytes;
    in.bytes_size = size;
    stuck = 0;
    (void)segment_records(&in, slots, &stuck);
    if (in.status == DB_OK && stuck < 0) return db_alloc_error(db);
    if (in.status == DB_OK && (stuck || in.bytes_at != size)) corrupt(&in);
    return in.status;
}

db_status_t db_translation_begin(db_t *db, ds_page_store_t *out, unsigned long page, unsigned long offset,
                                 const db_slot_map_t *maps, size_t count, db_translation_t **result)
{
    db_translation_t *t;
    unsigned long n, used, version;
    ds_status_t rc;
    *result = NULL;
    t = (db_translation_t *)db_calloc(db, 1, sizeof(*t));
    if (!t) return db_alloc_error(db);
    t->buffer = (unsigned char *)db_alloc(db, DB_PAGE_BYTES);
    if (!t->buffer) {
        db_free(db, t);
        return db_alloc_error(db);
    }
    t->db = db; t->out = out; t->page = page; t->offset = offset; t->maps = maps; t->count = count;
    ds_vec_init(&t->bytes, 1, &db->context);
    ds_vec_init(&t->slots, sizeof(db_segment_slot_t), &db->context);
    n = ds_page_store_count(out);
    t->pages = n;
    if (n) {
        rc = ds_page_store_read(out, n - 1, t->buffer);
        if (rc != DS_OK) {
            db_translation_end(t);
            return db_store_error(db, rc);
        }
        version = get32(t->buffer + 4);
        used = get32(t->buffer + 12);
        if (memcmp(t->buffer, "DSDL", 4) || get32(t->buffer + CRC_OFFSET) != db_crc32(0, t->buffer, CRC_OFFSET) ||
            (version != 1 && version != 2) || get32(t->buffer + 8) != n - 1 || !used || used > PAYLOAD_BYTES) {
            db_translation_end(t);
            return db_fail(db, DB_CORRUPT, 0, "invalid last page of a background compaction's image");
        }
        if (used + 64 <= PAYLOAD_BYTES) {
            t->resumable = 1;
            t->last = n - 1;
            t->used = (size_t)used;
        }
    }
    *result = t;
    return DB_OK;
}

void db_translation_end(db_translation_t *t)
{
    if (!t) return;
    ds_vec_destroy(&t->bytes);
    ds_vec_destroy(&t->slots);
    db_free(t->db, t->buffer);
    db_free(t->db, t);
}

unsigned long db_translation_changes(const db_translation_t *t)
{
    return t ? t->changes : 0;
}

unsigned long db_translation_segments(const db_translation_t *t)
{
    return t ? t->segments : 0;
}

/* Appending to the next generation: its last page again while it has
 * room, as a live store's commits share theirs (format 2). */
static void translation_writer(db_translation_t *t, snapshot_stream_t *w)
{
    memset(w, 0, sizeof(*w));
    w->db = t->db; w->magic = "DSDL"; w->append_store = t->out;
    w->write_buffer = t->buffer;
    w->pages_seen = t->pages;
    if (t->resumable) {
        w->page = t->buffer;
        w->number = t->last;
        w->position = t->used;
        w->version = 2;
    }
}

static db_status_t translation_written(db_translation_t *t, snapshot_stream_t *w)
{
    int partial;
    unsigned long last;
    size_t used;
    partial = w->page != NULL;
    last = w->number;
    used = w->position;
    if (w->status == DB_OK) finish_page(w, 1);
    if (w->status != DB_OK) {
        t->resumable = 0;
        return w->status;
    }
    t->pages = w->pages_seen;
    t->resumable = partial && used + 64 <= PAYLOAD_BYTES;
    t->last = last;
    t->used = used;
    return DB_OK;
}

/* One segment: read with its bytes kept, its slots renumbered, then
 * written as it was. A slot keeps its four bytes, so nothing moves. */
static void translate_segment(db_translation_t *t, snapshot_stream_t *in, snapshot_stream_t *w)
{
    unsigned long slot, renumbered, page;
    const db_slot_map_t *to;
    size_t i, offset;
    ds_vec_clear(&t->bytes);
    ds_vec_clear(&t->slots);
    in->read_tee = &t->bytes;
    t->changes += segment_records(in, &t->slots, &t->stuck);
    in->read_tee = NULL;
    if (in->status != DB_OK || t->stuck) return;
    for (i = 0; i < ds_vec_size(&t->slots); i++) {
        db_segment_slot_t *x;
        unsigned char *p;
        x = (db_segment_slot_t *)ds_vec_at(&t->slots, i);
        p = (unsigned char *)ds_vec_data(&t->bytes) + x->offset;
        slot = get32(p);
        to = db_slot_map_find(t->maps, t->count, x->table->name);
        if (!to || !db_translation_slot(to, x->table, slot, x->first, &renumbered)) {
            t->stuck = 1;
            return;
        }
        put32(p, renumbered);
    }
    page = w->page ? w->number : w->pages_seen;
    offset = w->page ? w->position : 0;
    write_bytes(w, ds_vec_data(&t->bytes), ds_vec_size(&t->bytes));
    if (w->status == DB_OK && t->shadow)
        db_paged_shadow_segment(t->shadow, (const unsigned char *)ds_vec_data(&t->bytes), ds_vec_size(&t->bytes),
                                page, offset);
    /* The next segment may begin inside this page. */
    if (w->page) w->version = 2;
    t->segments++;
}

db_status_t db_translation_step(db_translation_t *t, double deadline, int *done)
{
    snapshot_stream_t in, w;
    ds_page_store_t *store;
    unsigned long first;
    ds_status_t rc;
    db_status_t status;
    db_t *db;
    db = t->db;
    *done = 0;
    status = db_write_behind_flush(db);
    if (status != DB_OK) return status;
    store = db_live_wal(db);
    if (!store || t->page >= ds_page_store_count(store))
        return db_fail(db, DB_CORRUPT, 0, "a background compaction lost its place in the store");
    memset(&in, 0, sizeof(in));
    in.db = db; in.magic = "DSDL";
    rc = ds_pager_init(&in.pager, store, 2, NULL, &db->context);
    if (rc != DS_OK) return db_store_error(db, rc);
    in.pages_seen = t->page;
    read_page(&in);
    if (in.status == DB_OK && t->offset > in.used) corrupt(&in);
    if (in.status == DB_OK) in.position = (size_t)t->offset;
    translation_writer(t, &w);
    first = t->segments;
    while (in.status == DB_OK && w.status == DB_OK && !t->stuck) {
        if (in.position == in.used) {
            /* This page is done: the next segment begins on the next one,
             * or later on this one when a commit goes on with it. */
            if (in.pages_seen >= ds_pager_page_count(&in.pager)) {
                *done = 1;
                break;
            }
            finish_page(&in, 0);
            in.position = in.used = 0;
        }
        if (deadline > 0 && t->segments - first >= 2 && db_wall_seconds() >= deadline) break;
        translate_segment(t, &in, &w);
        if (in.status != DB_OK || t->stuck) break;
        t->page = in.number;
        t->offset = (unsigned long)in.position;
    }
    status = in.status != DB_OK ? in.status : w.status;
    finish_page(&in, 0);
    ds_pager_discard(&in.pager);
    if (status == DB_OK) status = translation_written(t, &w);
    if (status == DB_OK && t->stuck < 0) status = db_alloc_error(db);
    if (status == DB_OK && t->stuck) status = DB_DONE;
    /* A failed step leaves the last page as it was on disk: no more. */
    if (status != DB_OK) {
        t->resumable = 0;
        if (!t->stuck) t->stuck = 1;
    }
    return status;
}

db_status_t db_translation_mark(db_translation_t *t, unsigned long serial)
{
    snapshot_stream_t w;
    unsigned char marker[13];
    unsigned long page;
    size_t offset;
    if (t->stuck) return db_fail(t->db, DB_STATE, 0, "a background compaction's copy failed");
    translation_writer(t, &w);
    put32(marker, 1);
    marker[4] = 16;
    put32(marker + 5, (serial >> 16) >> 16);
    put32(marker + 9, serial & 0xFFFFFFFFUL);
    page = w.page ? w.number : w.pages_seen;
    offset = w.page ? w.position : 0;
    write_bytes(&w, marker, sizeof(marker));
    if (w.status == DB_OK && t->shadow) db_paged_shadow_segment(t->shadow, marker, sizeof(marker), page, offset);
    if (w.page) w.version = 2;
    return translation_written(t, &w);
}

/* ---- a paged writer's background compaction, replayed as it is copied ----
 *
 * The switch replays every commit copied after the image onto the image
 * (db_paged_rebase_replay) while the writer waits: a cold index page and a
 * tail entry for each changed slot. The shadow replays each copied segment
 * as the copy writes it, from its bytes, onto copies of the writer's
 * tables: rebased on the image as the switch would rebase them, reading the
 * next generation's index, their bookmarks the next generation's pages.
 * The copies share all but their pages with the tables (the copy ends at a
 * schema change), and only the replay's own fields are theirs: pages, last
 * ID, holes. At the switch they change hands with the index. A segment the
 * shadow cannot replay as the switch would gives it up, and the switch
 * replays as before. */

typedef struct shadow_table {
    db_table_t *table, *copy;
    unsigned long serial;               /* The table's write_serial at the copy. */
} shadow_table_t;

struct db_paged_shadow {
    db_t *db;
    db_isnap_t *index;                  /* The next generation's. */
    ds_vec_t tables;                    /* shadow_table_t */
    ds_rh_map_t names;                  /* A copy's name -> the copy. */
    ds_vec_t markers;                   /* Prepared commits' markers: high, low. */
    unsigned long logged, serial, segments;
    int names_ready, serial_set, unrunnable, failed, installed;
};

static struct db_paged_shadow *shadow_of(const db_t *db)
{
    return db->paged ? db->paged->replaying : NULL;
}

/* A record's table: the shadow's copy while it replays. */
static db_table_t **stream_table(snapshot_stream_t *s, const char *name)
{
    db_paged_shadow_t *x;
    const char *key;
    key = name;
    x = shadow_of(s->db);
    if (x) return (db_table_t **)ds_rh_map_get(&x->names, &key);
    return (db_table_t **)ds_rh_map_get(&s->db->catalog, &key);
}

int db_paged_shadow_checking(void)
{
    const char *on;
    on = getenv("DSADB_TEST_SHADOW_CHECK");
    return on && *on && strcmp(on, "0");
}

void db_paged_shadow_free(db_paged_shadow_t *x)
{
    size_t k;
    if (!x) return;
    for (k = 0; k < ds_vec_size(&x->tables); k++) {
        shadow_table_t *t;
        t = (shadow_table_t *)ds_vec_at(&x->tables, k);
        db_disk_drop(x->db, t->copy);
        db_free(x->db, t->copy);
    }
    ds_vec_destroy(&x->tables);
    ds_vec_destroy(&x->markers);
    if (x->names_ready) ds_rh_map_destroy(&x->names);
    db_live_index_view_close(x->index);
    db_free(x->db, x);
}

/* The image (the next generation's first segment), read as the switch's
 * replay reads it, onto the copies; with live_index the shadow's, as the
 * switch's replay has the new one. */
static db_status_t shadow_image(db_paged_shadow_t *x, ds_page_store_t *data)
{
    snapshot_stream_t s;
    db_t *db;
    db_isnap_t *index;
    unsigned long records;
    size_t k;
    ds_status_t rc;
    int tag;
    db = x->db;
    if (!db_paged_state_of(db)) return db_alloc_error(db);
    memset(&s, 0, sizeof(s));
    s.db = db; s.magic = "DSDL"; s.index = x->index; s.rebasing = 2;
    rc = ds_pager_init(&s.pager, data, 2, NULL, &db->context);
    if (rc != DS_OK) return db_store_error(db, rc);
    index = db->live_index;
    db->live_index = x->index;
    db->paged->replaying = x;
    records = read_u32(&s);
    if (!records) corrupt(&s);
    while (records != 0 && s.status == DB_OK) {
        tag = read_byte(&s);
        if (tag == 16) {
            unsigned long high, low;
            high = read_u32(&s);
            low = read_u32(&s);
            s.serial_set = 1;
            s.serial_value = ((high << 16) << 16) | low;
        } else if (tag == 1) read_table(&s, NULL);
        else corrupt(&s);
        records--;
    }
    if (s.status == DB_OK && !s.serial_set) corrupt(&s);
    if (s.status == DB_OK) s.status = db_live_index_base(db, s.serial_value, s.entries, s.pages_seen, s.position);
    finish_page(&s, 0);
    ds_pager_discard(&s.pager);
    db->paged->replaying = NULL;
    db->live_index = index;
    for (k = 0; s.status == DB_OK && k < ds_vec_size(&x->tables); k++)
        if (!((shadow_table_t *)ds_vec_at(&x->tables, k))->copy->disk) corrupt(&s);
    return s.status;
}

db_status_t db_paged_shadow_begin(db_t *db, db_live_next_t *next, const char *instance, db_paged_shadow_t **out)
{
    db_paged_shadow_t *x;
    ds_rh_map_config_t map;
    size_t cursor;
    const void *key;
    void *value;
    db_status_t status;
    *out = NULL;
    /* Its copies of the tails take memory beside the writer's own. */
    if (db_memory_room(db) < db->config.memory_limit / 2)
        return db_fail(db, DB_LIMIT, 0, "no memory for the background compaction's shadow");
    x = (db_paged_shadow_t *)db_calloc(db, 1, sizeof(*x));
    if (!x) return db_alloc_error(db);
    x->db = db;
    ds_vec_init(&x->tables, sizeof(shadow_table_t), &db->context);
    ds_vec_init(&x->markers, 2 * sizeof(unsigned long), &db->context);
    ds_rh_map_config_init(&map);
    map.key_size = sizeof(char *); map.value_size = sizeof(db_table_t *);
    map.hash = ds_rh_map_hash_cstr; map.equal = ds_rh_map_equal_cstr;
    map.context = &db->context;
    status = ds_rh_map_init(&x->names, &map, 16) == DS_OK ? DB_OK : db_alloc_error(db);
    x->names_ready = status == DB_OK;
    if (status == DB_OK) {
        status = db_live_index_view(db, next->generation, &next->data, instance, &x->index);
        if (status == DB_DONE) status = db_fail(db, DB_STATE, 0, "the next generation's index did not open");
    }
    /* A copy of each table the image has (background.c's mapped tables),
     * without its pages. */
    cursor = 0;
    while (status == DB_OK && ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        shadow_table_t t;
        t.table = *(db_table_t **)value;
        if (t.table->temporary || t.table->view_text || t.table->sequence) continue;
        if (!t.table->disk) {
            status = db_fail(db, DB_STATE, 0, "a paged writer's table without pages");
            break;
        }
        t.copy = (db_table_t *)db_alloc(db, sizeof(*t.copy));
        if (!t.copy) { status = db_alloc_error(db); break; }
        *t.copy = *t.table;
        t.copy->disk = NULL;
        t.serial = t.table->write_serial;
        if (ds_vec_push(&x->tables, &t) != DS_OK) {
            db_free(db, t.copy);
            status = db_alloc_error(db);
            break;
        }
        if (ds_rh_map_put(&x->names, &t.copy->name, &t.copy) != DS_OK) status = db_alloc_error(db);
    }
    if (status == DB_OK) status = shadow_image(x, &next->data);
    if (status != DB_OK) {
        db_paged_shadow_free(x);
        return status;
    }
    *out = x;
    return DB_OK;
}

/* A sequence's state (tag 12): the writer has it already. */
static void skip_sequence_record(snapshot_stream_t *s)
{
    char name[64];
    db_column_t big;
    int i;
    read_name(s, name);
    (void)read_byte(s);
    (void)read_byte(s);
    (void)read_byte(s);
    memset(&big, 0, sizeof(big));
    big.type = DB_BIGINT;
    big.not_null = 1;
    for (i = 0; i < 5 && s->status == DB_OK; i++) skip_cell(s, &big);
}

/* Given up: its pages and its index go now; the switch replays. */
static void shadow_release(db_paged_shadow_t *x)
{
    size_t k;
    x->failed = 1;
    for (k = 0; k < ds_vec_size(&x->tables); k++)
        db_disk_drop(x->db, ((shadow_table_t *)ds_vec_at(&x->tables, k))->copy);
    db_live_index_view_close(x->index);
    x->index = NULL;
}

void db_paged_shadow_segment(db_paged_shadow_t *x, const unsigned char *bytes, size_t size, unsigned long page,
                             size_t offset)
{
    snapshot_stream_t s;
    db_t *db;
    db_isnap_t *index;
    db_error_t saved;
    db_status_t allocation;
    unsigned long records, logged, pair[2];
    int tag;
    if (!x || x->failed) return;
    db = x->db;
    /* The writer's own memory first: past three quarters of the budget
     * in use, the shadow goes (the switch's replay drops the old tails
     * before it makes the new). */
    if (!db->paged || db_memory_room(db) < db->config.memory_limit / 4) {
        shadow_release(x);
        return;
    }
    /* From its bytes, which begin at this page and offset (bookmark). */
    memset(&s, 0, sizeof(s));
    s.db = db; s.magic = "DSDL"; s.bytes_in = bytes; s.bytes_size = size;
    s.number = page; s.position = offset;
    saved = db->error;
    allocation = db->allocation_error;
    /* As the switch's replay has them: the new index, the changes counted
     * afresh (db_paged_rebase_replay). */
    index = db->live_index;
    logged = db->logged_changes;
    db->live_index = x->index;
    db->logged_changes = 0;
    db->paged->replaying = x;
    records = read_u32(&s);
    if (!records) corrupt(&s);
    while (records != 0 && s.status == DB_OK) {
        tag = read_byte(&s);
        if (s.status != DB_OK) break;
        if (tag != 2 && tag != 3 && tag != 4 && tag != 16) s.unrunnable = 1;
        if (tag == 2) read_insert(&s);
        else if (tag == 3 || tag == 4) read_edits(&s, tag == 3 ? ST_UPDATE : ST_DELETE);
        else if (tag == 12) skip_sequence_record(&s);
        else if (tag == 16 || tag == 17) {
            pair[0] = read_u32(&s);
            pair[1] = read_u32(&s);
            if (s.status != DB_OK) break;
            if (tag == 16) {
                x->serial = ((pair[0] << 16) << 16) | pair[1];
                x->serial_set = 1;
            } else if (ds_vec_push(&x->markers, pair) != DS_OK) s.status = db_alloc_error(db);
        } else if (tag == 18) {
            unsigned long length;
            length = read_u32(&s);
            read_bytes(&s, NULL, length);
        } else if (tag == 20) {
            (void)read_u32(&s);
        } else corrupt(&s);
        records--;
    }
    if (s.status == DB_OK && s.bytes_at != size) corrupt(&s);
    if (s.status == DB_OK) db_live_index_segment(db);
    db->paged->replaying = NULL;
    x->logged += db->logged_changes;
    db->logged_changes = logged;
    db->live_index = index;
    if (s.unrunnable) x->unrunnable = 1;
    if (s.status == DB_OK) x->segments++;
    else {
        /* Given up: the switch replays. The copy goes on as it was. */
        shadow_release(x);
        db->error = saved;
        db->allocation_error = allocation;
    }
}

db_status_t db_paged_shadow_install(db_paged_shadow_t *x)
{
    db_t *db;
    size_t k;
    shadow_table_t *t;
    unsigned long *pair;
    if (!x || x->failed || !x->serial_set || !x->index) return DB_DONE;
    db = x->db;
    /* A commit the shadow did not see would leave a last ID behind. */
    for (k = 0; k < ds_vec_size(&x->tables); k++) {
        t = (shadow_table_t *)ds_vec_at(&x->tables, k);
        if (!t->copy->disk || t->copy->last_id != t->table->last_id) return DB_DONE;
    }
    for (k = 0; k < ds_vec_size(&x->tables); k++) {
        t = (shadow_table_t *)ds_vec_at(&x->tables, k);
        db_disk_drop(db, t->table);
        t->table->disk = t->copy->disk;
        t->copy->disk = NULL;
        t->table->holes = t->copy->holes;
        t->table->write_serial += t->copy->write_serial - t->serial;
    }
    db->live_index = x->index;
    x->index = NULL;
    db->logged_changes = x->logged;
    db->stream_serial = x->serial;
    if (x->unrunnable && db_paged_state_of(db)) db->paged->runs_blocked = 1;
    for (k = 0; k < ds_vec_size(&x->markers); k++) {
        pair = (unsigned long *)ds_vec_at(&x->markers, k);
        (void)db_prepared_marker(db, pair[0], pair[1]);
    }
    /* The marker's place in the slots' history, as the replay heals it:
     * a compaction's image, its count and tag read before the tag ended
     * the copy of its bytes. */
    if (db_retention_wants(db, x->serial)) db_retention_heal(db, 'P', x->serial, NULL, 5);
    x->installed = 1;
    return DB_OK;
}

int db_paged_shadow_installed(const db_paged_shadow_t *x)
{
    return x && x->installed;
}

void db_translation_shadow(db_translation_t *t, db_paged_shadow_t *x)
{
    if (t) t->shadow = x;
}

/* ---- the shadow against the replay (DSADB_TEST_SHADOW_CHECK) ---- */

static void shadow_differs(const char *table, const char *what, unsigned long slot)
{
    fprintf(stderr, "dsadb: the background compaction's shadow differs from the replay: table %s, %s (%lu)\n",
            table, what, slot);
    abort();
}

static int value_differs(const db_value_t *a, const db_value_t *b)
{
    if (a->type != b->type) return 1;
    if (a->type == DB_NULL) return 0;
    return db_compare_values(a, b) != 0;
}

static int range_differs(const disk_range_t *a, const disk_range_t *b)
{
    return a->start.page != b->start.page || a->start.offset != b->start.offset ||
           a->ids.previous != b->ids.previous || a->ids.maximum != b->ids.maximum ||
           a->ids.explicit_ids != b->ids.explicit_ids || a->live_count != b->live_count ||
           a->count != b->count || a->first_slot != b->first_slot || a->first_id != b->first_id ||
           a->last_id != b->last_id || a->estimate != b->estimate || value_differs(&a->key_min, &b->key_min) ||
           value_differs(&a->key_max, &b->key_max);
}

static int compare_words(const void *a, const void *b)
{
    unsigned long x, y;
    x = *(const unsigned long *)a;
    y = *(const unsigned long *)b;
    return x < y ? -1 : x > y;
}

/* The slots of a set's codes, every key (a superset may repeat one):
 * sorted, each once. */
static size_t code_set(db_tail_t *t, size_t set, unsigned long **slots, size_t *capacity)
{
    size_t count, i, n;
    count = 0;
    if (db_tail_code_slots(t, set, 0, ~0UL, slots, &count, capacity) != DB_OK) return (size_t)-1;
    if (!count) return 0;
    qsort(*slots, count, sizeof(**slots), compare_words);
    for (i = n = 1; i < count; i++)
        if ((*slots)[i] != (*slots)[n - 1]) (*slots)[n++] = (*slots)[i];
    return n;
}

static void compare_tails(db_t *db, const db_table_t *table, db_disk_table_t *a, db_disk_table_t *b)
{
    live_version_t x, y;
    unsigned long slot, owner_a, owner_b, *sa, *sb;
    size_t i, na, nb, ca, cb;
    db_status_t fa, fb;
    if (!a->tail != !b->tail) shadow_differs(table->name, "a tail", 0);
    if (!a->tail) return;
    if (db_tail_count(a->tail->rows) != db_tail_count(b->tail->rows))
        shadow_differs(table->name, "the tail's slots", db_tail_count(a->tail->rows));
    if (db_tail_edited(a->tail->rows) != db_tail_edited(b->tail->rows))
        shadow_differs(table->name, "the tail's edits", db_tail_edited(a->tail->rows));
    if (ds_rh_map_size(&a->tail->blocks) != ds_rh_map_size(&b->tail->blocks))
        shadow_differs(table->name, "the changed blocks", (unsigned long)ds_rh_map_size(&a->tail->blocks));
    for (slot = 0; slot < a->slots; slot++) {
        const disk_range_t *ra, *rb;
        unsigned long block;
        fa = db_tail_find(a->tail->rows, slot, &x);
        fb = db_tail_find(b->tail->rows, slot, &y);
        if (fa != fb) shadow_differs(table->name, "a slot's version", slot);
        if (fa == DB_ROW && (x.page != y.page || x.offset != y.offset || x.id != y.id || x.key != y.key ||
                             x.edited != y.edited))
            shadow_differs(table->name, "a slot's version", slot);
        if (fa == DB_ROW && table->primary != DB_NONE && x.page != (live_u32_t)U32_MAX_VALUE) {
            fa = db_tail_owner(a->tail->rows, x.key, &owner_a);
            fb = db_tail_owner(b->tail->rows, y.key, &owner_b);
            if (fa != fb || (fa == DB_ROW && owner_a != owner_b)) shadow_differs(table->name, "a key's owner", slot);
        }
        block = slot / DISK_RANGE_ROWS;
        if (slot % DISK_RANGE_ROWS || slot >= a->base_slots) continue;
        ra = (const disk_range_t *)ds_rh_map_get(&a->tail->blocks, &block);
        rb = (const disk_range_t *)ds_rh_map_get(&b->tail->blocks, &block);
        if (!ra != !rb || (ra && range_differs(ra, rb))) shadow_differs(table->name, "a changed block", block);
    }
    if (db_tail_coded(a->tail->rows) != db_tail_coded(b->tail->rows) ||
        db_tail_code_set_count(a->tail->rows) != db_tail_code_set_count(b->tail->rows))
        shadow_differs(table->name, "the codes", 0);
    sa = sb = NULL;
    ca = cb = 0;
    for (i = 0; db_tail_coded(a->tail->rows) && i < db_tail_code_set_count(a->tail->rows); i++) {
        na = code_set(a->tail->rows, i, &sa, &ca);
        nb = code_set(b->tail->rows, i, &sb, &cb);
        if (na != nb || (na && na != (size_t)-1 && memcmp(sa, sb, na * sizeof(*sa))))
            shadow_differs(table->name, "a set's codes", (unsigned long)i);
    }
    db_free(db, sa);
    db_free(db, sb);
}

void db_paged_shadow_compare(db_paged_shadow_t *x)
{
    db_t *db;
    size_t k, i;
    db_live_index_stats_t replayed, shadowed;
    db_isnap_t *index;
    if (!x || x->failed || !x->serial_set) return;
    db = x->db;
    for (k = 0; k < ds_vec_size(&x->tables); k++) {
        shadow_table_t *t;
        db_disk_table_t *a, *b;
        t = (shadow_table_t *)ds_vec_at(&x->tables, k);
        a = t->table->disk;
        b = t->copy->disk;
        if (!a || !b) shadow_differs(t->table->name, "pages", 0);
        if (t->table->last_id != t->copy->last_id) shadow_differs(t->table->name, "the last ID", t->copy->last_id);
        if (t->table->holes != t->copy->holes) shadow_differs(t->table->name, "the holes", t->copy->holes);
        if (a->slots != b->slots || a->base_slots != b->base_slots || a->base_last != b->base_last ||
            a->explicit_ids != b->explicit_ids || a->start != b->start || a->end != b->end || a->space != b->space ||
            a->key64 != b->key64 || a->key_groups != b->key_groups || a->ordered_keys != b->ordered_keys ||
            a->estimate != b->estimate || memcmp(a->meta, b->meta, sizeof(a->meta)) ||
            a->secondary.count != b->secondary.count)
            shadow_differs(t->table->name, "the pages' directory", b->slots);
        if (ds_vec_size(&a->ranges) != ds_vec_size(&b->ranges))
            shadow_differs(t->table->name, "the ranges", (unsigned long)ds_vec_size(&b->ranges));
        for (i = 0; i < ds_vec_size(&a->ranges); i++)
            if (range_differs((const disk_range_t *)ds_vec_at(&a->ranges, i),
                              (const disk_range_t *)ds_vec_at(&b->ranges, i)))
                shadow_differs(t->table->name, "a range", (unsigned long)i);
        compare_tails(db, t->table, a, b);
    }
    if (db->logged_changes != x->logged) shadow_differs("-", "the changes logged", x->logged);
    if (db->stream_serial != x->serial) shadow_differs("-", "the serial", x->serial);
    if (x->unrunnable != (db->paged && db->paged->runs_blocked)) shadow_differs("-", "runs blocked", 0);
    (void)db_live_index_stats(db, &replayed);
    index = db->live_index;
    db->live_index = x->index;
    (void)db_live_index_stats(db, &shadowed);
    db->live_index = index;
    if (memcmp(&replayed, &shadowed, sizeof(replayed))) shadow_differs("-", "the index's counts", 0);
}

#include "paged_writer.inc"
