/* Column mirrors: a table's INTEGER columns as arrays, built when an
 * aggregate query scans the table and kept while the table is unchanged
 * (its write serial, layout, row count and holes). A query of COUNT(*),
 * COUNT, SUM, MIN, MAX and AVG of columns over one table, filtered by a
 * WHERE of comparisons between a column (or a column modulo a constant)
 * and constants or parameters, joined by AND, and grouped by at most one
 * such column, runs over the arrays a column at a time: no row is read.
 * Anything else takes the row path, as does every query with SET
 * columnar_scans = off.
 *
 * A write makes the mirror stale. When every write since the build was
 * a pure append (table.append_serial), the next query reads only the new
 * rows into the arrays, which grow by doubling; any other write makes it
 * build the columns it reads again, in one pass over the rows, about what
 * one scan of them costs. When builds in a row each answer a single query (a write comes
 * between every two queries), the table goes back to the row path until
 * two queries meet with no write between them. */
#include "internal.h"

#include <string.h>

/* A TEXT column's dictionary: each distinct string a code, from 0 in
 * the order the rows show them; the keys are the codes. */
typedef struct mirror_dict {
    size_t count, codes_cap;       /* Codes, and room for them. */
    size_t slots;                  /* Hash slots, a power of 2: code + 1, 0 empty. */
    size_t *table;
    unsigned long *hashes;         /* By code. */
    size_t *offsets, *sizes;       /* By code: the string in text. */
    char *text;
    size_t text_used, text_cap;
} mirror_dict_t;

typedef struct mirror_column {
    int built, failed;             /* failed: a value the arrays cannot hold. */
    int type;                      /* The column's: DB_INTEGER, DB_TEXT, or one mirror_type takes. */
    mirror_dict_t *dict;           /* DB_TEXT. */
    long *values;                  /* Keys (encode): in the values' order. */
    int scale;                     /* DB_DECIMAL: the column's, of every key (the value times ten to it). */
    unsigned char *valid;
    long low, high;                /* The valid values' range, when any is. */
    size_t count;                  /* Valid values. */
} mirror_column_t;

struct db_column_mirror {
    db_table_t *owner;
    unsigned long serial, version, last_id, appends;
    size_t rows, holes;
    size_t capacity;               /* Slots the arrays hold; rows <= capacity. */
    int ready;                     /* live[] and the stamps are the table's. */
    unsigned long uses;            /* Queries this build answered. */
    unsigned long builds, catch_ups; /* Since the mirror was made. */
    unsigned reuse;                /* Queries a build answers, expected, in sixteenths; 0: none yet (2). */
    unsigned long skipped;         /* Write serial + 1 at the last query sent to the row path. */
    struct db_column_mirror *next, *prev; /* The db's mirrors. */
    size_t bytes;                  /* Of arrays, as db->mirror_bytes counts them. */
    unsigned char *live;
    unsigned char *mask;           /* Scratch: the rows a WHERE keeps. */
    void *scratch;                 /* Scratch for callers, scratch_bytes long. */
    size_t scratch_bytes;
    mirror_column_t columns[DB_MAX_COLUMNS];
};

/* ---- keys: values as longs, in their order ------------------------------ */

/* INTEGER as itself. DATE, TIME and TIMESTAMP as microseconds from day 0
 * (a TIME's day is 0). DOUBLE as its bits, the negative ones' magnitude
 * flipped, so that the keys sort as the numbers do; -0.0 has no key (it
 * equals 0.0 but prints apart), nor do zoned datetimes, whose instant
 * is not their whole value. Keys need 64-bit longs and doubles. */
#define MICROS_PER_DAY micros_per_day()
#define DB_LONG_MAX_BITS ((long)(~0UL >> 1))
#define MAX_KEY_DAY 100000000L

/* Only called with 64-bit longs (mirror_type). */
static long micros_per_day(void)
{
    long day;
    day = 86400L;
    return day * 1000000L;
}

static int mirror_type(int type)
{
    if (type == DB_INTEGER) return 1;
    if (sizeof(long) < 8 || sizeof(double) != sizeof(long)) return 0;
    return type == DB_DATE || type == DB_TIME || type == DB_TIMESTAMP || type == DB_DOUBLE || type == DB_DECIMAL;
}

/* An exact value (or an INTEGER) as a DECIMAL column's key: its digits
 * times ten to the column's scale, when they fit a long and no digit is
 * lost; else 0. */
static int decimal_key(const db_value_t *v, int scale, long *out)
{
    unsigned long n;
    int i, s, negative;
    if (v->type == DB_INTEGER) {
        negative = v->u.basic.integer < 0;
        n = negative ? 0UL - (unsigned long)v->u.basic.integer : (unsigned long)v->u.basic.integer;
        s = 0;
    } else if (v->type == DB_DECIMAL) {
        negative = v->u.num.negative;
        s = v->u.num.scale;
        for (i = DB_PRECISION / 2 - 1; i >= 0 && !v->u.num.pair[i]; i--) {}
        for (n = 0; i >= 0; i--) {
            if (n > (ULONG_MAX - 99UL) / 100UL) return 0;
            n = n * 100UL + v->u.num.pair[i];
        }
    } else return 0;
    for (; s > scale; s--) {
        if (n % 10UL) return 0;
        n /= 10UL;
    }
    for (; s < scale; s++) {
        if (n > ULONG_MAX / 10UL) return 0;
        n *= 10UL;
    }
    if (n > (unsigned long)LONG_MAX) return 0;
    *out = negative ? -(long)n : (long)n;
    return 1;
}

static void decimal_value(long key, int scale, db_value_t *out)
{
    unsigned long n;
    int i;
    db_value_clear(out);
    out->type = DB_DECIMAL;
    out->u.num.negative = (unsigned char)(key < 0);
    out->u.num.scale = (unsigned char)scale;
    n = key < 0 ? 0UL - (unsigned long)key : (unsigned long)key;
    for (i = 0; n; i++) {
        out->u.num.pair[i] = (unsigned char)(n % 100UL);
        n /= 100UL;
    }
}

static int encode(const db_value_t *v, int type, int scale, long *out)
{
    if (type == DB_DECIMAL) return decimal_key(v, scale, out);
    if ((int)v->type != type) return 0;
    switch (type) {
    case DB_INTEGER:
        *out = v->u.basic.integer;
        return 1;
    case DB_DOUBLE: {
        long bits;
        memcpy(&bits, &v->u.real, sizeof(bits));
        if (bits < 0) {
            if (v->u.real == 0) return 0;
            bits ^= DB_LONG_MAX_BITS;
        }
        *out = bits;
        return 1;
    }
    case DB_DATE: case DB_TIME: case DB_TIMESTAMP: {
        const db_temporal_t *x;
        x = &v->u.temporal;
        if (x->day <= -MAX_KEY_DAY || x->day >= MAX_KEY_DAY || x->second < 0 || x->second >= 86400 ||
            x->microsecond < 0 || x->microsecond >= 1000000)
            return 0;
        *out = x->day * MICROS_PER_DAY + x->second * 1000000L + x->microsecond;
        return 1;
    }
    default:
        return 0;
    }
}

static void decode(long key, int type, int scale, db_value_t *out)
{
    if (type == DB_DECIMAL) {
        decimal_value(key, scale, out);
        return;
    }
    db_value_clear(out);
    out->type = (db_type_t)type;
    if (type == DB_INTEGER) out->u.basic.integer = key;
    else if (type == DB_DOUBLE) {
        if (key < 0) key ^= DB_LONG_MAX_BITS;
        memcpy(&out->u.real, &key, sizeof(key));
    } else {
        long day, rest;
        day = key / MICROS_PER_DAY;
        rest = key % MICROS_PER_DAY;
        if (rest < 0) {
            rest += MICROS_PER_DAY;
            day--;
        }
        out->u.temporal.day = day;
        out->u.temporal.second = rest / 1000000L;
        out->u.temporal.microsecond = rest % 1000000L;
    }
}

/* Arrays the mirror holds, counted in db->mirror_bytes. */
static void *mirror_alloc(db_t *db, struct db_column_mirror *m, size_t bytes)
{
    void *p;
    if (!bytes) bytes = 1;
    p = db_alloc(db, bytes);
    if (p) {
        m->bytes += bytes;
        db->mirror_bytes += bytes;
    }
    return p;
}

static void mirror_free(db_t *db, struct db_column_mirror *m, void *p, size_t bytes)
{
    if (!p) return;
    if (!bytes) bytes = 1;
    db_free(db, p);
    m->bytes -= bytes;
    db->mirror_bytes -= bytes;
}

/* ---- TEXT dictionaries ---------------------------------------------------- */

/* A TEXT column the dictionary can key: VARCHAR or TEXT under the default
 * collation, where equal means the same bytes (no CHAR padding, no
 * collation, no domain's enumeration). */
static int text_column(const db_column_t *c)
{
    return c->type == DB_TEXT && !c->fixed_char && !c->collation && !c->domain && !c->labels;
}

static unsigned long text_hash(const char *p, size_t n)
{
    unsigned long h;
    size_t i;
    h = 2166136261UL;
    for (i = 0; i < n; i++) h = (h ^ (unsigned char)p[i]) * 16777619UL;
    return h;
}

/* `old` (old_bytes long) as `bytes`, copied: NULL on memory, old kept. */
static void *mirror_regrow(db_t *db, struct db_column_mirror *m, void *old, size_t old_bytes, size_t bytes)
{
    void *p;
    p = mirror_alloc(db, m, bytes);
    if (!p) return NULL;
    if (old) memcpy(p, old, old_bytes < bytes ? old_bytes : bytes);
    mirror_free(db, m, old, old_bytes);
    return p;
}

/* account: 0 when drop_columns has already taken the mirror's bytes. */
static void dict_free(db_t *db, struct db_column_mirror *m, mirror_dict_t *d, int account)
{
    if (!d) return;
    if (account) {
        mirror_free(db, m, d->table, d->slots * sizeof(size_t));
        mirror_free(db, m, d->hashes, d->codes_cap * sizeof(unsigned long));
        mirror_free(db, m, d->offsets, d->codes_cap * sizeof(size_t));
        mirror_free(db, m, d->sizes, d->codes_cap * sizeof(size_t));
        mirror_free(db, m, d->text, d->text_cap);
        mirror_free(db, m, d, sizeof(*d));
        return;
    }
    db_free(db, d->table);
    db_free(db, d->hashes);
    db_free(db, d->offsets);
    db_free(db, d->sizes);
    db_free(db, d->text);
    db_free(db, d);
}

static mirror_dict_t *dict_new(db_t *db, struct db_column_mirror *m)
{
    mirror_dict_t *d;
    d = (mirror_dict_t *)mirror_alloc(db, m, sizeof(*d));
    if (!d) return NULL;
    memset(d, 0, sizeof(*d));
    d->slots = 64;
    d->codes_cap = 32;
    d->text_cap = 256;
    d->table = (size_t *)mirror_alloc(db, m, d->slots * sizeof(size_t));
    d->hashes = (unsigned long *)mirror_alloc(db, m, d->codes_cap * sizeof(unsigned long));
    d->offsets = (size_t *)mirror_alloc(db, m, d->codes_cap * sizeof(size_t));
    d->sizes = (size_t *)mirror_alloc(db, m, d->codes_cap * sizeof(size_t));
    d->text = (char *)mirror_alloc(db, m, d->text_cap);
    if (!d->table || !d->hashes || !d->offsets || !d->sizes || !d->text) {
        dict_free(db, m, d, 1);
        return NULL;
    }
    memset(d->table, 0, d->slots * sizeof(size_t));
    return d;
}

/* The code of a string, or -1. */
static long dict_find(const mirror_dict_t *d, const char *p, size_t n, unsigned long h)
{
    size_t i, code;
    for (i = h & (d->slots - 1); (code = d->table[i]) != 0; i = (i + 1) & (d->slots - 1)) {
        code--;
        if (d->hashes[code] == h && d->sizes[code] == n && (!n || !memcmp(d->text + d->offsets[code], p, n)))
            return (long)code;
    }
    return -1;
}

/* The key of a TEXT value, added when new: 1; 0 when the dictionary
 * cannot key it (a tagged or CHAR value, or no memory). */
static int dict_key(db_t *db, struct db_column_mirror *m, mirror_column_t *c, const db_value_t *v, long *out)
{
    mirror_dict_t *d;
    const char *p;
    size_t n, i;
    unsigned long h;
    long code;
    if (v->type != DB_TEXT || v->zone || v->u.basic.integer) return 0;
    d = c->dict;
    p = v->u.basic.text.data;
    n = v->u.basic.text.size;
    h = text_hash(p, n);
    code = dict_find(d, p, n, h);
    if (code >= 0) {
        *out = code;
        return 1;
    }
    if (d->count == d->codes_cap) {
        size_t cap;
        unsigned long *hashes;
        size_t *offsets, *sizes;
        cap = d->codes_cap * 2;
        hashes = (unsigned long *)mirror_alloc(db, m, cap * sizeof(unsigned long));
        offsets = hashes ? (size_t *)mirror_alloc(db, m, cap * sizeof(size_t)) : NULL;
        sizes = offsets ? (size_t *)mirror_alloc(db, m, cap * sizeof(size_t)) : NULL;
        if (!sizes) {
            mirror_free(db, m, offsets, cap * sizeof(size_t));
            mirror_free(db, m, hashes, cap * sizeof(unsigned long));
            return 0;
        }
        memcpy(hashes, d->hashes, d->count * sizeof(unsigned long));
        memcpy(offsets, d->offsets, d->count * sizeof(size_t));
        memcpy(sizes, d->sizes, d->count * sizeof(size_t));
        mirror_free(db, m, d->hashes, d->codes_cap * sizeof(unsigned long));
        mirror_free(db, m, d->offsets, d->codes_cap * sizeof(size_t));
        mirror_free(db, m, d->sizes, d->codes_cap * sizeof(size_t));
        d->hashes = hashes;
        d->offsets = offsets;
        d->sizes = sizes;
        d->codes_cap = cap;
    }
    if (d->text_used + n > d->text_cap) {
        size_t cap;
        char *t;
        cap = d->text_cap * 2;
        while (cap < d->text_used + n) cap *= 2;
        t = (char *)mirror_regrow(db, m, d->text, d->text_cap, cap);
        if (!t) return 0;
        d->text = t;
        d->text_cap = cap;
    }
    if ((d->count + 1) * 2 > d->slots) {
        size_t slots, *table, k;
        slots = d->slots * 2;
        table = (size_t *)mirror_alloc(db, m, slots * sizeof(size_t));
        if (!table) return 0;
        memset(table, 0, slots * sizeof(size_t));
        for (k = 0; k < d->count; k++) {
            for (i = d->hashes[k] & (slots - 1); table[i]; i = (i + 1) & (slots - 1)) continue;
            table[i] = k + 1;
        }
        mirror_free(db, m, d->table, d->slots * sizeof(size_t));
        d->table = table;
        d->slots = slots;
    }
    if (n) memcpy(d->text + d->text_used, p, n);
    d->offsets[d->count] = d->text_used;
    d->sizes[d->count] = n;
    d->hashes[d->count] = h;
    d->text_used += n;
    for (i = h & (d->slots - 1); d->table[i]; i = (i + 1) & (d->slots - 1)) continue;
    d->table[i] = d->count + 1;
    *out = (long)d->count++;
    return 1;
}

/* A value's key in column c: the dictionary's for TEXT. */
static int column_key(db_t *db, struct db_column_mirror *m, mirror_column_t *c, const db_value_t *v, long *out)
{
    return c->type == DB_TEXT ? dict_key(db, m, c, v, out) : encode(v, c->type, c->scale, out);
}

static void drop_columns(db_t *db, struct db_column_mirror *m)
{
    size_t i;
    db->mirror_bytes -= m->bytes;
    m->bytes = 0;
    for (i = 0; i < DB_MAX_COLUMNS; i++) {
        db_free(db, m->columns[i].values);
        db_free(db, m->columns[i].valid);
        dict_free(db, m, m->columns[i].dict, 0);
        m->columns[i].dict = NULL;
        m->columns[i].values = NULL;
        m->columns[i].valid = NULL;
        m->columns[i].built = m->columns[i].failed = 0;
    }
    db_free(db, m->live);
    db_free(db, m->mask);
    db_free(db, m->scratch);
    m->live = m->mask = NULL;
    m->scratch = NULL;
    m->scratch_bytes = 0;
    m->capacity = 0;
    m->ready = 0;
}

static int mirror_current(const db_table_t *t, const struct db_column_mirror *m);

void db_mirror_describe(const db_table_t *t, db_mirror_info_t *out)
{
    const struct db_column_mirror *m;
    size_t i;
    memset(out, 0, sizeof(*out));
    m = t->mirror;
    if (!m) return;
    out->ready = m->ready && mirror_current(t, m);
    out->rows = m->ready ? m->rows : 0;
    for (i = 0; i < DB_MAX_COLUMNS; i++) out->columns += m->columns[i].built != 0;
    out->bytes = m->bytes;
    out->builds = m->builds;
    out->catch_ups = m->catch_ups;
}

void db_mirror_free(db_t *db, db_table_t *t)
{
    struct db_column_mirror *m;
    m = t->mirror;
    if (!m) return;
    drop_columns(db, m);
    if (m->prev) m->prev->next = m->next;
    else db->mirrors = m->next;
    if (m->next) m->next->prev = m->prev;
    db_free(db, m);
    t->mirror = NULL;
}

/* An empty mirror still owns a fixed column directory. Under pressure
 * return the whole cache to the budget, even after a failed build. */
void db_release_mirrors(db_t *db)
{
    if (db->mirror_pins) return;
    while (db->mirrors) db_mirror_free(db, db->mirrors->owner);
}

/* The row path's interrupt checks, a step a row, for `steps` rows at
 * once: the progress handler and the statement timeout run as often. */
static int interrupted(db_t *db, size_t steps)
{
    if (!db->progress_interval) return 0;
    while (steps >= db->progress_remaining) {
        steps -= db->progress_remaining;
        db->progress_remaining = 0;
        if (db_progress_stop(db)) return 1;
        if (!db->progress_interval) return 0;
    }
    db->progress_remaining -= steps;
    return 0;
}

static int mirror_current(const db_table_t *t, const struct db_column_mirror *m)
{
    return m->serial == t->write_serial && m->version == t->version && m->rows == ds_vec_size(&t->rows) &&
           m->holes == t->holes && m->last_id == t->last_id;
}

/* Since the build, only appends: the same rows before, and new ones at
 * the end, one id each. */
static int mirror_appended(const db_table_t *t, const struct db_column_mirror *m)
{
    size_t n;
    n = ds_vec_size(&t->rows);
    return m->version == t->version && m->holes == t->holes && n > m->rows &&
           t->write_serial - m->serial == t->append_serial - m->appends && t->last_id - m->last_id == n - m->rows;
}

/* Arrays of `capacity` slots in place of the mirror's, the first `keep`
 * copied: 1; 0 on memory, the mirror unchanged. */
static int mirror_grow(db_t *db, struct db_column_mirror *m, size_t capacity, size_t keep)
{
    unsigned char *live, *mask;
    long *values[DB_MAX_COLUMNS];
    unsigned char *valid[DB_MAX_COLUMNS];
    size_t i, j;
    live = (unsigned char *)mirror_alloc(db, m, capacity);
    mask = live ? (unsigned char *)mirror_alloc(db, m, capacity) : NULL;
    for (i = 0; i < DB_MAX_COLUMNS && mask; i++) {
        values[i] = NULL;
        valid[i] = NULL;
        if (!m->columns[i].built) continue;
        values[i] = (long *)mirror_alloc(db, m, capacity * sizeof(long));
        valid[i] = values[i] ? (unsigned char *)mirror_alloc(db, m, capacity) : NULL;
        if (!valid[i]) break;
    }
    if (!mask || i < DB_MAX_COLUMNS) {
        for (j = 0; j < i && mask; j++) {
            mirror_free(db, m, values[j], capacity * sizeof(long));
            mirror_free(db, m, valid[j], capacity);
        }
        if (mask && i < DB_MAX_COLUMNS) mirror_free(db, m, values[i], capacity * sizeof(long));
        mirror_free(db, m, mask, capacity);
        mirror_free(db, m, live, capacity);
        return 0;
    }
    memcpy(live, m->live, keep);
    mirror_free(db, m, m->live, m->capacity);
    mirror_free(db, m, m->mask, m->capacity);
    m->live = live;
    m->mask = mask;
    for (i = 0; i < DB_MAX_COLUMNS; i++) {
        mirror_column_t *c;
        c = &m->columns[i];
        if (!c->built) continue;
        memcpy(values[i], c->values, keep * sizeof(long));
        memcpy(valid[i], c->valid, keep);
        mirror_free(db, m, c->values, m->capacity * sizeof(long));
        mirror_free(db, m, c->valid, m->capacity);
        c->values = values[i];
        c->valid = valid[i];
    }
    m->capacity = capacity;
    return 1;
}

/* The rows appended since the build, read into the built columns: 1; 0
 * when the mirror must be built again (memory, a row not resident, a
 * value that is no INTEGER); -1 when interrupted (the error set). */
static int mirror_catch_up(db_t *db, db_table_t *t, struct db_column_mirror *m)
{
    const db_row_slot_t *slots;
    size_t i, j, n, from;
    n = ds_vec_size(&t->rows);
    from = m->rows;
    if (n > m->capacity && !mirror_grow(db, m, n < m->capacity * 2 ? m->capacity * 2 : n, from)) return 0;
    slots = (const db_row_slot_t *)ds_vec_data((ds_vec_t *)&t->rows);
    if (n - from > 4096 && interrupted(db, n - from)) return -1;
    for (i = from; i < n; i++) {
        const db_value_t *row;
        row = slots[i].stored;
        if (db_row_is_handle(row)) return 0;
        m->live[i] = row != NULL;
        for (j = 0; j < DB_MAX_COLUMNS; j++) {
            mirror_column_t *c;
            const db_value_t *v;
            long key;
            c = &m->columns[j];
            if (!c->built) continue;
            if (!row || row[j].type == DB_NULL) {
                c->values[i] = 0;
                c->valid[i] = 0;
                continue;
            }
            v = &row[j];
            if (!column_key(db, m, c, v, &key)) {
                c->failed = 1;
                return 0;
            }
            c->values[i] = key;
            c->valid[i] = 1;
            if (!c->count++) c->low = c->high = key;
            else if (key < c->low) c->low = key;
            else if (key > c->high) c->high = key;
        }
    }
    m->serial = t->write_serial;
    m->appends = t->append_serial;
    m->rows = n;
    m->last_id = t->last_id;
    m->catch_ups++;
    return 1;
}

/* The table's mirror, current, with every listed column built: 1; 0 when
 * the query takes the row path (writes between queries, memory, a value
 * that is no INTEGER); -1 when the build was interrupted (the error set). */
static int mirror_prepare(db_t *db, db_table_t *t, const size_t *columns, size_t count)
{
    struct db_column_mirror *m;
    const db_row_slot_t *slots;
    size_t i, j, k, n, missing[DB_MAX_COLUMNS];
    int ok, stopped, policy;
    policy = db_table_storage(db, t);
    if (policy == DB_STORAGE_ROW) return 0;
    m = t->mirror;
    if (!m) {
        m = (struct db_column_mirror *)db_calloc(db, 1, sizeof(*m));
        if (!m) return 0;
        m->owner = t;
        m->next = db->mirrors;
        if (m->next) m->next->prev = m;
        db->mirrors = m;
        t->mirror = m;
    }
    if (m->ready && !mirror_current(t, m)) {
        int caught;
        caught = mirror_appended(t, m) ? mirror_catch_up(db, t, m) : 0;
        if (caught < 0) return -1;
        if (caught) goto current;
    }
    if (m->ready && !mirror_current(t, m)) {
        /* Stale: how many queries did the build answer? A halving
         * average of them is the next build's expectation. */
        unsigned uses;
        uses = m->uses > 4096 ? 4096 : (unsigned)m->uses;
        m->reuse = ((m->reuse ? m->reuse : 32) + uses * 16) / 2;
        drop_columns(db, m);
    }
    n = ds_vec_size(&t->rows);
    slots = (const db_row_slot_t *)ds_vec_data((ds_vec_t *)&t->rows);
    if (!m->ready) {
        /* A build pays when the queries it is expected to answer save
         * more than it costs (engine.c); storage = column builds always.
         * Two queries that meet with no write between them build
         * anyway: the writes may have stopped. */
        if (policy != DB_STORAGE_COLUMN && !db_cost_column_build(db, m->reuse ? m->reuse : 32)) {
            if (m->skipped != t->write_serial + 1) {
                m->skipped = t->write_serial + 1;
                return 0;
            }
            m->reuse = 32;
        }
        m->skipped = 0;
        m->live = (unsigned char *)mirror_alloc(db, m, n);
        m->mask = m->live ? (unsigned char *)mirror_alloc(db, m, n) : NULL;
        if (!m->live || !m->mask) {
            drop_columns(db, m);
            return 0;
        }
        for (i = 0; i < n; i++) m->live[i] = slots[i].stored != NULL;
        m->serial = t->write_serial;
        m->version = t->version;
        m->rows = n;
        m->capacity = n;
        m->holes = t->holes;
        m->last_id = t->last_id;
        m->appends = t->append_serial;
        m->uses = 0;
        m->builds++;
        m->ready = 1;
    }
current:
    n = m->rows;
    slots = (const db_row_slot_t *)ds_vec_data((ds_vec_t *)&t->rows);
    /* The columns not built yet: one pass over the rows builds them all. */
    k = 0;
    for (i = 0; i < count; i++) {
        if (columns[i] >= DB_MAX_COLUMNS || m->columns[columns[i]].failed) return 0;
        if (m->columns[columns[i]].built) continue;
        for (j = 0; j < k && missing[j] != columns[i]; j++) continue;
        if (j == k) missing[k++] = columns[i];
    }
    if (!k) {
        m->uses++;
        return 1;
    }
    ok = 1;
    for (j = 0; j < k && ok; j++) {
        mirror_column_t *c;
        c = &m->columns[missing[j]];
        {
            const db_column_t *col;
            col = missing[j] < ds_vec_size(&t->columns)
                      ? (const db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, missing[j])
                      : NULL;
            c->type = col ? (int)col->type : DB_NULL;
            c->scale = col ? (int)col->scale : 0;
            /* Keys are at the column's scale: an unconstrained NUMERIC
             * column, whose values keep their own, is read by rows. */
            if (!col || (!mirror_type(c->type) && !text_column(col)) ||
                (c->type == DB_DECIMAL && !col->precision)) {
                c->failed = 1;
                ok = 0;
                break;
            }
        }
        if (c->type == DB_TEXT) {
            c->dict = dict_new(db, m);
            if (!c->dict) {
                ok = 0;
                break;
            }
        }
        c->count = 0;
        c->low = c->high = 0;
        c->values = (long *)mirror_alloc(db, m, m->capacity * sizeof(long));
        c->valid = c->values ? (unsigned char *)mirror_alloc(db, m, m->capacity) : NULL;
        ok = c->values && c->valid;
    }
    stopped = 0;
    if (ok) {
        for (i = 0; i < n; i++) {
            const db_value_t *row;
            if (!(i & 4095) && i && interrupted(db, 4096)) {
                stopped = 1;
                break;
            }
            row = slots[i].stored;
            /* A mirror is built from resident rows alone (evict.c). */
            if (db_row_is_handle(row)) {
                ok = 0;
                break;
            }
            for (j = 0; j < k; j++) {
                mirror_column_t *c;
                const db_value_t *v;
                c = &m->columns[missing[j]];
                if (!row) {
                    c->values[i] = 0;
                    c->valid[i] = 0;
                    continue;
                }
                v = &row[missing[j]];
                if (v->type != DB_NULL) {
                    long x;
                    if (!column_key(db, m, c, v, &x)) {
                        c->failed = 1;
                        break;
                    }
                    c->values[i] = x;
                    c->valid[i] = 1;
                    if (!c->count++) c->low = c->high = x;
                    else if (x < c->low) c->low = x;
                    else if (x > c->high) c->high = x;
                } else {
                    c->values[i] = 0;
                    c->valid[i] = 0;
                }
            }
            if (j < k) break;
        }
        if (i == n && interrupted(db, n & 4095)) stopped = 1;
        else if (i == n) {
            for (j = 0; j < k; j++) m->columns[missing[j]].built = 1;
            m->uses++;
            return 1;
        }
    }
    for (j = 0; j < k; j++) {
        mirror_column_t *c;
        c = &m->columns[missing[j]];
        mirror_free(db, m, c->values, m->capacity * sizeof(long));
        mirror_free(db, m, c->valid, m->capacity);
        dict_free(db, m, c->dict, 1);
        c->dict = NULL;
        c->values = NULL;
        c->valid = NULL;
    }
    return stopped ? -1 : 0;
}

/* ---- the WHERE as comparisons ------------------------------------------- */

#define MAX_TERMS 16

typedef struct term {
    size_t column;
    int type;                      /* The column's, which the key is of. */
    const db_value_t *text;        /* DB_TEXT: the constant, keyed once the dictionary is. */
    unsigned char *accept;         /* DB_TEXT ordered: by code, whether the string passes. */
    int nulls;                     /* 1: IS NULL, 2: IS NOT NULL; 0: a comparison. */
    long modulo;                   /* 0: the column itself. */
    int op;                        /* OP_EQ .. OP_GE, OP_IN */
    long value;
    /* OP_IN: its constants at code[in_first, in_first + in_count); keyed
     * once the mirror is (in_keys): a TEXT's codes or a span of keys from
     * value in accept, else keys sorted; a NULL among them (no row is
     * then FALSE). */
    size_t in_first, in_count, key_count;
    unsigned long span;
    long *keys;
    int null_items;
} term_t;

/* A WHERE as a postfix program over the terms: a term's index, or
 * OP_AND or OP_OR negated (two masks combined). */
#define MAX_OPS (MAX_TERMS * 2)

typedef struct node {
    int kind;                      /* 0 column, 1 constant, 2 column % k, 3 condition: ops[first, first + count) */
    size_t column;
    int type;                      /* kind 0 and 2: the column's. */
    const db_value_t *constant;    /* kind 1. */
    long value, modulo;
    size_t first, count;           /* kind 3: terms[first .. first + count) */
} node_t;

static const db_value_t *constant_of(const db_stmt_t *s, const db_instruction_t *ins)
{
    const db_parameter_t *p;
    if (ins->op == OP_LITERAL) return &ins->value;
    if (ins->index >= ds_vec_size((ds_vec_t *)&s->parameters)) return NULL;
    p = (const db_parameter_t *)ds_vec_at((ds_vec_t *)&s->parameters, ins->index);
    return p->bound ? &p->value : NULL;
}

/* A constant as a key of a column of `type`: of the type itself, or an
 * INTEGER under a DOUBLE (32 bits: exact). */
/* A DECIMAL column's scale, which its keys and its constants take. */
static int column_scale(const db_stmt_t *s, size_t column)
{
    const db_column_t *c;
    if (!s->table || column >= ds_vec_size((ds_vec_t *)&s->table->columns)) return 0;
    c = (const db_column_t *)ds_vec_at((ds_vec_t *)&s->table->columns, column);
    return (int)c->scale;
}

static int constant_key(const db_value_t *v, int type, int scale, long *out)
{
    if (type == DB_DOUBLE && v->type == DB_INTEGER) {
        db_value_t d;
        db_value_clear(&d);
        d.type = DB_DOUBLE;
        d.u.real = (double)v->u.basic.integer;
        return encode(&d, type, 0, out);
    }
    return encode(v, type, scale, out);
}

static int flip(int op)
{
    switch (op) {
    case OP_LT: return OP_GT;
    case OP_LE: return OP_GE;
    case OP_GT: return OP_LT;
    case OP_GE: return OP_LE;
    default: return op;
    }
}

/* The predicate's terms, all of which a row must pass; 0 when the
 * predicate is not such a conjunction. */
static int compile(const db_stmt_t *s, const db_program_t *p, term_t *terms, size_t *count, int *ops,
                   size_t *ops_count)
{
    node_t stack[MAX_TERMS * 3];
    db_value_t offsets[MAX_TERMS * 3];
    size_t top, i, n, used, emitted;
    const db_instruction_t *code;
    code = (const db_instruction_t *)ds_vec_data((ds_vec_t *)&p->code);
    n = ds_vec_size((ds_vec_t *)&p->code);
    top = used = emitted = 0;
    for (i = 0; i < n; i++) {
        const db_instruction_t *ins;
        ins = &code[i];
        if (top >= sizeof(stack) / sizeof(stack[0])) return 0;
        switch (ins->op) {
        case OP_COLUMN:
            if ((!mirror_type(ins->result_type) && ins->result_type != DB_TEXT) || ins->index >= DB_MAX_COLUMNS)
                return 0;
            stack[top].kind = 0;
            stack[top].type = ins->result_type;
            stack[top].column = ins->index;
            stack[top].modulo = 0;
            top++;
            break;
        case OP_LITERAL: case OP_PARAM:
            stack[top].constant = constant_of(s, ins);
            if (!stack[top].constant) return 0;
            stack[top].kind = 1;
            top++;
            break;
        case OP_ADD: case OP_SUB:
            /* Keep computed integers local to this run. The term stores
             * their encoded value, never a pointer into this stack. A
             * SMALLINT sum is checked by the interpreter. */
            if (top < 2 || stack[top - 2].kind != 1 || stack[top - 1].kind != 1 || ins->value.zone == DB_SMALL_RESULT ||
                !db_integer_offset(ins->op, stack[top - 2].constant, stack[top - 1].constant, &offsets[top - 2]))
                return 0;
            stack[top - 2].constant = &offsets[top - 2];
            top--;
            break;
        case OP_REM:
            if (top < 2 || stack[top - 2].kind != 0 || stack[top - 2].type != DB_INTEGER ||
                stack[top - 1].kind != 1 || stack[top - 1].constant->type != DB_INTEGER ||
                stack[top - 1].constant->u.basic.integer == 0)
                return 0;
            stack[top - 2].kind = 2;
            stack[top - 2].modulo = stack[top - 1].constant->u.basic.integer;
            top--;
            break;
        case OP_EQ: case OP_NE: case OP_LT: case OP_LE: case OP_GT: case OP_GE: {
            node_t *a, *b;
            int op;
            if (top < 2 || used == MAX_TERMS) return 0;
            a = &stack[top - 2];
            b = &stack[top - 1];
            op = ins->op;
            if (a->kind == 1 && (b->kind == 0 || b->kind == 2)) {
                node_t t;
                t = *a;
                *a = *b;
                *b = t;
                op = flip(op);
            }
            if ((a->kind != 0 && a->kind != 2) || b->kind != 1) return 0;
            terms[used].text = NULL;
            if (a->type == DB_TEXT) {
                /* Strings under the default collation: equal as their
                 * bytes, ordered as their code points, which UTF-8's
                 * bytes keep. */
                if (b->constant->type != DB_TEXT || b->constant->zone || b->constant->u.basic.integer) return 0;
                terms[used].text = b->constant;
                b->value = -1;
            } else if (!constant_key(b->constant, a->type, column_scale(s, a->column), &b->value))
                return 0;
            terms[used].accept = NULL;
            terms[used].nulls = 0;
            terms[used].column = a->column;
            terms[used].type = a->type;
            terms[used].modulo = a->kind == 2 ? a->modulo : 0;
            terms[used].op = op;
            terms[used].value = b->value;
            if (emitted == MAX_OPS) return 0;
            ops[emitted] = (int)used++;
            a->kind = 3;
            a->first = emitted++;
            a->count = 1;
            top--;
            break;
        }
        case OP_BETWEEN: {
            node_t *x, *lo, *hi;
            if (ins->index != 3 || top < 3 || used + 2 > MAX_TERMS) return 0;
            x = &stack[top - 3];
            lo = &stack[top - 2];
            hi = &stack[top - 1];
            if ((x->kind != 0 && x->kind != 2) || lo->kind != 1 || hi->kind != 1) return 0;
            terms[used].text = terms[used + 1].text = NULL;
            terms[used].accept = terms[used + 1].accept = NULL;
            terms[used].nulls = terms[used + 1].nulls = 0;
            if (x->type == DB_TEXT) {
                const db_value_t *c[2];
                size_t k;
                c[0] = lo->constant;
                c[1] = hi->constant;
                for (k = 0; k < 2; k++)
                    if (c[k]->type != DB_TEXT || c[k]->zone || c[k]->u.basic.integer) return 0;
                terms[used].text = c[0];
                terms[used + 1].text = c[1];
                lo->value = hi->value = -1;
            } else if (!constant_key(lo->constant, x->type, column_scale(s, x->column), &lo->value) ||
                       !constant_key(hi->constant, x->type, column_scale(s, x->column), &hi->value))
                return 0;
            terms[used].column = terms[used + 1].column = x->column;
            terms[used].type = terms[used + 1].type = x->type;
            terms[used].modulo = terms[used + 1].modulo = x->kind == 2 ? x->modulo : 0;
            terms[used].op = OP_GE;
            terms[used].value = lo->value;
            terms[used + 1].op = OP_LE;
            terms[used + 1].value = hi->value;
            if (emitted + 3 > MAX_OPS) return 0;
            ops[emitted] = (int)used;
            ops[emitted + 1] = (int)used + 1;
            ops[emitted + 2] = -OP_AND;
            x->kind = 3;
            x->first = emitted;
            x->count = 3;
            emitted += 3;
            used += 2;
            top -= 2;
            break;
        }
        case OP_IN: {
            /* column IN (literals and parameters), each its own code: the
             * constants keyed when the mirror is (in_keys). */
            node_t *x;
            size_t count, j;
            if (ins->index < 2 || top < ins->index || used == MAX_TERMS || emitted == MAX_OPS) return 0;
            count = ins->index - 1;
            x = &stack[top - ins->index];
            if (x->kind != 0 || i < count) return 0;
            for (j = i - count; j < i; j++)
                if (code[j].op != OP_LITERAL && code[j].op != OP_PARAM) return 0;
            memset(&terms[used], 0, sizeof(terms[used]));
            terms[used].column = x->column;
            terms[used].type = x->type;
            terms[used].op = OP_IN;
            terms[used].in_first = i - count;
            terms[used].in_count = count;
            ops[emitted] = (int)used++;
            x->kind = 3;
            x->first = emitted++;
            x->count = 1;
            top -= count;
            break;
        }
        case OP_IS_NULL: case OP_IS_NOT_NULL: {
            node_t *a;
            if (top < 1 || used >= MAX_TERMS || emitted == MAX_OPS) return 0;
            a = &stack[top - 1];
            if (a->kind != 0) return 0;
            memset(&terms[used], 0, sizeof(terms[used]));
            terms[used].column = a->column;
            terms[used].type = a->type;
            terms[used].nulls = ins->op == OP_IS_NULL ? 1 : 2;
            ops[emitted] = (int)used++;
            a->kind = 3;
            a->first = emitted++;
            a->count = 1;
            break;
        }
        case OP_NOT:
            if (top < 1 || stack[top - 1].kind != 3 || emitted == MAX_OPS) return 0;
            ops[emitted++] = -OP_NOT;
            stack[top - 1].count++;
            break;
        case OP_AND: case OP_OR:
            /* Conditions are made in order: two side by side are
             * contiguous in the program, which takes their operator. */
            if (top < 2 || stack[top - 2].kind != 3 || stack[top - 1].kind != 3 ||
                stack[top - 2].first + stack[top - 2].count != stack[top - 1].first || emitted == MAX_OPS)
                return 0;
            ops[emitted++] = -(int)ins->op;
            stack[top - 2].count += stack[top - 1].count + 1;
            top--;
            break;
        default:
            return 0;
        }
    }
    if (top != 1 || stack[0].kind != 3) return 0;
    *count = used;
    *ops_count = emitted;
    return 1;
}

static void apply_term(const term_t *t, const mirror_column_t *c, unsigned char *mask, size_t n);

/* The WHERE's program over masks, in three-valued logic: each operand a
 * pair, the rows for which it is TRUE and those for which it is FALSE
 * (unknown: neither). AND: TRUE in both, FALSE in either; OR: TRUE in
 * either, FALSE in both; NOT: the pair swapped. WHERE keeps the TRUE
 * rows, into out. 0 without memory. */
static int run_program(db_t *db, const term_t *terms, const int *ops, size_t count, const mirror_column_t *columns,
                       const unsigned char *live, unsigned char *out, size_t n)
{
    unsigned char *stack;
    size_t top, i, k, depth;
    depth = 0;
    for (i = 0, top = 0; i < count; i++) {
        if (ops[i] >= 0) top++;
        else if (-ops[i] != OP_NOT) top--;
        if (top > depth) depth = top;
    }
    stack = (unsigned char *)db_alloc(db, (depth ? depth : 1) * 2 * (n ? n : 1));
    if (!stack) return 0;
    top = 0;
    for (i = 0; i < count; i++) {
        unsigned char *t, *f, *t2, *f2;
        if (ops[i] >= 0) {
            const term_t *term;
            const unsigned char *valid;
            term = &terms[ops[i]];
            t = stack + top * 2 * n;
            f = t + n;
            top++;
            memcpy(t, live, n);
            apply_term(term, &columns[term->column], t, n);
            valid = columns[term->column].valid;
            if (term->null_items) memset(f, 0, n);
            else for (k = 0; k < n; k++) f[k] = (unsigned char)(live[k] & (term->nulls ? 1 : valid[k]) & !t[k]);
            continue;
        }
        t = stack + (top - 1) * 2 * n;
        f = t + n;
        if (-ops[i] == OP_NOT) {
            for (k = 0; k < n; k++) {
                unsigned char x;
                x = t[k];
                t[k] = f[k];
                f[k] = x;
            }
            continue;
        }
        t2 = t;
        f2 = f;
        t = stack + (top - 2) * 2 * n;
        f = t + n;
        if (-ops[i] == OP_AND)
            for (k = 0; k < n; k++) {
                t[k] &= t2[k];
                f[k] |= f2[k];
            }
        else
            for (k = 0; k < n; k++) {
                t[k] |= t2[k];
                f[k] &= f2[k];
            }
        top--;
    }
    memcpy(out, stack, n);
    db_free(db, stack);
    return 1;
}

/* A dictionary string against a constant: <0, 0, >0 by bytes. */
static int dict_compare(const mirror_dict_t *d, size_t code, const db_value_t *v)
{
    size_t a, b;
    int r;
    a = d->sizes[code];
    b = v->u.basic.text.size;
    r = memcmp(d->text + d->offsets[code], v->u.basic.text.data, a < b ? a : b);
    return r ? r : a < b ? -1 : a > b;
}

/* The codes that pass an ordered comparison of strings; NULL on memory. */
static unsigned char *dict_accept(db_t *db, const mirror_dict_t *d, int op, const db_value_t *v)
{
    unsigned char *accept;
    size_t c;
    accept = (unsigned char *)db_alloc(db, d->count ? d->count : 1);
    if (!accept) return NULL;
    for (c = 0; c < d->count; c++) {
        int r;
        r = dict_compare(d, c, v);
        accept[c] = (unsigned char)(op == OP_LT ? r < 0 : op == OP_LE ? r <= 0 : op == OP_GT ? r > 0 : r >= 0);
    }
    return accept;
}

static void apply_term(const term_t *t, const mirror_column_t *c, unsigned char *mask, size_t n)
{
    const long *v;
    const unsigned char *ok;
    long k, m;
    size_t i;
    v = c->values;
    ok = c->valid;
    k = t->value;
    m = t->modulo;
    if (t->op == OP_IN && t->type != DB_TEXT) {
        if (t->accept) {
            /* Keys within a span: a table of them. */
            unsigned long d;
            for (i = 0; i < n; i++) {
                d = (unsigned long)v[i] - (unsigned long)k;
                mask[i] &= (unsigned char)(ok[i] & (d <= t->span && t->accept[d]));
            }
            return;
        }
        for (i = 0; i < n; i++) {
            size_t lo, hi, mid;
            if (!(mask[i] &= ok[i])) continue;
            lo = 0;
            hi = t->key_count;
            while (lo < hi) {
                mid = lo + (hi - lo) / 2;
                if (t->keys[mid] < v[i]) lo = mid + 1;
                else hi = mid;
            }
            mask[i] = (unsigned char)(lo < t->key_count && t->keys[lo] == v[i]);
        }
        return;
    }
    if (t->nulls) {
        for (i = 0; i < n; i++) mask[i] &= (unsigned char)(t->nulls == 1 ? !ok[i] : ok[i]);
        return;
    }
    if (t->accept) {
        for (i = 0; i < n; i++) mask[i] &= (unsigned char)(ok[i] & t->accept[v[i]]);
        return;
    }
    for (i = 0; i < n; i++) mask[i] &= ok[i];
    if (m) {
        switch (t->op) {
        case OP_EQ: for (i = 0; i < n; i++) mask[i] &= (unsigned char)(v[i] % m == k); break;
        case OP_NE: for (i = 0; i < n; i++) mask[i] &= (unsigned char)(v[i] % m != k); break;
        case OP_LT: for (i = 0; i < n; i++) mask[i] &= (unsigned char)(v[i] % m < k); break;
        case OP_LE: for (i = 0; i < n; i++) mask[i] &= (unsigned char)(v[i] % m <= k); break;
        case OP_GT: for (i = 0; i < n; i++) mask[i] &= (unsigned char)(v[i] % m > k); break;
        default: for (i = 0; i < n; i++) mask[i] &= (unsigned char)(v[i] % m >= k); break;
        }
        return;
    }
    switch (t->op) {
    case OP_EQ: for (i = 0; i < n; i++) mask[i] &= (unsigned char)(v[i] == k); break;
    case OP_NE: for (i = 0; i < n; i++) mask[i] &= (unsigned char)(v[i] != k); break;
    case OP_LT: for (i = 0; i < n; i++) mask[i] &= (unsigned char)(v[i] < k); break;
    case OP_LE: for (i = 0; i < n; i++) mask[i] &= (unsigned char)(v[i] <= k); break;
    case OP_GT: for (i = 0; i < n; i++) mask[i] &= (unsigned char)(v[i] > k); break;
    default: for (i = 0; i < n; i++) mask[i] &= (unsigned char)(v[i] >= k); break;
    }
}

/* ---- aggregates ---------------------------------------------------------- */

/* A SUM of INTEGERs, as the row path keeps it: an INTEGER in its range,
 * past it the BIGINT the sum is (db_count_add). */
static db_status_t sum_column(db_stmt_t *s, db_value_t *state, const mirror_column_t *c, const unsigned char *mask,
                              size_t n)
{
    size_t i;
    long w;
    int any;
    db_value_t wide;
    db_status_t status;
    unsigned long bound;
    any = 0;
    w = 0;
    /* No sum of the column's values can leave the range: simd.c's lanes,
     * without a check per value. */
    bound = c->low < 0 ? 0UL - (unsigned long)c->low : (unsigned long)c->low;
    if (c->high > 0 && (unsigned long)c->high > bound) bound = (unsigned long)c->high;
    if (!c->count || bound <= (unsigned long)DB_INTEGER_MAX / c->count) {
        w = db_simd_sum(c->values, c->valid, mask, n, &any);
        n = 0;
    }
    db_value_clear(&wide);
    for (i = 0; i < n; i++) {
        long v;
        if (!(mask[i] & c->valid[i])) continue;
        v = c->values[i];
        if ((v > 0 && w > DB_INTEGER_MAX - v) || (v < 0 && w < DB_INTEGER_MIN - v)) {
            status = db_count_add(s->db, &wide, w);
            if (status != DB_OK) return status;
            w = 0;
        }
        w += v;
        any = 1;
    }
    if (any && wide.type != DB_NULL) {
        status = db_count_add(s->db, &wide, w);
        if (status != DB_OK) return status;
        *state = wide;
    } else if (any) {
        db_value_clear(state);
        state->type = DB_INTEGER;
        state->u.basic.integer = w;
    }
    return DB_OK;
}

/* A SUM of DECIMALs from their keys: the exact total, as the fold gives
 * it (at the column's scale), when it stays within a long; 0 when it
 * leaves it, for the fold to add the values instead. */
static int decimal_sum(const mirror_column_t *c, const unsigned char *mask, size_t n, db_value_t *state)
{
    size_t i;
    long w;
    int any;
    unsigned long bound;
    w = 0;
    any = 0;
    bound = c->low < 0 ? 0UL - (unsigned long)c->low : (unsigned long)c->low;
    if (c->high > 0 && (unsigned long)c->high > bound) bound = (unsigned long)c->high;
    if (!c->count || bound <= (unsigned long)LONG_MAX / c->count) w = db_simd_sum(c->values, c->valid, mask, n, &any);
    else
        for (i = 0; i < n; i++) {
            long v;
            if (!(mask[i] & c->valid[i])) continue;
            v = c->values[i];
            if ((v > 0 && w > LONG_MAX - v) || (v < 0 && w < LONG_MIN - v)) return 0;
            w += v;
            any = 1;
        }
    if (any) decimal_value(w, c->scale, state);
    return 1;
}

/* A table of the catalog, under its own name: its writes go through the
 * statements that keep the stamps. Derived tables, CTEs and transition
 * tables are filled again, and sorted, as their queries run. */
static int catalog_table(db_t *db, const db_table_t *t)
{
    db_table_t **found;
    if (!t->name || t->detached) return 0;
    found = (db_table_t **)ds_rh_map_get(&db->catalog, &t->name);
    return found && *found == t;
}

/* The statement's table, when its rows can be read through the mirror:
 * one resident table of the catalog, read whole (no key, range or probe). */
static int mirror_table(const db_stmt_t *s)
{
    const db_table_t *t;
    t = s->table;
    return s->db->settings[DB_SETTING_COLUMNAR_SCANS] && t && ds_vec_size(&t->rows) >= 64 &&
           catalog_table(s->db, t) && !t->disk && !t->info && !t->view_text && !s->series && !s->compound &&
           !s->key_cursor && s->id_order >= 0 &&
           !ds_vec_size((ds_vec_t *)&s->joins) && !s->lookup && !s->probe_list && !s->range_active && !s->lower_id &&
           !s->upper_id && !s->left_copy && !s->transient_rows && !s->group_cursor && ds_vec_size(&t->rows) >= 64;
}

/* A column db_columnar_mask prepared, with the range of its values
 * (*count of them). */
/* The table's mirror is built and has seen every write since. */
int db_columnar_current(const db_table_t *t)
{
    return t->mirror && t->mirror->ready && mirror_current(t, t->mirror);
}

int db_columnar_column(db_stmt_t *s, size_t column, const long **values, const unsigned char **valid)
{
    const struct db_column_mirror *m;
    m = s->table->mirror;
    if (column >= DB_MAX_COLUMNS || !m || !m->ready || !m->columns[column].built) return 0;
    *values = m->columns[column].values;
    *valid = m->columns[column].valid;
    return 1;
}

int db_columnar_range(db_stmt_t *s, size_t column, long *low, long *high, size_t *count)
{
    const struct db_column_mirror *m;
    m = s->table->mirror;
    if (column >= DB_MAX_COLUMNS || !m || !m->ready || !m->columns[column].built) return 0;
    *low = m->columns[column].low;
    *high = m->columns[column].high;
    *count = m->columns[column].count;
    return 1;
}

int db_columnar_typed(int type)
{
    return mirror_type(type);
}

int db_columnar_type(db_stmt_t *s, size_t column)
{
    const struct db_column_mirror *m;
    m = s->table->mirror;
    if (column >= DB_MAX_COLUMNS || !m || !m->ready || !m->columns[column].built) return -1;
    return m->columns[column].type;
}

void db_columnar_decode(long key, int type, db_value_t *out)
{
    decode(key, type, 0, out);
}

/* A key of the mirror's column as its value: a DECIMAL's at its scale. */
void db_columnar_decode_column(db_stmt_t *s, size_t column, long key, db_value_t *out)
{
    const struct db_column_mirror *m;
    m = s->table->mirror;
    decode(key, m->columns[column].type, m->columns[column].scale, out);
}

long db_columnar_day(void)
{
    return micros_per_day();
}

int db_columnar_text(db_stmt_t *s, size_t column, long code, db_value_t *out)
{
    const struct db_column_mirror *m;
    const mirror_dict_t *d;
    m = s->table->mirror;
    if (column >= DB_MAX_COLUMNS || !m || !m->ready || !m->columns[column].built || !m->columns[column].dict)
        return 0;
    d = m->columns[column].dict;
    if (code < 0 || (size_t)code >= d->count) return 0;
    db_value_clear(out);
    out->type = DB_TEXT;
    out->u.basic.text.data = d->text + d->offsets[code];
    out->u.basic.text.size = d->sizes[code];
    return 1;
}

static void release_accepts(db_t *db, term_t *terms, size_t count)
{
    size_t i;
    for (i = 0; i < count; i++) {
        db_free(db, terms[i].accept);
        db_free(db, terms[i].keys);
        terms[i].accept = NULL;
        terms[i].keys = NULL;
    }
}

static int compare_keys(const void *a, const void *b)
{
    long x, y;
    x = *(const long *)a;
    y = *(const long *)b;
    return (x > y) - (x < y);
}

/* An IN term's constants as the mirror's keys: a TEXT's codes in accept
 * (a string no row holds has none), others sorted in keys, and in accept
 * from value when they span at most 65,536. 1 done, 0 when a constant is
 * not one the mirror keys or memory ran out. */
static int in_keys(const db_stmt_t *s, const db_program_t *p, term_t *t, const mirror_column_t *c)
{
    const db_instruction_t *code;
    const db_value_t *v;
    size_t j, n;
    code = (const db_instruction_t *)ds_vec_data((ds_vec_t *)&p->code) + t->in_first;
    if (t->type == DB_TEXT) {
        t->accept = (unsigned char *)db_calloc(s->db, c->dict->count ? c->dict->count : 1, 1);
        if (!t->accept) return 0;
    } else {
        t->keys = (long *)db_alloc(s->db, t->in_count * sizeof(long));
        if (!t->keys) return 0;
    }
    for (j = n = 0; j < t->in_count; j++) {
        v = constant_of(s, code + j);
        if (!v) return 0;
        if (v->type == DB_NULL) {
            t->null_items = 1;
            continue;
        }
        if (t->type == DB_TEXT) {
            long found;
            if (v->type != DB_TEXT || v->zone || v->u.basic.integer) return 0;
            found = dict_find(c->dict, v->u.basic.text.data, v->u.basic.text.size,
                              text_hash(v->u.basic.text.data, v->u.basic.text.size));
            if (found >= 0) t->accept[found] = 1;
        } else if (!constant_key(v, t->type, column_scale(s, t->column), &t->keys[n++])) return 0;
    }
    if (t->type == DB_TEXT) return 1;
    qsort(t->keys, n, sizeof(long), compare_keys);
    for (j = t->key_count = 0; j < n; j++)
        if (!t->key_count || t->keys[t->key_count - 1] != t->keys[j]) t->keys[t->key_count++] = t->keys[j];
    if (t->key_count && (unsigned long)t->keys[t->key_count - 1] - (unsigned long)t->keys[0] < 65536UL) {
        t->value = t->keys[0];
        t->span = (unsigned long)t->keys[t->key_count - 1] - (unsigned long)t->keys[0];
        t->accept = (unsigned char *)db_calloc(s->db, (size_t)t->span + 1, 1);
        if (!t->accept) return 0;
        for (j = 0; j < t->key_count; j++) t->accept[(unsigned long)t->keys[j] - (unsigned long)t->value] = 1;
    } else if (!t->key_count) {
        /* Only NULLs: no row is TRUE. */
        t->span = 0;
        t->accept = (unsigned char *)db_calloc(s->db, 1, 1);
        if (!t->accept) return 0;
        t->value = 0;
    }
    return 1;
}

/* Scratch the mirror keeps for its callers, at least `bytes` long, until
 * the next call or the mirror's next build; NULL without memory. */
void *db_columnar_scratch(db_stmt_t *s, size_t bytes)
{
    struct db_column_mirror *m;
    m = s->table->mirror;
    if (!m || !m->ready) return NULL;
    if (m->scratch_bytes < bytes) {
        mirror_free(s->db, m, m->scratch, m->scratch_bytes);
        m->scratch = NULL;
        m->scratch_bytes = 0;
        m->scratch = mirror_alloc(s->db, m, bytes);
        if (!m->scratch) {
            db_clear_error(s->db);
            return NULL;
        }
        m->scratch_bytes = bytes ? bytes : 1;
    }
    return m->scratch;
}

/* The rows the WHERE keeps, a byte each (the mirror's, until its next
 * use), with the WHERE's columns and `columns` mirrored; DB_DONE when the
 * table or the WHERE is not one the mirror answers. */
db_status_t db_columnar_mask(db_stmt_t *s, const size_t *columns, size_t count, const unsigned char **out,
                             size_t *rows)
{
    term_t terms[MAX_TERMS];
    int ops[MAX_OPS], any_or;
    size_t terms_count, ops_count, i, n, wanted[DB_MAX_COLUMNS + MAX_TERMS];
    struct db_column_mirror *m;
    if (!mirror_table(s) || count > DB_MAX_COLUMNS) return DB_DONE;
    terms_count = ops_count = 0;
    memset(terms, 0, sizeof(terms));
    if (s->predicate && !compile(s, s->predicate, terms, &terms_count, ops, &ops_count)) return DB_DONE;
    for (i = 0; i < count; i++) wanted[i] = columns[i];
    for (i = 0; i < terms_count; i++) wanted[count + i] = terms[i].column;
    switch (mirror_prepare(s->db, s->table, wanted, count + terms_count)) {
    case 1: break;
    case 0: db_clear_error(s->db); return DB_DONE;
    default: return DB_CANCELLED;
    }
    m = s->table->mirror;
    n = m->rows;
    *rows = n;
    /* The rows the query reads, as the row path would count them. */
    if (interrupted(s->db, n)) return DB_CANCELLED;
    if (!terms_count) {
        *out = m->live;
        return DB_OK;
    }
    for (i = 0; i < terms_count; i++)
        if (m->columns[terms[i].column].type != terms[i].type) return DB_DONE;
    for (i = 0; i < terms_count; i++) {
        const mirror_dict_t *d;
        if (!terms[i].text) continue;
        d = m->columns[terms[i].column].dict;
        if (terms[i].op != OP_EQ && terms[i].op != OP_NE) {
            terms[i].accept = dict_accept(s->db, d, terms[i].op, terms[i].text);
            if (!terms[i].accept) {
                release_accepts(s->db, terms, i);
                db_clear_error(s->db);
                return DB_DONE;
            }
            continue;
        }
        /* A string no row holds: -1, the key of none. */
        terms[i].value = dict_find(d, terms[i].text->u.basic.text.data, terms[i].text->u.basic.text.size,
                                   text_hash(terms[i].text->u.basic.text.data, terms[i].text->u.basic.text.size));
    }
    for (i = 0; i < terms_count; i++)
        if (terms[i].op == OP_IN && !in_keys(s, s->predicate, &terms[i], &m->columns[terms[i].column])) {
            release_accepts(s->db, terms, terms_count);
            db_clear_error(s->db);
            return DB_DONE;
        }
    any_or = 0;
    for (i = 0; i < ops_count; i++) any_or |= ops[i] == -OP_OR || ops[i] == -OP_NOT;
    if (any_or) {
        /* OR or NOT: the three-valued program. */
        if (!run_program(s->db, terms, ops, ops_count, m->columns, m->live, m->mask, n)) {
            release_accepts(s->db, terms, terms_count);
            db_clear_error(s->db);
            return DB_DONE;
        }
    } else {
        /* A conjunction: each term narrows the one mask. */
        memcpy(m->mask, m->live, n);
        for (i = 0; i < terms_count; i++) apply_term(&terms[i], &m->columns[terms[i].column], m->mask, n);
    }
    release_accepts(s->db, terms, terms_count);
    *out = m->mask;
    return DB_OK;
}

/* DB_DONE when the query is not one the mirror answers. */
db_status_t db_columnar_aggregate(db_stmt_t *s, db_value_t *state)
{
    db_t *db;
    db_table_t *t;
    size_t n, i, k, used, columns[DB_MAX_COLUMNS];
    const unsigned char *mask;
    db_value_t total_value;
    db_status_t status;
    db = s->db;
    t = s->table;
    db_value_clear(&total_value);
    if (!mirror_table(s) || !ds_vec_size(&s->aggregates) || ds_vec_size(&t->rows) >= (size_t)DB_INTEGER_MAX)
        return DB_DONE;
    for (i = 0; i < ds_vec_size(&s->aggregates); i++) {
        db_aggregate_t *agg;
        const db_instruction_t *ins;
        agg = (db_aggregate_t *)ds_vec_at(&s->aggregates, i);
        if (agg->filter || agg->ordered || agg->distinct) return DB_DONE;
        if (!agg->argument) {
            if (agg->kind != AGG_COUNT) return DB_DONE;
            continue;
        }
        ins = (const db_instruction_t *)ds_vec_data(&agg->argument->code);
        if (ds_vec_size(&agg->argument->code) != 1 || ins->op != OP_COLUMN || ins->index >= DB_MAX_COLUMNS ||
            (!mirror_type(ins->result_type) &&
             (ins->result_type != DB_TEXT ||
              (agg->kind != AGG_COUNT && agg->kind != AGG_MIN && agg->kind != AGG_MAX))))
            return DB_DONE;
        if (agg->kind != AGG_COUNT && agg->kind != AGG_SUM && agg->kind != AGG_MIN && agg->kind != AGG_MAX &&
            agg->kind != AGG_AVG)
            return DB_DONE;
    }
    /* Every column the query reads, mirrored. */
    used = 0;
    for (i = 0; i < ds_vec_size(&s->aggregates) && used < DB_MAX_COLUMNS; i++) {
        db_aggregate_t *agg;
        agg = (db_aggregate_t *)ds_vec_at(&s->aggregates, i);
        if (agg->argument) columns[used++] = ((const db_instruction_t *)ds_vec_data(&agg->argument->code))->index;
    }
    if (i < ds_vec_size(&s->aggregates)) return DB_DONE;
    status = db_columnar_mask(s, columns, used, &mask, &n);
    if (status != DB_OK) return status;
    for (i = 0; i < ds_vec_size(&s->aggregates); i++) {
        db_aggregate_t *agg;
        const db_instruction_t *ins;
        agg = (db_aggregate_t *)ds_vec_at(&s->aggregates, i);
        if (!agg->argument) continue;
        ins = (const db_instruction_t *)ds_vec_data(&agg->argument->code);
        if (t->mirror->columns[ins->index].type != ins->result_type) return DB_DONE;
    }
    for (i = 0; i < ds_vec_size(&s->aggregates) && status == DB_OK; i++) {
        db_aggregate_t *agg;
        const mirror_column_t *c;
        agg = (db_aggregate_t *)ds_vec_at(&s->aggregates, i);
        if (!agg->argument) {
            long rows;
            rows = 0;
            for (k = 0; k < n; k++) rows += mask[k];
            state[i].type = DB_INTEGER;
            state[i].u.basic.integer = rows > DB_INTEGER_MAX ? DB_INTEGER_MAX : rows;
            continue;
        }
        c = &t->mirror->columns[((const db_instruction_t *)ds_vec_data(&agg->argument->code))->index];
        if (agg->kind == AGG_COUNT) {
            long rows;
            rows = 0;
            for (k = 0; k < n; k++) rows += mask[k] & c->valid[k];
            state[i].type = DB_INTEGER;
            state[i].u.basic.integer = rows > DB_INTEGER_MAX ? DB_INTEGER_MAX : rows;
        } else if (c->type == DB_TEXT) {
            /* MIN or MAX of strings: the codes the kept rows hold, marked
             * in one pass, then their strings compared once each; the best
             * folded as the rows fold it. */
            unsigned char *present;
            size_t code, count;
            long best;
            int any;
            count = c->dict->count;
            present = (unsigned char *)db_calloc(db, count ? count : 1, 1);
            if (!present) return db_alloc_error(db);
            for (k = 0; k < n; k++)
                if (mask[k] & c->valid[k]) present[c->values[k]] = 1;
            any = 0;
            best = 0;
            for (code = 0; code < count; code++) {
                db_value_t candidate;
                int r;
                if (!present[code]) continue;
                if (any) {
                    db_columnar_text(s, ((const db_instruction_t *)ds_vec_data(&agg->argument->code))->index,
                                     (long)code, &candidate);
                    r = dict_compare(c->dict, (size_t)best, &candidate);
                    if (agg->kind == AGG_MAX ? r >= 0 : r <= 0) continue;
                }
                best = (long)code;
                any = 1;
            }
            db_free(db, present);
            if (any) {
                db_value_t x;
                db_columnar_text(s, ((const db_instruction_t *)ds_vec_data(&agg->argument->code))->index, best, &x);
                status = db_fold_value(s, agg, &state[i], x);
            }
        } else if (c->type == DB_DECIMAL && agg->kind == AGG_SUM && decimal_sum(c, mask, n, &state[i])) {
            /* Done: the exact total of the keys, at the column's scale. */
        } else if (c->type == DB_DECIMAL && agg->kind == AGG_AVG && decimal_sum(c, mask, n, &total_value)) {
            unsigned long rows;
            rows = 0;
            for (k = 0; k < n; k++) rows += mask[k] & c->valid[k];
            status = db_average_total_value(s, agg, &state[i], &total_value, rows);
        } else if (c->type != DB_INTEGER && agg->kind != AGG_MIN && agg->kind != AGG_MAX) {
            /* SUM and AVG of DOUBLEs and DECIMALs (or of what the fold
             * refuses): the row path's fold, over the values in the rows'
             * order. */
            db_value_t x;
            for (k = 0; k < n && status == DB_OK; k++) {
                if (!(mask[k] & c->valid[k])) continue;
                decode(c->values[k], c->type, c->scale, &x);
                status = db_fold_value(s, agg, &state[i], x);
            }
        } else if (agg->kind == AGG_SUM) status = sum_column(s, &state[i], c, mask, n);
        else if (agg->kind == AGG_AVG && sizeof(long) >= 8) {
            /* The exact total (62 bits at most), added as the row path's
             * fold adds the values one at a time. */
            long total;
            unsigned long rows;
            total = 0;
            rows = 0;
            for (k = 0; k < n; k++) {
                unsigned char keep;
                keep = (unsigned char)(mask[k] & c->valid[k]);
                total += keep ? c->values[k] : 0;
                rows += keep;
            }
            status = db_average_total(s, agg, &state[i], total, rows);
        } else if (agg->kind == AGG_AVG) {
            db_value_t x;
            db_value_clear(&x);
            x.type = DB_INTEGER;
            for (k = 0; k < n && status == DB_OK; k++) {
                if (!(mask[k] & c->valid[k])) continue;
                x.u.basic.integer = c->values[k];
                status = db_fold_value(s, agg, &state[i], x);
            }
        } else {
            int any, max;
            long best;
            any = 0;
            best = 0;
            max = agg->kind == AGG_MAX;
            for (k = 0; k < n; k++) {
                if (!(mask[k] & c->valid[k])) continue;
                if (!any || (max ? c->values[k] > best : c->values[k] < best)) best = c->values[k];
                any = 1;
            }
            if (any) {
                db_value_clear(&state[i]);
                decode(best, c->type, c->scale, &state[i]);
            }
        }
    }
    (void)db;
    return status;
}
