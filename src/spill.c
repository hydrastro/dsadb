#define _POSIX_C_SOURCE 200809L
#include "internal.h"
#include "cipher.h"
#include <dsa/algorithms/sort.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <stdio.h>

/* Two input tapes alternate runs. Each merge pass writes alternate runs
 * to the other pair, so even one-row runs need at most four open files.
 * The native scalar encoding is private to one cursor in this process.
 * An encrypted store's tapes are sealed (cipher.c): each is written once,
 * from its start, under a nonce of its own, then read from its start. */
typedef struct tape {
    FILE *f;
    unsigned long at;               /* The next byte's offset, written or read. */
    unsigned long block;            /* stream's block of the key stream, + 1 (0: none). */
    unsigned char nonce[12], stream[64];
} tape_t;

typedef struct db_spill {
    tape_t tape[4];
    char buffers[4][1024];
    size_t runs;
    int exhausted;
    unsigned int base;
    db_keyring_t *keys;             /* An encrypted store's: the tapes sealed. */
} db_spill_t;

static void tape_seal(db_spill_t *p, tape_t *t, unsigned char *data, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++, t->at++) {
        if (t->block != t->at / 64 + 1) {
            db_keyring_block(p->keys, t->nonce, t->at / 64, t->stream);
            t->block = t->at / 64 + 1;
        }
        data[i] ^= t->stream[t->at % 64];
    }
}

static int tape_write(db_spill_t *p, tape_t *t, const void *data, size_t n)
{
    unsigned char chunk[256];
    const unsigned char *in;
    size_t k;
    if (!p->keys) return fwrite(data, 1, n, t->f) == n;
    in = (const unsigned char *)data;
    while (n) {
        k = n < sizeof(chunk) ? n : sizeof(chunk);
        memcpy(chunk, in, k);
        tape_seal(p, t, chunk, k);
        if (fwrite(chunk, 1, k, t->f) != k) return 0;
        in += k;
        n -= k;
    }
    return 1;
}

static int tape_putc(db_spill_t *p, tape_t *t, int c)
{
    unsigned char b;
    b = (unsigned char)c;
    if (p->keys) tape_seal(p, t, &b, 1);
    return fputc(b, t->f) != EOF;
}

static int tape_read(db_spill_t *p, tape_t *t, void *data, size_t n)
{
    if (fread(data, 1, n, t->f) != n) return 0;
    if (p->keys) tape_seal(p, t, (unsigned char *)data, n);
    return 1;
}

static int tape_getc(db_spill_t *p, tape_t *t)
{
    unsigned char b;
    int c;
    c = fgetc(t->f);
    if (c == EOF || !p->keys) return c;
    b = (unsigned char)c;
    tape_seal(p, t, &b, 1);
    return b;
}

static db_status_t io_error(db_stmt_t *s)
{
    return db_fail(s->db, DB_IO, 0, "temporary sort file I/O failed");
}

/* A byte distinct from every type tag delimits a run. Merging can discard
 * duplicate records without seeking back to patch a run length. An actual
 * EOF inside a run always signals an I/O error. */
#define RUN_END 255
#define FIXED_CHAR_TAG 254
/* A string under a collation (F690): its tag byte follows. */
#define COLLATED_TAG 253

static db_status_t new_tape(db_stmt_t *s, FILE **out)
{
    static const char suffix[] = "/dsadb-sort-XXXXXX";
    char *path;
    const char *directory;
    size_t n;
    int fd, rc;
    db_stat_temp_file(s->db, 0);
    directory = s->temp_directory;
    if (!directory) {
        *out = tmpfile();
        if (*out) return DB_OK;
        /* Some isolated builds have TMPDIR but no system /tmp. Do not
         * mask permission, descriptor or storage errors. */
        if (errno != ENOENT) return io_error(s);
        directory = getenv("TMPDIR");
        if (!directory || !*directory) return io_error(s);
    }
    n = strlen(directory);
    if (n > DB_NONE - sizeof(suffix)) return db_fail(s->db, DB_LIMIT, 0, "temporary path too long");
    path = (char *)db_alloc(s->db, n + sizeof(suffix));
    if (!path) return db_alloc_error(s->db);
    memcpy(path, directory, n);
    memcpy(path+n, suffix, sizeof(suffix));
    fd = mkstemp(path);
    if (fd >= 0) {
        do { rc = unlink(path); } while (rc < 0 && errno == EINTR);
        if (rc < 0) { (void)close(fd); fd = -1; }
    }
    db_free(s->db, path);
    if (fd < 0) return db_fail(s->db, DB_IO, 0, "cannot create anonymous sort file in temporary directory");
    *out = fdopen(fd, "w+b");
    if (!*out) { (void)close(fd); return io_error(s); }
    return DB_OK;
}

static db_status_t output_tape(db_stmt_t *s, unsigned int i, tape_t **out)
{
    db_spill_t *p;
    db_status_t status;
    p = s->spill;
    if (!p->tape[i].f) {
        status = new_tape(s, &p->tape[i].f);
        if (status != DB_OK) return status;
        if (fcntl(fileno(p->tape[i].f), F_SETFD, FD_CLOEXEC) < 0) return io_error(s);
        if (setvbuf(p->tape[i].f, p->buffers[i], _IOFBF, sizeof(p->buffers[i])) != 0)
            return io_error(s);
        p->tape[i].at = p->tape[i].block = 0;
        if (p->keys && !db_keyring_nonce(p->keys, p->tape[i].nonce)) return io_error(s);
    }
    *out = &p->tape[i];
    return DB_OK;
}

void db_sort_release_batch(db_stmt_t *s)
{
    db_free_text(s->db, &s->batch_text);
}

void db_sort_close(db_stmt_t *s)
{
    unsigned int i;
    db_sort_release_batch(s);
    db_free_text(s->db, &s->run_text);
    s->run_text_bytes = 0;
    s->run_cursor = NULL;
    s->run_room = 0;
    if (!s->spill) return;
    for (i = 0; i < 4; i++)
        if (s->spill->tape[i].f) {
            long size;
            size = ftell(s->spill->tape[i].f);
            if (size > 0) s->db->stat_temp_bytes += (double)size;
            fclose(s->spill->tape[i].f);
        }
    db_wipe(s->spill->tape, sizeof(s->spill->tape));
    db_free(s->db, s->spill);
    s->spill = NULL;
}

static int write_row(db_spill_t *p, tape_t *f, const db_value_t *row, size_t width)
{
    size_t i;
    for (i = 0; i < width; i++) {
        int tag;
        tag = row[i].type == DB_TEXT && row[i].u.basic.integer ? FIXED_CHAR_TAG : (int)row[i].type;
        if (row[i].type == DB_TEXT && row[i].zone) {
            /* A collation's or an enumerated type's tag. */
            if (!tape_putc(p, f, COLLATED_TAG) || !tape_putc(p, f, (row[i].zone >> 8) & 0xFF) ||
                !tape_putc(p, f, row[i].zone & 0xFF)) return 0;
        }
        if (!tape_putc(p, f, tag)) return 0;
        if (db_is_string(row[i].type)) {
            if (!tape_write(p, f, &row[i].u.basic.text.size, sizeof(size_t))) return 0;
            if (row[i].u.basic.text.size &&
                !tape_write(p, f, row[i].u.basic.text.data, row[i].u.basic.text.size)) return 0;
        } else if (db_is_temporal(row[i].type)) {
            if (!tape_write(p, f, &row[i].u.temporal, sizeof(db_temporal_t))) return 0;
            if (db_has_zone(row[i].type) && !tape_write(p, f, &row[i].zone, sizeof(row[i].zone))) return 0;
        } else if (db_is_wide(row[i].type) || db_is_interval(row[i].type)) {
            if (!tape_write(p, f, &row[i].u.num, sizeof(db_number_t))) return 0;
        } else if (row[i].type == DB_INTERVAL) {
            if (!tape_write(p, f, &row[i].u.pgi, sizeof(row[i].u.pgi))) return 0;
        } else if (row[i].type == DB_DOUBLE) {
            if (!tape_write(p, f, &row[i].u.real, sizeof(double))) return 0;
        } else if ((int)row[i].type == DB_PAIR) {
            if (!tape_write(p, f, &row[i].u.pair, sizeof(row[i].u.pair))) return 0;
        } else if (row[i].type != DB_NULL &&
                   !tape_write(p, f, &row[i].u.basic.integer, sizeof(long))) return 0;
    }
    return 1;
}

static db_status_t read_row(db_stmt_t *s, tape_t *f, db_value_t *row, db_text_block_t **owned)
{
    db_spill_t *p;
    size_t i, n;
    int type;
    db_text_block_t *block;
    p = s->spill;
    type = tape_getc(p, f);
    if (type == RUN_END) return DB_DONE;
    for (i = 0; i < s->result_width; i++) {
        if (i) type = tape_getc(p, f);
        db_value_clear(&row[i]);
        if (type == COLLATED_TAG) {
            int high, low;
            high = tape_getc(p, f);
            low = tape_getc(p, f);
            type = tape_getc(p, f);
            if (high == EOF || low == EOF || type == EOF) return io_error(s);
            row[i].zone = (short)((high << 8) | low);
        }
        if (type == FIXED_CHAR_TAG) {
            type = DB_TEXT;
            row[i].u.basic.integer = 1;
        }
        if ((type < DB_NULL || type > DB_LAST_TYPE) && type != DB_PAIR && !db_is_collection(type))
            return io_error(s);
        row[i].type = (db_type_t)type;
        if (db_is_string(type)) {
            if (!tape_read(p, f, &n, sizeof(n)) || n > DB_NONE - sizeof(*block))
                return io_error(s);
            row[i].u.basic.text.size = n;
            row[i].u.basic.text.data = "";
            if (n) {
                block = (db_text_block_t *)db_alloc(s->db, sizeof(*block) + n);
                if (!block) return db_alloc_error(s->db);
                block->next = *owned;
                *owned = block;
                row[i].u.basic.text.data = (const char *)(block + 1);
                if (!tape_read(p, f, block + 1, n)) return io_error(s);
            }
        } else if (db_is_temporal(type)) {
            if (!tape_read(p, f, &row[i].u.temporal, sizeof(db_temporal_t))) return io_error(s);
            if (db_has_zone(type) && !tape_read(p, f, &row[i].zone, sizeof(row[i].zone))) return io_error(s);
        } else if (db_is_wide(type) || db_is_interval(type)) {
            if (!tape_read(p, f, &row[i].u.num, sizeof(db_number_t))) return io_error(s);
        } else if (type == DB_INTERVAL) {
            if (!tape_read(p, f, &row[i].u.pgi, sizeof(row[i].u.pgi))) return io_error(s);
        } else if (type == DB_DOUBLE) {
            if (!tape_read(p, f, &row[i].u.real, sizeof(double))) return io_error(s);
        } else if (type == DB_PAIR) {
            if (!tape_read(p, f, &row[i].u.pair, sizeof(row[i].u.pair))) return io_error(s);
        } else if (type != DB_NULL && !tape_read(p, f, &row[i].u.basic.integer, sizeof(long)))
            return io_error(s);
    }
    return DB_ROW;
}

typedef struct indirect_order {
    ds_vec_compare_func_t compare;
    void *user;
} indirect_order_t;

static int compare_indirect(const void *a, const void *b, void *user)
{
    const indirect_order_t *order;
    order = (const indirect_order_t *)user;
    return order->compare(*(void *const *)a, *(void *const *)b, order->user);
}

/* Position i receives the record now at pointers[i]: move each record
 * once along the permutation's cycles, marking filled positions NULL. */
static void permute(unsigned char *base, size_t size, void **pointers, size_t n, unsigned char *hold)
{
    size_t i, j, next;
    for (i = 0; i < n; i++) {
        if (!pointers[i] || pointers[i] == base + i * size) continue;
        memcpy(hold, base + i * size, size);
        j = i;
        for (;;) {
            next = (size_t)((unsigned char *)pointers[j] - base) / size;
            pointers[j] = NULL;
            if (next == i) { memcpy(base + j * size, hold, size); break; }
            memcpy(base + j * size, base + next * size, size);
            j = next;
        }
    }
}

/* Sort wide records by sorting pointers to them (a stable merge sort),
 * then move each record once along the permutation's cycles. Without
 * memory for the pointers, fall back to the in-place heap sort. */
void db_sort_records(db_t *db, ds_vec_t *vec, ds_vec_compare_func_t compare, void *user)
{
    indirect_order_t order;
    unsigned char *base, *hold;
    void **pointers, **scratch;
    size_t n, size, i;
    db_error_t saved_error;
    db_status_t saved_kind;
    n = ds_vec_size(vec);
    if (n < 2) return;
    size = vec->elem_size;
    saved_error = db->error;
    saved_kind = db->allocation_error;
    pointers = n <= DB_NONE / (2 * sizeof(void *)) ?
               (void **)db_alloc(db, 2 * n * sizeof(void *)) : NULL;
    hold = pointers ? (unsigned char *)db_alloc(db, size) : NULL;
    if (!hold) {
        db_free(db, pointers);
        db->error = saved_error;
        db->allocation_error = saved_kind;
        ds_vec_sort(vec, compare, user);
        return;
    }
    scratch = pointers + n;
    base = (unsigned char *)ds_vec_data(vec);
    for (i = 0; i < n; i++) pointers[i] = base + i * size;
    order.compare = compare;
    order.user = user;
    ds_merge_sort(pointers, n, sizeof(void *), compare_indirect, &order, scratch);
    permute(base, size, pointers, n, hold);
    db_free(db, hold);
    db_free(db, pointers);
}

typedef db_keyed_t keyed_record_t;

/* A stable LSD radix sort of the records by key, one byte per pass:
 * every byte's counts come from one read, and bytes all records share
 * take no pass. Keys are 64-bit here (radix_run checks). */
static void radix_records(keyed_record_t *items, size_t n, keyed_record_t *scratch)
{
    size_t counts[8][256], *count, i, pass, sum, c;
    keyed_record_t *from, *to, *swap;
    unsigned long key;
    unsigned int shift;
    memset(counts, 0, sizeof(counts));
    for (i = 0; i < n; i++) {
        key = items[i].key;
        for (pass = 0; pass < 8; pass++) counts[pass][(key >> (8 * pass)) & 255]++;
    }
    from = items;
    to = scratch;
    for (pass = 0; pass < 8; pass++) {
        count = counts[pass];
        shift = (unsigned int)(8 * pass);
        if (count[(from[0].key >> shift) & 255] == n) continue;
        for (i = sum = 0; i < 256; i++) { c = count[i]; count[i] = sum; sum += c; }
        for (i = 0; i < n; i++) to[count[(from[i].key >> shift) & 255]++] = from[i];
        swap = from; from = to; to = swap;
    }
    if (from != items) memcpy(items, from, n * sizeof(*items));
}

/* INTEGER and short string sort keys: stable radix passes from the last
 * key to the first, each placing NULLs and direction as db_compare_order
 * does; DISTINCT's tuple tie-breaker comes last. A string of at most six
 * bytes (CHAR without its trailing spaces) keys as its bytes, zero
 * padded, then its length: the order db_compare_values gives. BIGINT and
 * DECIMAL of scale 0 (and INTEGERs among them) key as their 64-bit value,
 * DOUBLE as its bits ordered (sign flipped, negatives inverted), NULLs
 * then placed by one more pass. 0 when a key is of another type or a
 * longer string. */
#define RADIX_KEYS 8
#define RADIX_SIGN (1UL << 31 << 31 << 1)

/* A wide key's 64 bits in value order; 0 when it has none (a fraction,
 * or past 64 bits). */
int db_wide_key(const db_value_t *v, int type, unsigned long *out)
{
    unsigned long m;
    int i;
    if (type == DB_DOUBLE) {
        unsigned long bits;
        if (v->type != DB_DOUBLE || sizeof(double) != sizeof(unsigned long)) return 0;
        memcpy(&bits, &v->u.real, sizeof(bits));
        if (v->u.real == 0) bits = 0;      /* -0.0 is 0.0. */
        *out = bits & RADIX_SIGN ? ~bits : bits | RADIX_SIGN;
        return 1;
    }
    if (v->type == DB_INTEGER) {
        *out = v->u.basic.integer < 0 ? RADIX_SIGN - (0UL - (unsigned long)v->u.basic.integer) :
                                        RADIX_SIGN + (unsigned long)v->u.basic.integer;
        return 1;
    }
    if ((v->type != DB_BIGINT && v->type != DB_DECIMAL) || v->u.num.scale) return 0;
    for (i = DB_PRECISION / 2 - 1; i >= 10; i--)
        if (v->u.num.pair[i]) return 0;
    /* Under 18 * 10^18 (the top pair under 18): within 64 bits. */
    if (v->u.num.pair[9] >= 18) return 0;
    m = 0;
    for (i = 9; i >= 0; i--) m = m * 100UL + v->u.num.pair[i];
    if (v->u.num.negative ? m > RADIX_SIGN : m >= RADIX_SIGN) return 0;
    *out = v->u.num.negative ? RADIX_SIGN - m : RADIX_SIGN + m;
    return 1;
}

int db_radix_keys(db_keyed_t *items, size_t n, db_keyed_t *scratch, const size_t *slot,
                  const int *descending, const int *nulls_first, size_t keys)
{
    const db_value_t *v;
    unsigned long key, top;
    size_t i, k;
    if (sizeof(unsigned long) < 8) return 0;
    for (k = keys; k-- > 0;) {
        int type;
        /* Values map to 1 .. 2^32 (INTEGER) or 1 .. 2^56 (strings), NULL
         * below or above them. */
        type = DB_INTEGER;
        for (i = 0; i < n; i++) {
            v = (const db_value_t *)items[i].record + slot[k];
            if (v->type != DB_NULL) { type = (int)v->type; break; }
        }
        if (type == DB_BIGINT || type == DB_DECIMAL || type == DB_DOUBLE) {
            /* The value's bits, then NULLs before or after them. */
            int nulls;
            nulls = 0;
            for (i = 0; i < n; i++) {
                v = (const db_value_t *)items[i].record + slot[k];
                if (v->type == DB_NULL) {
                    nulls = 1;
                    key = 0;
                } else if (!db_wide_key(v, type, &key)) return 0;
                items[i].key = descending[k] ? ~key : key;
            }
            radix_records(items, n, scratch);
            if (!nulls) continue;
            for (i = 0; i < n; i++) {
                v = (const db_value_t *)items[i].record + slot[k];
                items[i].key = (unsigned long)((v->type == DB_NULL) != (nulls_first[k] != 0));
            }
            radix_records(items, n, scratch);
            continue;
        }
        top = type == DB_INTEGER ? (unsigned long)DB_INTEGER_MAX - (unsigned long)DB_INTEGER_MIN + 2UL :
              (1UL << 28 << 28) + 1UL;
        for (i = 0; i < n; i++) {
            v = (const db_value_t *)items[i].record + slot[k];
            if (v->type == DB_NULL) key = nulls_first[k] ? 0 : top;
            else if (v->type == DB_INTEGER && type == DB_INTEGER) {
                key = (unsigned long)(v->u.basic.integer - DB_INTEGER_MIN) + 1UL;
                if (descending[k]) key = top - key;
            } else if ((v->type == DB_TEXT || v->type == DB_BINARY) && (int)v->type == type && !v->zone) {
                /* Bytes order a string only under the default collation. */
                const unsigned char *bytes;
                size_t length, j;
                bytes = (const unsigned char *)v->u.basic.text.data;
                length = v->u.basic.text.size;
                if (v->type == DB_TEXT && v->u.basic.integer) while (length && bytes[length - 1] == ' ') length--;
                if (length > 6) break;
                key = 0;
                for (j = 0; j < 6; j++) key = (key << 8) | (j < length ? bytes[j] : 0);
                key = (key << 8) | length;
                key = descending[k] ? top - 1 - key : key + 1;
            } else break;
            items[i].key = key;
        }
        if (i < n) return 0;
        radix_records(items, n, scratch);
    }
    return 1;
}

static int radix_run(db_stmt_t *s)
{
    db_t *db;
    db_order_t *order;
    keyed_record_t *items, *scratch;
    unsigned char *base, *hold;
    void **pointers;
    db_error_t saved_error;
    db_status_t saved_kind;
    size_t n, size, i, keys, k, slot[RADIX_KEYS];
    int descending[RADIX_KEYS], nulls_first[RADIX_KEYS];
    db = s->db;
    n = ds_vec_size(&s->results);
    keys = ds_vec_size(&s->order) + (s->sorted_distinct ? s->result_width : 0);
    if (sizeof(unsigned long) < 8 || keys > RADIX_KEYS || n < 2 ||
        n > DB_NONE / (2 * sizeof(keyed_record_t)))
        return 0;
    order = (db_order_t *)ds_vec_data(&s->order);
    for (k = 0; k < keys; k++) {
        if (k < ds_vec_size(&s->order)) {
            slot[k] = order[k].slot;
            descending[k] = order[k].descending;
            nulls_first[k] = order[k].nulls_first;
        } else {
            slot[k] = k - ds_vec_size(&s->order);
            descending[k] = 0;
            nulls_first[k] = 1;
        }
    }
    size = s->results.elem_size;
    base = (unsigned char *)ds_vec_data(&s->results);
    saved_error = db->error;
    saved_kind = db->allocation_error;
    items = (keyed_record_t *)db_alloc(db, 2 * n * sizeof(keyed_record_t));
    hold = items ? (unsigned char *)db_alloc(db, size) : NULL;
    if (!hold) {
        db_free(db, items);
        db->error = saved_error;
        db->allocation_error = saved_kind;
        return 0;
    }
    scratch = items + n;
    for (i = 0; i < n; i++) items[i].record = base + i * size;
    if (!db_radix_keys(items, n, scratch, slot, descending, nulls_first, keys)) {
        db_free(db, hold);
        db_free(db, items);
        return 0;
    }
    /* Reuse the scratch half as the pointer array. */
    pointers = (void **)scratch;
    for (i = 0; i < n; i++) pointers[i] = items[i].record;
    permute(base, size, pointers, n, hold);
    db_free(db, hold);
    db_free(db, items);
    return 1;
}

/* Input that arrives in order, such as rows read in primary key order,
 * needs no sort. Unordered input fails this check within a few rows. */
static int in_order(db_stmt_t *s)
{
    size_t i, count;
    count = ds_vec_size(&s->results);
    for (i = 1; i < count; i++)
        if (db_compare_order(ds_vec_at(&s->results, i - 1), ds_vec_at(&s->results, i), s) > 0) return 0;
    return 1;
}

static void sort_run(db_stmt_t *s)
{
    size_t read, keep, count;
    void *row, *previous;
    if (!in_order(s) && !radix_run(s)) db_sort_records(s->db, &s->results, db_compare_order, s);
    count = ds_vec_size(&s->results);
    if (!s->sorted_distinct || count < 2) return;
    keep = 1;
    for (read = 1; read < count; read++) {
        row = ds_vec_at(&s->results, read);
        previous = ds_vec_at(&s->results, keep - 1);
        if (!db_compare_order(previous, row, s)) continue;
        if (read != keep) ds_vec_set(&s->results, keep, row);
        keep++;
    }
    ds_vec_resize(&s->results, keep, NULL);
    s->sort_stats.duplicates_removed += count - keep;
}

static db_status_t flush_run(db_stmt_t *s)
{
    size_t i, count;
    tape_t *f;
    db_status_t status;
    count = ds_vec_size(&s->results);
    if (!count) return DB_OK;
    if (!s->spill) {
        s->spill = (db_spill_t *)db_calloc(s->db, 1, sizeof(*s->spill));
        if (!s->spill) return db_alloc_error(s->db);
        s->spill->keys = db_store_keys(s->db);
    }
    status = output_tape(s, (unsigned int)(s->spill->runs % 2), &f);
    if (status != DB_OK) return status;
    sort_run(s);
    count = ds_vec_size(&s->results);
    for (i = 0; i < count; i++)
        if (!write_row(s->spill, f, (const db_value_t *)ds_vec_at(&s->results, i), s->result_width))
            return io_error(s);
    if (!tape_putc(s->spill, f, RUN_END)) return io_error(s);
    s->spill->runs++;
    s->sort_stats.method = DB_SORT_EXTERNAL;
    s->sort_stats.initial_runs++;
    ds_vec_clear(&s->results);
    db_free_text(s->db, &s->run_text);
    s->run_text_bytes = 0;
    s->run_cursor = NULL;
    s->run_room = 0;
    return DB_OK;
}

static db_status_t append_owned(db_stmt_t *s, const db_value_t *values)
{
    db_value_t *row;
    db_status_t status;
    row = (db_value_t *)ds_vec_emplace(&s->results);
    if (!row) return db_alloc_error(s->db);
    memcpy(row, values, s->results.elem_size);
    status = db_hold_run_text(s, row, s->result_width);
    if (status != DB_OK) ds_vec_pop(&s->results, NULL);
    return status;
}

db_status_t db_sort_append(db_stmt_t *s, const db_value_t *values)
{
    size_t count;
    db_status_t status;
    s->sort_stats.input_rows++;
    if (s->sort_stats.method == DB_SORT_NONE) s->sort_stats.method = DB_SORT_MEMORY;
    count = ds_vec_size(&s->results);
    if (s->sort_memory && count && (s->run_text_bytes >= s->sort_memory ||
        count >= (s->sort_memory - s->run_text_bytes) / s->results.elem_size)) {
        status = flush_run(s);
        if (status != DB_OK) return status;
    }
    status = append_owned(s, values);
    if (status != DB_LIMIT || !s->sort_memory || !ds_vec_size(&s->results)) return status;
    status = flush_run(s);
    if (status != DB_OK) return status;
    db_clear_error(s->db);
    return append_owned(s, values);
}

static db_status_t rewind_inputs(db_stmt_t *s)
{
    unsigned int i;
    tape_t *t;
    for (i = 0; i < 2; i++) {
        t = &s->spill->tape[s->spill->base + i];
        if (t->f && (fflush(t->f) != 0 || fseek(t->f, 0L, SEEK_SET) != 0)) return io_error(s);
        t->at = 0;
    }
    return DB_OK;
}

static db_status_t merge_pair(db_stmt_t *s, tape_t *out, int has_right, db_value_t *cells)
{
    tape_t *input[2];
    db_value_t *row[2];
    db_text_block_t *owned[2];
    db_status_t state[2], status;
    unsigned int pick, i;
    int cmp, equal;
    input[0] = &s->spill->tape[s->spill->base];
    input[1] = &s->spill->tape[s->spill->base + 1];
    row[0] = cells; row[1] = cells + s->result_width;
    owned[0] = owned[1] = NULL;
    state[0] = read_row(s, input[0], row[0], &owned[0]);
    state[1] = DB_DONE;
    if (has_right && state[0] == DB_ROW)
        state[1] = read_row(s, input[1], row[1], &owned[1]);
    status = DB_OK;
    for (;;) {
        for (i = 0; i < 2; i++)
            if (state[i] != DB_ROW && state[i] != DB_DONE) status = state[i];
        if (status != DB_OK || (state[0] == DB_DONE && state[1] == DB_DONE)) break;
        if (DB_INTERRUPTED(s->db)) { status = DB_CANCELLED; break; }
        cmp = state[0] == DB_DONE ? 1 : state[1] == DB_DONE ? -1 :
              db_compare_order(row[0], row[1], s);
        pick = cmp > 0;
        equal = s->sorted_distinct && !cmp;
        if (!write_row(s->spill, out, row[pick], s->result_width)) { status = io_error(s); break; }
        /* The two inputs are individually unique. An equal pair advances both. */
        for (i = 0; i < 2; i++) {
            if (i != pick && !equal) continue;
            db_free_text(s->db, &owned[i]);
            state[i] = read_row(s, input[i], row[i], &owned[i]);
            if (state[i] != DB_ROW && state[i] != DB_DONE) { status = state[i]; break; }
        }
        if (equal) s->sort_stats.duplicates_removed++;
    }
    db_free_text(s->db, &owned[0]);
    db_free_text(s->db, &owned[1]);
    if (status == DB_OK && !tape_putc(s->spill, out, RUN_END)) status = io_error(s);
    return status;
}

static db_status_t merge_pass(db_stmt_t *s, db_value_t *cells)
{
    db_spill_t *p;
    tape_t *out;
    size_t runs, written;
    unsigned int i, dest;
    db_status_t status;
    p = s->spill;
    dest = 2 - p->base;
    written = 0;
    runs = p->runs;
    while (runs) {
        status = output_tape(s, dest + (unsigned int)(written % 2), &out);
        if (status != DB_OK) return status;
        status = merge_pair(s, out, runs > 1, cells);
        if (status != DB_OK) return status;
        runs -= runs > 1 ? 2 : 1;
        written++;
    }
    for (i = p->base; i < p->base + 2; i++) {
        long size;
        size = ftell(p->tape[i].f);
        if (size > 0) s->db->stat_temp_bytes += (double)size;
        fclose(p->tape[i].f);
        p->tape[i].f = NULL;
    }
    p->base = dest;
    p->runs = written;
    status = rewind_inputs(s);
    if (status == DB_OK) s->sort_stats.merge_passes++;
    return status;
}

db_status_t db_sort_read(db_stmt_t *s)
{
    db_spill_t *p;
    db_status_t status;
    p = s->spill;
    if (p->exhausted) return DB_DONE;
    status = read_row(s, &p->tape[p->base], s->candidate, &s->batch_text);
    if (status == DB_DONE) p->exhausted = 1;
    return status;
}

db_status_t db_sort_finish(db_stmt_t *s)
{
    db_spill_t *p;
    db_value_t *cells;
    db_status_t status;
    size_t i;
    p = s->spill;
    if (!p) {
        s->sort_stats.method = DB_SORT_MEMORY;
        sort_run(s);
        return DB_OK;
    }
    status = flush_run(s);
    ds_vec_destroy(&s->results);
    if (status != DB_OK) return status;
    status = rewind_inputs(s);
    if (status != DB_OK) return status;
    cells = (db_value_t *)db_alloc(s->db, 2 * s->results.elem_size);
    if (!cells) return db_alloc_error(s->db);
    while (p->runs > 1 && status == DB_OK) status = merge_pass(s, cells);
    db_free(s->db, cells);
    if (status != DB_OK) return status;
    for (i = 0; i < s->offset; i++) {
        status = db_sort_read(s);
        db_sort_release_batch(s);
        if (status == DB_DONE) break;
        if (status != DB_ROW) return status;
    }
    return DB_OK;
}

/* Iterate a private sorter with no OFFSET. Its owner holds the read guard. */
db_status_t db_sort_next_record(db_stmt_t *s, const db_value_t **row)
{
    db_status_t status;
    *row = NULL;
    if (s->spill) {
        db_sort_release_batch(s);
        status = db_sort_read(s);
        if (status == DB_ROW) *row = s->candidate;
        return status;
    }
    if (s->result_position == ds_vec_size(&s->results)) return DB_DONE;
    *row = (const db_value_t *)ds_vec_at(&s->results, s->result_position++);
    return DB_ROW;
}
