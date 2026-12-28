/* Redis's protocol (RESP2, and RESP3 after HELLO 3) on --redis-port, so
 * redis-cli and Redis's clients keep their keys here. Database n is the
 * tables of the schema redis that start db<n>: db<n> holds each key, its
 * type, a string's value and its deadline (NULL: none), and db<n>_hash,
 * db<n>_list, db<n>_set and db<n>_zset the other types' elements, each
 * made when first written. SQL reads and writes them as any other tables.
 * A key's h, crc32(k), orders SCAN, whose cursor is the next key's h plus
 * one, so keys others remove or add do not make it skip the rest.
 * Included by server.c, which it shares buffers, sessions and waits with.
 *
 * A command runs as one transaction, MULTI ... EXEC as one with each
 * command under a savepoint, so a command's failure leaves the others. A
 * command that waits for another transaction's locks rolls back and runs
 * again whole once that one ends. An expired key reads as missing, and the
 * command that finds it removes it. WATCH sees the writes this protocol
 * makes. Only trust logins: AUTH is answered, not checked. */

#define RD_DATABASES 16
#define RD_MAX_ARGS 1048576UL
#define RD_MAX_BULK 536870912UL
#define RD_SLOTS 4096
#define RD_CACHE 256
#define RD_DBL_MAX 1.7976931348623157e308
/* The most rows a LIMIT or OFFSET binds (SQL's INTEGER). */
#define RD_ROWS 2147483647L
#define RD_CACHE_MAX 4096
/* A statement that waited for another transaction's locks: the command
 * runs again (c->busy). */
#define RD_WAIT ((db_status_t)-101)
/* A blocking pop with nothing to pop: the command runs again when one of
 * its keys changes or its deadline passes (c->redis_block). */
#define RD_BLOCK ((db_status_t)-102)

enum { RK_NONE = 0, RK_STRING = 's', RK_HASH = 'h', RK_LIST = 'l', RK_SET = 'S', RK_ZSET = 'z' };

typedef struct rd_arg {
    const char *p;
    size_t n;
} rd_arg_t;

/* A statement prepared once for the connection, by its text. */
typedef struct rd_cached {
    struct rd_cached *next;
    char *sql;
    db_stmt_t *stmt;
} rd_cached_t;

typedef struct rd_cache {
    rd_cached_t *buckets[RD_CACHE];
    size_t count;
} rd_cache_t;

/* MULTI's queued commands: their arguments, copied. */
typedef struct rd_queued {
    struct rd_queued *next;
    size_t argc;
    rd_arg_t *argv;
    char *bytes;
} rd_queued_t;

/* A key WATCH watches (Redis's watchedKey): in its client's list (next)
 * and in its slot's chain of every client's watches (back: where it is
 * linked); what the key was at WATCH: missing, there until its deadline
 * (until, -1 for none), or there but past it (which Redis counts as
 * missing); touched by a committed change of the key since. */
enum { RW_ABSENT, RW_LIVE, RW_EXPIRED };
typedef struct rd_watch {
    struct rd_watch *next;
    struct rd_watch *chain, **back;
    int db, state, touched;
    double until;
    size_t slot, n;
    char *key;                     /* n bytes, after the struct. */
} rd_watch_t;

typedef struct rd_param {
    int type;                      /* RP_* */
    const char *p;
    size_t n;
    long i;
    double d;
} rd_param_t;

enum { RP_BLOB = 1, RP_TEXT, RP_INT, RP_DOUBLE, RP_STAMP, RP_NULL };

typedef db_status_t (*rd_row_t)(void *user, const db_batch_t *batch, size_t row);

static server_t *rd_server;

/* ---- replies ------------------------------------------------------------------ */

static void rd_put(client_t *c, const char *text)
{
    put_bytes(&c->held, text, strlen(text));
}

static void rd_line(client_t *c, int type, const char *text, size_t n)
{
    put_byte(&c->held, type);
    put_bytes(&c->held, text, n);
    put_bytes(&c->held, "\r\n", 2);
}

static void rd_ok(client_t *c)
{
    rd_put(c, "+OK\r\n");
}

static void rd_simple(client_t *c, const char *text)
{
    rd_line(c, '+', text, strlen(text));
}

/* An error: its text, a line (no CR or LF). */
static void rd_error(client_t *c, const char *text)
{
    size_t n;
    char line[300];
    for (n = 0; text[n] && n < sizeof(line) - 1; n++) line[n] = text[n] == '\r' || text[n] == '\n' ? ' ' : text[n];
    rd_line(c, '-', line, n);
}

static void rd_count(client_t *c, int type, long n)
{
    char text[32];
    sprintf(text, "%c%ld\r\n", type, n);
    rd_put(c, text);
}

static void rd_int(client_t *c, long n)
{
    rd_count(c, ':', n);
}

static void rd_bulk(client_t *c, const char *p, size_t n)
{
    char text[32], *at;
    unsigned long left;
    /* $<n>\r\n, the digits written from the end. */
    at = text + sizeof(text);
    *--at = '\n';
    *--at = '\r';
    left = (unsigned long)n;
    do {
        *--at = (char)('0' + left % 10);
        left /= 10;
    } while (left);
    *--at = '$';
    put_bytes(&c->held, at, (size_t)(text + sizeof(text) - at));
    put_bytes(&c->held, p, n);
    put_bytes(&c->held, "\r\n", 2);
}

static void rd_bulk_text(client_t *c, const char *text)
{
    rd_bulk(c, text, strlen(text));
}

static void rd_null(client_t *c)
{
    rd_put(c, c->redis_proto == 3 ? "_\r\n" : "$-1\r\n");
}

static void rd_null_array(client_t *c)
{
    rd_put(c, c->redis_proto == 3 ? "_\r\n" : "*-1\r\n");
}

static void rd_array(client_t *c, size_t n)
{
    rd_count(c, '*', (long)n);
}

/* A map of n pairs: RESP3's, or an array of 2n. */
static void rd_map(client_t *c, size_t n)
{
    if (c->redis_proto == 3) rd_count(c, '%', (long)n);
    else rd_count(c, '*', (long)(2 * n));
}

static void rd_set_of(client_t *c, size_t n)
{
    rd_count(c, c->redis_proto == 3 ? '~' : '*', (long)n);
}

/* A double as Redis writes one: an integer's digits, inf, -inf, or the
 * fewest of 15, 16 or 17 significant digits that read back the same. */
static size_t rd_double_text(double d, char *out)
{
    int digits;
    size_t n;
    if (d == 0) return (size_t)sprintf(out, 1.0 / d < 0 ? "-0" : "0");
    if (d != d) return (size_t)sprintf(out, "nan");
    if (d > 1.7976931348623157e308 || d < -1.7976931348623157e308) return (size_t)sprintf(out, d > 0 ? "inf" : "-inf");
    if (d > -4503599627370495.0 && d < 4503599627370496.0 && d == (double)(long)d)
        return (size_t)sprintf(out, "%ld", (long)d);
    for (digits = 15, n = 0; digits <= 17; digits++) {
        n = (size_t)sprintf(out, "%.*g", digits, d);
        if (strtod(out, NULL) == d) break;
    }
    return n;
}

static void rd_double(client_t *c, double d)
{
    char text[64];
    size_t n;
    if (c->redis_proto == 3) {
        text[0] = ',';
        n = rd_double_text(d, text + 1);
        memcpy(text + 1 + n, "\r\n", 3);
        rd_put(c, text);
        return;
    }
    n = rd_double_text(d, text);
    rd_bulk(c, text, n);
}

/* ---- arguments ---------------------------------------------------------------- */

static int rd_is(const rd_arg_t *a, const char *word)
{
    size_t i;
    for (i = 0; i < a->n && word[i]; i++)
        if (toupper((unsigned char)a->p[i]) != toupper((unsigned char)word[i])) return 0;
    return i == a->n && !word[i];
}

/* An integer as Redis reads one (string2ll): an optional -, no leading
 * zeros, at most 20 digits, inside 64 bits. */
static int rd_long(const char *p, size_t n, long *out)
{
    size_t i;
    int negative;
    unsigned long v, limit;
    if (!n || n > 20) return 0;
    if (n == 1 && p[0] == '0') {
        *out = 0;
        return 1;
    }
    i = 0;
    negative = p[0] == '-';
    if (negative) i++;
    if (i == n || p[i] < '1' || p[i] > '9') return 0;
    limit = negative ? (unsigned long)LONG_MAX + 1UL : (unsigned long)LONG_MAX;
    for (v = 0; i < n; i++) {
        if (p[i] < '0' || p[i] > '9') return 0;
        if (v > (limit - (unsigned long)(p[i] - '0')) / 10) return 0;
        v = v * 10 + (unsigned long)(p[i] - '0');
    }
    *out = negative ? (v == (unsigned long)LONG_MAX + 1UL ? LONG_MIN : -(long)v) : (long)v;
    return 1;
}

static int rd_arg_long(client_t *c, const rd_arg_t *a, long *out)
{
    if (rd_long(a->p, a->n, out)) return 1;
    rd_error(c, "ERR value is not an integer or out of range");
    return 0;
}

/* A double as Redis reads a score (string2d): strtod's whole text, no
 * space before it, no NaN, neither overflow nor underflow to zero; inf,
 * infinity and their signs in any case when infinite. */
static int rd_parse_double(const char *p, size_t n, double *out, int infinite)
{
    char text[128], word[16], *end;
    size_t sign, w;
    if (!n || n >= sizeof(text) || isspace((unsigned char)p[0])) return 0;
    memcpy(text, p, n);
    text[n] = '\0';
    sign = text[0] == '+' || text[0] == '-';
    for (w = 0; w + sign < n && w < sizeof(word) - 1; w++) word[w] = (char)tolower((unsigned char)text[w + sign]);
    word[w] = '\0';
    if (w + sign == n && (!strcmp(word, "inf") || !strcmp(word, "infinity"))) {
        *out = text[0] == '-' ? -HUGE_VAL : HUGE_VAL;
        return infinite;
    }
    errno = 0;
    *out = strtod(text, &end);
    if (end != text + n || *out != *out) return 0;
    if (errno == ERANGE && (*out == 0 || *out > 1.7976931348623157e308 || *out < -1.7976931348623157e308)) return 0;
    return 1;
}

/* ---- time ----------------------------------------------------------------------- */

static double rd_now_ms(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (double)tv.tv_sec * 1000.0 + (double)(tv.tv_usec / 1000);
}

/* Days from 1970-01-01 to y-m-d (proleptic Gregorian). */
static long rd_days(long y, long m, long d)
{
    long era, yoe, doy, doe;
    y -= m <= 2;
    era = (y >= 0 ? y : y - 399) / 400;
    yoe = y - era * 400;
    doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

/* A deadline in ms since 1970 as TIMESTAMP's text, UTC. */
static void rd_stamp(double ms, char out[80])
{
    long days, secs, z, era, doe, yoe, y, doy, mp, d, m, rest;
    double whole;
    whole = floor(ms / 1000.0);
    rest = (long)(ms - whole * 1000.0);
    days = (long)floor(whole / 86400.0);
    secs = (long)(whole - (double)days * 86400.0);
    z = days + 719468;
    era = (z >= 0 ? z : z - 146096) / 146097;
    doe = z - era * 146097;
    yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    y = yoe + era * 400;
    doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    mp = (5 * doy + 2) / 153;
    d = doy - (153 * mp + 2) / 5 + 1;
    m = mp + (mp < 10 ? 3 : -9);
    y += m <= 2;
    sprintf(out, "%04d-%02d-%02d %02d:%02d:%02d.%03d000", (int)(y % 100000), (int)(m % 100), (int)(d % 100),
            (int)(secs / 3600 % 100), (int)(secs / 60 % 60), (int)(secs % 60), (int)(rest % 1000));
}

/* TIMESTAMP's text back in ms, or -1. */
static double rd_stamp_ms(const char *p, size_t n)
{
    long y, mo, d, h, mi, s, frac, digits;
    size_t i;
    char text[48];
    if (n >= sizeof(text)) return -1;
    memcpy(text, p, n);
    text[n] = '\0';
    if (sscanf(text, "%ld-%ld-%ld %ld:%ld:%ld", &y, &mo, &d, &h, &mi, &s) != 6) return -1;
    frac = 0;
    digits = 0;
    for (i = 0; text[i] && text[i] != '.'; i++) {}
    if (text[i] == '.')
        for (i++; text[i] >= '0' && text[i] <= '9' && digits < 3; i++, digits++) frac = frac * 10 + (text[i] - '0');
    while (digits < 3) {
        frac *= 10;
        digits++;
    }
    return ((double)rd_days(y, mo, d) * 86400.0 + (double)(h * 3600 + mi * 60 + s)) * 1000.0 + (double)frac;
}

/* ---- statements --------------------------------------------------------------- */

/* A word at a time: statements' texts are long. */
static unsigned long rd_hash(const char *p, size_t n)
{
    unsigned long h, w;
    size_t i;
    h = 2166136261UL;
    for (i = 0; i + sizeof(w) <= n; i += sizeof(w)) {
        memcpy(&w, p + i, sizeof(w));
        h = (h ^ w) * 2654435761UL;
        h ^= h >> 15;
    }
    for (; i < n; i++) h = (h ^ (unsigned char)p[i]) * 16777619UL;
    h ^= (h >> 16) >> 16;
    h ^= h >> 13;
    return h & 0xFFFFFFFFUL;
}

static void rd_cache_clear(rd_cache_t *cache)
{
    size_t b;
    for (b = 0; b < RD_CACHE; b++) {
        rd_cached_t *e;
        while ((e = cache->buckets[b])) {
            cache->buckets[b] = e->next;
            db_finalize(e->stmt);
            free(e->sql);
            free(e);
        }
    }
    cache->count = 0;
}

static void rd_cache_free(client_t *c)
{
    if (!c->redis_cache) return;
    rd_cache_clear(c->redis_cache);
    free(c->redis_cache);
    c->redis_cache = NULL;
}

/* sql's statement, prepared once (again when it went stale). */
static db_status_t rd_statement(server_t *s, client_t *c, const char *sql, db_stmt_t **out)
{
    rd_cached_t *e;
    unsigned long b;
    db_status_t status;
    size_t n;
    if (!c->redis_cache) {
        c->redis_cache = (rd_cache_t *)calloc(1, sizeof(rd_cache_t));
        if (!c->redis_cache) return DB_NOMEM;
    }
    n = strlen(sql);
    b = rd_hash(sql, n) % RD_CACHE;
    for (e = c->redis_cache->buckets[b]; e && strcmp(e->sql, sql); e = e->next) {}
    if (e && db_stale(e->stmt)) {
        db_finalize(e->stmt);
        e->stmt = NULL;
        status = db_prepare(s->db, sql, &e->stmt);
        if (status != DB_OK) {
            rd_cached_t **link;
            for (link = &c->redis_cache->buckets[b]; *link != e; link = &(*link)->next) {}
            *link = e->next;
            free(e->sql);
            free(e);
            c->redis_cache->count--;
            return status;
        }
    }
    if (!e) {
        /* Texts are few (no values in them); a cache past its bound starts
         * again rather than grow. */
        if (c->redis_cache->count >= RD_CACHE_MAX) rd_cache_clear(c->redis_cache);
        e = (rd_cached_t *)calloc(1, sizeof(*e));
        if (!e) return DB_NOMEM;
        e->sql = (char *)malloc(n + 1);
        if (!e->sql) {
            free(e);
            return DB_NOMEM;
        }
        memcpy(e->sql, sql, n + 1);
        status = db_prepare(s->db, sql, &e->stmt);
        if (status != DB_OK) {
            free(e->sql);
            free(e);
            return status;
        }
        db_raw_doubles(e->stmt, 1);
        e->next = c->redis_cache->buckets[b];
        c->redis_cache->buckets[b] = e;
        c->redis_cache->count++;
    }
    *out = e->stmt;
    return DB_OK;
}

/* sql with params bound in order, each row to each, the rows it changed
 * to *changes. */
static db_status_t rd_run(server_t *s, client_t *c, const char *sql, const rd_param_t *params, size_t count,
                          rd_row_t each, void *user, size_t *changes)
{
    db_stmt_t *stmt;
    db_status_t status;
    size_t i;
    if (changes) *changes = 0;
    stmt = NULL;
    status = rd_statement(s, c, sql, &stmt);
    for (i = 0; status == DB_OK && i < count; i++) {
        const rd_param_t *p;
        p = &params[i];
        switch (p->type) {
        case RP_BLOB: status = db_bind_blob(stmt, i + 1, p->p ? p->p : "", p->n); break;
        case RP_TEXT: status = db_bind_text(stmt, i + 1, p->p, p->n); break;
        case RP_INT:
            if (p->i >= -2147483647L - 1 && p->i <= 2147483647L) status = db_bind_integer(stmt, i + 1, p->i);
            else {
                char text[32];
                sprintf(text, "%ld", p->i);
                status = db_bind_bigint(stmt, i + 1, text);
            }
            break;
        case RP_DOUBLE: status = db_bind_double(stmt, i + 1, p->d); break;
        case RP_STAMP: status = db_bind_timestamp(stmt, i + 1, p->p); break;
        default: status = db_bind_null(stmt, i + 1); break;
        }
    }
    if (status == DB_OK) status = db_execute(stmt);
    if (status == DB_OK && db_column_count(stmt)) {
        const db_batch_t *batch;
        size_t r;
        while ((status = db_next(stmt, &batch)) == DB_ROW) {
            status = DB_OK;
            for (r = 0; each && status == DB_OK && r < batch->row_count; r++) status = each(user, batch, r);
            if (status != DB_OK) break;
        }
        if (status == DB_DONE) status = DB_OK;
    }
    if (changes && status == DB_OK) *changes = db_changes(stmt);
    return status;
}

static db_status_t rd_plain(server_t *s, client_t *c, const char *sql)
{
    return rd_run(s, c, sql, NULL, 0, NULL, NULL, NULL);
}

/* A column's bytes at row, or 0 for NULL. */
static int rd_cell(const db_batch_t *b, size_t col, size_t row, const char **p, size_t *n)
{
    const db_vector_t *v;
    v = &b->columns[col];
    if (v->valid && !v->valid[row]) return 0;
    *p = v->texts[row].data;
    *n = v->texts[row].size;
    return 1;
}

static long rd_cell_long(const db_batch_t *b, size_t col, size_t row)
{
    const db_vector_t *v;
    v = &b->columns[col];
    if (v->valid && !v->valid[row]) return 0;
    if (v->integers) return v->integers[row];
    if (v->texts) return strtol(v->texts[row].data, NULL, 10);
    return 0;
}

static double rd_cell_double(const db_batch_t *b, size_t col, size_t row)
{
    const db_vector_t *v;
    v = &b->columns[col];
    if (v->valid && !v->valid[row]) return 0;
    if (v->reals) return v->reals[row];
    if (v->integers) return (double)v->integers[row];
    return v->texts ? strtod(v->texts[row].data, NULL) : 0;
}

/* Copied bytes, appended. */
typedef struct rd_bytes {
    char *p;
    size_t n, cap;
    int failed;
} rd_bytes_t;

static void rd_bytes_add(rd_bytes_t *b, const char *p, size_t n)
{
    if (b->failed) return;
    if (b->n + n + 1 > b->cap) {
        size_t cap;
        char *grown;
        cap = b->cap ? b->cap * 2 : 64;
        while (cap < b->n + n + 1) cap *= 2;
        grown = (char *)realloc(b->p, cap);
        if (!grown) {
            b->failed = 1;
            return;
        }
        b->p = grown;
        b->cap = cap;
    }
    if (n) memcpy(b->p + b->n, p, n);
    b->n += n;
    b->p[b->n] = '\0';
}

static void rd_bytes_free(rd_bytes_t *b)
{
    free(b->p);
    memset(b, 0, sizeof(*b));
}

/* Rows of byte strings (and, with doubles, a score after each), kept. */
typedef struct rd_list {
    rd_bytes_t data;
    size_t *at, *len;
    double *score;
    long *index;
    size_t count, cap;
    size_t columns;                /* Byte columns a row has: 1 or 2. */
    int scored, indexed, failed;
} rd_list_t;

/* Room for more rows (two byte columns, a score and an index each): 0
 * out of memory, the list marked failed. */
static int rd_list_grow(rd_list_t *l)
{
    size_t cap;
    size_t *at, *len;
    double *score;
    long *index;
    cap = l->cap ? l->cap * 2 : 16;
    at = (size_t *)realloc(l->at, cap * 2 * sizeof(size_t));
    if (at) l->at = at;
    len = (size_t *)realloc(l->len, cap * 2 * sizeof(size_t));
    if (len) l->len = len;
    score = (double *)realloc(l->score, cap * sizeof(double));
    if (score) l->score = score;
    index = (long *)realloc(l->index, cap * sizeof(long));
    if (index) l->index = index;
    if (!at || !len || !score || !index) {
        l->failed = 1;
        return 0;
    }
    l->cap = cap;
    return 1;
}

static db_status_t rd_list_row(void *user, const db_batch_t *b, size_t row)
{
    rd_list_t *l;
    size_t k, col;
    l = (rd_list_t *)user;
    if (l->count + 2 > l->cap && !rd_list_grow(l)) return DB_OK;
    col = 0;
    for (k = 0; k < l->columns; k++) {
        const char *p;
        size_t n;
        if (!rd_cell(b, col, row, &p, &n)) {
            p = "";
            n = 0;
        }
        l->at[l->count * 2 + k] = l->data.n;
        l->len[l->count * 2 + k] = n;
        rd_bytes_add(&l->data, p, n);
        col++;
    }
    if (l->scored) {
        double v;
        long inf;
        v = rd_cell_double(b, col++, row);
        inf = rd_cell_long(b, col++, row);
        l->score[l->count] = inf > 0 ? HUGE_VAL : inf < 0 ? -HUGE_VAL : v;
    }
    if (l->indexed) l->index[l->count] = rd_cell_long(b, col++, row);
    l->count++;
    return DB_OK;
}

/* One more row of one byte column. */
static void rd_list_row_bytes(rd_list_t *l, const char *p, size_t n)
{
    if (l->count + 2 > l->cap) {
        size_t cap;
        size_t *at, *len;
        cap = l->cap ? l->cap * 2 : 16;
        at = (size_t *)realloc(l->at, cap * 2 * sizeof(size_t));
        if (at) l->at = at;
        len = (size_t *)realloc(l->len, cap * 2 * sizeof(size_t));
        if (len) l->len = len;
        if (!at || !len) {
            l->failed = 1;
            return;
        }
        l->cap = cap;
    }
    l->at[l->count * 2] = l->data.n;
    l->len[l->count * 2] = n;
    rd_bytes_add(&l->data, p, n);
    l->count++;
}

/* One more row of one byte column and a score (a scored list's). */
static void rd_list_row_scored(rd_list_t *l, const char *p, size_t n, double score)
{
    if (l->count + 2 > l->cap && !rd_list_grow(l)) return;
    l->at[l->count * 2] = l->data.n;
    l->len[l->count * 2] = n;
    rd_bytes_add(&l->data, p, n);
    l->score[l->count] = score;
    l->count++;
}

static void rd_list_init(rd_list_t *l, size_t columns, int scored, int indexed)
{
    memset(l, 0, sizeof(*l));
    l->columns = columns;
    l->scored = scored;
    l->indexed = indexed;
}

static void rd_list_free(rd_list_t *l)
{
    rd_bytes_free(&l->data);
    free(l->at);
    free(l->len);
    free(l->score);
    free(l->index);
    memset(l, 0, sizeof(*l));
}

static const char *rd_item(const rd_list_t *l, size_t i, size_t k, size_t *n)
{
    *n = l->len[i * 2 + k];
    return l->data.p + l->at[i * 2 + k];
}

/* ---- the tables ------------------------------------------------------------------ */

static const char *rd_suffix(int kind)
{
    return kind == RK_HASH ? "_hash" : kind == RK_LIST ? "_list" : kind == RK_SET ? "_set" :
           kind == RK_ZSET ? "_zset" : "";
}

static const char *rd_type_name(int kind)
{
    return kind == RK_STRING ? "string" : kind == RK_HASH ? "hash" : kind == RK_LIST ? "list" :
           kind == RK_SET ? "set" : kind == RK_ZSET ? "zset" : "none";
}

static int rd_kind_of(const char *p, size_t n)
{
    if (n == 6 && !memcmp(p, "string", 6)) return RK_STRING;
    if (n == 4 && !memcmp(p, "hash", 4)) return RK_HASH;
    if (n == 4 && !memcmp(p, "list", 4)) return RK_LIST;
    if (n == 3 && !memcmp(p, "set", 3)) return RK_SET;
    if (n == 4 && !memcmp(p, "zset", 4)) return RK_ZSET;
    return RK_NONE;
}

static int rd_kind_bit(int kind)
{
    return kind == RK_HASH ? 2 : kind == RK_LIST ? 4 : kind == RK_SET ? 8 : kind == RK_ZSET ? 16 : 1;
}

/* sql with "T" put for the table "redis"."db<n><suffix>" (of kind) and
 * "M" for the keys' table, into out. */
/* A table's quoted name: "redis"."db<n><suffix>", written without printf
 * (a command builds several statements' texts). */
static size_t rd_table_name(char *out, int db, const char *suffix)
{
    size_t n;
    memcpy(out, "\"redis\".\"db", 11);
    n = 11;
    if (db >= 10) out[n++] = (char)('0' + db / 10);
    out[n++] = (char)('0' + db % 10);
    while (*suffix) out[n++] = *suffix++;
    out[n++] = '"';
    return n;
}

static void rd_sql(char *out, const char *pattern, int db, int kind)
{
    size_t n;
    for (;;) {
        /* The text up to the next table, copied at once. */
        n = strcspn(pattern, "@#");
        memcpy(out, pattern, n);
        out += n;
        pattern += n;
        if (!*pattern) break;
        out += rd_table_name(out, db, *pattern == '@' ? rd_suffix(kind) : "");
        pattern++;
    }
    *out = '\0';
}

/* The tables of database db for kind (and the keys' table), made when
 * they are not. */
static db_status_t rd_ensure(server_t *s, client_t *c, int db, int kind)
{
    char sql[512];
    db_status_t status;
    int bit;
    bit = rd_kind_bit(kind);
    if ((s->redis_made[db] & 1) && (s->redis_made[db] & bit)) return DB_OK;
    if (!(s->redis_made[db] & 1)) {
        status = rd_plain(s, c, "CREATE SCHEMA IF NOT EXISTS \"redis\"");
        if (status != DB_OK) return status;
        rd_sql(sql, "CREATE TABLE IF NOT EXISTS # (k BYTEA PRIMARY KEY, kind TEXT NOT NULL, v BYTEA, "
               "until TIMESTAMP(6), n BIGINT, lo BIGINT, hi BIGINT, h BIGINT GENERATED ALWAYS AS (crc32(k)) STORED)",
               db, RK_STRING);
        status = rd_plain(s, c, sql);
        if (status == DB_OK) {
            sprintf(sql, "CREATE INDEX IF NOT EXISTS \"db%d_h\" ON \"redis\".\"db%d\" (h)", db, db);
            status = rd_plain(s, c, sql);
        }
        if (status != DB_OK) return status;
        s->redis_made[db] |= 1;
    }
    if (kind == RK_STRING || kind == RK_NONE || (s->redis_made[db] & bit)) return DB_OK;
    if (kind == RK_HASH) {
        rd_sql(sql, "CREATE TABLE IF NOT EXISTS @ (k BYTEA NOT NULL, f BYTEA NOT NULL, v BYTEA NOT NULL, "
               "PRIMARY KEY (k, f))", db, kind);
        status = rd_plain(s, c, sql);
        if (status == DB_OK) {
            sprintf(sql, "CREATE INDEX IF NOT EXISTS \"db%d_hash_k\" ON \"redis\".\"db%d_hash\" (k)", db, db);
            status = rd_plain(s, c, sql);
        }
    } else if (kind == RK_LIST) {
        rd_sql(sql, "CREATE TABLE IF NOT EXISTS @ (k BYTEA NOT NULL, i BIGINT NOT NULL, v BYTEA NOT NULL, "
               "PRIMARY KEY (k, i))", db, kind);
        status = rd_plain(s, c, sql);
        if (status == DB_OK) {
            sprintf(sql, "CREATE INDEX IF NOT EXISTS \"db%d_list_ki\" ON \"redis\".\"db%d_list\" (k, i)", db, db);
            status = rd_plain(s, c, sql);
        }
    } else if (kind == RK_SET) {
        rd_sql(sql, "CREATE TABLE IF NOT EXISTS @ (k BYTEA NOT NULL, m BYTEA NOT NULL, PRIMARY KEY (k, m))", db,
               kind);
        status = rd_plain(s, c, sql);
        if (status == DB_OK) {
            sprintf(sql, "CREATE INDEX IF NOT EXISTS \"db%d_set_k\" ON \"redis\".\"db%d_set\" (k)", db, db);
            status = rd_plain(s, c, sql);
        }
    } else {
        rd_sql(sql, "CREATE TABLE IF NOT EXISTS @ (k BYTEA NOT NULL, m BYTEA NOT NULL, s DOUBLE PRECISION NOT "
               "NULL, inf SMALLINT NOT NULL DEFAULT 0, PRIMARY KEY (k, m))", db, kind);
        status = rd_plain(s, c, sql);
        if (status == DB_OK) {
            /* Its view keeps (k, s): the ranges after a key's equality
             * read by score; inf and m only break ties, which a top-N
             * settles; two keys add a fifth of the memory four add. */
            sprintf(sql, "CREATE INDEX IF NOT EXISTS \"db%d_zset_ksim\" ON \"redis\".\"db%d_zset\" (k, s, inf, m) "
                    "WITH (order = 'auto(keys=2)')", db, db);
            status = rd_plain(s, c, sql);
        }
    }
    if (status == DB_OK) s->redis_made[db] |= bit;
    return status;
}

/* ---- keys -------------------------------------------------------------------------- */

/* A key as found: its kind (RK_NONE when it is missing or expired), its
 * deadline (ms, or -1), a string's value. */
typedef struct rd_key {
    int kind;
    double until;
    rd_bytes_t value;
    int expired;                   /* There, but past its deadline. */
    long n;                        /* A collection's elements. */
    long lo, hi;                   /* A list's first and last positions. */
} rd_key_t;

static db_status_t rd_key_row(void *user, const db_batch_t *b, size_t row)
{
    rd_key_t *k;
    const char *p;
    size_t n;
    k = (rd_key_t *)user;
    if (rd_cell(b, 0, row, &p, &n)) k->kind = rd_kind_of(p, n);
    k->until = rd_cell(b, 2, row, &p, &n) ? rd_stamp_ms(p, n) : -1;
    if (rd_cell(b, 1, row, &p, &n)) rd_bytes_add(&k->value, p, n);
    k->n = rd_cell_long(b, 3, row);
    k->lo = rd_cell_long(b, 4, row);
    k->hi = rd_cell_long(b, 5, row);
    return DB_OK;
}

static void rd_note(server_t *s, int db, const rd_arg_t *key);

/* Every row of a key, of its kind's table too. */
static db_status_t rd_remove(server_t *s, client_t *c, int db, const rd_arg_t *key, int kind)
{
    char sql[256];
    rd_param_t p;
    db_status_t status;
    memset(&p, 0, sizeof(p));
    p.type = RP_BLOB;
    p.p = key->p;
    p.n = key->n;
    if (kind != RK_STRING && kind != RK_NONE) {
        status = rd_ensure(s, c, db, kind);
        if (status != DB_OK) return status;
        rd_sql(sql, "DELETE FROM @ WHERE k = ?", db, kind);
        status = rd_run(s, c, sql, &p, 1, NULL, NULL, NULL);
        if (status != DB_OK) return status;
    }
    rd_sql(sql, "DELETE FROM # WHERE k = ?", db, kind);
    status = rd_run(s, c, sql, &p, 1, NULL, NULL, NULL);
    if (status == DB_OK) rd_note(s, db, key);
    return status;
}

/* The key in database db: an expired one is removed and reads missing. */
static db_status_t rd_lookup(server_t *s, client_t *c, int db, const rd_arg_t *key, rd_key_t *out)
{
    char sql[256];
    rd_param_t p;
    db_status_t status;
    memset(out, 0, sizeof(*out));
    out->until = -1;
    status = rd_ensure(s, c, db, RK_NONE);
    if (status != DB_OK) return status;
    memset(&p, 0, sizeof(p));
    p.type = RP_BLOB;
    p.p = key->p;
    p.n = key->n;
    rd_sql(sql, "SELECT kind, v, until, n, lo, hi FROM # WHERE k = ?", db, RK_NONE);
    status = rd_run(s, c, sql, &p, 1, rd_key_row, out, NULL);
    if (status != DB_OK) return status;
    if (out->value.failed) return DB_NOMEM;
    if (out->kind && out->until >= 0 && out->until <= rd_now_ms()) {
        int kind;
        kind = out->kind;
        out->kind = RK_NONE;
        out->expired = 1;
        rd_bytes_free(&out->value);
        status = rd_remove(s, c, db, key, kind);
    }
    return status;
}

static void rd_key_free(rd_key_t *k)
{
    rd_bytes_free(&k->value);
}

/* The versions blocked clients wait on: a write bumps its key's slot.
 * The slot chains WATCH's keys too. */
static size_t rd_slot_bytes(int db, const char *p, size_t n)
{
    return (rd_hash(p, n) ^ (unsigned long)db * 2654435761UL) % RD_SLOTS;
}

static size_t rd_slot(int db, const rd_arg_t *key)
{
    return rd_slot_bytes(db, key->p, key->n);
}

/* Commits are shown to the server (rd_committed) while a client watches
 * keys or waits on them. */
static void rd_commit_on(server_t *s)
{
    db_commit_watch_on(s->db, s->redis_watch_count != 0 || s->redis_blocked != 0);
}

/* A committed change of key in database db: its slot bumped, and the
 * watches of it touched. A row of a kind's table (keyrow 0), one of the
 * key's elements, is nothing to a key missing or past its deadline at
 * WATCH. A key past its deadline then and now deleted is missing as it
 * was, as Redis has it. */
static void rd_touch(server_t *s, int db, const db_text_t *key, int keyrow, int deleted)
{
    rd_watch_t *w;
    size_t slot;
    slot = rd_slot_bytes(db, key->data, key->size);
    s->redis_versions[slot]++;
    for (w = s->redis_watched[slot]; w; w = w->chain) {
        if (w->db != db || w->n != key->size || (key->size && memcmp(w->key, key->data, key->size))) continue;
        if (w->state != RW_LIVE && !keyrow) continue;
        if (w->state == RW_EXPIRED && deleted) w->state = RW_ABSENT;
        else w->touched = 1;
    }
}

/* Changes whose rows are unknown: every watch of database db touched
 * (any database's for db -1). */
static void rd_touch_db(server_t *s, int db)
{
    rd_watch_t *w;
    size_t i;
    for (i = 0; i < RD_SLOTS; i++) {
        s->redis_versions[i]++;
        for (w = s->redis_watched[i]; w; w = w->chain)
            if (db < 0 || w->db == db) w->touched = 1;
    }
}

/* A table of the redis schema as db<n> (keyrow 1) or db<n><suffix>, its
 * database; -1 for any other name. */
static int rd_table_db(const char *name, int *keyrow)
{
    int db;
    if (name[0] != 'd' || name[1] != 'b' || name[2] < '0' || name[2] > '9') return -1;
    db = name[2] - '0';
    name += 3;
    if (*name >= '0' && *name <= '9' && db) db = db * 10 + *name++ - '0';
    if (db >= RD_DATABASES) return -1;
    *keyrow = *name == '\0';
    return db;
}

/* Every commit's change of a row of the redis schema, whoever made it:
 * a Redis command, or SQL (db_set_commit_watch). */
static void rd_committed(void *user, const char *table, const db_text_t *before, const db_text_t *after)
{
    server_t *s;
    int db, keyrow, same;
    s = (server_t *)user;
    if (!table) {
        rd_touch_db(s, -1);
        return;
    }
    db = rd_table_db(table, &keyrow);
    if (db < 0) return;
    if (!before && !after) {
        rd_touch_db(s, db);
        return;
    }
    same = before && after && before->size == after->size &&
           (!before->size || !memcmp(before->data, after->data, before->size));
    if (before) rd_touch(s, db, before, keyrow, !same);
    if (after && !same) rd_touch(s, db, after, keyrow, 0);
}

static void rd_note(server_t *s, int db, const rd_arg_t *key)
{
    s->redis_versions[rd_slot(db, key)]++;
}

static void rd_note_all(server_t *s)
{
    size_t i;
    for (i = 0; i < RD_SLOTS; i++) s->redis_versions[i]++;
}

/* The key's row: made (of kind) or its kind kept, its deadline kept. */
static db_status_t rd_mark(server_t *s, client_t *c, int db, const rd_arg_t *key, int kind)
{
    char sql[256];
    rd_param_t p[2];
    memset(p, 0, sizeof(p));
    p[0].type = RP_BLOB;
    p[0].p = key->p;
    p[0].n = key->n;
    p[1].type = RP_TEXT;
    p[1].p = rd_type_name(kind);
    p[1].n = strlen(p[1].p);
    rd_sql(sql, kind == RK_LIST ? "INSERT INTO # (k, kind, v, until, n, lo, hi) VALUES (?, ?, NULL, NULL, 0, 0, -1) "
           "ON CONFLICT (k) DO NOTHING" : "INSERT INTO # (k, kind, v, until, n) VALUES (?, ?, NULL, NULL, 0) "
           "ON CONFLICT (k) DO NOTHING", db, kind);
    rd_note(s, db, key);
    return rd_run(s, c, sql, p, 2, NULL, NULL, NULL);
}

/* A string's value set; until: its deadline (ms), -1 none, -2 the one it
 * has. */
static db_status_t rd_write_string(server_t *s, client_t *c, int db, const rd_arg_t *key, const char *v, size_t n,
                                   double until)
{
    char sql[320], stamp[80];
    rd_param_t p[3];
    memset(p, 0, sizeof(p));
    p[0].type = RP_BLOB;
    p[0].p = key->p;
    p[0].n = key->n;
    p[1].type = RP_BLOB;
    p[1].p = v;
    p[1].n = n;
    rd_note(s, db, key);
    if (until == -2) {
        rd_sql(sql, "INSERT INTO # (k, kind, v, until) VALUES (?, 'string', ?, NULL) ON CONFLICT (k) DO UPDATE "
               "SET kind = 'string', v = excluded.v", db, RK_STRING);
        return rd_run(s, c, sql, p, 2, NULL, NULL, NULL);
    }
    if (until >= 0) {
        rd_stamp(until, stamp);
        p[2].type = RP_STAMP;
        p[2].p = stamp;
    } else p[2].type = RP_NULL;
    rd_sql(sql, "INSERT INTO # (k, kind, v, until) VALUES (?, 'string', ?, ?) ON CONFLICT (k) DO UPDATE "
           "SET kind = 'string', v = excluded.v, until = excluded.until", db, RK_STRING);
    return rd_run(s, c, sql, p, 3, NULL, NULL, NULL);
}

/* A key's deadline set (ms), or (until < 0) taken away. */
static db_status_t rd_set_until(server_t *s, client_t *c, int db, const rd_arg_t *key, double until)
{
    char sql[256], stamp[80];
    rd_param_t p[2];
    memset(p, 0, sizeof(p));
    if (until >= 0) {
        rd_stamp(until, stamp);
        p[0].type = RP_STAMP;
        p[0].p = stamp;
    } else p[0].type = RP_NULL;
    p[1].type = RP_BLOB;
    p[1].p = key->p;
    p[1].n = key->n;
    rd_sql(sql, "UPDATE # SET until = ? WHERE k = ?", db, RK_NONE);
    rd_note(s, db, key);
    return rd_run(s, c, sql, p, 2, NULL, NULL, NULL);
}

/* The elements a collection key has left (its kind's table). */
static db_status_t rd_size(server_t *s, client_t *c, int db, const rd_arg_t *key, int kind, long *out)
{
    char sql[256];
    rd_param_t p;
    rd_list_t l;
    db_status_t status;
    memset(&p, 0, sizeof(p));
    p.type = RP_BLOB;
    p.p = key->p;
    p.n = key->n;
    *out = 0;
    status = rd_ensure(s, c, db, kind);
    if (status != DB_OK) return status;
    rd_sql(sql, "SELECT n FROM # WHERE k = ?", db, kind);
    rd_list_init(&l, 0, 0, 1);
    status = rd_run(s, c, sql, &p, 1, rd_list_row, &l, NULL);
    if (status == DB_OK && l.count) *out = l.index[0];
    if (status == DB_OK && l.failed) status = DB_NOMEM;
    rd_list_free(&l);
    return status;
}

/* A collection's count (its key row's n) moved by delta as its elements
 * were written; with none left the key goes too. */
static db_status_t rd_counted(server_t *s, client_t *c, int db, const rd_arg_t *key, long delta)
{
    char sql[256];
    rd_param_t p[2];
    rd_list_t l;
    db_status_t status;
    memset(p, 0, sizeof(p));
    p[0].type = RP_INT;
    p[0].i = delta;
    p[1].type = RP_BLOB;
    p[1].p = key->p;
    p[1].n = key->n;
    rd_sql(sql, "UPDATE # SET n = n + ? WHERE k = ? RETURNING n", db, RK_NONE);
    rd_list_init(&l, 0, 0, 1);
    status = rd_run(s, c, sql, p, 2, rd_list_row, &l, NULL);
    if (status == DB_OK && l.count && l.index[0] <= 0) {
        rd_sql(sql, "DELETE FROM # WHERE k = ?", db, RK_NONE);
        status = rd_run(s, c, sql, &p[1], 1, NULL, NULL, NULL);
    }
    rd_list_free(&l);
    rd_note(s, db, key);
    return status;
}

/* ---- glob-style patterns (Redis's stringmatchlen) ------------------------------------ */

static int rd_match(const char *pattern, size_t plen, const char *string, size_t slen, int depth)
{
    if (depth > 1000) return 0;
    while (plen && slen) {
        switch (pattern[0]) {
        case '*':
            while (plen > 1 && pattern[1] == '*') {
                pattern++;
                plen--;
            }
            if (plen == 1) return 1;
            while (slen) {
                if (rd_match(pattern + 1, plen - 1, string, slen, depth + 1)) return 1;
                string++;
                slen--;
            }
            return 0;
        case '?':
            string++;
            slen--;
            break;
        case '[': {
            int negate, matched;
            pattern++;
            plen--;
            negate = plen && pattern[0] == '^';
            if (negate) {
                pattern++;
                plen--;
            }
            matched = 0;
            for (;;) {
                if (!plen) break;
                if (pattern[0] == '\\' && plen >= 2) {
                    pattern++;
                    plen--;
                    if (pattern[0] == string[0]) matched = 1;
                } else if (pattern[0] == ']') {
                    break;
                } else if (plen >= 3 && pattern[1] == '-') {
                    int start, end, ch;
                    start = (unsigned char)pattern[0];
                    end = (unsigned char)pattern[2];
                    ch = (unsigned char)string[0];
                    if (start > end) {
                        int t;
                        t = start;
                        start = end;
                        end = t;
                    }
                    pattern += 2;
                    plen -= 2;
                    if (ch >= start && ch <= end) matched = 1;
                } else if (pattern[0] == string[0]) matched = 1;
                pattern++;
                plen--;
            }
            if (!plen) {
                pattern--;
                plen++;
            }
            if (negate) matched = !matched;
            if (!matched) return 0;
            string++;
            slen--;
            break;
        }
        case '\\':
            if (plen >= 2) {
                pattern++;
                plen--;
            }
            /* fall through */
        default:
            if (pattern[0] != string[0]) return 0;
            string++;
            slen--;
            break;
        }
        pattern++;
        plen--;
        if (!slen) {
            while (plen && pattern[0] == '*') {
                pattern++;
                plen--;
            }
            break;
        }
    }
    return !plen && !slen;
}

/* ---- commands -------------------------------------------------------------------------- */

typedef struct rd_ctx {
    server_t *s;
    client_t *c;
    size_t argc;
    const rd_arg_t *argv;
    int db;
    int opened;                    /* The command opened the transaction it runs in. */
} rd_ctx_t;

/* A command: done (DB_OK, its reply written), or a statement's failure
 * (the reply is the caller's). */
typedef db_status_t (*rd_fn_t)(rd_ctx_t *x);

/* The command's transaction, unless one is open (EXEC's, or SQL's). */
static db_status_t rd_begin(rd_ctx_t *x)
{
    db_status_t status;
    if (x->opened || db_in_transaction(x->s->db)) return DB_OK;
    status = rd_plain(x->s, x->c, "BEGIN");
    if (status == DB_OK) x->opened = 1;
    return status;
}

static const char *rd_wrongtype = "WRONGTYPE Operation against a key holding the wrong kind of value";

static void rd_param_blob(rd_param_t *p, const char *data, size_t n)
{
    memset(p, 0, sizeof(*p));
    p->type = RP_BLOB;
    p->p = data;
    p->n = n;
}

static void rd_param_key(rd_param_t *p, const rd_arg_t *a)
{
    rd_param_blob(p, a->p, a->n);
}

static void rd_param_long(rd_param_t *p, long i)
{
    memset(p, 0, sizeof(*p));
    p->type = RP_INT;
    p->i = i;
}

static void rd_param_double(rd_param_t *p, double d)
{
    memset(p, 0, sizeof(*p));
    p->type = RP_DOUBLE;
    p->d = d;
}

/* The key, of kind or missing: 1 found, 0 missing, -1 of another kind
 * (WRONGTYPE answered), -2 a failure (status). */
static int rd_want(rd_ctx_t *x, const rd_arg_t *key, int kind, rd_key_t *k, db_status_t *status)
{
    *status = rd_lookup(x->s, x->c, x->db, key, k);
    if (*status != DB_OK) return -2;
    if (!k->kind) return 0;
    if (k->kind != kind) {
        rd_error(x->c, rd_wrongtype);
        return -1;
    }
    return 1;
}

/* ---- strings ---------------------------------------------------------------------------- */

static db_status_t rd_get(rd_ctx_t *x)
{
    rd_key_t k;
    db_status_t status;
    int found;
    found = rd_want(x, &x->argv[1], RK_STRING, &k, &status);
    if (found == 1) rd_bulk(x->c, k.value.p ? k.value.p : "", k.value.n);
    else if (found == 0) rd_null(x->c);
    rd_key_free(&k);
    return status;
}

/* SET's and GETEX's expiry options at argv[from...]: the deadline (ms),
 * -1 none, -2 keep; 0 for a syntax error (answered). */
typedef struct rd_expiry {
    double until;
    int given, keep, persist;
} rd_expiry_t;

static int rd_expiry_option(rd_ctx_t *x, size_t *i, rd_expiry_t *e, const char *command, int getex)
{
    const rd_arg_t *a;
    long n;
    double now;
    char message[96];
    a = &x->argv[*i];
    if (rd_is(a, "KEEPTTL") && !getex) {
        if (e->given) return 0;
        e->keep = e->given = 1;
        return 1;
    }
    if (rd_is(a, "PERSIST") && getex) {
        if (e->given) return 0;
        e->persist = e->given = 1;
        return 1;
    }
    if (!rd_is(a, "EX") && !rd_is(a, "PX") && !rd_is(a, "EXAT") && !rd_is(a, "PXAT")) return -1;
    if (e->given || *i + 1 >= x->argc) return 0;
    (*i)++;
    if (!rd_long(x->argv[*i].p, x->argv[*i].n, &n)) {
        rd_error(x->c, "ERR value is not an integer or out of range");
        return -2;
    }
    sprintf(message, "ERR invalid expire time in '%s' command", command);
    if (n <= 0 || (double)n > 9.2e15) {
        rd_error(x->c, message);
        return -2;
    }
    now = rd_now_ms();
    if (rd_is(a, "EX")) e->until = now + (double)n * 1000.0;
    else if (rd_is(a, "PX")) e->until = now + (double)n;
    else if (rd_is(a, "EXAT")) e->until = (double)n * 1000.0;
    else e->until = (double)n;
    e->given = 1;
    return 1;
}

/* A string or no key: one statement writes it, as an update of a
 * string's row or a new row (with its deadline, ms, or none for -1);
 * *changed 0 for a key of another kind, which the update leaves for the
 * caller's way. */
static db_status_t rd_set_string(rd_ctx_t *x, const rd_arg_t *key, const rd_arg_t *value, double until,
                                 size_t *changed)
{
    char sql[320], stamp[80];
    rd_param_t p[3];
    db_status_t status;
    *changed = 0;
    rd_param_key(&p[0], key);
    rd_param_blob(&p[1], value->p, value->n);
    memset(&p[2], 0, sizeof(p[2]));
    if (until >= 0) {
        rd_stamp(until, stamp);
        p[2].type = RP_STAMP;
        p[2].p = stamp;
    } else p[2].type = RP_NULL;
    status = rd_ensure(x->s, x->c, x->db, RK_NONE);
    if (status != DB_OK) return status;
    rd_sql(sql, "INSERT INTO # (k, kind, v, until) VALUES (?, 'string', ?, ?) ON CONFLICT (k) DO UPDATE "
           "SET v = excluded.v, until = excluded.until WHERE kind = 'string'", x->db, RK_STRING);
    status = rd_run(x->s, x->c, sql, p, 3, NULL, NULL, changed);
    if (status == DB_OK && *changed) rd_note(x->s, x->db, key);
    return status;
}

static db_status_t rd_set(rd_ctx_t *x)
{
    rd_expiry_t e;
    rd_key_t k;
    db_status_t status;
    size_t i;
    int nx, xx, get;
    memset(&e, 0, sizeof(e));
    e.until = -1;
    nx = xx = get = 0;
    for (i = 3; i < x->argc; i++) {
        int got;
        if (rd_is(&x->argv[i], "NX") && !xx) nx = 1;
        else if (rd_is(&x->argv[i], "XX") && !nx) xx = 1;
        else if (rd_is(&x->argv[i], "GET")) get = 1;
        else {
            got = rd_expiry_option(x, &i, &e, "set", 0);
            if (got == -2) return DB_OK;
            if (got <= 0) {
                rd_error(x->c, "ERR syntax error");
                return DB_OK;
            }
        }
    }
    if (!nx && !xx && !get && !e.keep) {
        size_t changed;
        status = rd_set_string(x, &x->argv[1], &x->argv[2], e.until, &changed);
        if (status != DB_OK) return status;
        if (changed) {
            rd_ok(x->c);
            return DB_OK;
        }
    }
    status = rd_begin(x);
    if (status != DB_OK) return status;
    status = rd_lookup(x->s, x->c, x->db, &x->argv[1], &k);
    if (status != DB_OK) {
        rd_key_free(&k);
        return status;
    }
    if (get && k.kind && k.kind != RK_STRING) {
        rd_key_free(&k);
        rd_error(x->c, rd_wrongtype);
        return DB_OK;
    }
    if ((nx && k.kind) || (xx && !k.kind)) {
        if (get && k.kind) rd_bulk(x->c, k.value.p ? k.value.p : "", k.value.n);
        else rd_null(x->c);
        rd_key_free(&k);
        return DB_OK;
    }
    if (k.kind && k.kind != RK_STRING) status = rd_remove(x->s, x->c, x->db, &x->argv[1], k.kind);
    if (status == DB_OK)
        status = rd_write_string(x->s, x->c, x->db, &x->argv[1], x->argv[2].p, x->argv[2].n,
                                 !e.keep ? e.until : k.kind == RK_STRING ? -2 : k.kind ? k.until : -1);
    if (status == DB_OK) {
        if (!get) rd_ok(x->c);
        else if (k.kind) rd_bulk(x->c, k.value.p ? k.value.p : "", k.value.n);
        else rd_null(x->c);
    }
    rd_key_free(&k);
    return status;
}

/* A string written whatever the key held. */
static db_status_t rd_put_string(rd_ctx_t *x, const rd_arg_t *key, const char *v, size_t n, double until, int kind)
{
    db_status_t status;
    status = DB_OK;
    if (kind && kind != RK_STRING) status = rd_remove(x->s, x->c, x->db, key, kind);
    if (status == DB_OK) status = rd_write_string(x->s, x->c, x->db, key, v, n, until);
    return status;
}

static db_status_t rd_setnx(rd_ctx_t *x)
{
    rd_key_t k;
    db_status_t status;
    status = rd_lookup(x->s, x->c, x->db, &x->argv[1], &k);
    if (status == DB_OK) {
        if (k.kind) rd_int(x->c, 0);
        else {
            status = rd_put_string(x, &x->argv[1], x->argv[2].p, x->argv[2].n, -1, 0);
            if (status == DB_OK) rd_int(x->c, 1);
        }
    }
    rd_key_free(&k);
    return status;
}

static db_status_t rd_setex(rd_ctx_t *x)
{
    rd_key_t k;
    db_status_t status;
    long n;
    int ms;
    char message[96];
    ms = rd_is(&x->argv[0], "PSETEX");
    if (!rd_arg_long(x->c, &x->argv[2], &n)) return DB_OK;
    if (n <= 0 || (double)n > 9.2e15) {
        sprintf(message, "ERR invalid expire time in '%s' command", ms ? "psetex" : "setex");
        rd_error(x->c, message);
        return DB_OK;
    }
    status = rd_lookup(x->s, x->c, x->db, &x->argv[1], &k);
    if (status == DB_OK)
        status = rd_put_string(x, &x->argv[1], x->argv[3].p, x->argv[3].n,
                               rd_now_ms() + (double)n * (ms ? 1.0 : 1000.0), k.kind);
    if (status == DB_OK) rd_ok(x->c);
    rd_key_free(&k);
    return status;
}

static db_status_t rd_getset(rd_ctx_t *x)
{
    rd_key_t k;
    db_status_t status;
    int found;
    found = rd_want(x, &x->argv[1], RK_STRING, &k, &status);
    if (found >= 0) {
        status = rd_put_string(x, &x->argv[1], x->argv[2].p, x->argv[2].n, -1, k.kind);
        if (status == DB_OK) {
            if (found) rd_bulk(x->c, k.value.p ? k.value.p : "", k.value.n);
            else rd_null(x->c);
        }
    }
    rd_key_free(&k);
    return status;
}

static db_status_t rd_getdel(rd_ctx_t *x)
{
    rd_key_t k;
    db_status_t status;
    int found;
    found = rd_want(x, &x->argv[1], RK_STRING, &k, &status);
    if (found == 1) {
        status = rd_remove(x->s, x->c, x->db, &x->argv[1], RK_STRING);
        if (status == DB_OK) rd_bulk(x->c, k.value.p ? k.value.p : "", k.value.n);
    } else if (found == 0) rd_null(x->c);
    rd_key_free(&k);
    return status;
}

static db_status_t rd_getex(rd_ctx_t *x)
{
    rd_expiry_t e;
    rd_key_t k;
    db_status_t status;
    size_t i;
    int found;
    memset(&e, 0, sizeof(e));
    e.until = -1;
    for (i = 2; i < x->argc; i++) {
        int got;
        got = rd_expiry_option(x, &i, &e, "getex", 1);
        if (got == -2) return DB_OK;
        if (got <= 0) {
            rd_error(x->c, "ERR syntax error");
            return DB_OK;
        }
    }
    found = rd_want(x, &x->argv[1], RK_STRING, &k, &status);
    if (found == 1) {
        if (e.persist && k.until >= 0) status = rd_set_until(x->s, x->c, x->db, &x->argv[1], -1);
        else if (e.given && !e.persist) {
            if (e.until <= rd_now_ms()) status = rd_remove(x->s, x->c, x->db, &x->argv[1], RK_STRING);
            else status = rd_set_until(x->s, x->c, x->db, &x->argv[1], e.until);
        }
        if (status == DB_OK) rd_bulk(x->c, k.value.p ? k.value.p : "", k.value.n);
    } else if (found == 0) rd_null(x->c);
    rd_key_free(&k);
    return status;
}

/* MGET's keys, read up to 16 a statement: each asked key's row (kind 0
 * for none), a key asked twice filling both. */
#define RD_MGET_ROWS 16
typedef struct rd_mget_rows {
    const rd_arg_t *keys;
    size_t count;
    rd_key_t rows[RD_MGET_ROWS];
} rd_mget_rows_t;

static db_status_t rd_mget_row(void *user, const db_batch_t *b, size_t row)
{
    rd_mget_rows_t *m;
    const char *p, *kp;
    size_t n, kn, j;
    m = (rd_mget_rows_t *)user;
    if (!rd_cell(b, 0, row, &kp, &kn)) return DB_OK;
    for (j = 0; j < m->count; j++) {
        rd_key_t *k;
        if (m->keys[j].n != kn || (kn && memcmp(m->keys[j].p, kp, kn))) continue;
        k = &m->rows[j];
        if (rd_cell(b, 1, row, &p, &n)) k->kind = rd_kind_of(p, n);
        k->until = rd_cell(b, 3, row, &p, &n) ? rd_stamp_ms(p, n) : -1;
        if (rd_cell(b, 2, row, &p, &n)) rd_bytes_add(&k->value, p, n);
    }
    return DB_OK;
}

static db_status_t rd_mget(rd_ctx_t *x)
{
    char pattern[64 + 3 * RD_MGET_ROWS], sql[64 + 3 * RD_MGET_ROWS + 32];
    rd_param_t p[RD_MGET_ROWS];
    rd_mget_rows_t m;
    size_t i, j, n;
    db_status_t status;
    rd_array(x->c, x->argc - 1);
    status = rd_ensure(x->s, x->c, x->db, RK_NONE);
    for (i = 1; status == DB_OK && i < x->argc; i += m.count) {
        m.keys = &x->argv[i];
        m.count = x->argc - i < RD_MGET_ROWS ? x->argc - i : RD_MGET_ROWS;
        memset(m.rows, 0, sizeof(m.rows));
        strcpy(pattern, "SELECT k, kind, v, until FROM # WHERE k IN (?");
        n = strlen(pattern);
        for (j = 0; j < m.count; j++) {
            m.rows[j].until = -1;
            rd_param_key(&p[j], &m.keys[j]);
            if (j) {
                memcpy(pattern + n, ", ?", 3);
                n += 3;
            }
        }
        strcpy(pattern + n, ")");
        rd_sql(sql, pattern, x->db, RK_NONE);
        status = rd_run(x->s, x->c, sql, p, m.count, rd_mget_row, &m, NULL);
        for (j = 0; status == DB_OK && j < m.count; j++) {
            rd_key_t *k;
            k = &m.rows[j];
            if (k->value.failed) status = DB_NOMEM;
            else if (k->kind && k->until >= 0 && k->until <= rd_now_ms()) {
                /* Past its deadline: read again, which removes it. */
                rd_key_free(k);
                status = rd_lookup(x->s, x->c, x->db, &m.keys[j], k);
            }
            if (status != DB_OK) break;
            if (k->kind == RK_STRING) rd_bulk(x->c, k->value.p ? k->value.p : "", k->value.n);
            else rd_null(x->c);
        }
        for (j = 0; j < m.count; j++) rd_key_free(&m.rows[j]);
    }
    return status;
}

/* MSET's pairs from argv[i] on, count of them (2 to 16), in one statement:
 * SET's upsert of strings or new keys; *changed the rows it wrote, all
 * of them unless a key is of another kind. */
#define RD_MSET_ROWS 16
#define RD_MSET_TEXT (64 + 24 * RD_MSET_ROWS + 96)   /* The text's first row, the others, the rest. */
static db_status_t rd_set_strings(rd_ctx_t *x, size_t i, size_t count, size_t *changed)
{
    char pattern[RD_MSET_TEXT], sql[RD_MSET_TEXT + 32];
    rd_param_t p[2 * RD_MSET_ROWS];
    db_status_t status;
    size_t j, n;
    *changed = 0;
    status = rd_ensure(x->s, x->c, x->db, RK_NONE);
    if (status != DB_OK) return status;
    strcpy(pattern, "INSERT INTO # (k, kind, v, until) VALUES (?, 'string', ?, NULL)");
    n = strlen(pattern);
    for (j = 0; j < count; j++) {
        if (j) {
            memcpy(pattern + n, ", (?, 'string', ?, NULL)", 24);
            n += 24;
        }
        rd_param_key(&p[2 * j], &x->argv[i + 2 * j]);
        rd_param_blob(&p[2 * j + 1], x->argv[i + 2 * j + 1].p, x->argv[i + 2 * j + 1].n);
    }
    strcpy(pattern + n, " ON CONFLICT (k) DO UPDATE SET v = excluded.v, until = NULL WHERE kind = 'string'");
    rd_sql(sql, pattern, x->db, RK_STRING);
    return rd_run(x->s, x->c, sql, p, 2 * count, NULL, NULL, changed);
}

/* MSET and MSETNX, in the command's transaction: up to 16 pairs a
 * statement; one with a key of another kind, again one pair at a time. */
static db_status_t rd_mset(rd_ctx_t *x)
{
    size_t i, j, count, changed;
    db_status_t status;
    int nx;
    char message[96];
    nx = rd_is(&x->argv[0], "MSETNX");
    if (x->argc % 2 != 1) {
        sprintf(message, "ERR wrong number of arguments for '%s' command", nx ? "msetnx" : "mset");
        rd_error(x->c, message);
        return DB_OK;
    }
    if (nx)
        for (i = 1; i < x->argc; i += 2) {
            rd_key_t k;
            status = rd_lookup(x->s, x->c, x->db, &x->argv[i], &k);
            rd_key_free(&k);
            if (status != DB_OK) return status;
            if (k.kind) {
                rd_int(x->c, 0);
                return DB_OK;
            }
        }
    for (i = 1; i < x->argc; i += 2 * count) {
        count = (x->argc - i) / 2;
        if (count > RD_MSET_ROWS) count = RD_MSET_ROWS;
        if (count > 1) {
            status = rd_set_strings(x, i, count, &changed);
            if (status != DB_OK) return status;
            if (changed == count) {
                for (j = 0; j < count; j++) rd_note(x->s, x->db, &x->argv[i + 2 * j]);
                continue;
            }
        }
        for (j = i; j < i + 2 * count; j += 2) {
            rd_key_t k;
            /* As SET writes a string or a new key, in one statement; a
             * key of another kind is looked up, removed and written. */
            status = rd_set_string(x, &x->argv[j], &x->argv[j + 1], -1, &changed);
            if (status != DB_OK) return status;
            if (changed) continue;
            status = rd_lookup(x->s, x->c, x->db, &x->argv[j], &k);
            rd_key_free(&k);
            if (status == DB_OK)
                status = rd_put_string(x, &x->argv[j], x->argv[j + 1].p, x->argv[j + 1].n, -1, k.kind);
            if (status != DB_OK) return status;
        }
    }
    if (nx) rd_int(x->c, 1);
    else rd_ok(x->c);
    return DB_OK;
}

static db_status_t rd_incr(rd_ctx_t *x)
{
    rd_key_t k;
    db_status_t status;
    long by, v;
    int found;
    char text[32];
    if (rd_is(&x->argv[0], "INCR")) by = 1;
    else if (rd_is(&x->argv[0], "DECR")) by = -1;
    else {
        if (!rd_arg_long(x->c, &x->argv[2], &by)) return DB_OK;
        if (rd_is(&x->argv[0], "DECRBY")) {
            if (by == LONG_MIN) {
                rd_error(x->c, "ERR decrement would overflow");
                return DB_OK;
            }
            by = -by;
        }
    }
    found = rd_want(x, &x->argv[1], RK_STRING, &k, &status);
    if (found >= 0) {
        v = 0;
        if (found && !rd_long(k.value.p ? k.value.p : "", k.value.n, &v))
            rd_error(x->c, "ERR value is not an integer or out of range");
        else if ((by > 0 && v > LONG_MAX - by) || (by < 0 && v < LONG_MIN - by))
            rd_error(x->c, "ERR increment or decrement would overflow");
        else {
            v += by;
            sprintf(text, "%ld", v);
            status = rd_write_string(x->s, x->c, x->db, &x->argv[1], text, strlen(text), found ? -2 : -1);
            if (status == DB_OK) rd_int(x->c, v);
        }
    }
    rd_key_free(&k);
    return status;
}

/* A long double as Redis writes INCRBYFLOAT's: %.17Lf, its trailing
 * zeros gone. */
static size_t rd_long_double_text(long double v, char *out)
{
    size_t n;
    n = (size_t)sprintf(out, "%.17Lf", v);
    if (strchr(out, '.')) {
        while (n && out[n - 1] == '0') n--;
        if (n && out[n - 1] == '.') n--;
    }
    out[n] = '\0';
    if (n == 2 && out[0] == '-' && out[1] == '0') {
        strcpy(out, "0");
        n = 1;
    }
    return n;
}

static int rd_long_double(const char *p, size_t n, long double *out)
{
    char text[400], extra;
    if (!n || n >= sizeof(text) || isspace((unsigned char)p[0]) || isspace((unsigned char)p[n - 1]) ||
        memchr(p, '\0', n)) return 0;
    memcpy(text, p, n);
    text[n] = '\0';
    if (sscanf(text, "%Lf%c", out, &extra) != 1) return 0;
    return *out == *out && *out < 1.18e4932L && *out > -1.18e4932L;
}

static db_status_t rd_incrbyfloat(rd_ctx_t *x)
{
    rd_key_t k;
    db_status_t status;
    long double by, v;
    int found;
    char text[5200];
    size_t n;
    if (!rd_long_double(x->argv[2].p, x->argv[2].n, &by)) {
        rd_error(x->c, "ERR value is not a valid float");
        return DB_OK;
    }
    found = rd_want(x, &x->argv[1], RK_STRING, &k, &status);
    if (found >= 0) {
        v = 0;
        if (found && !rd_long_double(k.value.p ? k.value.p : "", k.value.n, &v))
            rd_error(x->c, "ERR value is not a valid float");
        else {
            v += by;
            if (v != v || v > 1.18e4932L || v < -1.18e4932L)
                rd_error(x->c, "ERR increment would produce NaN or Infinity");
            else {
                n = rd_long_double_text(v, text);
                status = rd_write_string(x->s, x->c, x->db, &x->argv[1], text, n, found ? -2 : -1);
                if (status == DB_OK) rd_bulk(x->c, text, n);
            }
        }
    }
    rd_key_free(&k);
    return status;
}

static db_status_t rd_append(rd_ctx_t *x)
{
    rd_key_t k;
    db_status_t status;
    int found;
    found = rd_want(x, &x->argv[1], RK_STRING, &k, &status);
    if (found >= 0) {
        rd_bytes_add(&k.value, x->argv[2].p, x->argv[2].n);
        if (k.value.failed) status = DB_NOMEM;
        else status = rd_write_string(x->s, x->c, x->db, &x->argv[1], k.value.p ? k.value.p : "", k.value.n,
                                      found ? -2 : -1);
        if (status == DB_OK) rd_int(x->c, (long)k.value.n);
    }
    rd_key_free(&k);
    return status;
}

static db_status_t rd_strlen(rd_ctx_t *x)
{
    rd_key_t k;
    db_status_t status;
    int found;
    found = rd_want(x, &x->argv[1], RK_STRING, &k, &status);
    if (found >= 0) rd_int(x->c, found ? (long)k.value.n : 0);
    rd_key_free(&k);
    return status;
}

/* Redis's range of start..end (inclusive, negatives from the end) over n
 * elements: 0 when empty. */
static int rd_range(long start, long end, long n, long *from, long *to)
{
    if (start < 0) start += n;
    if (end < 0) end += n;
    if (start < 0) start = 0;
    if (end >= n) end = n - 1;
    if (start > end || start >= n || n == 0) return 0;
    *from = start;
    *to = end;
    return 1;
}

static db_status_t rd_getrange(rd_ctx_t *x)
{
    rd_key_t k;
    db_status_t status;
    long start, end, from, to;
    int found;
    if (!rd_arg_long(x->c, &x->argv[2], &start) || !rd_arg_long(x->c, &x->argv[3], &end)) return DB_OK;
    found = rd_want(x, &x->argv[1], RK_STRING, &k, &status);
    if (found >= 0) {
        /* Redis 7's rule: a negative end past the start reads as 0. */
        long n;
        n = (long)k.value.n;
        from = start < 0 ? start + n : start;
        to = end < 0 ? end + n : end;
        if (from < 0) from = 0;
        if (to < 0) to = 0;
        if (to >= n) to = n - 1;
        if (found && n && !(start < 0 && end < 0 && start > end) && from <= to)
            rd_bulk(x->c, k.value.p + from, (size_t)(to - from + 1));
        else rd_bulk(x->c, "", 0);
    }
    rd_key_free(&k);
    return status;
}

static db_status_t rd_setrange(rd_ctx_t *x)
{
    rd_key_t k;
    db_status_t status;
    long offset;
    int found;
    if (!rd_arg_long(x->c, &x->argv[2], &offset)) return DB_OK;
    if (offset < 0) {
        rd_error(x->c, "ERR offset is out of range");
        return DB_OK;
    }
    if ((unsigned long)offset + x->argv[3].n > RD_MAX_BULK) {
        rd_error(x->c, "ERR string exceeds maximum allowed size (proto-max-bulk-len)");
        return DB_OK;
    }
    found = rd_want(x, &x->argv[1], RK_STRING, &k, &status);
    if (found >= 0) {
        if (!x->argv[3].n) rd_int(x->c, found ? (long)k.value.n : 0);
        else {
            size_t need;
            need = (size_t)offset + x->argv[3].n;
            while (k.value.n < need && !k.value.failed) rd_bytes_add(&k.value, "\0", 1);
            if (k.value.failed) status = DB_NOMEM;
            else {
                memcpy(k.value.p + offset, x->argv[3].p, x->argv[3].n);
                status = rd_write_string(x->s, x->c, x->db, &x->argv[1], k.value.p, k.value.n, found ? -2 : -1);
                if (status == DB_OK) rd_int(x->c, (long)k.value.n);
            }
        }
    }
    rd_key_free(&k);
    return status;
}

/* ---- keys -------------------------------------------------------------------------------- */

static db_status_t rd_del(rd_ctx_t *x)
{
    size_t i;
    long n;
    db_status_t status;
    for (n = 0, i = 1; i < x->argc; i++) {
        rd_key_t k;
        status = rd_lookup(x->s, x->c, x->db, &x->argv[i], &k);
        rd_key_free(&k);
        if (status == DB_OK && k.kind) {
            status = rd_remove(x->s, x->c, x->db, &x->argv[i], k.kind);
            n++;
        }
        if (status != DB_OK) return status;
    }
    rd_int(x->c, n);
    return DB_OK;
}

static db_status_t rd_exists(rd_ctx_t *x)
{
    size_t i;
    long n;
    db_status_t status;
    for (n = 0, i = 1; i < x->argc; i++) {
        rd_key_t k;
        status = rd_lookup(x->s, x->c, x->db, &x->argv[i], &k);
        rd_key_free(&k);
        if (status != DB_OK) return status;
        if (k.kind) n++;
    }
    rd_int(x->c, n);
    return DB_OK;
}

static db_status_t rd_type(rd_ctx_t *x)
{
    rd_key_t k;
    db_status_t status;
    status = rd_lookup(x->s, x->c, x->db, &x->argv[1], &k);
    if (status == DB_OK) rd_simple(x->c, rd_type_name(k.kind));
    rd_key_free(&k);
    return status;
}

/* The live keys of a database in their order, of kind (0: any). */
static db_status_t rd_keys_of(rd_ctx_t *x, int kind, rd_list_t *out)
{
    char sql[320], now[80];
    rd_param_t p[2];
    db_status_t status;
    rd_list_init(out, 1, 0, 0);
    status = rd_ensure(x->s, x->c, x->db, RK_NONE);
    if (status != DB_OK) return status;
    rd_stamp(rd_now_ms(), now);
    memset(p, 0, sizeof(p));
    p[0].type = RP_STAMP;
    p[0].p = now;
    p[1].type = RP_TEXT;
    p[1].p = rd_type_name(kind);
    p[1].n = strlen(p[1].p);
    rd_sql(sql, kind ? "SELECT k FROM # WHERE (until IS NULL OR until > ?) AND kind = ? ORDER BY k" :
           "SELECT k FROM # WHERE until IS NULL OR until > ? ORDER BY k", x->db, RK_NONE);
    status = rd_run(x->s, x->c, sql, p, kind ? 2 : 1, rd_list_row, out, NULL);
    if (status == DB_OK && (out->failed || out->data.failed)) status = DB_NOMEM;
    return status;
}

static db_status_t rd_keys(rd_ctx_t *x)
{
    rd_list_t l;
    db_status_t status;
    size_t i, count;
    status = rd_keys_of(x, 0, &l);
    if (status == DB_OK) {
        for (count = 0, i = 0; i < l.count; i++) {
            size_t n;
            const char *k;
            k = rd_item(&l, i, 0, &n);
            if (rd_match(x->argv[1].p, x->argv[1].n, k, n, 0)) count++;
        }
        rd_array(x->c, count);
        for (i = 0; i < l.count; i++) {
            size_t n;
            const char *k;
            k = rd_item(&l, i, 0, &n);
            if (rd_match(x->argv[1].p, x->argv[1].n, k, n, 0)) rd_bulk(x->c, k, n);
        }
    }
    rd_list_free(&l);
    return status;
}

/* SCAN's and the *SCANs' options from argv[from]: MATCH, COUNT, TYPE. */
static int rd_scan_options(rd_ctx_t *x, size_t from, const rd_arg_t **match, long *count, int *kind, int types)
{
    size_t i;
    *match = NULL;
    *count = 10;
    *kind = 0;
    for (i = from; i < x->argc; i++) {
        if (rd_is(&x->argv[i], "MATCH") && i + 1 < x->argc) *match = &x->argv[++i];
        else if (rd_is(&x->argv[i], "COUNT") && i + 1 < x->argc) {
            if (!rd_arg_long(x->c, &x->argv[++i], count)) return 0;
            if (*count < 1) {
                rd_error(x->c, "ERR syntax error");
                return 0;
            }
        } else if (types && rd_is(&x->argv[i], "TYPE") && i + 1 < x->argc) {
            i++;
            *kind = rd_kind_of(x->argv[i].p, x->argv[i].n);
            if (!*kind) *kind = -1;
        } else {
            rd_error(x->c, "ERR syntax error");
            return 0;
        }
    }
    return 1;
}

/* Live keys (of kind, 0: any) whose h is at least from, in h's order: at
 * most limit (-1: all), or those of h alone (exact). */
static db_status_t rd_keys_by_hash(rd_ctx_t *x, long from, int exact, long limit, int kind, rd_list_t *out)
{
    char sql[384], now[80];
    rd_param_t p[4];
    size_t n;
    db_status_t status;
    rd_list_init(out, 1, 0, 1);
    status = rd_ensure(x->s, x->c, x->db, RK_NONE);
    if (status != DB_OK) return status;
    rd_stamp(rd_now_ms(), now);
    memset(p, 0, sizeof(p));
    rd_param_long(&p[0], from);
    p[1].type = RP_STAMP;
    p[1].p = now;
    n = 2;
    rd_sql(sql, exact ? "SELECT k, h FROM # WHERE h = ? AND (until IS NULL OR until > ?)" :
           "SELECT k, h FROM # WHERE h >= ? AND (until IS NULL OR until > ?)", x->db, RK_NONE);
    if (kind) {
        strcat(sql, " AND kind = ?");
        p[n].type = RP_TEXT;
        p[n].p = rd_type_name(kind);
        p[n].n = strlen(p[n].p);
        n++;
    }
    strcat(sql, " ORDER BY h, k");
    if (limit >= 0) {
        strcat(sql, " LIMIT ?");
        rd_param_long(&p[n++], limit < RD_ROWS ? limit : RD_ROWS);
    }
    status = rd_run(x->s, x->c, sql, p, n, rd_list_row, out, NULL);
    if (status == DB_OK && (out->failed || out->data.failed)) status = DB_NOMEM;
    return status;
}

/* SCAN: keys in the order of h, crc32(k); the cursor is the next key's h
 * plus one (0: from the start, and back at the end). A batch ends with
 * every key of its last h, so a cursor never falls inside one. */
static db_status_t rd_scan(rd_ctx_t *x)
{
    const rd_arg_t *match;
    rd_list_t l, same;
    long cursor, count, last;
    int kind;
    db_status_t status;
    size_t i, shown, n;
    char next[32];
    if (!rd_long(x->argv[1].p, x->argv[1].n, &cursor) || cursor < 0) {
        rd_error(x->c, "ERR invalid cursor");
        return DB_OK;
    }
    if (!rd_scan_options(x, 2, &match, &count, &kind, 1)) return DB_OK;
    if (kind < 0) {
        rd_array(x->c, 2);
        rd_bulk_text(x->c, "0");
        rd_array(x->c, 0);
        return DB_OK;
    }
    status = rd_keys_by_hash(x, cursor ? cursor - 1 : 0, 0, count, kind, &l);
    rd_list_init(&same, 1, 0, 1);
    last = -1;
    if (status == DB_OK && (long)l.count >= count && l.count) {
        last = l.index[l.count - 1];
        status = rd_keys_by_hash(x, last, 1, -1, kind, &same);
    }
    if (status == DB_OK) {
        /* The batch: the keys before the last h, then all of that h. */
        size_t keep;
        for (keep = l.count; last >= 0 && keep && l.index[keep - 1] == last; keep--) {}
        sprintf(next, "%ld", last >= 0 ? last + 2 : 0L);
        for (shown = 0, i = 0; i < keep + same.count; i++) {
            const char *k;
            k = i < keep ? rd_item(&l, i, 0, &n) : rd_item(&same, i - keep, 0, &n);
            if (!match || rd_match(match->p, match->n, k, n, 0)) shown++;
        }
        rd_array(x->c, 2);
        rd_bulk_text(x->c, next);
        rd_array(x->c, shown);
        for (i = 0; i < keep + same.count; i++) {
            const char *k;
            k = i < keep ? rd_item(&l, i, 0, &n) : rd_item(&same, i - keep, 0, &n);
            if (!match || rd_match(match->p, match->n, k, n, 0)) rd_bulk(x->c, k, n);
        }
    }
    rd_list_free(&same);
    rd_list_free(&l);
    return status;
}

static db_status_t rd_dbsize(rd_ctx_t *x)
{
    char sql[256], now[80];
    rd_param_t p;
    rd_list_t l;
    db_status_t status;
    status = rd_ensure(x->s, x->c, x->db, RK_NONE);
    if (status != DB_OK) return status;
    rd_stamp(rd_now_ms(), now);
    memset(&p, 0, sizeof(p));
    p.type = RP_STAMP;
    p.p = now;
    rd_sql(sql, "SELECT count(*) FROM # WHERE until IS NULL OR until > ?", x->db, RK_NONE);
    rd_list_init(&l, 0, 0, 1);
    status = rd_run(x->s, x->c, sql, &p, 1, rd_list_row, &l, NULL);
    if (status == DB_OK) rd_int(x->c, l.count ? l.index[0] : 0);
    rd_list_free(&l);
    return status;
}

/* RANDOMKEY: the first key from a random h on, or from the start. */
static db_status_t rd_randomkey(rd_ctx_t *x)
{
    rd_list_t l;
    db_status_t status;
    long from;
    from = (long)((((unsigned long)rand() & 0xffffUL) << 16 | ((unsigned long)rand() & 0xffffUL)) & 0xffffffffUL);
    status = rd_keys_by_hash(x, from, 0, 1, 0, &l);
    if (status == DB_OK && !l.count) {
        rd_list_free(&l);
        status = rd_keys_by_hash(x, 0, 0, 1, 0, &l);
    }
    if (status == DB_OK) {
        if (!l.count) rd_null(x->c);
        else {
            size_t n;
            const char *k;
            k = rd_item(&l, 0, 0, &n);
            rd_bulk(x->c, k, n);
        }
    }
    rd_list_free(&l);
    return status;
}

/* Every row of database db gone (FLUSHDB), its tables kept. */
static db_status_t rd_flush_db(server_t *s, client_t *c, int db)
{
    char sql[128];
    int kinds[5], k;
    db_status_t status;
    kinds[0] = RK_STRING;
    kinds[1] = RK_HASH;
    kinds[2] = RK_LIST;
    kinds[3] = RK_SET;
    kinds[4] = RK_ZSET;
    status = rd_ensure(s, c, db, RK_NONE);
    for (k = 1; status == DB_OK && k < 5; k++) status = rd_ensure(s, c, db, kinds[k]);
    for (k = 0; status == DB_OK && k < 5; k++) {
        rd_sql(sql, k ? "DELETE FROM @" : "DELETE FROM #", db, kinds[k]);
        status = rd_plain(s, c, sql);
    }
    return status;
}

static db_status_t rd_flushdb(rd_ctx_t *x)
{
    db_status_t status;
    int db;
    status = DB_OK;
    if (rd_is(&x->argv[0], "FLUSHALL"))
        for (db = 0; status == DB_OK && db < RD_DATABASES; db++) status = rd_flush_db(x->s, x->c, db);
    else status = rd_flush_db(x->s, x->c, x->db);
    if (status == DB_OK) {
        rd_note_all(x->s);
        rd_ok(x->c);
    }
    return status;
}

/* COPY source destination [DB destination-db] [REPLACE]: the key's rows
 * and deadline copied. */
static db_status_t rd_copy(rd_ctx_t *x)
{
    rd_key_t from, to;
    db_status_t status;
    char sql[384];
    rd_param_t p[2];
    long target;
    size_t opt;
    int replace, db;
    replace = 0;
    target = x->db;
    for (opt = 3; opt < x->argc; opt++) {
        if (rd_is(&x->argv[opt], "REPLACE")) replace = 1;
        else if (rd_is(&x->argv[opt], "DB") && opt + 1 < x->argc) {
            if (!rd_arg_long(x->c, &x->argv[++opt], &target)) return DB_OK;
            if (target < 0 || target >= RD_DATABASES) {
                rd_error(x->c, "ERR DB index is out of range");
                return DB_OK;
            }
        } else {
            rd_error(x->c, "ERR syntax error");
            return DB_OK;
        }
    }
    db = (int)target;
    if (db == x->db && x->argv[1].n == x->argv[2].n && !memcmp(x->argv[1].p, x->argv[2].p, x->argv[1].n)) {
        rd_error(x->c, "ERR source and destination objects are the same");
        return DB_OK;
    }
    status = rd_lookup(x->s, x->c, x->db, &x->argv[1], &from);
    if (status == DB_OK) status = rd_lookup(x->s, x->c, db, &x->argv[2], &to);
    rd_key_free(&to);
    if (status != DB_OK || !from.kind || (to.kind && !replace)) {
        rd_key_free(&from);
        if (status == DB_OK) rd_int(x->c, 0);
        return status;
    }
    if (to.kind) status = rd_remove(x->s, x->c, db, &x->argv[2], to.kind);
    if (status == DB_OK) status = rd_ensure(x->s, x->c, db, from.kind);
    if (status == DB_OK) status = rd_ensure(x->s, x->c, x->db, from.kind);
    rd_param_key(&p[0], &x->argv[2]);
    rd_param_key(&p[1], &x->argv[1]);
    if (status == DB_OK) {
        /* The key's row: its kind, value and deadline. */
        char src[64];
        sprintf(sql, "INSERT INTO \"redis\".\"db%d\" (k, kind, v, until, n, lo, hi) SELECT ?, kind, v, until, n, lo, "
                "hi FROM ", db);
        sprintf(src, "\"redis\".\"db%d\" WHERE k = ?", x->db);
        strcat(sql, src);
        status = rd_run(x->s, x->c, sql, p, 2, NULL, NULL, NULL);
    }
    if (status == DB_OK && from.kind != RK_STRING) {
        const char *cols, *suffix;
        char src[96];
        cols = from.kind == RK_HASH ? "f, v" : from.kind == RK_LIST ? "i, v" : from.kind == RK_SET ? "m" : "m, s, inf";
        suffix = from.kind == RK_HASH ? "hash" : from.kind == RK_LIST ? "list" : from.kind == RK_SET ? "set" : "zset";
        sprintf(sql, "INSERT INTO \"redis\".\"db%d_%s\" (k, %s) SELECT ?, %s FROM ", db, suffix, cols, cols);
        sprintf(src, "\"redis\".\"db%d_%s\" WHERE k = ?", x->db, suffix);
        strcat(sql, src);
        status = rd_run(x->s, x->c, sql, p, 2, NULL, NULL, NULL);
    }
    rd_key_free(&from);
    if (status == DB_OK) {
        rd_note(x->s, db, &x->argv[2]);
        rd_int(x->c, 1);
    }
    return status;
}

static db_status_t rd_rename(rd_ctx_t *x)
{
    rd_key_t from, to;
    db_status_t status;
    char sql[256];
    rd_param_t p[2];
    int nx;
    nx = rd_is(&x->argv[0], "RENAMENX");
    status = rd_lookup(x->s, x->c, x->db, &x->argv[1], &from);
    if (status != DB_OK) {
        rd_key_free(&from);
        return status;
    }
    if (!from.kind) {
        rd_key_free(&from);
        rd_error(x->c, "ERR no such key");
        return DB_OK;
    }
    if (x->argv[1].n == x->argv[2].n && !memcmp(x->argv[1].p, x->argv[2].p, x->argv[1].n)) {
        rd_key_free(&from);
        if (nx) rd_int(x->c, 0);
        else rd_ok(x->c);
        return DB_OK;
    }
    status = rd_lookup(x->s, x->c, x->db, &x->argv[2], &to);
    if (status == DB_OK && to.kind && nx) {
        rd_int(x->c, 0);
        rd_key_free(&from);
        rd_key_free(&to);
        return DB_OK;
    }
    if (status == DB_OK && to.kind) status = rd_remove(x->s, x->c, x->db, &x->argv[2], to.kind);
    rd_param_key(&p[0], &x->argv[2]);
    rd_param_key(&p[1], &x->argv[1]);
    if (status == DB_OK) {
        rd_sql(sql, "UPDATE # SET k = ? WHERE k = ?", x->db, RK_NONE);
        status = rd_run(x->s, x->c, sql, p, 2, NULL, NULL, NULL);
    }
    if (status == DB_OK && from.kind != RK_STRING) {
        rd_sql(sql, "UPDATE @ SET k = ? WHERE k = ?", x->db, from.kind);
        status = rd_run(x->s, x->c, sql, p, 2, NULL, NULL, NULL);
    }
    if (status == DB_OK) {
        rd_note(x->s, x->db, &x->argv[1]);
        rd_note(x->s, x->db, &x->argv[2]);
        if (nx) rd_int(x->c, 1);
        else rd_ok(x->c);
    }
    rd_key_free(&from);
    rd_key_free(&to);
    return status;
}

static db_status_t rd_expire(rd_ctx_t *x)
{
    rd_key_t k;
    db_status_t status;
    long n;
    double until, now;
    int nx, xx, gt, lt;
    size_t i;
    const rd_arg_t *name;
    char message[96], lower[16];
    name = &x->argv[0];
    if (!rd_arg_long(x->c, &x->argv[2], &n)) return DB_OK;
    nx = xx = gt = lt = 0;
    for (i = 3; i < x->argc; i++) {
        if (rd_is(&x->argv[i], "NX")) nx = 1;
        else if (rd_is(&x->argv[i], "XX")) xx = 1;
        else if (rd_is(&x->argv[i], "GT")) gt = 1;
        else if (rd_is(&x->argv[i], "LT")) lt = 1;
        else {
            size_t length;
            length = x->argv[i].n < 40 ? x->argv[i].n : 40;
            strcpy(message, "ERR Unsupported option ");
            memcpy(message + strlen(message), x->argv[i].p, length);
            message[23 + length] = '\0';
            rd_error(x->c, message);
            return DB_OK;
        }
    }
    if (nx && (xx || gt || lt)) {
        rd_error(x->c, "ERR NX and XX, GT or LT options at the same time are not compatible");
        return DB_OK;
    }
    if (gt && lt) {
        rd_error(x->c, "ERR GT and LT options at the same time are not compatible");
        return DB_OK;
    }
    for (i = 0; i < name->n && i < sizeof(lower) - 1; i++) lower[i] = (char)tolower((unsigned char)name->p[i]);
    lower[i] = '\0';
    now = rd_now_ms();
    if (rd_is(name, "EXPIRE")) until = now + (double)n * 1000.0;
    else if (rd_is(name, "PEXPIRE")) until = now + (double)n;
    else if (rd_is(name, "EXPIREAT")) until = (double)n * 1000.0;
    else until = (double)n;
    if ((double)n > 9.2e15 || (double)n < -9.2e15 || until > 9.2e15) {
        sprintf(message, "ERR invalid expire time in '%s' command", lower);
        rd_error(x->c, message);
        return DB_OK;
    }
    status = rd_lookup(x->s, x->c, x->db, &x->argv[1], &k);
    if (status == DB_OK) {
        int set;
        set = k.kind != 0;
        if (set && nx && k.until >= 0) set = 0;
        if (set && xx && k.until < 0) set = 0;
        if (set && gt && (k.until < 0 || until <= k.until)) set = 0;
        if (set && lt && k.until >= 0 && until >= k.until) set = 0;
        if (set) {
            if (until <= now) status = rd_remove(x->s, x->c, x->db, &x->argv[1], k.kind);
            else status = rd_set_until(x->s, x->c, x->db, &x->argv[1], until);
        }
        if (status == DB_OK) rd_int(x->c, set);
    }
    rd_key_free(&k);
    return status;
}

static db_status_t rd_ttl(rd_ctx_t *x)
{
    rd_key_t k;
    db_status_t status;
    double left;
    status = rd_lookup(x->s, x->c, x->db, &x->argv[1], &k);
    if (status == DB_OK) {
        if (!k.kind) rd_int(x->c, -2);
        else if (k.until < 0) rd_int(x->c, -1);
        else if (rd_is(&x->argv[0], "EXPIRETIME")) rd_int(x->c, (long)floor((k.until + 500.0) / 1000.0));
        else if (rd_is(&x->argv[0], "PEXPIRETIME")) rd_int(x->c, (long)k.until);
        else {
            left = k.until - rd_now_ms();
            if (left < 0) left = 0;
            rd_int(x->c, rd_is(&x->argv[0], "PTTL") ? (long)left : (long)floor((left + 500.0) / 1000.0));
        }
    }
    rd_key_free(&k);
    return status;
}

static db_status_t rd_persist(rd_ctx_t *x)
{
    rd_key_t k;
    db_status_t status;
    status = rd_lookup(x->s, x->c, x->db, &x->argv[1], &k);
    if (status == DB_OK) {
        if (k.kind && k.until >= 0) {
            status = rd_set_until(x->s, x->c, x->db, &x->argv[1], -1);
            if (status == DB_OK) rd_int(x->c, 1);
        } else rd_int(x->c, 0);
    }
    rd_key_free(&k);
    return status;
}

/* ---- hashes -------------------------------------------------------------------------------- */

/* A field's value: found 1, missing 0. */
static db_status_t rd_field(rd_ctx_t *x, const rd_arg_t *key, const rd_arg_t *field, rd_bytes_t *out, int *found)
{
    char sql[256];
    rd_param_t p[2];
    rd_list_t l;
    db_status_t status;
    *found = 0;
    rd_param_key(&p[0], key);
    rd_param_key(&p[1], field);
    rd_sql(sql, "SELECT v FROM @ WHERE k = ? AND f = ?", x->db, RK_HASH);
    rd_list_init(&l, 1, 0, 0);
    status = rd_run(x->s, x->c, sql, p, 2, rd_list_row, &l, NULL);
    if (status == DB_OK && (l.failed || l.data.failed)) status = DB_NOMEM;
    if (status == DB_OK && l.count) {
        size_t n;
        const char *v;
        v = rd_item(&l, 0, 0, &n);
        rd_bytes_add(out, v, n);
        *found = 1;
    }
    rd_list_free(&l);
    return status;
}

/* How rd_put_field writes a field: an insert, then an update when it is
 * there; an insert only (HSETNX); an update, for a field read as there;
 * or, the hash having fields, the order the connection's last writes of
 * such fields suggest: the update first after two that were there. */
#define RD_FIELD_ANY 0
#define RD_FIELD_NEW 1
#define RD_FIELD_THERE 2
#define RD_FIELD_GUESS 3

/* The connection's guess (0 to 3) told whether a field was there. */
static void rd_field_seen(client_t *c, int there)
{
    if (there && c->redis_fields < 3) c->redis_fields++;
    else if (!there && c->redis_fields > 0) c->redis_fields--;
}

/* A hash's field set to v, *added 1 when it is new (mode RD_FIELD_*). */
static db_status_t rd_put_field(rd_ctx_t *x, const rd_arg_t *key, const rd_arg_t *field, const char *v, size_t n,
                                int mode, size_t *added)
{
    char sql[320];
    rd_param_t p[3];
    db_status_t status;
    size_t changed;
    int first;
    if (added) *added = 0;
    first = mode == RD_FIELD_THERE || (mode == RD_FIELD_GUESS && x->c->redis_fields >= 2);
    if (first) {
        rd_sql(sql, "UPDATE @ SET v = ? WHERE k = ? AND f = ?", x->db, RK_HASH);
        rd_param_blob(&p[0], v, n);
        rd_param_key(&p[1], key);
        rd_param_key(&p[2], field);
        status = rd_run(x->s, x->c, sql, p, 3, NULL, NULL, &changed);
        if (status != DB_OK) return status;
        if (mode == RD_FIELD_GUESS) rd_field_seen(x->c, changed != 0);
        if (changed) return DB_OK;
    }
    rd_param_key(&p[0], key);
    rd_param_key(&p[1], field);
    rd_param_blob(&p[2], v, n);
    /* A new field is the one an INSERT adds. */
    rd_sql(sql, "INSERT INTO @ (k, f, v) VALUES (?, ?, ?) ON CONFLICT (k, f) DO NOTHING", x->db, RK_HASH);
    status = rd_run(x->s, x->c, sql, p, 3, NULL, NULL, &changed);
    if (status != DB_OK) return status;
    if (added) *added = changed;
    if (mode == RD_FIELD_GUESS && !first) rd_field_seen(x->c, changed == 0);
    if (changed || mode == RD_FIELD_NEW) return DB_OK;
    rd_sql(sql, "UPDATE @ SET v = ? WHERE k = ? AND f = ?", x->db, RK_HASH);
    rd_param_blob(&p[0], v, n);
    rd_param_key(&p[1], key);
    rd_param_key(&p[2], field);
    return rd_run(x->s, x->c, sql, p, 3, NULL, NULL, NULL);
}

/* A collection's key ready for writes of kind: missing made, of another
 * kind -1 (WRONGTYPE answered). */
static int rd_prepare_kind(rd_ctx_t *x, const rd_arg_t *key, int kind, int *existed, db_status_t *status)
{
    rd_key_t k;
    int found;
    found = rd_want(x, key, kind, &k, status);
    rd_key_free(&k);
    if (found < 0) return found;
    *existed = found;
    *status = rd_ensure(x->s, x->c, x->db, kind);
    if (*status == DB_OK && !found) *status = rd_mark(x->s, x->c, x->db, key, kind);
    if (*status == DB_OK) rd_note(x->s, x->db, key);
    return *status == DB_OK ? 1 : -2;
}

static db_status_t rd_hset(rd_ctx_t *x)
{
    db_status_t status;
    size_t i, added, total;
    int existed, multi;
    char message[96];
    multi = rd_is(&x->argv[0], "HMSET");
    if (x->argc % 2 != 0) {
        sprintf(message, "ERR wrong number of arguments for '%s' command", multi ? "hmset" : "hset");
        rd_error(x->c, message);
        return DB_OK;
    }
    if (rd_prepare_kind(x, &x->argv[1], RK_HASH, &existed, &status) < 0) return status;
    for (total = 0, i = 2; i < x->argc; i += 2) {
        status = rd_put_field(x, &x->argv[1], &x->argv[i], x->argv[i + 1].p, x->argv[i + 1].n,
                              existed ? RD_FIELD_GUESS : RD_FIELD_ANY, &added);
        if (status != DB_OK) return status;
        total += added;
    }
    /* No new field of a hash that had some: its count stands. */
    if (total || !existed) status = rd_counted(x->s, x->c, x->db, &x->argv[1], (long)total);
    if (status != DB_OK) return status;
    if (multi) rd_ok(x->c);
    else rd_int(x->c, (long)total);
    return DB_OK;
}

static db_status_t rd_hsetnx(rd_ctx_t *x)
{
    db_status_t status;
    size_t added;
    int existed;
    if (rd_prepare_kind(x, &x->argv[1], RK_HASH, &existed, &status) < 0) return status;
    status = rd_put_field(x, &x->argv[1], &x->argv[2], x->argv[3].p, x->argv[3].n, RD_FIELD_NEW, &added);
    if (status == DB_OK && (added || !existed)) status = rd_counted(x->s, x->c, x->db, &x->argv[1], (long)added);
    if (status == DB_OK) rd_int(x->c, (long)added);
    return status;
}

/* The rows of key argv[1]'s members argv[i..i+count) (column: m, or f of
 * a hash) in kind's table, `what` of them read (one or two byte columns,
 * then a score where l is scored), into l: one statement, a probe of the
 * key for each (at most 16). */
#define RD_READ_ROWS 16
static db_status_t rd_read_members(rd_ctx_t *x, int kind, const char *column, const char *what, size_t i,
                                   size_t count, rd_list_t *l)
{
    char pattern[96 + 3 * RD_READ_ROWS], sql[96 + 3 * RD_READ_ROWS + 32];
    rd_param_t p[1 + RD_READ_ROWS];
    db_status_t status;
    size_t j, n;
    sprintf(pattern, "SELECT %s FROM @ WHERE k = ? AND %s IN (?", what, column);
    n = strlen(pattern);
    for (j = 1; j < count; j++) {
        memcpy(pattern + n, ", ?", 3);
        n += 3;
    }
    strcpy(pattern + n, ")");
    rd_param_key(&p[0], &x->argv[1]);
    for (j = 0; j < count; j++) rd_param_key(&p[1 + j], &x->argv[i + j]);
    rd_sql(sql, pattern, x->db, kind);
    status = rd_run(x->s, x->c, sql, p, 1 + count, rd_list_row, l, NULL);
    if (status == DB_OK && (l->failed || l->data.failed)) status = DB_NOMEM;
    return status;
}

/* The row of l whose first column is member a: its place, l->count for
 * none. */
static size_t rd_member_row(const rd_list_t *l, const rd_arg_t *a)
{
    const char *v;
    size_t r, n;
    for (r = 0; r < l->count; r++) {
        v = rd_item(l, r, 0, &n);
        if (n == a->n && (!n || !memcmp(v, a->p, n))) return r;
    }
    return l->count;
}

static db_status_t rd_hget(rd_ctx_t *x)
{
    rd_key_t k;
    rd_bytes_t v;
    db_status_t status;
    size_t i;
    int found, got, many;
    many = rd_is(&x->argv[0], "HMGET");
    found = rd_want(x, &x->argv[1], RK_HASH, &k, &status);
    rd_key_free(&k);
    if (found < 0) return status;
    if (many) rd_array(x->c, x->argc - 2);
    if (many && found && x->argc > 3) {
        /* Up to 16 fields a statement. */
        size_t j, r, count;
        rd_list_t l;
        for (i = 2; i < x->argc; i += count) {
            count = x->argc - i < RD_READ_ROWS ? x->argc - i : RD_READ_ROWS;
            rd_list_init(&l, 2, 0, 0);
            status = rd_read_members(x, RK_HASH, "f", "f, v", i, count, &l);
            for (j = i; status == DB_OK && j < i + count; j++) {
                r = rd_member_row(&l, &x->argv[j]);
                if (r < l.count) {
                    const char *v;
                    size_t n;
                    v = rd_item(&l, r, 1, &n);
                    rd_bulk(x->c, v, n);
                } else rd_null(x->c);
            }
            rd_list_free(&l);
            if (status != DB_OK) return status;
        }
        return DB_OK;
    }
    for (i = 2; i < x->argc; i++) {
        memset(&v, 0, sizeof(v));
        got = 0;
        if (found) status = rd_field(x, &x->argv[1], &x->argv[i], &v, &got);
        if (status != DB_OK) {
            rd_bytes_free(&v);
            return status;
        }
        if (got) rd_bulk(x->c, v.p ? v.p : "", v.n);
        else rd_null(x->c);
        rd_bytes_free(&v);
    }
    return DB_OK;
}

/* The members argv[2..] of argv[1] (column: m, or f of a hash) taken out
 * of kind's table, up to 16 a statement (a probe of the key for each);
 * *removed how many were there, a repeated one counted once. */
#define RD_IN_ROWS 16
static db_status_t rd_delete_members(rd_ctx_t *x, int kind, const char *column, long *removed)
{
    char pattern[64 + 3 * RD_IN_ROWS], sql[64 + 3 * RD_IN_ROWS + 32];
    rd_param_t p[1 + RD_IN_ROWS];
    db_status_t status;
    size_t i, j, n, count, changed;
    *removed = 0;
    for (i = 2; i < x->argc; i += count) {
        count = x->argc - i < RD_IN_ROWS ? x->argc - i : RD_IN_ROWS;
        sprintf(pattern, "DELETE FROM @ WHERE k = ? AND %s IN (?", column);
        n = strlen(pattern);
        for (j = 1; j < count; j++) {
            memcpy(pattern + n, ", ?", 3);
            n += 3;
        }
        strcpy(pattern + n, ")");
        rd_param_key(&p[0], &x->argv[1]);
        for (j = 0; j < count; j++) rd_param_key(&p[1 + j], &x->argv[i + j]);
        rd_sql(sql, pattern, x->db, kind);
        status = rd_run(x->s, x->c, sql, p, 1 + count, NULL, NULL, &changed);
        if (status != DB_OK) return status;
        *removed += (long)changed;
    }
    return DB_OK;
}

static db_status_t rd_hdel(rd_ctx_t *x)
{
    rd_key_t k;
    db_status_t status;
    long n;
    int found;
    found = rd_want(x, &x->argv[1], RK_HASH, &k, &status);
    rd_key_free(&k);
    if (found < 0) return status;
    n = 0;
    if (found) {
        status = rd_delete_members(x, RK_HASH, "f", &n);
        if (status != DB_OK) return status;
        if (n) {
            rd_note(x->s, x->db, &x->argv[1]);
            status = rd_counted(x->s, x->c, x->db, &x->argv[1], -n);
        }
    }
    if (status == DB_OK) rd_int(x->c, n);
    return status;
}

/* A collection's length: 0 for a missing key. */
static db_status_t rd_length(rd_ctx_t *x)
{
    rd_key_t k;
    db_status_t status;
    long n;
    int found, kind;
    kind = rd_is(&x->argv[0], "HLEN") ? RK_HASH : rd_is(&x->argv[0], "LLEN") ? RK_LIST :
           rd_is(&x->argv[0], "SCARD") ? RK_SET : RK_ZSET;
    found = rd_want(x, &x->argv[1], kind, &k, &status);
    rd_key_free(&k);
    if (found < 0) return status;
    n = found ? k.n : 0;
    rd_int(x->c, n);
    return DB_OK;
}

static db_status_t rd_hexists(rd_ctx_t *x)
{
    rd_key_t k;
    rd_bytes_t v;
    db_status_t status;
    int found, got;
    int strlen_of;
    strlen_of = rd_is(&x->argv[0], "HSTRLEN");
    found = rd_want(x, &x->argv[1], RK_HASH, &k, &status);
    rd_key_free(&k);
    if (found < 0) return status;
    memset(&v, 0, sizeof(v));
    got = 0;
    if (found) status = rd_field(x, &x->argv[1], &x->argv[2], &v, &got);
    if (status == DB_OK) rd_int(x->c, strlen_of ? (got ? (long)v.n : 0) : got);
    rd_bytes_free(&v);
    return status;
}

/* A hash's fields and values in their order. */
static db_status_t rd_fields(rd_ctx_t *x, const rd_arg_t *key, rd_list_t *out)
{
    char sql[256];
    rd_param_t p;
    db_status_t status;
    rd_param_key(&p, key);
    rd_sql(sql, "SELECT f, v FROM @ WHERE k = ? ORDER BY f", x->db, RK_HASH);
    rd_list_init(out, 2, 0, 0);
    status = rd_run(x->s, x->c, sql, &p, 1, rd_list_row, out, NULL);
    if (status == DB_OK && (out->failed || out->data.failed)) status = DB_NOMEM;
    return status;
}

/* HRANDFIELD key [count [WITHVALUES]]. */
static db_status_t rd_hrandfield(rd_ctx_t *x)
{
    rd_key_t k;
    rd_list_t l;
    db_status_t status;
    long count;
    size_t i, n, take, *order;
    int found, counted, values;
    counted = x->argc >= 3;
    values = x->argc == 4 && rd_is(&x->argv[3], "WITHVALUES");
    if (x->argc > 4 || (x->argc == 4 && !values)) {
        rd_error(x->c, "ERR syntax error");
        return DB_OK;
    }
    count = 1;
    if (counted && !rd_arg_long(x->c, &x->argv[2], &count)) return DB_OK;
    if (counted && (count < -LONG_MAX / 2 || (values && count < -LONG_MAX / 4))) {
        rd_error(x->c, "ERR value is out of range");
        return DB_OK;
    }
    found = rd_want(x, &x->argv[1], RK_HASH, &k, &status);
    rd_key_free(&k);
    if (found < 0) return status;
    rd_list_init(&l, 2, 0, 0);
    if (found && count) status = rd_fields(x, &x->argv[1], &l);
    if (status != DB_OK) {
        rd_list_free(&l);
        return status;
    }
    if (!counted) {
        if (!l.count) rd_null(x->c);
        else {
            const char *f;
            f = rd_item(&l, (size_t)rand() % l.count, 0, &n);
            rd_bulk(x->c, f, n);
        }
        rd_list_free(&l);
        return DB_OK;
    }
    take = count < 0 ? (l.count ? (size_t)-count : 0) : (size_t)count < l.count ? (size_t)count : l.count;
    order = (size_t *)malloc((l.count + 1) * sizeof(size_t));
    if (!order) {
        rd_list_free(&l);
        return DB_NOMEM;
    }
    for (i = 0; i < l.count; i++) order[i] = i;
    for (i = 0; count > 0 && i < take; i++) {
        size_t j, t;
        j = i + (size_t)rand() % (l.count - i);
        t = order[i];
        order[i] = order[j];
        order[j] = t;
    }
    if (values && x->c->redis_proto != 3) rd_array(x->c, take * 2);
    else rd_array(x->c, take);
    for (i = 0; i < take; i++) {
        size_t at;
        const char *f;
        at = count < 0 ? (size_t)rand() % l.count : order[i];
        if (values && x->c->redis_proto == 3) rd_array(x->c, 2);
        f = rd_item(&l, at, 0, &n);
        rd_bulk(x->c, f, n);
        if (values) {
            f = rd_item(&l, at, 1, &n);
            rd_bulk(x->c, f, n);
        }
    }
    free(order);
    rd_list_free(&l);
    return DB_OK;
}

static db_status_t rd_hgetall(rd_ctx_t *x)
{
    rd_key_t k;
    rd_list_t l;
    db_status_t status;
    size_t i, n;
    int found, keys, values;
    keys = !rd_is(&x->argv[0], "HVALS");
    values = !rd_is(&x->argv[0], "HKEYS");
    found = rd_want(x, &x->argv[1], RK_HASH, &k, &status);
    rd_key_free(&k);
    if (found < 0) return status;
    rd_list_init(&l, 2, 0, 0);
    if (found) status = rd_fields(x, &x->argv[1], &l);
    if (status == DB_OK) {
        if (keys && values) rd_map(x->c, l.count);
        else rd_array(x->c, l.count);
        for (i = 0; i < l.count; i++) {
            const char *v;
            if (keys) {
                v = rd_item(&l, i, 0, &n);
                rd_bulk(x->c, v, n);
            }
            if (values) {
                v = rd_item(&l, i, 1, &n);
                rd_bulk(x->c, v, n);
            }
        }
    }
    rd_list_free(&l);
    return status;
}

static db_status_t rd_hincrby(rd_ctx_t *x)
{
    rd_bytes_t v;
    db_status_t status;
    int existed, got, floating;
    long by, now;
    long double fby, fnow;
    char text[5200];
    size_t n, added;
    floating = rd_is(&x->argv[0], "HINCRBYFLOAT");
    if (floating ? !rd_long_double(x->argv[3].p, x->argv[3].n, &fby) : !rd_long(x->argv[3].p, x->argv[3].n, &by)) {
        rd_error(x->c, floating ? "ERR value is not a valid float" : "ERR value is not an integer or out of range");
        return DB_OK;
    }
    if (rd_prepare_kind(x, &x->argv[1], RK_HASH, &existed, &status) < 0) return status;
    memset(&v, 0, sizeof(v));
    status = rd_field(x, &x->argv[1], &x->argv[2], &v, &got);
    if (status != DB_OK) {
        rd_bytes_free(&v);
        return status;
    }
    if (floating) {
        fnow = 0;
        if (got && !rd_long_double(v.p ? v.p : "", v.n, &fnow)) {
            rd_bytes_free(&v);
            rd_error(x->c, "ERR hash value is not a float");
            return DB_OK;
        }
        fnow += fby;
        if (fnow != fnow || fnow > 1.18e4932L || fnow < -1.18e4932L) {
            rd_bytes_free(&v);
            rd_error(x->c, "ERR increment would produce NaN or Infinity");
            return DB_OK;
        }
        n = rd_long_double_text(fnow, text);
    } else {
        now = 0;
        if (got && !rd_long(v.p ? v.p : "", v.n, &now)) {
            rd_bytes_free(&v);
            rd_error(x->c, "ERR hash value is not an integer");
            return DB_OK;
        }
        if ((by > 0 && now > LONG_MAX - by) || (by < 0 && now < LONG_MIN - by)) {
            rd_bytes_free(&v);
            rd_error(x->c, "ERR increment or decrement would overflow");
            return DB_OK;
        }
        now += by;
        n = (size_t)sprintf(text, "%ld", now);
    }
    rd_bytes_free(&v);
    /* The field read above: an update of it, or an insert of a new one. */
    status = rd_put_field(x, &x->argv[1], &x->argv[2], text, n, got ? RD_FIELD_THERE : RD_FIELD_ANY, &added);
    if (status == DB_OK && (added || !existed)) status = rd_counted(x->s, x->c, x->db, &x->argv[1], (long)added);
    if (status == DB_OK) {
        if (floating) rd_bulk(x->c, text, n);
        else rd_int(x->c, now);
    }
    return status;
}

static db_status_t rd_hscan(rd_ctx_t *x)
{
    rd_key_t k;
    rd_list_t l;
    const rd_arg_t *match;
    db_status_t status;
    long count;
    size_t i, n, shown;
    int found, kind, set;
    set = rd_is(&x->argv[0], "SSCAN");
    if (!rd_scan_options(x, 3, &match, &count, &kind, 0)) return DB_OK;
    found = rd_want(x, &x->argv[1], set ? RK_SET : RK_HASH, &k, &status);
    rd_key_free(&k);
    if (found < 0) return status;
    rd_list_init(&l, 2, 0, 0);
    if (found && !set) status = rd_fields(x, &x->argv[1], &l);
    else if (found) {
        char sql[256];
        rd_param_t p;
        rd_param_key(&p, &x->argv[1]);
        rd_sql(sql, "SELECT m FROM @ WHERE k = ? ORDER BY m", x->db, RK_SET);
        rd_list_init(&l, 1, 0, 0);
        status = rd_run(x->s, x->c, sql, &p, 1, rd_list_row, &l, NULL);
    }
    if (status == DB_OK) {
        for (shown = 0, i = 0; i < l.count; i++) {
            const char *f;
            f = rd_item(&l, i, 0, &n);
            if (!match || rd_match(match->p, match->n, f, n, 0)) shown++;
        }
        rd_array(x->c, 2);
        rd_bulk_text(x->c, "0");
        rd_array(x->c, set ? shown : shown * 2);
        for (i = 0; i < l.count; i++) {
            const char *f;
            f = rd_item(&l, i, 0, &n);
            if (match && !rd_match(match->p, match->n, f, n, 0)) continue;
            rd_bulk(x->c, f, n);
            if (!set) {
                f = rd_item(&l, i, 1, &n);
                rd_bulk(x->c, f, n);
            }
        }
    }
    rd_list_free(&l);
    return status;
}

/* ---- lists ---------------------------------------------------------------------------------- */

/* A list's elements sit at the positions lo..hi of its key's row, none
 * missing between them, so an index is a position: pushes, pops, LINDEX
 * and LSET touch one row, LRANGE the rows it answers with. */

/* Few positions, or few of the list: read or removed one by one. */
static int rd_list_few(long count, long total)
{
    (void)total;
    return count <= 1;
}

/* The elements at positions from..to, in order or reversed (columns: v,
 * then the position), into out. */
static db_status_t rd_list_read(rd_ctx_t *x, const rd_arg_t *key, long from, long to, long total, int reverse,
                                rd_list_t *out)
{
    char sql[256];
    rd_param_t p[3];
    db_status_t status;
    long i;
    rd_list_init(out, 1, 0, 1);
    if (to < from) return DB_OK;
    rd_param_key(&p[0], key);
    if (rd_list_few(to - from + 1, total)) {
        rd_sql(sql, "SELECT v, i FROM @ WHERE k = ? AND i = ?", x->db, RK_LIST);
        for (i = 0, status = DB_OK; status == DB_OK && i <= to - from; i++) {
            rd_param_long(&p[1], reverse ? to - i : from + i);
            status = rd_run(x->s, x->c, sql, p, 2, rd_list_row, out, NULL);
        }
    } else {
        rd_param_long(&p[1], from);
        rd_param_long(&p[2], to);
        rd_sql(sql, reverse ? "SELECT v, i FROM @ WHERE k = ? AND i >= ? AND i <= ? ORDER BY i DESC" :
               "SELECT v, i FROM @ WHERE k = ? AND i >= ? AND i <= ? ORDER BY i", x->db, RK_LIST);
        status = rd_run(x->s, x->c, sql, p, 3, rd_list_row, out, NULL);
    }
    if (status == DB_OK && (out->failed || out->data.failed)) status = DB_NOMEM;
    return status;
}

/* The elements at positions from..to removed. */
static db_status_t rd_list_cut(rd_ctx_t *x, const rd_arg_t *key, long from, long to, long total)
{
    char sql[256];
    rd_param_t p[3];
    db_status_t status;
    long i;
    if (to < from) return DB_OK;
    rd_param_key(&p[0], key);
    if (rd_list_few(to - from + 1, total)) {
        rd_sql(sql, "DELETE FROM @ WHERE k = ? AND i = ?", x->db, RK_LIST);
        for (i = from, status = DB_OK; status == DB_OK && i <= to; i++) {
            rd_param_long(&p[1], i);
            status = rd_run(x->s, x->c, sql, p, 2, NULL, NULL, NULL);
        }
        return status;
    }
    rd_param_long(&p[1], from);
    rd_param_long(&p[2], to);
    rd_sql(sql, "DELETE FROM @ WHERE k = ? AND i >= ? AND i <= ?", x->db, RK_LIST);
    return rd_run(x->s, x->c, sql, p, 3, NULL, NULL, NULL);
}

static db_status_t rd_list_put(rd_ctx_t *x, const rd_arg_t *key, long at, const char *v, size_t n)
{
    char sql[256];
    rd_param_t p[3];
    rd_param_key(&p[0], key);
    rd_param_long(&p[1], at);
    rd_param_blob(&p[2], v, n);
    rd_sql(sql, "INSERT INTO @ (k, i, v) VALUES (?, ?, ?)", x->db, RK_LIST);
    return rd_run(x->s, x->c, sql, p, 3, NULL, NULL, NULL);
}

/* LPUSH's and RPUSH's elements argv[i..] (count of them, at most 16) at
 * the positions from `at` on, down from it at the head: one statement. */
#define RD_PUSH_ROWS 16
#define RD_PUSH_TEXT (64 + 11 * RD_PUSH_ROWS)   /* The text's first row, then the others. */
static db_status_t rd_list_put_many(rd_ctx_t *x, const rd_arg_t *key, long at, int tail, size_t i, size_t count)
{
    char pattern[RD_PUSH_TEXT], sql[RD_PUSH_TEXT + 32];
    rd_param_t p[3 * RD_PUSH_ROWS];
    size_t j, n;
    strcpy(pattern, "INSERT INTO @ (k, i, v) VALUES (?, ?, ?)");
    n = strlen(pattern);
    for (j = 0; j < count; j++) {
        if (j) {
            memcpy(pattern + n, ", (?, ?, ?)", 11);
            n += 11;
        }
        rd_param_key(&p[3 * j], key);
        rd_param_long(&p[3 * j + 1], tail ? at + (long)j : at - (long)j);
        rd_param_blob(&p[3 * j + 2], x->argv[i + j].p, x->argv[i + j].n);
    }
    pattern[n] = '\0';
    rd_sql(sql, pattern, x->db, RK_LIST);
    return rd_run(x->s, x->c, sql, p, 3 * count, NULL, NULL, NULL);
}

/* The list's positions lo..hi kept in its key's row; none: the key goes. */
static db_status_t rd_list_bounds(rd_ctx_t *x, const rd_arg_t *key, long lo, long hi)
{
    char sql[256];
    rd_param_t p[4];
    rd_note(x->s, x->db, key);
    if (hi < lo) {
        rd_param_key(&p[0], key);
        rd_sql(sql, "DELETE FROM # WHERE k = ?", x->db, RK_LIST);
        return rd_run(x->s, x->c, sql, p, 1, NULL, NULL, NULL);
    }
    rd_param_long(&p[0], hi - lo + 1);
    rd_param_long(&p[1], lo);
    rd_param_long(&p[2], hi);
    rd_param_key(&p[3], key);
    rd_sql(sql, "UPDATE # SET n = ?, lo = ?, hi = ? WHERE k = ?", x->db, RK_LIST);
    return rd_run(x->s, x->c, sql, p, 4, NULL, NULL, NULL);
}

/* The list (key row k), made when missing (k->lo 0, k->hi -1). */
static db_status_t rd_list_make(rd_ctx_t *x, const rd_arg_t *key, rd_key_t *k)
{
    db_status_t status;
    if (k->kind) return DB_OK;
    status = rd_ensure(x->s, x->c, x->db, RK_LIST);
    if (status == DB_OK) status = rd_mark(x->s, x->c, x->db, key, RK_LIST);
    k->kind = RK_LIST;
    k->n = 0;
    k->lo = 0;
    k->hi = -1;
    return status;
}

/* LPUSH, RPUSH, LPUSHX and RPUSHX. */
static db_status_t rd_push(rd_ctx_t *x)
{
    rd_key_t k;
    db_status_t status;
    size_t i, count;
    int tail, only_existing, found;
    tail = rd_is(&x->argv[0], "RPUSH") || rd_is(&x->argv[0], "RPUSHX");
    only_existing = rd_is(&x->argv[0], "LPUSHX") || rd_is(&x->argv[0], "RPUSHX");
    found = rd_want(x, &x->argv[1], RK_LIST, &k, &status);
    rd_key_free(&k);
    if (found < 0) return status;
    if (!found && only_existing) {
        rd_int(x->c, 0);
        return DB_OK;
    }
    status = rd_list_make(x, &x->argv[1], &k);
    /* Up to 16 elements a statement. */
    for (i = 2; status == DB_OK && i < x->argc; i += count) {
        count = x->argc - i < RD_PUSH_ROWS ? x->argc - i : RD_PUSH_ROWS;
        status = rd_list_put_many(x, &x->argv[1], tail ? k.hi + 1 : k.lo - 1, tail, i, count);
        if (tail) k.hi += (long)count;
        else k.lo -= (long)count;
    }
    if (status == DB_OK) status = rd_list_bounds(x, &x->argv[1], k.lo, k.hi);
    if (status == DB_OK) rd_int(x->c, k.hi - k.lo + 1);
    return status;
}

/* Up to count elements of list k (its row read) from its head or tail,
 * taken out, into out; one is taken and read in one statement. */
static db_status_t rd_pop_known(rd_ctx_t *x, const rd_arg_t *key, const rd_key_t *k, long count, int tail,
                                rd_list_t *out)
{
    db_status_t status;
    long take, from, to;
    take = count < k->n ? count : k->n;
    if (take <= 0) return DB_OK;
    from = tail ? k->hi - take + 1 : k->lo;
    to = tail ? k->hi : k->lo + take - 1;
    rd_list_free(out);
    if (from == to) {
        char sql[256];
        rd_param_t p[2];
        rd_list_init(out, 1, 0, 1);
        rd_param_key(&p[0], key);
        rd_param_long(&p[1], from);
        rd_sql(sql, "DELETE FROM @ WHERE k = ? AND i = ? RETURNING v, i", x->db, RK_LIST);
        status = rd_run(x->s, x->c, sql, p, 2, rd_list_row, out, NULL);
        if (status == DB_OK && (out->failed || out->data.failed)) status = DB_NOMEM;
    } else {
        status = rd_list_read(x, key, from, to, k->n, tail, out);
        if (status == DB_OK) status = rd_list_cut(x, key, from, to, k->n);
    }
    if (status == DB_OK) status = rd_list_bounds(x, key, tail ? k->lo : to + 1, tail ? from - 1 : k->hi);
    return status;
}

static db_status_t rd_pop_some(rd_ctx_t *x, const rd_arg_t *key, long count, int tail, rd_list_t *out)
{
    rd_key_t k;
    db_status_t status;
    int found;
    rd_list_init(out, 1, 0, 1);
    found = rd_want(x, key, RK_LIST, &k, &status);
    rd_key_free(&k);
    if (found <= 0) return found < 0 ? status : DB_OK;
    return rd_pop_known(x, key, &k, count, tail, out);
}

/* LPOP and RPOP key [count]. */
static db_status_t rd_pop(rd_ctx_t *x)
{
    rd_key_t k;
    rd_list_t l;
    db_status_t status;
    long count;
    size_t i, n;
    int tail, found, counted;
    tail = rd_is(&x->argv[0], "RPOP");
    counted = x->argc == 3;
    count = 1;
    if (counted && (!rd_long(x->argv[2].p, x->argv[2].n, &count) || count < 0)) {
        rd_error(x->c, "ERR value is out of range, must be positive");
        return DB_OK;
    }
    if (x->argc > 3) {
        rd_error(x->c, "ERR syntax error");
        return DB_OK;
    }
    found = rd_want(x, &x->argv[1], RK_LIST, &k, &status);
    rd_key_free(&k);
    if (found < 0) return status;
    if (!found) {
        if (counted) rd_null_array(x->c);
        else rd_null(x->c);
        return DB_OK;
    }
    rd_list_init(&l, 1, 0, 1);
    /* The key's row read above: its bounds say what to take. */
    if (count) status = rd_pop_known(x, &x->argv[1], &k, count, tail, &l);
    if (status == DB_OK) {
        if (counted) rd_array(x->c, l.count);
        for (i = 0; i < l.count; i++) {
            const char *v;
            v = rd_item(&l, i, 0, &n);
            rd_bulk(x->c, v, n);
        }
        if (!counted && !l.count) rd_null(x->c);
    }
    rd_list_free(&l);
    return status;
}

/* LPOS key element [RANK rank] [COUNT num] [MAXLEN len]. */
static db_status_t rd_lpos(rd_ctx_t *x)
{
    rd_key_t k;
    rd_list_t l;
    db_status_t status;
    long rank, count, maxlen, seen, matched, span;
    size_t i, opt, n;
    int found, counted;
    rank = 1;
    count = maxlen = 0;
    counted = 0;
    for (opt = 3; opt < x->argc; opt += 2) {
        long v;
        if (opt + 1 >= x->argc) {
            rd_error(x->c, "ERR syntax error");
            return DB_OK;
        }
        if (!rd_arg_long(x->c, &x->argv[opt + 1], &v)) return DB_OK;
        if (rd_is(&x->argv[opt], "RANK")) {
            if (v == 0) {
                rd_error(x->c, "ERR RANK can't be zero: use 1 to start from the first match, 2 from the second ... "
                         "or use negative to start from the end of the list");
                return DB_OK;
            }
            if (v == LONG_MIN) {
                rd_error(x->c, "ERR value is out of range");
                return DB_OK;
            }
            rank = v;
        } else if (rd_is(&x->argv[opt], "COUNT")) {
            if (v < 0) {
                rd_error(x->c, "ERR COUNT can't be negative");
                return DB_OK;
            }
            count = v;
            counted = 1;
        } else if (rd_is(&x->argv[opt], "MAXLEN")) {
            if (v < 0) {
                rd_error(x->c, "ERR MAXLEN can't be negative");
                return DB_OK;
            }
            maxlen = v;
        } else {
            rd_error(x->c, "ERR syntax error");
            return DB_OK;
        }
    }
    found = rd_want(x, &x->argv[1], RK_LIST, &k, &status);
    rd_key_free(&k);
    if (found < 0) return status;
    rd_list_init(&l, 1, 0, 1);
    span = found ? (maxlen && maxlen < k.n ? maxlen : k.n) : 0;
    if (span) {
        rd_list_free(&l);
        status = rd_list_read(x, &x->argv[1], rank < 0 ? k.hi - span + 1 : k.lo, rank < 0 ? k.hi : k.lo + span - 1, k.n,
                              rank < 0, &l);
    }
    if (status != DB_OK) {
        rd_list_free(&l);
        return status;
    }
    {
        long *at;
        at = (long *)malloc((l.count + 1) * sizeof(long));
        if (!at) {
            rd_list_free(&l);
            return DB_NOMEM;
        }
        seen = 0;
        matched = 0;
        for (i = 0; i < l.count; i++) {
            const char *v;
            v = rd_item(&l, i, 0, &n);
            if (n != x->argv[2].n || memcmp(v, x->argv[2].p, n)) continue;
            if (++seen < (rank < 0 ? -rank : rank)) continue;
            at[matched++] = l.index[i] - k.lo;
            if (!counted || (count && matched == count)) break;
        }
        if (!counted) {
            if (matched) rd_int(x->c, at[0]);
            else rd_null(x->c);
        } else {
            rd_array(x->c, (size_t)matched);
            for (i = 0; i < (size_t)matched; i++) rd_int(x->c, at[i]);
        }
        free(at);
    }
    rd_list_free(&l);
    return DB_OK;
}

/* LINSERT key BEFORE|AFTER pivot element: the elements on the shorter
 * side of the new one move over a position. */
static db_status_t rd_linsert(rd_ctx_t *x)
{
    rd_key_t k;
    rd_list_t l, side;
    db_status_t status;
    long at, from, to;
    size_t i, n;
    int found, after, head;
    after = rd_is(&x->argv[2], "AFTER");
    if (!after && !rd_is(&x->argv[2], "BEFORE")) {
        rd_error(x->c, "ERR syntax error");
        return DB_OK;
    }
    found = rd_want(x, &x->argv[1], RK_LIST, &k, &status);
    rd_key_free(&k);
    if (found <= 0) {
        if (!found) rd_int(x->c, 0);
        return status;
    }
    status = rd_list_read(x, &x->argv[1], k.lo, k.hi, k.n, 0, &l);
    for (i = 0; status == DB_OK && i < l.count; i++) {
        const char *v;
        v = rd_item(&l, i, 0, &n);
        if (n == x->argv[3].n && !memcmp(v, x->argv[3].p, n)) break;
    }
    if (status != DB_OK || i == l.count) {
        rd_list_free(&l);
        if (status == DB_OK) rd_int(x->c, -1);
        return status;
    }
    /* The new element's position at: those from it on move up one, or
     * those before it down one, whichever are fewer. */
    at = l.index[i] + (after ? 1 : 0);
    head = at - k.lo < k.hi - at + 1;
    from = head ? k.lo : at;
    to = head ? at - 1 : k.hi;
    rd_list_init(&side, 1, 0, 1);
    for (i = 0; i < l.count; i++)
        if (l.index[i] >= from && l.index[i] <= to) {
            const char *v;
            v = rd_item(&l, i, 0, &n);
            rd_list_row_bytes(&side, v, n);
        }
    rd_list_free(&l);
    if (side.failed || side.data.failed) status = DB_NOMEM;
    if (status == DB_OK) status = rd_list_cut(x, &x->argv[1], from, to, k.n);
    for (i = 0; status == DB_OK && i < side.count; i++) {
        const char *v;
        v = rd_item(&side, i, 0, &n);
        status = rd_list_put(x, &x->argv[1], from + (long)i + (head ? -1 : 1), v, n);
    }
    rd_list_free(&side);
    if (status == DB_OK) status = rd_list_put(x, &x->argv[1], head ? at - 1 : at, x->argv[4].p, x->argv[4].n);
    if (status == DB_OK) status = rd_list_bounds(x, &x->argv[1], head ? k.lo - 1 : k.lo, head ? k.hi : k.hi + 1);
    if (status == DB_OK) rd_int(x->c, k.n + 1);
    return status;
}

static db_status_t rd_lrange(rd_ctx_t *x)
{
    rd_key_t k;
    rd_list_t l;
    db_status_t status;
    long start, stop, from, to;
    size_t i, m;
    int found;
    if (!rd_arg_long(x->c, &x->argv[2], &start) || !rd_arg_long(x->c, &x->argv[3], &stop)) return DB_OK;
    found = rd_want(x, &x->argv[1], RK_LIST, &k, &status);
    rd_key_free(&k);
    if (found < 0) return status;
    if (!found || !rd_range(start, stop, k.n, &from, &to)) {
        rd_array(x->c, 0);
        return DB_OK;
    }
    status = rd_list_read(x, &x->argv[1], k.lo + from, k.lo + to, k.n, 0, &l);
    if (status == DB_OK) {
        rd_array(x->c, l.count);
        for (i = 0; i < l.count; i++) {
            const char *v;
            v = rd_item(&l, i, 0, &m);
            rd_bulk(x->c, v, m);
        }
    }
    rd_list_free(&l);
    return status;
}

/* The position of index (negatives from the end) in list k, or 0 when it
 * has none there. */
static int rd_position(const rd_key_t *k, long index, long *at)
{
    if (index < 0) index += k->n;
    if (index < 0 || index >= k->n) return 0;
    *at = k->lo + index;
    return 1;
}

static db_status_t rd_lindex(rd_ctx_t *x)
{
    rd_key_t k;
    rd_list_t l;
    db_status_t status;
    long index, at;
    int found;
    size_t n;
    if (!rd_arg_long(x->c, &x->argv[2], &index)) return DB_OK;
    found = rd_want(x, &x->argv[1], RK_LIST, &k, &status);
    rd_key_free(&k);
    if (found < 0) return status;
    if (!found || !rd_position(&k, index, &at)) {
        rd_null(x->c);
        return DB_OK;
    }
    status = rd_list_read(x, &x->argv[1], at, at, k.n, 0, &l);
    if (status == DB_OK) {
        if (l.count) {
            const char *v;
            v = rd_item(&l, 0, 0, &n);
            rd_bulk(x->c, v, n);
        } else rd_null(x->c);
    }
    rd_list_free(&l);
    return status;
}

static db_status_t rd_lset(rd_ctx_t *x)
{
    rd_key_t k;
    db_status_t status;
    char sql[256];
    rd_param_t p[3];
    long index, at;
    int found;
    if (!rd_arg_long(x->c, &x->argv[2], &index)) return DB_OK;
    found = rd_want(x, &x->argv[1], RK_LIST, &k, &status);
    rd_key_free(&k);
    if (found < 0) return status;
    if (!found) {
        rd_error(x->c, "ERR no such key");
        return DB_OK;
    }
    if (!rd_position(&k, index, &at)) {
        rd_error(x->c, "ERR index out of range");
        return DB_OK;
    }
    rd_param_blob(&p[0], x->argv[3].p, x->argv[3].n);
    rd_param_key(&p[1], &x->argv[1]);
    rd_param_long(&p[2], at);
    rd_sql(sql, "UPDATE @ SET v = ? WHERE k = ? AND i = ?", x->db, RK_LIST);
    status = rd_run(x->s, x->c, sql, p, 3, NULL, NULL, NULL);
    if (status == DB_OK) {
        rd_note(x->s, x->db, &x->argv[1]);
        rd_ok(x->c);
    }
    return status;
}

static db_status_t rd_ltrim(rd_ctx_t *x)
{
    rd_key_t k;
    db_status_t status;
    long start, stop, from, to;
    int found;
    if (!rd_arg_long(x->c, &x->argv[2], &start) || !rd_arg_long(x->c, &x->argv[3], &stop)) return DB_OK;
    found = rd_want(x, &x->argv[1], RK_LIST, &k, &status);
    rd_key_free(&k);
    if (found <= 0) {
        if (!found) rd_ok(x->c);
        return status;
    }
    if (!rd_range(start, stop, k.n, &from, &to)) status = rd_remove(x->s, x->c, x->db, &x->argv[1], RK_LIST);
    else {
        status = rd_list_cut(x, &x->argv[1], k.lo, k.lo + from - 1, k.n);
        if (status == DB_OK) status = rd_list_cut(x, &x->argv[1], k.lo + to + 1, k.hi, k.n);
        if (status == DB_OK) status = rd_list_bounds(x, &x->argv[1], k.lo + from, k.lo + to);
    }
    if (status == DB_OK) rd_ok(x->c);
    return status;
}

/* LREM key count element: the list written again without them. */
static db_status_t rd_lrem(rd_ctx_t *x)
{
    rd_key_t k;
    rd_list_t l, kept;
    db_status_t status;
    long count, removed, first;
    size_t i, n;
    int found;
    if (!rd_arg_long(x->c, &x->argv[2], &count)) return DB_OK;
    found = rd_want(x, &x->argv[1], RK_LIST, &k, &status);
    rd_key_free(&k);
    if (found <= 0) {
        if (!found) rd_int(x->c, 0);
        return status;
    }
    status = rd_list_read(x, &x->argv[1], k.lo, k.hi, k.n, count < 0, &l);
    rd_list_init(&kept, 1, 0, 1);
    first = -1;
    for (removed = 0, i = 0; status == DB_OK && i < l.count; i++) {
        const char *v;
        v = rd_item(&l, i, 0, &n);
        if ((!count || removed < (count < 0 ? -count : count)) && n == x->argv[3].n && !memcmp(v, x->argv[3].p, n)) {
            removed++;
            continue;
        }
        rd_list_row_bytes(&kept, v, n);
    }
    if (kept.failed || kept.data.failed) status = DB_NOMEM;
    rd_list_free(&l);
    if (status == DB_OK && removed) {
        /* The rest from lo on, in the list's order. */
        status = rd_list_cut(x, &x->argv[1], k.lo, k.hi, k.n);
        for (i = 0; status == DB_OK && i < kept.count; i++) {
            const char *v;
            size_t at;
            at = count < 0 ? kept.count - 1 - i : i;
            v = rd_item(&kept, at, 0, &n);
            status = rd_list_put(x, &x->argv[1], k.lo + (long)i, v, n);
        }
        first = k.lo;
        if (status == DB_OK) status = rd_list_bounds(x, &x->argv[1], first, first + (long)kept.count - 1);
    }
    rd_list_free(&kept);
    if (status == DB_OK) rd_int(x->c, removed);
    return status;
}

/* LMOVE source destination LEFT|RIGHT LEFT|RIGHT, and RPOPLPUSH. */
static db_status_t rd_lmove(rd_ctx_t *x)
{
    rd_key_t k;
    rd_list_t l;
    db_status_t status;
    int from_tail, to_tail, found;
    size_t n;
    const char *v;
    if (rd_is(&x->argv[0], "RPOPLPUSH")) {
        from_tail = 1;
        to_tail = 0;
    } else {
        if ((!rd_is(&x->argv[3], "LEFT") && !rd_is(&x->argv[3], "RIGHT")) ||
            (!rd_is(&x->argv[4], "LEFT") && !rd_is(&x->argv[4], "RIGHT"))) {
            rd_error(x->c, "ERR syntax error");
            return DB_OK;
        }
        from_tail = rd_is(&x->argv[3], "RIGHT");
        to_tail = rd_is(&x->argv[4], "RIGHT");
    }
    found = rd_want(x, &x->argv[1], RK_LIST, &k, &status);
    rd_key_free(&k);
    if (found <= 0) {
        if (!found) rd_null(x->c);
        return status;
    }
    found = rd_want(x, &x->argv[2], RK_LIST, &k, &status);
    rd_key_free(&k);
    if (found < 0) return status;
    status = rd_pop_some(x, &x->argv[1], 1, from_tail, &l);
    if (status == DB_OK && l.count) {
        /* The destination as the pop left it (the same list, maybe). */
        found = rd_want(x, &x->argv[2], RK_LIST, &k, &status);
        rd_key_free(&k);
        if (found >= 0) status = rd_list_make(x, &x->argv[2], &k);
        if (found >= 0 && status == DB_OK) {
            v = rd_item(&l, 0, 0, &n);
            if (to_tail) k.hi++;
            else k.lo--;
            status = rd_list_put(x, &x->argv[2], to_tail ? k.hi : k.lo, v, n);
            if (status == DB_OK) status = rd_list_bounds(x, &x->argv[2], k.lo, k.hi);
            if (status == DB_OK) rd_bulk(x->c, v, n);
        }
    }
    rd_list_free(&l);
    return status;
}

/* ---- sets ------------------------------------------------------------------------------------ */

static db_status_t rd_members(rd_ctx_t *x, const rd_arg_t *key, rd_list_t *out)
{
    char sql[256];
    rd_param_t p;
    db_status_t status;
    rd_param_key(&p, key);
    rd_sql(sql, "SELECT m FROM @ WHERE k = ? ORDER BY m", x->db, RK_SET);
    rd_list_init(out, 1, 0, 0);
    status = rd_run(x->s, x->c, sql, &p, 1, rd_list_row, out, NULL);
    if (status == DB_OK && (out->failed || out->data.failed)) status = DB_NOMEM;
    return status;
}

/* SADD: up to 16 members a statement, an insert of those not there. */
#define RD_SADD_ROWS 16
#define RD_SADD_TEXT (64 + 8 * RD_SADD_ROWS + 40)   /* The text's first row, the others, the rest. */
static db_status_t rd_sadd(rd_ctx_t *x)
{
    db_status_t status;
    char pattern[RD_SADD_TEXT], sql[RD_SADD_TEXT + 32];
    rd_param_t p[2 * RD_SADD_ROWS];
    size_t i, j, n, count, changed;
    long added;
    int existed;
    if (rd_prepare_kind(x, &x->argv[1], RK_SET, &existed, &status) < 0) return status;
    for (added = 0, i = 2; i < x->argc; i += count) {
        count = x->argc - i < RD_SADD_ROWS ? x->argc - i : RD_SADD_ROWS;
        strcpy(pattern, "INSERT INTO @ (k, m) VALUES (?, ?)");
        n = strlen(pattern);
        for (j = 0; j < count; j++) {
            if (j) {
                memcpy(pattern + n, ", (?, ?)", 8);
                n += 8;
            }
            rd_param_key(&p[2 * j], &x->argv[1]);
            rd_param_key(&p[2 * j + 1], &x->argv[i + j]);
        }
        strcpy(pattern + n, " ON CONFLICT (k, m) DO NOTHING");
        rd_sql(sql, pattern, x->db, RK_SET);
        status = rd_run(x->s, x->c, sql, p, 2 * count, NULL, NULL, &changed);
        if (status != DB_OK) return status;
        added += (long)changed;
    }
    /* No new member of a set that had some: its count stands. */
    if (added || !existed) status = rd_counted(x->s, x->c, x->db, &x->argv[1], added);
    if (status == DB_OK) rd_int(x->c, added);
    return status;
}

static db_status_t rd_srem(rd_ctx_t *x)
{
    rd_key_t k;
    db_status_t status;
    long removed;
    int found;
    found = rd_want(x, &x->argv[1], RK_SET, &k, &status);
    rd_key_free(&k);
    if (found <= 0) {
        if (!found) rd_int(x->c, 0);
        return status;
    }
    status = rd_delete_members(x, RK_SET, "m", &removed);
    if (status != DB_OK) return status;
    if (removed) status = rd_counted(x->s, x->c, x->db, &x->argv[1], -removed);
    if (status == DB_OK) rd_int(x->c, removed);
    return status;
}

static db_status_t rd_smembers(rd_ctx_t *x)
{
    rd_key_t k;
    rd_list_t l;
    db_status_t status;
    size_t i, n;
    int found;
    found = rd_want(x, &x->argv[1], RK_SET, &k, &status);
    rd_key_free(&k);
    if (found < 0) return status;
    rd_list_init(&l, 1, 0, 0);
    if (found) status = rd_members(x, &x->argv[1], &l);
    if (status == DB_OK) {
        rd_set_of(x->c, l.count);
        for (i = 0; i < l.count; i++) {
            const char *m;
            m = rd_item(&l, i, 0, &n);
            rd_bulk(x->c, m, n);
        }
    }
    rd_list_free(&l);
    return status;
}

static db_status_t rd_sismember(rd_ctx_t *x)
{
    rd_key_t k;
    db_status_t status;
    char sql[256];
    rd_param_t p[2];
    rd_list_t l;
    size_t i;
    int found, many;
    many = rd_is(&x->argv[0], "SMISMEMBER");
    found = rd_want(x, &x->argv[1], RK_SET, &k, &status);
    rd_key_free(&k);
    if (found < 0) return status;
    if (many) rd_array(x->c, x->argc - 2);
    if (many && found && x->argc > 3) {
        /* Up to 16 members a statement. */
        size_t j, count;
        for (i = 2; i < x->argc; i += count) {
            count = x->argc - i < RD_READ_ROWS ? x->argc - i : RD_READ_ROWS;
            rd_list_init(&l, 1, 0, 0);
            status = rd_read_members(x, RK_SET, "m", "m", i, count, &l);
            for (j = i; status == DB_OK && j < i + count; j++) rd_int(x->c, rd_member_row(&l, &x->argv[j]) < l.count);
            rd_list_free(&l);
            if (status != DB_OK) return status;
        }
        return DB_OK;
    }
    rd_sql(sql, "SELECT count(*) FROM @ WHERE k = ? AND m = ?", x->db, RK_SET);
    for (i = 2; i < x->argc; i++) {
        long there;
        there = 0;
        if (found) {
            rd_param_key(&p[0], &x->argv[1]);
            rd_param_key(&p[1], &x->argv[i]);
            rd_list_init(&l, 0, 0, 1);
            status = rd_run(x->s, x->c, sql, p, 2, rd_list_row, &l, NULL);
            there = status == DB_OK && l.count ? l.index[0] : 0;
            rd_list_free(&l);
            if (status != DB_OK) return status;
        }
        rd_int(x->c, there ? 1 : 0);
    }
    return DB_OK;
}

static int rd_compare(const char *a, size_t an, const char *b, size_t bn)
{
    int r;
    r = memcmp(a, b, an < bn ? an : bn);
    return r ? r : (an > bn) - (an < bn);
}

/* SINTER, SUNION or SDIFF of the sets at argv[from..to) into acc, sorted;
 * -1 when a key held another kind (WRONGTYPE answered), -2 a failure. */
static int rd_setop_of(rd_ctx_t *x, size_t from, size_t to, int op, rd_list_t *acc, db_status_t *status)
{
    rd_list_t next, out;
    size_t i, a, b, n, m;
    rd_list_init(acc, 1, 0, 0);
    *status = DB_OK;
    for (i = from; i < to; i++) {
        rd_key_t k;
        int found;
        found = rd_want(x, &x->argv[i], RK_SET, &k, status);
        rd_key_free(&k);
        if (found < 0) {
            rd_list_free(acc);
            return found;
        }
        rd_list_init(&next, 1, 0, 0);
        if (found && (op != 'i' || i == from || acc->count)) *status = rd_members(x, &x->argv[i], &next);
        if (*status != DB_OK) {
            rd_list_free(&next);
            rd_list_free(acc);
            return -2;
        }
        if (i == from) {
            rd_list_free(acc);
            *acc = next;
            continue;
        }
        rd_list_init(&out, 1, 0, 0);
        a = b = n = m = 0;
        while (a < acc->count || b < next.count) {
            const char *pa, *pb;
            int r;
            pa = a < acc->count ? rd_item(acc, a, 0, &n) : NULL;
            pb = b < next.count ? rd_item(&next, b, 0, &m) : NULL;
            r = !pa ? 1 : !pb ? -1 : rd_compare(pa, n, pb, m);
            if (r < 0) {
                if (op != 'i') rd_list_row_bytes(&out, pa, n);
                a++;
            } else if (r > 0) {
                if (op == 'u') rd_list_row_bytes(&out, pb, m);
                b++;
            } else {
                if (op != 'd') rd_list_row_bytes(&out, pa, n);
                a++;
                b++;
            }
        }
        rd_list_free(acc);
        rd_list_free(&next);
        *acc = out;
    }
    if (acc->failed || acc->data.failed) {
        *status = DB_NOMEM;
        rd_list_free(acc);
        return -2;
    }
    return 1;
}

static db_status_t rd_setop(rd_ctx_t *x)
{
    rd_list_t acc;
    db_status_t status;
    size_t i, n;
    int op;
    op = rd_is(&x->argv[0], "SINTER") ? 'i' : rd_is(&x->argv[0], "SUNION") ? 'u' : 'd';
    if (rd_setop_of(x, 1, x->argc, op, &acc, &status) < 0) return status;
    rd_set_of(x->c, acc.count);
    for (i = 0; i < acc.count; i++) {
        const char *v;
        v = rd_item(&acc, i, 0, &n);
        rd_bulk(x->c, v, n);
    }
    rd_list_free(&acc);
    return DB_OK;
}

/* Members written as dst's set (a key there of any kind replaced; none
 * for no members): their count answered. */
static db_status_t rd_set_store(rd_ctx_t *x, const rd_arg_t *dst, const rd_list_t *l)
{
    rd_key_t k;
    db_status_t status;
    char sql[256];
    rd_param_t p[2];
    size_t i, n;
    status = rd_lookup(x->s, x->c, x->db, dst, &k);
    rd_key_free(&k);
    if (status == DB_OK && k.kind) status = rd_remove(x->s, x->c, x->db, dst, k.kind);
    if (status == DB_OK && l->count) status = rd_ensure(x->s, x->c, x->db, RK_SET);
    if (status == DB_OK && l->count) status = rd_mark(x->s, x->c, x->db, dst, RK_SET);
    rd_sql(sql, "INSERT INTO @ (k, m) VALUES (?, ?)", x->db, RK_SET);
    for (i = 0; status == DB_OK && i < l->count; i++) {
        const char *m;
        m = rd_item(l, i, 0, &n);
        rd_param_key(&p[0], dst);
        rd_param_blob(&p[1], m, n);
        status = rd_run(x->s, x->c, sql, p, 2, NULL, NULL, NULL);
    }
    if (status == DB_OK && l->count) status = rd_counted(x->s, x->c, x->db, dst, (long)l->count);
    rd_note(x->s, x->db, dst);
    if (status == DB_OK) rd_int(x->c, (long)l->count);
    return status;
}

/* SINTERSTORE, SUNIONSTORE and SDIFFSTORE. */
static db_status_t rd_setopstore(rd_ctx_t *x)
{
    rd_list_t acc;
    db_status_t status;
    int op;
    op = rd_is(&x->argv[0], "SINTERSTORE") ? 'i' : rd_is(&x->argv[0], "SUNIONSTORE") ? 'u' : 'd';
    if (rd_setop_of(x, 2, x->argc, op, &acc, &status) < 0) return status;
    status = rd_set_store(x, &x->argv[1], &acc);
    rd_list_free(&acc);
    return status;
}

/* SINTERCARD numkeys key [key ...] [LIMIT limit]. */
static db_status_t rd_sintercard(rd_ctx_t *x)
{
    rd_list_t acc;
    db_status_t status;
    long keys, limit;
    if (!rd_long(x->argv[1].p, x->argv[1].n, &keys) || keys <= 0) {
        rd_error(x->c, "ERR numkeys should be greater than 0");
        return DB_OK;
    }
    if (keys > (long)x->argc - 2) {
        rd_error(x->c, "ERR Number of keys can't be greater than number of args");
        return DB_OK;
    }
    limit = 0;
    if ((size_t)keys + 2 < x->argc) {
        if ((size_t)keys + 4 != x->argc || !rd_is(&x->argv[keys + 2], "LIMIT")) {
            rd_error(x->c, "ERR syntax error");
            return DB_OK;
        }
        if (!rd_long(x->argv[keys + 3].p, x->argv[keys + 3].n, &limit) || limit < 0) {
            rd_error(x->c, "ERR LIMIT can't be negative");
            return DB_OK;
        }
    }
    if (rd_setop_of(x, 2, (size_t)keys + 2, 'i', &acc, &status) < 0) return status;
    rd_int(x->c, limit && (long)acc.count > limit ? limit : (long)acc.count);
    rd_list_free(&acc);
    return DB_OK;
}

/* SMOVE source destination member. */
static db_status_t rd_smove(rd_ctx_t *x)
{
    rd_key_t k;
    db_status_t status;
    char sql[256];
    rd_param_t p[2];
    size_t changed;
    int found, there, existed;
    found = rd_want(x, &x->argv[1], RK_SET, &k, &status);
    rd_key_free(&k);
    if (found < 0) return status;
    if (!found) {
        rd_int(x->c, 0);
        return DB_OK;
    }
    there = rd_want(x, &x->argv[2], RK_SET, &k, &status);
    rd_key_free(&k);
    if (there < 0) return status;
    rd_param_key(&p[0], &x->argv[1]);
    rd_param_key(&p[1], &x->argv[3]);
    if (x->argv[1].n == x->argv[2].n && !memcmp(x->argv[1].p, x->argv[2].p, x->argv[1].n)) {
        rd_list_t l;
        rd_sql(sql, "SELECT m FROM @ WHERE k = ? AND m = ?", x->db, RK_SET);
        rd_list_init(&l, 1, 0, 0);
        status = rd_run(x->s, x->c, sql, p, 2, rd_list_row, &l, NULL);
        if (status == DB_OK) rd_int(x->c, l.count ? 1 : 0);
        rd_list_free(&l);
        return status;
    }
    rd_sql(sql, "DELETE FROM @ WHERE k = ? AND m = ?", x->db, RK_SET);
    status = rd_run(x->s, x->c, sql, p, 2, NULL, NULL, &changed);
    if (status != DB_OK) return status;
    if (!changed) {
        rd_int(x->c, 0);
        return DB_OK;
    }
    status = rd_counted(x->s, x->c, x->db, &x->argv[1], -1);
    if (status == DB_OK && rd_prepare_kind(x, &x->argv[2], RK_SET, &existed, &status) < 0) return status;
    if (status != DB_OK) return status;
    rd_param_key(&p[0], &x->argv[2]);
    rd_sql(sql, "INSERT INTO @ (k, m) VALUES (?, ?) ON CONFLICT (k, m) DO NOTHING", x->db, RK_SET);
    status = rd_run(x->s, x->c, sql, p, 2, NULL, NULL, &changed);
    if (status == DB_OK) status = rd_counted(x->s, x->c, x->db, &x->argv[2], (long)changed);
    if (status == DB_OK) rd_int(x->c, 1);
    return status;
}

static db_status_t rd_spop(rd_ctx_t *x)
{
    rd_key_t k;
    rd_list_t l;
    db_status_t status;
    char sql[256];
    rd_param_t p[2];
    long count, taken;
    size_t i, n;
    int found, counted, pop;
    pop = rd_is(&x->argv[0], "SPOP");
    counted = x->argc >= 3;
    count = 1;
    if (counted && !rd_arg_long(x->c, &x->argv[2], &count)) return DB_OK;
    if (counted && count < 0 && pop) {
        rd_error(x->c, "ERR value is out of range, must be positive");
        return DB_OK;
    }
    found = rd_want(x, &x->argv[1], RK_SET, &k, &status);
    rd_key_free(&k);
    if (found < 0) return status;
    if (!found) {
        if (counted) rd_array(x->c, 0);
        else rd_null(x->c);
        return DB_OK;
    }
    status = rd_members(x, &x->argv[1], &l);
    if (status != DB_OK) {
        rd_list_free(&l);
        return status;
    }
    /* A random subset: shuffled (Fisher-Yates over the order), the first
     * count taken; SRANDMEMBER's negative count may repeat. */
    taken = count < 0 ? -count : count > (long)l.count ? (long)l.count : count;
    for (i = 0; count >= 0 && i < l.count; i++) {
        size_t j, t;
        j = i + (size_t)rand() % (l.count - i);
        t = l.at[i * 2];
        l.at[i * 2] = l.at[j * 2];
        l.at[j * 2] = t;
        t = l.len[i * 2];
        l.len[i * 2] = l.len[j * 2];
        l.len[j * 2] = t;
    }
    /* SPOP's members are a set, SRANDMEMBER's may repeat. */
    if (counted && pop) rd_set_of(x->c, (size_t)taken);
    else if (counted) rd_array(x->c, (size_t)taken);
    rd_sql(sql, "DELETE FROM @ WHERE k = ? AND m = ?", x->db, RK_SET);
    for (i = 0; status == DB_OK && (long)i < taken; i++) {
        const char *m;
        m = rd_item(&l, count < 0 ? (size_t)rand() % l.count : i, 0, &n);
        rd_bulk(x->c, m, n);
        if (pop) {
            rd_param_key(&p[0], &x->argv[1]);
            rd_param_blob(&p[1], m, n);
            status = rd_run(x->s, x->c, sql, p, 2, NULL, NULL, NULL);
        }
    }
    if (status == DB_OK && pop && taken) status = rd_counted(x->s, x->c, x->db, &x->argv[1], -taken);
    rd_list_free(&l);
    return status;
}

/* ---- sorted sets ------------------------------------------------------------------------------ */

/* dsadb's DOUBLE PRECISION has no infinities: a score of -inf or +inf is
 * kept as -/+1.7976931348623157e308 with inf at -1 or 1 (0 for the rest),
 * and members order by (s, inf, m), as Redis orders them. */
static void rd_param_score(rd_param_t *s, rd_param_t *inf, double v)
{
    rd_param_double(s, v > RD_DBL_MAX ? RD_DBL_MAX : v < -RD_DBL_MAX ? -RD_DBL_MAX : v);
    rd_param_long(inf, v > RD_DBL_MAX ? 1 : v < -RD_DBL_MAX ? -1 : 0);
}

/* A member's score: 1 found. */
static db_status_t rd_score(rd_ctx_t *x, const rd_arg_t *key, const char *m, size_t n, double *out, int *found)
{
    char sql[256];
    rd_param_t p[2];
    rd_list_t l;
    db_status_t status;
    rd_param_key(&p[0], key);
    rd_param_blob(&p[1], m, n);
    rd_sql(sql, "SELECT s, inf FROM @ WHERE k = ? AND m = ?", x->db, RK_ZSET);
    rd_list_init(&l, 0, 1, 0);
    status = rd_run(x->s, x->c, sql, p, 2, rd_list_row, &l, NULL);
    *found = status == DB_OK && l.count;
    *out = *found ? l.score[0] : 0;
    rd_list_free(&l);
    return status;
}

static db_status_t rd_put_score(rd_ctx_t *x, const rd_arg_t *key, const rd_arg_t *m, double score, int update)
{
    char sql[256];
    rd_param_t p[4];
    if (update) {
        rd_param_score(&p[0], &p[1], score);
        rd_param_key(&p[2], key);
        rd_param_key(&p[3], m);
        rd_sql(sql, "UPDATE @ SET s = ?, inf = ? WHERE k = ? AND m = ?", x->db, RK_ZSET);
    } else {
        rd_param_key(&p[0], key);
        rd_param_key(&p[1], m);
        rd_param_score(&p[2], &p[3], score);
        rd_sql(sql, "INSERT INTO @ (k, m, s, inf) VALUES (?, ?, ?, ?)", x->db, RK_ZSET);
    }
    return rd_run(x->s, x->c, sql, p, 4, NULL, NULL, NULL);
}

static db_status_t rd_zadd(rd_ctx_t *x)
{
    db_status_t status;
    size_t i, first;
    int nx, xx, gt, lt, ch, incr, existed, done_any;
    long added, changed;
    double incr_result;
    int incr_set;
    nx = xx = gt = lt = ch = incr = 0;
    first = 2;
    if (rd_is(&x->argv[0], "ZINCRBY")) incr = 1;
    else
        for (; first < x->argc; first++) {
            const rd_arg_t *a;
            a = &x->argv[first];
            if (rd_is(a, "NX")) nx = 1;
            else if (rd_is(a, "XX")) xx = 1;
            else if (rd_is(a, "GT")) gt = 1;
            else if (rd_is(a, "LT")) lt = 1;
            else if (rd_is(a, "CH")) ch = 1;
            else if (rd_is(a, "INCR")) incr = 1;
            else break;
        }
    if (first >= x->argc || (x->argc - first) % 2) {
        rd_error(x->c, "ERR syntax error");
        return DB_OK;
    }
    if (nx && xx) {
        rd_error(x->c, "ERR XX and NX options at the same time are not compatible");
        return DB_OK;
    }
    if ((gt && nx) || (lt && nx) || (gt && lt)) {
        rd_error(x->c, "ERR GT, LT, and/or NX options at the same time are not compatible");
        return DB_OK;
    }
    if (incr && x->argc - first != 2) {
        rd_error(x->c, "ERR INCR option supports a single increment-element pair");
        return DB_OK;
    }
    for (i = first; i < x->argc; i += 2) {
        double d;
        const rd_arg_t *score;
        score = rd_is(&x->argv[0], "ZINCRBY") ? &x->argv[2] : &x->argv[i];
        if (!rd_parse_double(score->p, score->n, &d, 1)) {
            rd_error(x->c, "ERR value is not a valid float");
            return DB_OK;
        }
    }
    if (rd_prepare_kind(x, &x->argv[1], RK_ZSET, &existed, &status) < 0) return status;
    added = changed = 0;
    incr_set = 0;
    incr_result = 0;
    done_any = 0;
    for (i = first; i < x->argc; i += 2) {
        double score, now, want;
        int found;
        const rd_arg_t *member, *given;
        if (rd_is(&x->argv[0], "ZINCRBY")) {
            given = &x->argv[2];
            member = &x->argv[3];
        } else {
            given = &x->argv[i];
            member = &x->argv[i + 1];
        }
        (void)rd_parse_double(given->p, given->n, &score, 1);
        status = rd_score(x, &x->argv[1], member->p, member->n, &now, &found);
        if (status != DB_OK) return status;
        if ((found && nx) || (!found && xx)) continue;
        want = incr && found ? now + score : score;
        if (want != want) {
            rd_error(x->c, "ERR resulting score is not a number (NaN)");
            return DB_OK;
        }
        if (found && ((gt && want <= now) || (lt && want >= now))) continue;
        if (found && want == now) {
            incr_set = 1;
            incr_result = want;
            continue;
        }
        status = rd_put_score(x, &x->argv[1], member, want, found);
        if (status != DB_OK) return status;
        done_any = 1;
        if (found) changed++;
        else added++;
        incr_set = 1;
        incr_result = want;
    }
    (void)done_any;
    if (added || !existed) {
        status = rd_counted(x->s, x->c, x->db, &x->argv[1], added);
        if (status != DB_OK) return status;
    }
    if (incr) {
        if (incr_set) rd_double(x->c, incr_result);
        else rd_null(x->c);
    } else rd_int(x->c, ch ? added + changed : added);
    return DB_OK;
}

static db_status_t rd_zscore(rd_ctx_t *x)
{
    rd_key_t k;
    db_status_t status;
    size_t i;
    int found, many;
    many = rd_is(&x->argv[0], "ZMSCORE");
    found = rd_want(x, &x->argv[1], RK_ZSET, &k, &status);
    rd_key_free(&k);
    if (found < 0) return status;
    if (many) rd_array(x->c, x->argc - 2);
    if (many && found && x->argc > 3) {
        /* Up to 16 members a statement. */
        size_t j, r, count;
        rd_list_t l;
        for (i = 2; i < x->argc; i += count) {
            count = x->argc - i < RD_READ_ROWS ? x->argc - i : RD_READ_ROWS;
            rd_list_init(&l, 1, 1, 0);
            status = rd_read_members(x, RK_ZSET, "m", "m, s, inf", i, count, &l);
            for (j = i; status == DB_OK && j < i + count; j++) {
                r = rd_member_row(&l, &x->argv[j]);
                if (r < l.count) rd_double(x->c, l.score[r]);
                else rd_null(x->c);
            }
            rd_list_free(&l);
            if (status != DB_OK) return status;
        }
        return DB_OK;
    }
    for (i = 2; i < x->argc; i++) {
        double score;
        int got;
        got = 0;
        if (found) {
            status = rd_score(x, &x->argv[1], x->argv[i].p, x->argv[i].n, &score, &got);
            if (status != DB_OK) return status;
        }
        if (got) rd_double(x->c, score);
        else rd_null(x->c);
    }
    return DB_OK;
}

static db_status_t rd_zrem(rd_ctx_t *x)
{
    rd_key_t k;
    db_status_t status;
    long removed;
    int found;
    found = rd_want(x, &x->argv[1], RK_ZSET, &k, &status);
    rd_key_free(&k);
    if (found <= 0) {
        if (!found) rd_int(x->c, 0);
        return status;
    }
    status = rd_delete_members(x, RK_ZSET, "m", &removed);
    if (status != DB_OK) return status;
    if (removed) status = rd_counted(x->s, x->c, x->db, &x->argv[1], -removed);
    if (status == DB_OK) rd_int(x->c, removed);
    return status;
}

/* A score bound as ZRANGEBYSCORE reads one (strtod's): (x exclusive. */
static int rd_score_bound(const rd_arg_t *a, double *v, int *exclusive)
{
    char text[128], *end;
    size_t n;
    *exclusive = a->n && a->p[0] == '(';
    n = a->n - (size_t)*exclusive;
    if (n >= sizeof(text)) return 0;
    memcpy(text, a->p + *exclusive, n);
    text[n] = '\0';
    if (n && rd_parse_double(text, n, v, 1)) return 1;
    *v = strtod(text, &end);
    return !*end && *v == *v;
}

/* A lex bound: -, +, [x inclusive, (x exclusive. */
static int rd_lex_bound(const rd_arg_t *a, int *kind, int *exclusive)
{
    if (a->n == 1 && a->p[0] == '-') *kind = -1;
    else if (a->n == 1 && a->p[0] == '+') *kind = 1;
    else if (a->n && (a->p[0] == '[' || a->p[0] == '(')) {
        *kind = 0;
        *exclusive = a->p[0] == '(';
    } else return 0;
    return 1;
}

static int rd_lex_after(const rd_arg_t *bound, int kind, int exclusive, const char *m, size_t n)
{
    int r;
    if (kind) return kind < 0;
    r = rd_compare(m, n, bound->p + 1, bound->n - 1);
    return exclusive ? r > 0 : r >= 0;
}

static int rd_lex_before(const rd_arg_t *bound, int kind, int exclusive, const char *m, size_t n)
{
    int r;
    if (kind) return kind > 0;
    r = rd_compare(m, n, bound->p + 1, bound->n - 1);
    return exclusive ? r < 0 : r <= 0;
}

/* A score interval: the conditions on (s, inf) its members meet, after
 * the key's, their parameters at p[*np]; 0 when no member can be in it. */
static int rd_zspec_sql(double min, int minex, double max, int maxex, char *out, rd_param_t *p, size_t *np)
{
    out[0] = '\0';
    if (min < -RD_DBL_MAX) {
        if (minex) strcat(out, " AND inf >= 0");
    } else if (min > RD_DBL_MAX || (minex && min == RD_DBL_MAX)) {
        if (minex && min > RD_DBL_MAX) return 0;
        strcat(out, " AND s >= ? AND inf = 1");
        rd_param_double(&p[(*np)++], RD_DBL_MAX);
    } else {
        strcat(out, minex ? " AND s > ?" : " AND s >= ?");
        rd_param_double(&p[(*np)++], min);
        if (!minex && min == -RD_DBL_MAX) strcat(out, " AND inf >= 0");
    }
    if (max > RD_DBL_MAX) {
        if (maxex) strcat(out, " AND inf <= 0");
    } else if (max < -RD_DBL_MAX || (maxex && max == -RD_DBL_MAX)) {
        if (maxex && max < -RD_DBL_MAX) return 0;
        strcat(out, " AND s <= ? AND inf = -1");
        rd_param_double(&p[(*np)++], -RD_DBL_MAX);
    } else {
        strcat(out, maxex ? " AND s < ?" : " AND s <= ?");
        rd_param_double(&p[(*np)++], max);
        if (!maxex && max == RD_DBL_MAX) strcat(out, " AND inf <= 0");
    }
    return 1;
}

/* A sorted set's members with their scores, in order or reversed: those
 * cond keeps (its count parameters after the key's), from offset, at
 * most limit (-1: all). */
static db_status_t rd_zselect(rd_ctx_t *x, const rd_arg_t *key, const char *cond, const rd_param_t *cp, size_t count,
                              int reverse, long offset, long limit, rd_list_t *out)
{
    char sql[512];
    rd_param_t p[8];
    db_status_t status;
    size_t i, n;
    rd_param_key(&p[0], key);
    for (n = 1, i = 0; i < count; i++) p[n++] = cp[i];
    rd_sql(sql, "SELECT m, s, inf FROM @ WHERE k = ?", x->db, RK_ZSET);
    strcat(sql, cond);
    strcat(sql, reverse ? " ORDER BY s DESC, inf DESC, m DESC" : " ORDER BY s, inf, m");
    if (limit >= 0 || offset > 0) {
        strcat(sql, " LIMIT ? OFFSET ?");
        rd_param_long(&p[n++], limit >= 0 && limit < RD_ROWS ? limit : RD_ROWS);
        rd_param_long(&p[n++], offset > 0 && offset < RD_ROWS ? offset : offset > 0 ? RD_ROWS : 0);
    }
    rd_list_init(out, 1, 1, 0);
    status = rd_run(x->s, x->c, sql, p, n, rd_list_row, out, NULL);
    if (status == DB_OK && (out->failed || out->data.failed)) status = DB_NOMEM;
    return status;
}

/* A sorted set's members in order (scores, then members), reversed. */
static db_status_t rd_zmembers(rd_ctx_t *x, const rd_arg_t *key, int reverse, rd_list_t *out)
{
    return rd_zselect(x, key, "", NULL, 0, reverse, 0, -1, out);
}

/* Members (with scores) as a range's reply. */
static void rd_zreply(client_t *c, const rd_list_t *l, const size_t *pick, size_t count, int scores)
{
    size_t i, n;
    if (scores && c->redis_proto != 3) rd_array(c, count * 2);
    else rd_array(c, count);
    for (i = 0; i < count; i++) {
        const char *m;
        size_t at;
        at = pick ? pick[i] : i;
        m = rd_item(l, at, 0, &n);
        if (scores && c->redis_proto == 3) rd_array(c, 2);
        rd_bulk(c, m, n);
        if (scores) rd_double(c, l->score[at]);
    }
}

/* A rank range's members: start and stop as ZRANGE reads them (from the
 * end when negative, the set's size counted only then). */
static db_status_t rd_zrank_range(rd_ctx_t *x, const rd_arg_t *key, long start, long stop, int reverse,
                                  rd_list_t *out)
{
    long size, from, to;
    db_status_t status;
    rd_list_init(out, 1, 1, 0);
    size = LONG_MAX / 4;
    if (start < 0 || stop < 0) {
        status = rd_size(x->s, x->c, x->db, key, RK_ZSET, &size);
        if (status != DB_OK) return status;
    }
    if (!rd_range(start, stop, size, &from, &to)) return DB_OK;
    return rd_zselect(x, key, "", NULL, 0, reverse, from, to - from + 1, out);
}

/* A sorted set written whole to dst (a key there of any kind replaced;
 * none for no members): its size answered. */
static db_status_t rd_zstore(rd_ctx_t *x, const rd_arg_t *dst, const rd_list_t *l, const size_t *pick, size_t count)
{
    rd_key_t k;
    db_status_t status;
    char sql[256];
    rd_param_t p[4];
    size_t i, n;
    status = rd_lookup(x->s, x->c, x->db, dst, &k);
    rd_key_free(&k);
    if (status == DB_OK && k.kind) status = rd_remove(x->s, x->c, x->db, dst, k.kind);
    if (status == DB_OK && count) status = rd_ensure(x->s, x->c, x->db, RK_ZSET);
    if (status == DB_OK && count) status = rd_mark(x->s, x->c, x->db, dst, RK_ZSET);
    rd_sql(sql, "INSERT INTO @ (k, m, s, inf) VALUES (?, ?, ?, ?)", x->db, RK_ZSET);
    for (i = 0; status == DB_OK && i < count; i++) {
        const char *m;
        size_t at;
        at = pick ? pick[i] : i;
        m = rd_item(l, at, 0, &n);
        rd_param_key(&p[0], dst);
        rd_param_blob(&p[1], m, n);
        rd_param_score(&p[2], &p[3], l->score[at]);
        status = rd_run(x->s, x->c, sql, p, 4, NULL, NULL, NULL);
    }
    if (status == DB_OK && count) status = rd_counted(x->s, x->c, x->db, dst, (long)count);
    rd_note(x->s, x->db, dst);
    if (status == DB_OK) rd_int(x->c, (long)count);
    return status;
}

/* ZRANGE and its older kinds, and ZRANGESTORE (store set: the members
 * written to argv[1], their count answered). */
static db_status_t rd_zrange(rd_ctx_t *x)
{
    rd_key_t k;
    rd_list_t l;
    db_status_t status;
    const rd_arg_t *lo, *hi, *key;
    size_t i, count, *pick, opt, first;
    long offset, limit;
    int by_score, by_lex, reverse, scores, found, limited, store;
    store = rd_is(&x->argv[0], "ZRANGESTORE");
    first = store ? 2 : 1;
    key = &x->argv[first];
    by_score = rd_is(&x->argv[0], "ZRANGEBYSCORE") || rd_is(&x->argv[0], "ZREVRANGEBYSCORE");
    by_lex = rd_is(&x->argv[0], "ZRANGEBYLEX") || rd_is(&x->argv[0], "ZREVRANGEBYLEX");
    reverse = rd_is(&x->argv[0], "ZREVRANGE") || rd_is(&x->argv[0], "ZREVRANGEBYSCORE") ||
              rd_is(&x->argv[0], "ZREVRANGEBYLEX");
    scores = limited = 0;
    offset = 0;
    limit = -1;
    lo = &x->argv[first + 1];
    hi = &x->argv[first + 2];
    for (opt = first + 3; opt < x->argc; opt++) {
        const rd_arg_t *a;
        int modern;
        a = &x->argv[opt];
        modern = rd_is(&x->argv[0], "ZRANGE") || store;
        if (rd_is(a, "WITHSCORES") && !by_lex && !store) scores = 1;
        else if (rd_is(a, "BYSCORE") && modern) by_score = 1;
        else if (rd_is(a, "BYLEX") && modern) by_lex = 1;
        else if (rd_is(a, "REV") && modern) reverse = 1;
        else if (rd_is(a, "LIMIT") && opt + 2 < x->argc && !rd_is(&x->argv[0], "ZREVRANGE")) {
            if (!rd_arg_long(x->c, &x->argv[opt + 1], &offset) || !rd_arg_long(x->c, &x->argv[opt + 2], &limit))
                return DB_OK;
            limited = 1;
            opt += 2;
        } else {
            rd_error(x->c, "ERR syntax error");
            return DB_OK;
        }
    }
    if (by_score && by_lex) {
        rd_error(x->c, "ERR syntax error");
        return DB_OK;
    }
    if (limited && !by_score && !by_lex) {
        rd_error(x->c, "ERR syntax error, LIMIT is only supported in combination with either BYSCORE or BYLEX");
        return DB_OK;
    }
    if (by_lex && scores) {
        rd_error(x->c, "ERR syntax error, WITHSCORES not supported in combination with BYLEX");
        return DB_OK;
    }
    /* REV and the ZREV* kinds take the bounds high first. */
    if (reverse && (by_score || by_lex)) {
        const rd_arg_t *t;
        t = lo;
        lo = hi;
        hi = t;
    }
    {
        double smin, smax;
        int emin, emax, kmin, kmax, xmin, xmax;
        long start, stop;
        smin = smax = 0;
        emin = emax = kmin = kmax = xmin = xmax = 0;
        start = stop = 0;
        if (by_score && (!rd_score_bound(lo, &smin, &emin) || !rd_score_bound(hi, &smax, &emax))) {
            rd_error(x->c, "ERR min or max is not a float");
            return DB_OK;
        }
        if (by_lex && (!rd_lex_bound(lo, &kmin, &xmin) || !rd_lex_bound(hi, &kmax, &xmax))) {
            rd_error(x->c, "ERR min or max not valid string range item");
            return DB_OK;
        }
        if (!by_score && !by_lex && (!rd_arg_long(x->c, lo, &start) || !rd_arg_long(x->c, hi, &stop))) return DB_OK;
        found = rd_want(x, key, RK_ZSET, &k, &status);
        rd_key_free(&k);
        if (found < 0) return status;
        rd_list_init(&l, 1, 1, 0);
        pick = NULL;
        count = 0;
        if (!found || (limited && offset < 0)) {
            /* Nothing to read. */
        } else if (!by_score && !by_lex) {
            status = rd_zrank_range(x, key, start, stop, reverse, &l);
            count = l.count;
        } else if (by_score) {
            char cond[160];
            rd_param_t p[2];
            size_t n;
            n = 0;
            if (rd_zspec_sql(smin, emin, smax, emax, cond, p, &n))
                status = rd_zselect(x, key, cond, p, n, reverse, offset, limited ? limit : -1, &l);
            count = l.count;
        } else {
            long skipped;
            status = rd_zmembers(x, key, reverse, &l);
            if (status == DB_OK) {
                pick = (size_t *)malloc((l.count + 1) * sizeof(size_t));
                if (!pick) status = DB_NOMEM;
            }
            for (skipped = 0, i = 0; status == DB_OK && i < l.count; i++) {
                size_t n;
                const char *m;
                m = rd_item(&l, i, 0, &n);
                if (!rd_lex_after(lo, kmin, xmin, m, n) || !rd_lex_before(hi, kmax, xmax, m, n)) continue;
                if (limited && skipped < offset) {
                    skipped++;
                    continue;
                }
                if (limited && limit >= 0 && (long)count >= limit) break;
                pick[count++] = i;
            }
        }
        if (status == DB_OK && store) status = rd_zstore(x, &x->argv[1], &l, pick, count);
        else if (status == DB_OK) rd_zreply(x->c, &l, pick, count, scores);
        free(pick);
        rd_list_free(&l);
    }
    return status;
}

static db_status_t rd_zcount(rd_ctx_t *x)
{
    rd_key_t k;
    rd_list_t l;
    db_status_t status;
    double smin, smax;
    int emin, emax, found, lex, kmin, kmax, xmin, xmax;
    size_t i, n;
    long count;
    smin = smax = 0;
    emin = emax = kmin = kmax = xmin = xmax = 0;
    lex = rd_is(&x->argv[0], "ZLEXCOUNT");
    if (!lex && (!rd_score_bound(&x->argv[2], &smin, &emin) || !rd_score_bound(&x->argv[3], &smax, &emax))) {
        rd_error(x->c, "ERR min or max is not a float");
        return DB_OK;
    }
    if (lex && (!rd_lex_bound(&x->argv[2], &kmin, &xmin) || !rd_lex_bound(&x->argv[3], &kmax, &xmax))) {
        rd_error(x->c, "ERR min or max not valid string range item");
        return DB_OK;
    }
    found = rd_want(x, &x->argv[1], RK_ZSET, &k, &status);
    rd_key_free(&k);
    if (found < 0) return status;
    count = 0;
    if (found && !lex) {
        char sql[384], cond[160];
        rd_param_t p[3];
        n = 1;
        rd_param_key(&p[0], &x->argv[1]);
        if (rd_zspec_sql(smin, emin, smax, emax, cond, p, &n)) {
            rd_sql(sql, "SELECT count(*) FROM @ WHERE k = ?", x->db, RK_ZSET);
            strcat(sql, cond);
            rd_list_init(&l, 0, 0, 1);
            status = rd_run(x->s, x->c, sql, p, n, rd_list_row, &l, NULL);
            if (status == DB_OK && l.count) count = l.index[0];
            rd_list_free(&l);
        }
    } else if (found) {
        rd_list_init(&l, 1, 1, 0);
        status = rd_zmembers(x, &x->argv[1], 0, &l);
        for (i = 0; status == DB_OK && i < l.count; i++) {
            const char *m;
            m = rd_item(&l, i, 0, &n);
            if (rd_lex_after(&x->argv[2], kmin, xmin, m, n) && rd_lex_before(&x->argv[3], kmax, xmax, m, n)) count++;
        }
        rd_list_free(&l);
    }
    if (status == DB_OK) rd_int(x->c, count);
    return status;
}

/* ZRANK and ZREVRANK: the members before this one in the order, counted. */
static db_status_t rd_zrank(rd_ctx_t *x)
{
    rd_key_t k;
    rd_list_t l;
    db_status_t status;
    double score;
    int found, reverse, scores, got;
    reverse = rd_is(&x->argv[0], "ZREVRANK");
    scores = x->argc == 4 && rd_is(&x->argv[3], "WITHSCORE");
    if (x->argc == 4 && !scores) {
        rd_error(x->c, "ERR syntax error");
        return DB_OK;
    }
    found = rd_want(x, &x->argv[1], RK_ZSET, &k, &status);
    rd_key_free(&k);
    if (found < 0) return status;
    got = 0;
    score = 0;
    if (found) status = rd_score(x, &x->argv[1], x->argv[2].p, x->argv[2].n, &score, &got);
    if (status != DB_OK) return status;
    if (!got) {
        if (scores) rd_null_array(x->c);
        else rd_null(x->c);
        return DB_OK;
    }
    {
        char sql[384];
        rd_param_t p[6];
        rd_param_key(&p[0], &x->argv[1]);
        rd_param_score(&p[1], &p[3], score);
        p[2] = p[1];
        p[4] = p[3];
        rd_param_key(&p[5], &x->argv[2]);
        rd_sql(sql, reverse ? "SELECT count(*) FROM @ WHERE k = ? AND s >= ? AND (s > ? OR inf > ? OR (inf = ? AND "
               "m > ?))" : "SELECT count(*) FROM @ WHERE k = ? AND s <= ? AND (s < ? OR inf < ? OR (inf = ? AND "
               "m < ?))", x->db, RK_ZSET);
        rd_list_init(&l, 0, 0, 1);
        status = rd_run(x->s, x->c, sql, p, 6, rd_list_row, &l, NULL);
        if (status == DB_OK) {
            long rank;
            rank = l.count ? l.index[0] : 0;
            if (scores) {
                rd_array(x->c, 2);
                rd_int(x->c, rank);
                rd_double(x->c, score);
            } else rd_int(x->c, rank);
        }
        rd_list_free(&l);
    }
    return status;
}

/* Up to count members off a sorted set's low (or high) end, removed,
 * into out (scored). */
static db_status_t rd_zpop_some(rd_ctx_t *x, const rd_arg_t *key, long count, int max, rd_list_t *out)
{
    char sql[256];
    rd_param_t p[2];
    db_status_t status;
    size_t i, n;
    status = rd_zselect(x, key, "", NULL, 0, max, 0, count, out);
    rd_sql(sql, "DELETE FROM @ WHERE k = ? AND m = ?", x->db, RK_ZSET);
    for (i = 0; status == DB_OK && i < out->count; i++) {
        const char *m;
        m = rd_item(out, i, 0, &n);
        rd_param_key(&p[0], key);
        rd_param_blob(&p[1], m, n);
        status = rd_run(x->s, x->c, sql, p, 2, NULL, NULL, NULL);
    }
    if (status == DB_OK && out->count) status = rd_counted(x->s, x->c, x->db, key, -(long)out->count);
    return status;
}

static db_status_t rd_zpop(rd_ctx_t *x)
{
    rd_key_t k;
    rd_list_t l;
    db_status_t status;
    long count;
    size_t i, n;
    int found, max, counted;
    max = rd_is(&x->argv[0], "ZPOPMAX");
    counted = x->argc == 3;
    count = 1;
    if (counted && (!rd_long(x->argv[2].p, x->argv[2].n, &count) || count < 0)) {
        rd_error(x->c, "ERR value is out of range, must be positive");
        return DB_OK;
    }
    found = rd_want(x, &x->argv[1], RK_ZSET, &k, &status);
    rd_key_free(&k);
    if (found < 0) return status;
    rd_list_init(&l, 1, 1, 0);
    if (found && count) status = rd_zpop_some(x, &x->argv[1], count, max, &l);
    if (status == DB_OK) {
        if (counted && x->c->redis_proto == 3) rd_array(x->c, l.count);
        else rd_array(x->c, l.count * 2);
        for (i = 0; i < l.count; i++) {
            const char *m;
            m = rd_item(&l, i, 0, &n);
            if (counted && x->c->redis_proto == 3) rd_array(x->c, 2);
            rd_bulk(x->c, m, n);
            rd_double(x->c, l.score[i]);
        }
    }
    rd_list_free(&l);
    return status;
}

/* ---- sorted-set algebra ------------------------------------------------------------------------- */

/* A sorted set's members with their scores, in member order. */
static db_status_t rd_zby_member(rd_ctx_t *x, const rd_arg_t *key, rd_list_t *out)
{
    char sql[256];
    rd_param_t p;
    db_status_t status;
    rd_param_key(&p, key);
    rd_sql(sql, "SELECT m, s, inf FROM @ WHERE k = ? ORDER BY m", x->db, RK_ZSET);
    rd_list_init(out, 1, 1, 0);
    status = rd_run(x->s, x->c, sql, &p, 1, rd_list_row, out, NULL);
    if (status == DB_OK && (out->failed || out->data.failed)) status = DB_NOMEM;
    return status;
}

/* The indexes 0..count-1 ordered by key, stably (a merge sort): NULL out
 * of memory. */
static size_t *rd_order_by(const double *key, size_t count)
{
    size_t *at, *tmp, *swap, width, lo, mid, hi, a, b, k;
    at = (size_t *)malloc((count + 1) * sizeof(size_t));
    tmp = (size_t *)malloc((count + 1) * sizeof(size_t));
    if (!at || !tmp) {
        free(at);
        free(tmp);
        return NULL;
    }
    for (k = 0; k < count; k++) at[k] = k;
    for (width = 1; width < count; width *= 2) {
        for (lo = 0; lo < count; lo += 2 * width) {
            mid = count - lo > width ? lo + width : count;
            hi = count - mid > width ? mid + width : count;
            a = lo;
            b = mid;
            k = lo;
            while (a < mid && b < hi) tmp[k++] = key[at[b]] < key[at[a]] ? at[b++] : at[a++];
            while (a < mid) tmp[k++] = at[a++];
            while (b < hi) tmp[k++] = at[b++];
        }
        swap = at;
        at = tmp;
        tmp = swap;
    }
    free(tmp);
    return at;
}

/* Two scores combined as ZUNION and ZINTER's AGGREGATE does: 's' summed
 * (inf and -inf give 0), 'n' the smaller, 'x' the larger; b a NaN leaves
 * a as it is for the last two. */
static double rd_zcombine(double a, double b, int how)
{
    double r;
    if (how == 'n') return b < a ? b : a;
    if (how == 'x') return b > a ? b : a;
    r = a + b;
    return r != r ? 0.0 : r;
}

/* acc (scored, in member order) merged with in (in member order too):
 * 'u' keeps the members of either, 'i' those of both, 'd' acc's that in
 * lacks. A member of in counts weight times its score (1 in a set), a
 * NaN made 0 when nan0; a member of both gets the two combined. 0 out of
 * memory. */
static int rd_zmerge(rd_list_t *acc, const rd_list_t *in, double weight, int op, int how, int nan0)
{
    rd_list_t out;
    size_t a, b, n, m;
    rd_list_init(&out, 1, 1, 0);
    a = b = n = m = 0;
    while (a < acc->count || b < in->count) {
        const char *pa, *pb;
        double v;
        int r;
        pa = a < acc->count ? rd_item(acc, a, 0, &n) : NULL;
        pb = b < in->count ? rd_item(in, b, 0, &m) : NULL;
        r = !pa ? 1 : !pb ? -1 : rd_compare(pa, n, pb, m);
        v = 0;
        if (r >= 0) {
            v = weight * (in->scored ? in->score[b] : 1.0);
            if (v != v && nan0) v = 0;
        }
        if (r < 0) {
            if (op != 'i') rd_list_row_scored(&out, pa, n, acc->score[a]);
            a++;
        } else if (r > 0) {
            if (op == 'u') rd_list_row_scored(&out, pb, m, v);
            b++;
        } else {
            if (op != 'd') rd_list_row_scored(&out, pa, n, rd_zcombine(acc->score[a], v, how));
            a++;
            b++;
        }
    }
    rd_list_free(acc);
    *acc = out;
    return !out.failed && !out.data.failed;
}

/* ZUNION, ZINTER and ZDIFF numkeys key [key ...] (ZUNION's and ZINTER's
 * WEIGHTS and AGGREGATE, WITHSCORES), their STOREs (the destination
 * first), and ZINTERCARD numkeys key [key ...] [LIMIT limit], as Redis
 * runs them: the key types checked before the options; a set's members
 * scored 1; a union or an intersection reads its inputs smallest first
 * (which decides what inf and -inf give), a weighted NaN 0 where Redis
 * makes it so; an intersection stops at its first empty input. */
static db_status_t rd_zalgebra(rd_ctx_t *x)
{
    rd_list_t *in, acc;
    double *weight, *size;
    size_t from, keys, i, j, *order, *pick;
    db_status_t status;
    long numkeys, limit;
    int op, how, store, card, scores, *kind, missing;
    char name[24], text[96];
    for (i = 0; i < x->argv[0].n && i + 1 < sizeof(name); i++) name[i] = (char)tolower((unsigned char)x->argv[0].p[i]);
    name[i] = '\0';
    store = name[i - 1] == 'e';
    card = !strcmp(name, "zintercard");
    op = name[1];
    from = store ? 2 : 1;
    if (!rd_long(x->argv[from].p, x->argv[from].n, &numkeys)) {
        rd_error(x->c, "ERR value is not an integer or out of range");
        return DB_OK;
    }
    if (numkeys < 1) {
        sprintf(text, "ERR at least 1 input key is needed for '%s' command", name);
        rd_error(x->c, text);
        return DB_OK;
    }
    if ((unsigned long)numkeys > x->argc - from - 1) {
        rd_error(x->c, "ERR syntax error");
        return DB_OK;
    }
    keys = (size_t)numkeys;
    in = (rd_list_t *)calloc(keys, sizeof(rd_list_t));
    weight = (double *)malloc(keys * sizeof(double));
    size = (double *)malloc(keys * sizeof(double));
    kind = (int *)malloc(keys * sizeof(int));
    order = pick = NULL;
    rd_list_init(&acc, 1, 1, 0);
    status = in && weight && size && kind ? DB_OK : DB_NOMEM;
    for (missing = 0, i = 0; status == DB_OK && i < keys; i++) {
        rd_key_t k;
        rd_list_init(&in[i], 1, 1, 0);
        weight[i] = 1;
        status = rd_lookup(x->s, x->c, x->db, &x->argv[from + 1 + i], &k);
        rd_key_free(&k);
        kind[i] = k.kind;
        if (!k.kind) missing = 1;
        if (status == DB_OK && k.kind && k.kind != RK_SET && k.kind != RK_ZSET) {
            rd_error(x->c, rd_wrongtype);
            goto done;
        }
    }
    how = 's';
    limit = 0;
    scores = 0;
    for (j = from + 1 + keys; status == DB_OK && j < x->argc;) {
        size_t left;
        left = x->argc - j;
        if (op != 'd' && !card && left > keys && rd_is(&x->argv[j], "WEIGHTS")) {
            for (i = 0; i < keys; i++)
                if (!rd_parse_double(x->argv[j + 1 + i].p, x->argv[j + 1 + i].n, &weight[i], 1)) {
                    rd_error(x->c, "ERR weight value is not a float");
                    goto done;
                }
            j += keys + 1;
        } else if (op != 'd' && !card && left >= 2 && rd_is(&x->argv[j], "AGGREGATE")) {
            how = rd_is(&x->argv[j + 1], "SUM") ? 's' : rd_is(&x->argv[j + 1], "MIN") ? 'n' :
                  rd_is(&x->argv[j + 1], "MAX") ? 'x' : 0;
            if (!how) {
                rd_error(x->c, "ERR syntax error");
                goto done;
            }
            j += 2;
        } else if (!store && !card && rd_is(&x->argv[j], "WITHSCORES")) {
            scores = 1;
            j++;
        } else if (card && left >= 2 && rd_is(&x->argv[j], "LIMIT")) {
            if (!rd_long(x->argv[j + 1].p, x->argv[j + 1].n, &limit) || limit < 0) {
                rd_error(x->c, "ERR LIMIT can't be negative");
                goto done;
            }
            j += 2;
        } else {
            rd_error(x->c, "ERR syntax error");
            goto done;
        }
    }
    /* An intersection with a key missing is empty, as a difference from a
     * missing key is: nothing read for them. */
    if (status == DB_OK && !((op == 'i' && missing) || (op == 'd' && !kind[0])))
        for (i = 0; status == DB_OK && i < keys; i++) {
            if (kind[i] == RK_SET) status = rd_members(x, &x->argv[from + 1 + i], &in[i]);
            else if (kind[i] == RK_ZSET) status = rd_zby_member(x, &x->argv[from + 1 + i], &in[i]);
            size[i] = op == 'd' ? 0 : (double)in[i].count;
        }
    if (status == DB_OK && !((op == 'i' && missing) || (op == 'd' && !kind[0]))) {
        order = rd_order_by(size, keys);
        if (!order) status = DB_NOMEM;
        for (i = 0; status == DB_OK && i < keys; i++) {
            size_t at;
            at = order[i];
            if (!rd_zmerge(&acc, &in[at], weight[at], i ? op : 'u', how, op == 'u' || !i)) status = DB_NOMEM;
            if (op != 'u' && !acc.count) break;
        }
    }
    if (status != DB_OK) goto done;
    if (card) rd_int(x->c, limit && (long)acc.count > limit ? limit : (long)acc.count);
    else if (store) {
        /* A score of -0 kept as 0, as Redis's small sorted sets keep it. */
        for (i = 0; i < acc.count; i++)
            if (acc.score[i] == 0) acc.score[i] = 0;
        status = rd_zstore(x, &x->argv[1], &acc, NULL, acc.count);
    } else {
        pick = rd_order_by(acc.score, acc.count);
        if (!pick) status = DB_NOMEM;
        else rd_zreply(x->c, &acc, pick, acc.count, scores);
    }
done:
    for (i = 0; in && i < keys; i++) rd_list_free(&in[i]);
    rd_list_free(&acc);
    free(in);
    free(weight);
    free(size);
    free(kind);
    free(order);
    free(pick);
    return status;
}

#include "redisbits.inc"

/* ---- the connection and the server ------------------------------------------------------------- */

/* ZREMRANGEBYSCORE, ZREMRANGEBYRANK and ZREMRANGEBYLEX. */
static db_status_t rd_zremrange(rd_ctx_t *x)
{
    rd_key_t k;
    rd_list_t l;
    db_status_t status;
    char sql[384];
    rd_param_t p[4];
    size_t i, n, changed;
    long removed;
    int found, kind;
    double smin, smax;
    int emin, emax, kmin, kmax, xmin, xmax;
    long start, stop;
    kind = rd_is(&x->argv[0], "ZREMRANGEBYSCORE") ? 's' : rd_is(&x->argv[0], "ZREMRANGEBYRANK") ? 'r' : 'l';
    smin = smax = 0;
    emin = emax = kmin = kmax = xmin = xmax = 0;
    start = stop = 0;
    if (kind == 's' && (!rd_score_bound(&x->argv[2], &smin, &emin) || !rd_score_bound(&x->argv[3], &smax, &emax))) {
        rd_error(x->c, "ERR min or max is not a float");
        return DB_OK;
    }
    if (kind == 'l' && (!rd_lex_bound(&x->argv[2], &kmin, &xmin) || !rd_lex_bound(&x->argv[3], &kmax, &xmax))) {
        rd_error(x->c, "ERR min or max not valid string range item");
        return DB_OK;
    }
    if (kind == 'r' && (!rd_arg_long(x->c, &x->argv[2], &start) || !rd_arg_long(x->c, &x->argv[3], &stop)))
        return DB_OK;
    found = rd_want(x, &x->argv[1], RK_ZSET, &k, &status);
    rd_key_free(&k);
    if (found <= 0) {
        if (!found) rd_int(x->c, 0);
        return status;
    }
    removed = 0;
    if (kind == 's') {
        char cond[160];
        n = 1;
        rd_param_key(&p[0], &x->argv[1]);
        if (rd_zspec_sql(smin, emin, smax, emax, cond, p, &n)) {
            rd_sql(sql, "DELETE FROM @ WHERE k = ?", x->db, RK_ZSET);
            strcat(sql, cond);
            status = rd_run(x->s, x->c, sql, p, n, NULL, NULL, &changed);
            removed = (long)changed;
        }
    } else {
        if (kind == 'r') status = rd_zrank_range(x, &x->argv[1], start, stop, 0, &l);
        else {
            rd_list_init(&l, 1, 1, 0);
            status = rd_zmembers(x, &x->argv[1], 0, &l);
        }
        rd_sql(sql, "DELETE FROM @ WHERE k = ? AND m = ?", x->db, RK_ZSET);
        for (i = 0; status == DB_OK && i < l.count; i++) {
            const char *m;
            m = rd_item(&l, i, 0, &n);
            if (kind == 'l' && (!rd_lex_after(&x->argv[2], kmin, xmin, m, n) ||
                                !rd_lex_before(&x->argv[3], kmax, xmax, m, n))) continue;
            rd_param_key(&p[0], &x->argv[1]);
            rd_param_blob(&p[1], m, n);
            status = rd_run(x->s, x->c, sql, p, 2, NULL, NULL, &changed);
            removed += (long)changed;
        }
        rd_list_free(&l);
    }
    if (status == DB_OK && removed) status = rd_counted(x->s, x->c, x->db, &x->argv[1], -removed);
    if (status == DB_OK) rd_int(x->c, removed);
    return status;
}

/* ZSCAN: every member and its score, in one pass (cursor 0 back). */
static db_status_t rd_zscan(rd_ctx_t *x)
{
    rd_key_t k;
    rd_list_t l;
    const rd_arg_t *match;
    db_status_t status;
    long count, cursor;
    size_t i, n, shown;
    int found, kind;
    if (!rd_long(x->argv[2].p, x->argv[2].n, &cursor) || cursor < 0) {
        rd_error(x->c, "ERR invalid cursor");
        return DB_OK;
    }
    if (!rd_scan_options(x, 3, &match, &count, &kind, 0)) return DB_OK;
    found = rd_want(x, &x->argv[1], RK_ZSET, &k, &status);
    rd_key_free(&k);
    if (found < 0) return status;
    rd_list_init(&l, 1, 1, 0);
    if (found && !cursor) status = rd_zmembers(x, &x->argv[1], 0, &l);
    if (status == DB_OK) {
        for (shown = 0, i = 0; i < l.count; i++) {
            const char *m;
            m = rd_item(&l, i, 0, &n);
            if (!match || rd_match(match->p, match->n, m, n, 0)) shown++;
        }
        rd_array(x->c, 2);
        rd_bulk_text(x->c, "0");
        rd_array(x->c, shown * 2);
        for (i = 0; i < l.count; i++) {
            const char *m;
            char text[64];
            m = rd_item(&l, i, 0, &n);
            if (match && !rd_match(match->p, match->n, m, n, 0)) continue;
            rd_bulk(x->c, m, n);
            n = rd_double_text(l.score[i], text);
            rd_bulk(x->c, text, n);
        }
    }
    rd_list_free(&l);
    return status;
}

/* ZRANDMEMBER key [count [WITHSCORES]]: as SRANDMEMBER picks, with the
 * scores after. */
static db_status_t rd_zrandmember(rd_ctx_t *x)
{
    rd_key_t k;
    rd_list_t l;
    db_status_t status;
    long count;
    size_t i, n, take, *order;
    int found, counted, scores;
    counted = x->argc >= 3;
    scores = x->argc == 4 && rd_is(&x->argv[3], "WITHSCORES");
    if (x->argc > 4 || (x->argc == 4 && !scores)) {
        rd_error(x->c, "ERR syntax error");
        return DB_OK;
    }
    count = 1;
    if (counted && !rd_arg_long(x->c, &x->argv[2], &count)) return DB_OK;
    if (counted && (count < -LONG_MAX / 2 || (scores && count < -LONG_MAX / 4))) {
        rd_error(x->c, "ERR value is out of range");
        return DB_OK;
    }
    found = rd_want(x, &x->argv[1], RK_ZSET, &k, &status);
    rd_key_free(&k);
    if (found < 0) return status;
    rd_list_init(&l, 1, 1, 0);
    if (found && count) status = rd_zmembers(x, &x->argv[1], 0, &l);
    if (status != DB_OK) {
        rd_list_free(&l);
        return status;
    }
    if (!counted) {
        if (!l.count) rd_null(x->c);
        else {
            const char *m;
            m = rd_item(&l, (size_t)rand() % l.count, 0, &n);
            rd_bulk(x->c, m, n);
        }
        rd_list_free(&l);
        return DB_OK;
    }
    take = count < 0 ? (l.count ? (size_t)-count : 0) : (size_t)count < l.count ? (size_t)count : l.count;
    order = (size_t *)malloc((l.count + 1) * sizeof(size_t));
    if (!order) {
        rd_list_free(&l);
        return DB_NOMEM;
    }
    for (i = 0; i < l.count; i++) order[i] = i;
    for (i = 0; count > 0 && i < take; i++) {
        size_t j, t;
        j = i + (size_t)rand() % (l.count - i);
        t = order[i];
        order[i] = order[j];
        order[j] = t;
    }
    if (scores && x->c->redis_proto != 3) rd_array(x->c, take * 2);
    else rd_array(x->c, take);
    for (i = 0; i < take; i++) {
        size_t at;
        const char *m;
        at = count < 0 ? (size_t)rand() % l.count : order[i];
        m = rd_item(&l, at, 0, &n);
        if (scores && x->c->redis_proto == 3) rd_array(x->c, 2);
        rd_bulk(x->c, m, n);
        if (scores) rd_double(x->c, l.score[at]);
    }
    free(order);
    rd_list_free(&l);
    return DB_OK;
}

/* ---- publish and subscribe ------------------------------------------------------------------------ */

/* A channel or pattern a connection subscribed to. */
typedef struct rd_name {
    char *p;
    size_t n;
} rd_name_t;

static void rd_push_of(client_t *c, size_t n)
{
    rd_count(c, c->redis_proto == 3 ? '>' : '*', (long)n);
}

static size_t rd_subscriptions(const client_t *c)
{
    return c->redis_channel_count + c->redis_pattern_count;
}

/* The name's place in the list, or count when it is not there. */
static size_t rd_name_find(const rd_name_t *list, size_t count, const char *p, size_t n)
{
    size_t i;
    for (i = 0; i < count; i++)
        if (list[i].n == n && !memcmp(list[i].p, p, n)) break;
    return i;
}

/* name added: 1, or 0 when it was there; -1 out of memory. */
static int rd_name_add(rd_name_t **list, size_t *count, const char *p, size_t n)
{
    rd_name_t *grown;
    char *copy;
    if (rd_name_find(*list, *count, p, n) < *count) return 0;
    grown = (rd_name_t *)realloc(*list, (*count + 1) * sizeof(rd_name_t));
    if (!grown) return -1;
    *list = grown;
    copy = (char *)malloc(n + 1);
    if (!copy) return -1;
    memcpy(copy, p, n);
    copy[n] = '\0';
    grown[*count].p = copy;
    grown[*count].n = n;
    (*count)++;
    return 1;
}

static void rd_name_remove(rd_name_t *list, size_t *count, size_t at)
{
    free(list[at].p);
    list[at] = list[--*count];
}

static void rd_names_free(rd_name_t **list, size_t *count)
{
    while (*count) rd_name_remove(*list, count, *count - 1);
    free(*list);
    *list = NULL;
}

/* SUBSCRIBE and PSUBSCRIBE. */
static db_status_t rd_subscribe(rd_ctx_t *x)
{
    size_t i;
    int patterns;
    patterns = rd_is(&x->argv[0], "PSUBSCRIBE");
    for (i = 1; i < x->argc; i++) {
        if (rd_name_add(patterns ? &x->c->redis_patterns : &x->c->redis_channels,
                        patterns ? &x->c->redis_pattern_count : &x->c->redis_channel_count, x->argv[i].p,
                        x->argv[i].n) < 0) return DB_NOMEM;
        rd_push_of(x->c, 3);
        rd_bulk_text(x->c, patterns ? "psubscribe" : "subscribe");
        rd_bulk(x->c, x->argv[i].p, x->argv[i].n);
        rd_int(x->c, (long)rd_subscriptions(x->c));
    }
    return DB_OK;
}

/* UNSUBSCRIBE and PUNSUBSCRIBE: the names given, or every one. */
static db_status_t rd_unsubscribe(rd_ctx_t *x)
{
    rd_name_t *list;
    size_t *count, i, at;
    int patterns;
    const char *word;
    patterns = rd_is(&x->argv[0], "PUNSUBSCRIBE");
    word = patterns ? "punsubscribe" : "unsubscribe";
    list = patterns ? x->c->redis_patterns : x->c->redis_channels;
    count = patterns ? &x->c->redis_pattern_count : &x->c->redis_channel_count;
    if (x->argc == 1) {
        if (!*count) {
            rd_push_of(x->c, 3);
            rd_bulk_text(x->c, word);
            rd_null(x->c);
            rd_int(x->c, (long)rd_subscriptions(x->c));
        }
        while (*count) {
            rd_push_of(x->c, 3);
            rd_bulk_text(x->c, word);
            rd_bulk(x->c, list[0].p, list[0].n);
            rd_name_remove(list, count, 0);
            rd_int(x->c, (long)rd_subscriptions(x->c));
        }
        return DB_OK;
    }
    for (i = 1; i < x->argc; i++) {
        at = rd_name_find(list, *count, x->argv[i].p, x->argv[i].n);
        if (at < *count) rd_name_remove(list, count, at);
        rd_push_of(x->c, 3);
        rd_bulk_text(x->c, word);
        rd_bulk(x->c, x->argv[i].p, x->argv[i].n);
        rd_int(x->c, (long)rd_subscriptions(x->c));
    }
    return DB_OK;
}

/* A message to every Redis connection subscribed to channel, by name or
 * pattern (NOTIFY's too): how many subscriptions got it. */
static long redis_deliver(server_t *s, const char *channel, size_t cn, const char *message, size_t mn)
{
    client_t *t;
    long receivers;
    size_t k;
    receivers = 0;
    for (t = s->clients; t; t = t->next) {
        long before;
        if (!t->redis || t->closing || !rd_subscriptions(t)) continue;
        before = receivers;
        if (rd_name_find(t->redis_channels, t->redis_channel_count, channel, cn) < t->redis_channel_count) {
            rd_push_of(t, 3);
            rd_bulk_text(t, "message");
            rd_bulk(t, channel, cn);
            rd_bulk(t, message, mn);
            receivers++;
        }
        for (k = 0; k < t->redis_pattern_count; k++)
            if (rd_match(t->redis_patterns[k].p, t->redis_patterns[k].n, channel, cn, 0)) {
                rd_push_of(t, 4);
                rd_bulk_text(t, "pmessage");
                rd_bulk(t, t->redis_patterns[k].p, t->redis_patterns[k].n);
                rd_bulk(t, channel, cn);
                rd_bulk(t, message, mn);
                receivers++;
            }
        if (receivers != before) visit_client(s, t);
    }
    return receivers;
}

/* PUBLISH's message to Redis's subscribers, and to the PostgreSQL
 * connections that LISTEN to the channel (a name of 63 bytes or fewer;
 * the payload up to a NUL): how many got it. */
static long redis_publish(server_t *s, int from_pid, const char *channel, size_t cn, const char *message, size_t mn)
{
    client_t *t;
    long receivers;
    size_t k, text;
    receivers = redis_deliver(s, channel, cn, message, mn);
    if (cn >= 64 || memchr(channel, '\0', cn)) return receivers;
    text = memchr(message, '\0', mn) ? (size_t)((const char *)memchr(message, '\0', mn) - message) : mn;
    for (t = s->clients; t; t = t->next) {
        if (t->redis || t->cql || t->mongo || t->closing) continue;
        for (k = 0; k < t->channel_count; k++)
            if (strlen(t->channels[k]) == cn && !memcmp(t->channels[k], channel, cn)) {
                size_t at;
                at = begin(&t->held, 'A');
                put_int32(&t->held, from_pid);
                put_bytes(&t->held, channel, cn);
                put_byte(&t->held, 0);
                put_bytes(&t->held, message, text);
                put_byte(&t->held, 0);
                finish(&t->held, at);
                receivers++;
                visit_client(s, t);
                break;
            }
    }
    return receivers;
}

static db_status_t rd_publish(rd_ctx_t *x)
{
    rd_int(x->c, redis_publish(x->s, x->c->pid, x->argv[1].p, x->argv[1].n, x->argv[2].p, x->argv[2].n));
    return DB_OK;
}

/* PUBSUB CHANNELS [pattern] | NUMSUB [channel ...] | NUMPAT. */
static db_status_t rd_pubsub(rd_ctx_t *x)
{
    client_t *t;
    size_t i, k, count;
    if (rd_is(&x->argv[1], "CHANNELS") && x->argc <= 3) {
        size_t pass;
        /* Each channel once: the first connection that has it names it. */
        for (pass = 0; pass < 2; pass++) {
            count = 0;
            for (t = x->s->clients; t; t = t->next)
                for (k = 0; t->redis && k < t->redis_channel_count; k++) {
                    client_t *u;
                    const rd_name_t *name;
                    name = &t->redis_channels[k];
                    for (u = x->s->clients; u != t; u = u->next)
                        if (u->redis && rd_name_find(u->redis_channels, u->redis_channel_count, name->p, name->n) <
                            u->redis_channel_count) break;
                    if (u != t) continue;
                    if (x->argc == 3 && !rd_match(x->argv[2].p, x->argv[2].n, name->p, name->n, 0)) continue;
                    if (pass) rd_bulk(x->c, name->p, name->n);
                    count++;
                }
            if (!pass) rd_array(x->c, count);
        }
        return DB_OK;
    }
    if (rd_is(&x->argv[1], "NUMSUB")) {
        rd_map(x->c, x->argc - 2);
        for (i = 2; i < x->argc; i++) {
            for (count = 0, t = x->s->clients; t; t = t->next)
                if (t->redis && rd_name_find(t->redis_channels, t->redis_channel_count, x->argv[i].p, x->argv[i].n) <
                    t->redis_channel_count) count++;
            rd_bulk(x->c, x->argv[i].p, x->argv[i].n);
            rd_int(x->c, (long)count);
        }
        return DB_OK;
    }
    if (rd_is(&x->argv[1], "NUMPAT") && x->argc == 2) {
        for (count = 0, t = x->s->clients; t; t = t->next)
            for (k = 0; t->redis && k < t->redis_pattern_count; k++) {
                client_t *u;
                for (u = x->s->clients; u != t; u = u->next)
                    if (u->redis && rd_name_find(u->redis_patterns, u->redis_pattern_count, t->redis_patterns[k].p,
                                                 t->redis_patterns[k].n) < u->redis_pattern_count) break;
                if (u == t) count++;
            }
        rd_int(x->c, (long)count);
        return DB_OK;
    }
    {
        char message[160], name[48];
        size_t n;
        n = x->argv[1].n < 40 ? x->argv[1].n : 40;
        memcpy(name, x->argv[1].p, n);
        name[n] = '\0';
        sprintf(message, "ERR unknown subcommand '%s'. Try PUBSUB HELP.", name);
        rd_error(x->c, message);
    }
    return DB_OK;
}

/* ---- blocking pops ---------------------------------------------------------------------------- */

/* A connection blocked by BLPOP and its kinds: the versions of its keys'
 * slots when it blocked, its deadline (ms; 0: none). */
typedef struct rd_block {
    size_t count;
    double until;
    int woken;
    size_t *slots;
    unsigned long *versions;
} rd_block_t;

static void rd_unblock(server_t *s, client_t *c)
{
    if (!c->redis_block) return;
    free(c->redis_block->slots);
    free(c->redis_block->versions);
    free(c->redis_block);
    c->redis_block = NULL;
    if (s->redis_blocked) s->redis_blocked--;
    rd_commit_on(s);
}

/* timeout in seconds, as Redis reads it: 0 forever. */
static int rd_timeout(client_t *c, const rd_arg_t *a, double *seconds)
{
    if (!rd_parse_double(a->p, a->n, seconds, 0) || *seconds > 1e15) {
        rd_error(c, "ERR timeout is not a float or out of range");
        return 0;
    }
    if (*seconds < 0) {
        rd_error(c, "ERR timeout is negative");
        return 0;
    }
    return 1;
}

/* Nothing to pop: blocked until a key's slot changes or the deadline
 * passes (RD_BLOCK, the command runs again then); in MULTI, or once the
 * deadline passed, the empty reply. */
static db_status_t rd_block_on(rd_ctx_t *x, const rd_arg_t *keys, size_t count, double seconds, int array)
{
    rd_block_t *b;
    size_t i;
    b = x->c->redis_block;
    if (x->c->redis_multi || (b && b->until > 0 && rd_now_ms() >= b->until)) {
        if (array) rd_null_array(x->c);
        else rd_null(x->c);
        rd_unblock(x->s, x->c);
        return DB_OK;
    }
    if (!b) {
        b = (rd_block_t *)calloc(1, sizeof(rd_block_t));
        if (!b) return DB_NOMEM;
        b->slots = (size_t *)malloc((count + 1) * sizeof(size_t));
        b->versions = (unsigned long *)malloc((count + 1) * sizeof(unsigned long));
        if (!b->slots || !b->versions) {
            free(b->slots);
            free(b->versions);
            free(b);
            return DB_NOMEM;
        }
        b->count = count;
        b->until = seconds > 0 ? rd_now_ms() + seconds * 1000.0 : 0;
        x->c->redis_block = b;
        x->s->redis_blocked++;
        rd_commit_on(x->s);
    }
    for (i = 0; i < count; i++) {
        b->slots[i] = rd_slot(x->db, &keys[i]);
        b->versions[i] = x->s->redis_versions[b->slots[i]];
    }
    b->woken = 0;
    return RD_BLOCK;
}

/* The blocked connections whose keys changed, or whose deadline passed,
 * run their command again; *wait_ms shortened to the next deadline. */
static void redis_timers(server_t *s, int *wait_ms)
{
    client_t *c;
    double now;
    if (!s->redis_blocked) return;
    now = rd_now_ms();
    for (c = s->clients; c; c = c->next) {
        rd_block_t *b;
        size_t i;
        b = c->redis_block;
        if (!b || b->woken || c->closing) continue;
        for (i = 0; i < b->count && s->redis_versions[b->slots[i]] == b->versions[i]; i++) {}
        if (i < b->count || (b->until > 0 && now >= b->until)) {
            b->woken = 1;
            visit_client(s, c);
            s->woken = 1;
        } else if (b->until > 0 && b->until - now < (double)*wait_ms)
            *wait_ms = (int)(b->until - now) + 1;
    }
}

/* BLPOP and BRPOP key [key ...] timeout. */
static db_status_t rd_blpop(rd_ctx_t *x)
{
    double seconds;
    size_t i;
    db_status_t status;
    int tail;
    tail = rd_is(&x->argv[0], "BRPOP");
    if (!rd_timeout(x->c, &x->argv[x->argc - 1], &seconds)) return DB_OK;
    for (i = 1; i + 1 < x->argc; i++) {
        rd_key_t k;
        rd_list_t l;
        int found;
        found = rd_want(x, &x->argv[i], RK_LIST, &k, &status);
        rd_key_free(&k);
        if (found < 0) {
            rd_unblock(x->s, x->c);
            return status;
        }
        if (!found) continue;
        status = rd_pop_some(x, &x->argv[i], 1, tail, &l);
        if (status == DB_OK && l.count) {
            size_t n;
            const char *v;
            v = rd_item(&l, 0, 0, &n);
            rd_array(x->c, 2);
            rd_bulk(x->c, x->argv[i].p, x->argv[i].n);
            rd_bulk(x->c, v, n);
        }
        rd_list_free(&l);
        if (status != DB_OK) return status;
        rd_unblock(x->s, x->c);
        return DB_OK;
    }
    return rd_block_on(x, &x->argv[1], x->argc - 2, seconds, 1);
}

/* BZPOPMIN and BZPOPMAX key [key ...] timeout. */
static db_status_t rd_bzpop(rd_ctx_t *x)
{
    double seconds;
    size_t i, n;
    db_status_t status;
    int max;
    max = rd_is(&x->argv[0], "BZPOPMAX");
    if (!rd_timeout(x->c, &x->argv[x->argc - 1], &seconds)) return DB_OK;
    for (i = 1; i + 1 < x->argc; i++) {
        rd_key_t k;
        rd_list_t l;
        int found;
        found = rd_want(x, &x->argv[i], RK_ZSET, &k, &status);
        rd_key_free(&k);
        if (found < 0) {
            rd_unblock(x->s, x->c);
            return status;
        }
        if (!found) continue;
        status = rd_zpop_some(x, &x->argv[i], 1, max, &l);
        if (status == DB_OK && l.count) {
            const char *m;
            m = rd_item(&l, 0, 0, &n);
            rd_array(x->c, 3);
            rd_bulk(x->c, x->argv[i].p, x->argv[i].n);
            rd_bulk(x->c, m, n);
            rd_double(x->c, l.score[0]);
        }
        rd_list_free(&l);
        if (status != DB_OK) return status;
        rd_unblock(x->s, x->c);
        return DB_OK;
    }
    return rd_block_on(x, &x->argv[1], x->argc - 2, seconds, 1);
}

/* LMPOP numkeys key [key ...] LEFT|RIGHT [COUNT count], ZMPOP numkeys
 * key [key ...] MIN|MAX [COUNT count], and BLMPOP and BZMPOP (a timeout
 * before numkeys): the first of the keys that exists gives up to count
 * elements from that end, answered with its name; nothing there, a null
 * array (or a wait, for BLMPOP and BZMPOP). Redis's order of checks:
 * numkeys, the end, COUNT, the timeout. */
static db_status_t rd_mpop(rd_ctx_t *x)
{
    double seconds;
    size_t from, keys, i, j, n;
    long numkeys, count;
    int blocking, zset, end;
    db_status_t status;
    blocking = (x->argv[0].p[0] | 0x20) == 'b';
    zset = (x->argv[0].p[blocking] | 0x20) == 'z';
    from = blocking ? 2 : 1;
    if (!rd_long(x->argv[from].p, x->argv[from].n, &numkeys) || numkeys < 1) {
        rd_error(x->c, "ERR numkeys should be greater than 0");
        return DB_OK;
    }
    if ((unsigned long)numkeys >= x->argc - from - 1) {
        rd_error(x->c, "ERR syntax error");
        return DB_OK;
    }
    keys = (size_t)numkeys;
    j = from + 1 + keys;
    end = rd_is(&x->argv[j], zset ? "MIN" : "LEFT") ? 0 : rd_is(&x->argv[j], zset ? "MAX" : "RIGHT") ? 1 : -1;
    if (end < 0) {
        rd_error(x->c, "ERR syntax error");
        return DB_OK;
    }
    count = -1;
    for (j++; j < x->argc; j++) {
        if (count == -1 && j + 1 < x->argc && rd_is(&x->argv[j], "COUNT")) {
            j++;
            if (!rd_long(x->argv[j].p, x->argv[j].n, &count) || count < 1) {
                rd_error(x->c, "ERR count should be greater than 0");
                return DB_OK;
            }
        } else {
            rd_error(x->c, "ERR syntax error");
            return DB_OK;
        }
    }
    if (count == -1) count = 1;
    if (blocking && !rd_timeout(x->c, &x->argv[1], &seconds)) return DB_OK;
    for (i = 0; i < keys; i++) {
        const rd_arg_t *key;
        rd_key_t k;
        rd_list_t l;
        int found;
        key = &x->argv[from + 1 + i];
        found = rd_want(x, key, zset ? RK_ZSET : RK_LIST, &k, &status);
        rd_key_free(&k);
        if (found < 0) {
            rd_unblock(x->s, x->c);
            return status;
        }
        if (!found) continue;
        if (zset) status = rd_zpop_some(x, key, count, end, &l);
        else status = rd_pop_some(x, key, count, end, &l);
        if (status == DB_OK) {
            rd_array(x->c, 2);
            rd_bulk(x->c, key->p, key->n);
            rd_array(x->c, l.count);
            for (j = 0; j < l.count; j++) {
                const char *v;
                v = rd_item(&l, j, 0, &n);
                if (zset) rd_array(x->c, 2);
                rd_bulk(x->c, v, n);
                if (zset) rd_double(x->c, l.score[j]);
            }
        }
        rd_list_free(&l);
        if (status != DB_OK) return status;
        rd_unblock(x->s, x->c);
        return DB_OK;
    }
    if (!blocking) {
        rd_null_array(x->c);
        return DB_OK;
    }
    return rd_block_on(x, &x->argv[from + 1], keys, seconds, 1);
}

/* BLMOVE source destination LEFT|RIGHT LEFT|RIGHT timeout, and
 * BRPOPLPUSH source destination timeout: LMOVE once the source has one. */
static db_status_t rd_blmove(rd_ctx_t *x)
{
    double seconds;
    rd_key_t k;
    db_status_t status;
    int found, old;
    old = rd_is(&x->argv[0], "BRPOPLPUSH");
    if (!old && ((!rd_is(&x->argv[3], "LEFT") && !rd_is(&x->argv[3], "RIGHT")) ||
                 (!rd_is(&x->argv[4], "LEFT") && !rd_is(&x->argv[4], "RIGHT")))) {
        rd_error(x->c, "ERR syntax error");
        return DB_OK;
    }
    if (!rd_timeout(x->c, &x->argv[x->argc - 1], &seconds)) return DB_OK;
    found = rd_want(x, &x->argv[1], RK_LIST, &k, &status);
    rd_key_free(&k);
    if (found < 0) {
        rd_unblock(x->s, x->c);
        return status;
    }
    if (!found) {
        if (x->c->redis_multi) {
            rd_null(x->c);
            return DB_OK;
        }
        return rd_block_on(x, &x->argv[1], 1, seconds, 1);
    }
    rd_unblock(x->s, x->c);
    {
        rd_ctx_t y;
        rd_arg_t argv[5];
        y = *x;
        argv[0].p = "LMOVE";
        argv[0].n = 5;
        argv[1] = x->argv[1];
        argv[2] = x->argv[2];
        if (old) {
            argv[3].p = "RIGHT";
            argv[3].n = 5;
            argv[4].p = "LEFT";
            argv[4].n = 4;
        } else {
            argv[3] = x->argv[3];
            argv[4] = x->argv[4];
        }
        y.argv = argv;
        y.argc = 5;
        return rd_lmove(&y);
    }
}

static db_status_t rd_ping(rd_ctx_t *x)
{
    if (x->argc > 2) {
        rd_error(x->c, "ERR wrong number of arguments for 'ping' command");
        return DB_OK;
    }
    if (x->c->redis_proto != 3 && rd_subscriptions(x->c)) {
        /* Subscribed (RESP2): a pong as a message. */
        rd_array(x->c, 2);
        rd_bulk_text(x->c, "pong");
        rd_bulk(x->c, x->argc == 2 ? x->argv[1].p : "", x->argc == 2 ? x->argv[1].n : 0);
    } else if (x->argc == 2) rd_bulk(x->c, x->argv[1].p, x->argv[1].n);
    else rd_simple(x->c, "PONG");
    return DB_OK;
}

static db_status_t rd_echo(rd_ctx_t *x)
{
    rd_bulk(x->c, x->argv[1].p, x->argv[1].n);
    return DB_OK;
}

static db_status_t rd_quit(rd_ctx_t *x)
{
    rd_ok(x->c);
    x->c->redis_quit = 1;
    return DB_OK;
}

static db_status_t rd_select(rd_ctx_t *x)
{
    long n;
    if (!rd_long(x->argv[1].p, x->argv[1].n, &n)) {
        rd_error(x->c, "ERR value is not an integer or out of range");
        return DB_OK;
    }
    if (n < 0 || n >= RD_DATABASES) {
        rd_error(x->c, "ERR DB index is out of range");
        return DB_OK;
    }
    x->c->redis_db = (int)n;
    rd_ok(x->c);
    return DB_OK;
}

static int rd_name_ok(const rd_arg_t *a)
{
    size_t i;
    for (i = 0; i < a->n; i++)
        if (a->p[i] < '!' || a->p[i] > '~') return 0;
    return 1;
}

static void rd_set_name(client_t *c, const rd_arg_t *a)
{
    size_t n;
    n = a->n < sizeof(c->redis_name) - 1 ? a->n : sizeof(c->redis_name) - 1;
    memcpy(c->redis_name, a->p, n);
    c->redis_name[n] = '\0';
}

static db_status_t rd_hello(rd_ctx_t *x)
{
    size_t i;
    long proto;
    proto = x->c->redis_proto;
    if (x->argc >= 2 && (!rd_long(x->argv[1].p, x->argv[1].n, &proto) || proto < 2 || proto > 3)) {
        rd_error(x->c, "NOPROTO unsupported protocol version");
        return DB_OK;
    }
    for (i = 2; i < x->argc; i++) {
        if (rd_is(&x->argv[i], "AUTH") && i + 2 < x->argc) i += 2;
        else if (rd_is(&x->argv[i], "SETNAME") && i + 1 < x->argc) {
            if (!rd_name_ok(&x->argv[i + 1])) {
                rd_error(x->c, "ERR Client names cannot contain spaces, newlines or special characters.");
                return DB_OK;
            }
            rd_set_name(x->c, &x->argv[++i]);
        } else {
            char message[128];
            size_t n;
            n = x->argv[i].n < 40 ? x->argv[i].n : 40;
            strcpy(message, "ERR Syntax error in HELLO option '");
            memcpy(message + strlen(message), x->argv[i].p, n);
            message[34 + n] = '\0';
            strcat(message, "'");
            rd_error(x->c, message);
            return DB_OK;
        }
    }
    x->c->redis_proto = (int)proto;
    rd_map(x->c, 7);
    rd_bulk_text(x->c, "server");
    rd_bulk_text(x->c, "redis");
    rd_bulk_text(x->c, "version");
    rd_bulk_text(x->c, "7.2.0");
    rd_bulk_text(x->c, "proto");
    rd_int(x->c, proto);
    rd_bulk_text(x->c, "id");
    rd_int(x->c, x->c->pid);
    rd_bulk_text(x->c, "mode");
    rd_bulk_text(x->c, "standalone");
    rd_bulk_text(x->c, "role");
    rd_bulk_text(x->c, "master");
    rd_bulk_text(x->c, "modules");
    rd_array(x->c, 0);
    return DB_OK;
}

static db_status_t rd_auth(rd_ctx_t *x)
{
    if (x->argc > 3) {
        rd_error(x->c, "ERR syntax error");
        return DB_OK;
    }
    /* Trust: whatever the password. */
    rd_ok(x->c);
    return DB_OK;
}

static void rd_client_line(server_t *s, client_t *k, rd_bytes_t *b)
{
    char line[400];
    sprintf(line, "id=%ld addr=%.60s fd=%d name=%.63s age=%ld idle=%ld db=%d multi=%d resp=%d lib-name= lib-ver=\n",
            k->pid, k->addr[0] ? k->addr : "?", k->fd, k->redis_name, (long)(now_seconds() - k->backend_start),
            (long)(time(NULL) - k->active), k->redis_db, k->redis_multi ? (int)k->redis_queued : -1, k->redis_proto);
    (void)s;
    rd_bytes_add(b, line, strlen(line));
}

static db_status_t rd_client(rd_ctx_t *x)
{
    const rd_arg_t *sub;
    char message[160];
    size_t n;
    sub = &x->argv[1];
    if (rd_is(sub, "SETNAME") && x->argc == 3) {
        if (!rd_name_ok(&x->argv[2])) {
            rd_error(x->c, "ERR Client names cannot contain spaces, newlines or special characters.");
            return DB_OK;
        }
        rd_set_name(x->c, &x->argv[2]);
        rd_ok(x->c);
    } else if (rd_is(sub, "GETNAME") && x->argc == 2) {
        if (x->c->redis_name[0]) rd_bulk_text(x->c, x->c->redis_name);
        else rd_null(x->c);
    } else if (rd_is(sub, "ID") && x->argc == 2) rd_int(x->c, x->c->pid);
    else if ((rd_is(sub, "SETINFO") && x->argc == 4) || ((rd_is(sub, "NO-EVICT") || rd_is(sub, "NO-TOUCH")) &&
                                                         x->argc == 3))
        rd_ok(x->c);
    else if ((rd_is(sub, "INFO") && x->argc == 2) || (rd_is(sub, "LIST") && x->argc >= 2)) {
        rd_bytes_t b;
        client_t *k;
        memset(&b, 0, sizeof(b));
        if (rd_is(sub, "INFO")) rd_client_line(x->s, x->c, &b);
        else
            for (k = x->s->clients; k; k = k->next)
                if (k->redis && !k->closing) rd_client_line(x->s, k, &b);
        if (b.failed) {
            rd_bytes_free(&b);
            return DB_NOMEM;
        }
        rd_bulk(x->c, b.p ? b.p : "", b.n);
        rd_bytes_free(&b);
    } else {
        n = sub->n < 40 ? sub->n : 40;
        strcpy(message, "ERR unknown subcommand '");
        memcpy(message + strlen(message), sub->p, n);
        message[24 + n] = '\0';
        strcat(message, "'. Try CLIENT HELP.");
        rd_error(x->c, message);
    }
    return DB_OK;
}

static db_status_t rd_time(rd_ctx_t *x)
{
    struct timeval tv;
    char text[32];
    gettimeofday(&tv, NULL);
    rd_array(x->c, 2);
    sprintf(text, "%ld", (long)tv.tv_sec);
    rd_bulk_text(x->c, text);
    sprintf(text, "%ld", (long)tv.tv_usec);
    rd_bulk_text(x->c, text);
    return DB_OK;
}

static db_status_t rd_save(rd_ctx_t *x)
{
    /* Every commit is already in the log. */
    if (rd_is(&x->argv[0], "LASTSAVE")) rd_int(x->c, (long)time(NULL));
    else if (rd_is(&x->argv[0], "BGSAVE")) rd_simple(x->c, "Background saving started");
    else rd_ok(x->c);
    return DB_OK;
}

static db_status_t rd_config(rd_ctx_t *x)
{
    static const char *const params[][2] = {
        {"databases", "16"}, {"maxmemory", "0"}, {"maxmemory-policy", "noeviction"}, {"appendonly", "yes"},
        {"appendfsync", "always"}, {"save", ""}, {"timeout", "0"}, {"proto-max-bulk-len", "536870912"},
        {"maxclients", "10000"}, {"notify-keyspace-events", ""}, {"cluster-enabled", "no"}
    };
    static const char *const fsyncs[] = {"always", "everysec", "no"};
    const size_t fixed = sizeof(params) / sizeof(params[0]);
    size_t i, j, count;
    char port[16], sparse[24];
    if (rd_is(&x->argv[1], "GET") && x->argc >= 3) {
        sprintf(port, "%d", x->s->options.redis_port);
        sprintf(sparse, "%lu", (unsigned long)x->s->redis_hll_sparse);
        for (count = 0, i = 0; i < fixed + 2; i++) {
            const char *name;
            name = i < fixed ? params[i][0] : i == fixed ? "port" : "hll-sparse-max-bytes";
            for (j = 2; j < x->argc; j++)
                if (rd_match(x->argv[j].p, x->argv[j].n, name, strlen(name), 0)) {
                    count++;
                    break;
                }
        }
        rd_map(x->c, count);
        for (i = 0; i < fixed + 2; i++) {
            const char *name, *value;
            name = i < fixed ? params[i][0] : i == fixed ? "port" : "hll-sparse-max-bytes";
            value = i < fixed ? params[i][1] : i == fixed ? port : sparse;
            if (!strcmp(name, "appendfsync")) value = fsyncs[x->s->redis_fsync];
            for (j = 2; j < x->argc; j++)
                if (rd_match(x->argv[j].p, x->argv[j].n, name, strlen(name), 0)) {
                    rd_bulk_text(x->c, name);
                    rd_bulk_text(x->c, value);
                    break;
                }
        }
        return DB_OK;
    }
    if ((rd_is(&x->argv[1], "RESETSTAT") || rd_is(&x->argv[1], "REWRITE")) && x->argc == 2) {
        rd_ok(x->c);
        return DB_OK;
    }
    if (rd_is(&x->argv[1], "SET") && x->argc == 4 && rd_is(&x->argv[2], "APPENDFSYNC")) {
        /* The server's, for every Redis connection: a commit waits for its
         * sync (always), or returns before it (everysec, no). */
        for (i = 0; i < 3 && !rd_is(&x->argv[3], fsyncs[i]); i++) {}
        if (i == 3) {
            rd_error(x->c, "ERR CONFIG SET failed (possibly related to argument 'appendfsync') - argument(s) must be "
                     "one of the following: always, everysec, no");
            return DB_OK;
        }
        x->s->redis_fsync = (int)i;
        x->s->redis_fsync_generation++;
        rd_ok(x->c);
        return DB_OK;
    }
    if (rd_is(&x->argv[1], "SET") && x->argc == 4 && rd_is(&x->argv[2], "HLL-SPARSE-MAX-BYTES")) {
        /* The server's: how long a sparse HyperLogLog grows before it
         * turns dense. A memory value as Redis reads one: digits, then
         * b, k (1000), kb (1024), m, mb, g or gb. */
        unsigned long v, unit;
        const char *p;
        size_t n, digits;
        p = x->argv[3].p;
        n = x->argv[3].n;
        for (digits = 0; digits < n && isdigit((unsigned char)p[digits]); digits++) {}
        unit = 0;
        if (digits == n || (n - digits == 1 && (p[digits] | 0x20) == 'b')) unit = 1;
        else if (n - digits <= 2 && (n - digits == 1 || (p[digits + 1] | 0x20) == 'b')) {
            int c, binary;
            c = p[digits] | 0x20;
            binary = n - digits == 2;
            unit = c == 'k' ? (binary ? 1024UL : 1000UL) : c == 'm' ? (binary ? 1048576UL : 1000000UL) :
                   c == 'g' ? (binary ? 1073741824UL : 1000000000UL) : 0;
        }
        for (v = 0, i = 0; unit && i < digits; i++) {
            if (v > (ULONG_MAX - (unsigned long)(p[i] - '0')) / 10) unit = 0;
            else v = v * 10 + (unsigned long)(p[i] - '0');
        }
        if (!unit || !digits || v > (unsigned long)LONG_MAX / unit) {
            rd_error(x->c, "ERR CONFIG SET failed (possibly related to argument 'hll-sparse-max-bytes') - "
                     "argument must be a memory value");
            return DB_OK;
        }
        x->s->redis_hll_sparse = (size_t)(v * unit);
        rd_ok(x->c);
        return DB_OK;
    }
    if (rd_is(&x->argv[1], "SET")) {
        rd_error(x->c, "ERR CONFIG SET takes appendfsync and hll-sparse-max-bytes here: dsadb's other settings "
                 "are SQL's SET");
        return DB_OK;
    }
    rd_error(x->c, "ERR unknown subcommand or wrong number of arguments for 'config' command");
    return DB_OK;
}

typedef struct rd_command {
    const char *name;
    rd_fn_t fn;
    int arity;                     /* As Redis counts: exactly n arguments, the name one; -n at least n. */
    int flags;
} rd_command_t;

#define RF_WRITE 1
#define RF_NOQUEUE 2               /* Runs at once inside MULTI too. */
/* A write that is one statement when it can, which commits on its own:
 * the command opens a transaction (rd_begin) before it writes more. A key
 * found past its deadline may go in a commit of its own before it: the
 * key reads as missing either way. */
#define RF_SOLO 4

static db_status_t rd_info(rd_ctx_t *x);
static db_status_t rd_command_cmd(rd_ctx_t *x);
static db_status_t rd_multi(rd_ctx_t *x);
static db_status_t rd_exec(rd_ctx_t *x);
static db_status_t rd_discard(rd_ctx_t *x);
static db_status_t rd_watch(rd_ctx_t *x);
static db_status_t rd_reset(rd_ctx_t *x);

static const rd_command_t rd_commands[] = {
    {"append", rd_append, 3, RF_WRITE}, {"auth", rd_auth, -2, 0}, {"bgsave", rd_save, -1, 0},
    {"bitcount", rd_bitcount, -2, 0}, {"bitfield", rd_bitfield, -2, RF_WRITE}, {"bitfield_ro", rd_bitfield, -2, 0},
    {"bitop", rd_bitop, -4, RF_WRITE}, {"bitpos", rd_bitpos, -3, 0}, {"blmove", rd_blmove, 6, RF_WRITE},
    {"blmpop", rd_mpop, -5, RF_WRITE}, {"blpop", rd_blpop, -3, RF_WRITE}, {"brpop", rd_blpop, -3, RF_WRITE},
    {"brpoplpush", rd_blmove, 4, RF_WRITE}, {"bzmpop", rd_mpop, -5, RF_WRITE}, {"bzpopmax", rd_bzpop, -3, RF_WRITE},
    {"bzpopmin", rd_bzpop, -3, RF_WRITE}, {"client", rd_client, -2, 0}, {"command", rd_command_cmd, -1, 0},
    {"config", rd_config, -2, 0}, {"copy", rd_copy, -3, RF_WRITE}, {"dbsize", rd_dbsize, 1, 0},
    {"decr", rd_incr, 2, RF_WRITE | RF_SOLO}, {"decrby", rd_incr, 3, RF_WRITE | RF_SOLO}, {"del", rd_del, -2, RF_WRITE},
    {"discard", rd_discard, 1, RF_NOQUEUE}, {"echo", rd_echo, 2, 0}, {"exec", rd_exec, 1, RF_NOQUEUE},
    {"exists", rd_exists, -2, 0}, {"expire", rd_expire, -3, RF_WRITE}, {"expireat", rd_expire, -3, RF_WRITE},
    {"expiretime", rd_ttl, 2, 0}, {"flushall", rd_flushdb, -1, RF_WRITE}, {"flushdb", rd_flushdb, -1, RF_WRITE},
    {"get", rd_get, 2, 0}, {"getbit", rd_getbit, 3, 0}, {"getdel", rd_getdel, 2, RF_WRITE},
    {"getex", rd_getex, -2, RF_WRITE}, {"getrange", rd_getrange, 4, 0}, {"getset", rd_getset, 3, RF_WRITE},
    {"hdel", rd_hdel, -3, RF_WRITE}, {"hello", rd_hello, -1, RF_NOQUEUE}, {"hexists", rd_hexists, 3, 0},
    {"hget", rd_hget, 3, 0}, {"hgetall", rd_hgetall, 2, 0}, {"hincrby", rd_hincrby, 4, RF_WRITE},
    {"hincrbyfloat", rd_hincrby, 4, RF_WRITE}, {"hkeys", rd_hgetall, 2, 0}, {"hlen", rd_length, 2, 0},
    {"hmget", rd_hget, -3, 0}, {"hmset", rd_hset, -4, RF_WRITE}, {"hrandfield", rd_hrandfield, -2, 0},
    {"hscan", rd_hscan, -3, 0}, {"hset", rd_hset, -4, RF_WRITE}, {"hsetnx", rd_hsetnx, 4, RF_WRITE},
    {"hstrlen", rd_hexists, 3, 0}, {"hvals", rd_hgetall, 2, 0}, {"incr", rd_incr, 2, RF_WRITE | RF_SOLO},
    {"incrby", rd_incr, 3, RF_WRITE | RF_SOLO}, {"incrbyfloat", rd_incrbyfloat, 3, RF_WRITE}, {"info", rd_info, -1, 0},
    {"keys", rd_keys, 2, 0}, {"lastsave", rd_save, 1, 0}, {"lindex", rd_lindex, 3, 0},
    {"linsert", rd_linsert, 5, RF_WRITE}, {"llen", rd_length, 2, 0}, {"lmove", rd_lmove, 5, RF_WRITE},
    {"lmpop", rd_mpop, -4, RF_WRITE}, {"lpop", rd_pop, -2, RF_WRITE}, {"lpos", rd_lpos, -3, 0},
    {"lpush", rd_push, -3, RF_WRITE}, {"lpushx", rd_push, -3, RF_WRITE}, {"lrange", rd_lrange, 4, 0},
    {"lrem", rd_lrem, 4, RF_WRITE}, {"lset", rd_lset, 4, RF_WRITE}, {"ltrim", rd_ltrim, 4, RF_WRITE},
    {"mget", rd_mget, -2, 0}, {"mset", rd_mset, -3, RF_WRITE}, {"msetnx", rd_mset, -3, RF_WRITE},
    {"multi", rd_multi, 1, RF_NOQUEUE}, {"persist", rd_persist, 2, RF_WRITE}, {"pexpire", rd_expire, -3, RF_WRITE},
    {"pexpireat", rd_expire, -3, RF_WRITE}, {"pexpiretime", rd_ttl, 2, 0}, {"pfadd", rd_pfadd, -2, RF_WRITE},
    {"pfcount", rd_pfcount, -2, RF_WRITE}, {"pfdebug", rd_pfdebug, 3, RF_WRITE}, {"pfmerge", rd_pfmerge, -2, RF_WRITE},
    {"ping", rd_ping, -1, 0}, {"psetex", rd_setex, 4, RF_WRITE}, {"psubscribe", rd_subscribe, -2, 0},
    {"pttl", rd_ttl, 2, 0}, {"publish", rd_publish, 3, 0}, {"pubsub", rd_pubsub, -2, 0},
    {"punsubscribe", rd_unsubscribe, -1, 0}, {"quit", rd_quit, -1, RF_NOQUEUE}, {"randomkey", rd_randomkey, 1, 0},
    {"rename", rd_rename, 3, RF_WRITE}, {"renamenx", rd_rename, 3, RF_WRITE}, {"reset", rd_reset, 1, RF_NOQUEUE},
    {"rpop", rd_pop, -2, RF_WRITE}, {"rpoplpush", rd_lmove, 3, RF_WRITE}, {"rpush", rd_push, -3, RF_WRITE},
    {"rpushx", rd_push, -3, RF_WRITE}, {"sadd", rd_sadd, -3, RF_WRITE}, {"save", rd_save, 1, 0},
    {"scan", rd_scan, -2, 0}, {"scard", rd_length, 2, 0}, {"sdiff", rd_setop, -2, 0},
    {"sdiffstore", rd_setopstore, -3, RF_WRITE}, {"select", rd_select, 2, 0}, {"set", rd_set, -3, RF_WRITE | RF_SOLO},
    {"setbit", rd_setbit, 4, RF_WRITE}, {"setex", rd_setex, 4, RF_WRITE}, {"setnx", rd_setnx, 3, RF_WRITE},
    {"setrange", rd_setrange, 4, RF_WRITE}, {"sinter", rd_setop, -2, 0}, {"sintercard", rd_sintercard, -3, 0},
    {"sinterstore", rd_setopstore, -3, RF_WRITE}, {"sismember", rd_sismember, 3, 0}, {"smembers", rd_smembers, 2, 0},
    {"smismember", rd_sismember, -3, 0}, {"smove", rd_smove, 4, RF_WRITE}, {"spop", rd_spop, -2, RF_WRITE},
    {"srandmember", rd_spop, -2, 0}, {"srem", rd_srem, -3, RF_WRITE}, {"sscan", rd_hscan, -3, 0},
    {"strlen", rd_strlen, 2, 0}, {"subscribe", rd_subscribe, -2, 0}, {"substr", rd_getrange, 4, 0},
    {"sunion", rd_setop, -2, 0}, {"sunionstore", rd_setopstore, -3, RF_WRITE}, {"time", rd_time, 1, 0},
    {"touch", rd_exists, -2, 0}, {"ttl", rd_ttl, 2, 0}, {"type", rd_type, 2, 0}, {"unlink", rd_del, -2, RF_WRITE},
    {"unsubscribe", rd_unsubscribe, -1, 0}, {"unwatch", rd_watch, 1, RF_NOQUEUE}, {"watch", rd_watch, -2, RF_NOQUEUE},
    {"zadd", rd_zadd, -4, RF_WRITE}, {"zcard", rd_length, 2, 0}, {"zcount", rd_zcount, 4, 0},
    {"zdiff", rd_zalgebra, -3, 0}, {"zdiffstore", rd_zalgebra, -4, RF_WRITE}, {"zincrby", rd_zadd, 4, RF_WRITE},
    {"zinter", rd_zalgebra, -3, 0}, {"zintercard", rd_zalgebra, -3, 0}, {"zinterstore", rd_zalgebra, -4, RF_WRITE},
    {"zlexcount", rd_zcount, 4, 0}, {"zmpop", rd_mpop, -4, RF_WRITE}, {"zmscore", rd_zscore, -3, 0},
    {"zpopmax", rd_zpop, -2, RF_WRITE}, {"zpopmin", rd_zpop, -2, RF_WRITE}, {"zrandmember", rd_zrandmember, -2, 0},
    {"zrange", rd_zrange, -4, 0}, {"zrangebylex", rd_zrange, -4, 0}, {"zrangebyscore", rd_zrange, -4, 0},
    {"zrangestore", rd_zrange, -5, RF_WRITE}, {"zrank", rd_zrank, -3, 0}, {"zrem", rd_zrem, -3, RF_WRITE},
    {"zremrangebylex", rd_zremrange, 4, RF_WRITE}, {"zremrangebyrank", rd_zremrange, 4, RF_WRITE},
    {"zremrangebyscore", rd_zremrange, 4, RF_WRITE}, {"zrevrange", rd_zrange, -4, 0},
    {"zrevrangebylex", rd_zrange, -4, 0}, {"zrevrangebyscore", rd_zrange, -4, 0}, {"zrevrank", rd_zrank, -3, 0},
    {"zscan", rd_zscan, -3, 0}, {"zscore", rd_zscore, 3, 0}, {"zunion", rd_zalgebra, -3, 0},
    {"zunionstore", rd_zalgebra, -4, RF_WRITE}
};

#define RD_COMMANDS (sizeof(rd_commands) / sizeof(rd_commands[0]))

static const rd_command_t *rd_find(const rd_arg_t *name)
{
    size_t lo, hi;
    char lower[24];
    size_t i;
    if (name->n >= sizeof(lower)) return NULL;
    for (i = 0; i < name->n; i++) lower[i] = (char)tolower((unsigned char)name->p[i]);
    lower[i] = '\0';
    lo = 0;
    hi = RD_COMMANDS;
    while (lo < hi) {
        size_t mid;
        int r;
        mid = (lo + hi) / 2;
        r = strcmp(rd_commands[mid].name, lower);
        if (!r) return &rd_commands[mid];
        if (r < 0) lo = mid + 1;
        else hi = mid;
    }
    return NULL;
}

static void rd_command_entry(client_t *c, const rd_command_t *k)
{
    rd_array(c, 10);
    rd_bulk_text(c, k->name);
    rd_int(c, k->arity);
    rd_set_of(c, 1);
    rd_simple(c, k->flags & RF_WRITE ? "write" : "readonly");
    rd_int(c, 1);
    rd_int(c, 1);
    rd_int(c, 1);
    rd_set_of(c, 0);
    rd_set_of(c, 0);
    rd_array(c, 0);
    rd_array(c, 0);
}

static db_status_t rd_command_cmd(rd_ctx_t *x)
{
    size_t i;
    if (x->argc == 1) {
        rd_array(x->c, RD_COMMANDS);
        for (i = 0; i < RD_COMMANDS; i++) rd_command_entry(x->c, &rd_commands[i]);
    } else if (rd_is(&x->argv[1], "COUNT") && x->argc == 2) rd_int(x->c, (long)RD_COMMANDS);
    else if (rd_is(&x->argv[1], "DOCS")) rd_map(x->c, 0);
    else if (rd_is(&x->argv[1], "LIST")) {
        rd_array(x->c, RD_COMMANDS);
        for (i = 0; i < RD_COMMANDS; i++) rd_bulk_text(x->c, rd_commands[i].name);
    } else if (rd_is(&x->argv[1], "INFO")) {
        rd_array(x->c, x->argc - 2);
        for (i = 2; i < x->argc; i++) {
            const rd_command_t *k;
            k = rd_find(&x->argv[i]);
            if (k) rd_command_entry(x->c, k);
            else rd_null_array(x->c);
        }
    } else rd_error(x->c, "ERR unknown subcommand or wrong number of arguments for 'command' command");
    return DB_OK;
}

typedef struct rd_count_pair {
    long keys, expires;
} rd_count_pair_t;

static db_status_t rd_count_row(void *user, const db_batch_t *b, size_t row)
{
    rd_count_pair_t *p;
    p = (rd_count_pair_t *)user;
    p->keys = rd_cell_long(b, 0, row);
    p->expires = rd_cell_long(b, 1, row);
    return DB_OK;
}

static db_status_t rd_made_row(void *user, const db_batch_t *b, size_t row)
{
    int *made;
    const char *p;
    size_t n;
    made = (int *)user;
    if (rd_cell(b, 0, row, &p, &n) && n > 2 && n < 6 && !memcmp(p, "db", 2)) {
        long db;
        if (rd_long(p + 2, n - 2, &db) && db >= 0 && db < RD_DATABASES) made[db] = 1;
    }
    return DB_OK;
}

static int rd_section(const rd_ctx_t *x, const char *name)
{
    size_t i;
    for (i = 1; i < x->argc; i++)
        if (rd_is(&x->argv[i], name)) return 1;
    return 0;
}

static db_status_t rd_info(rd_ctx_t *x)
{
    rd_bytes_t b;
    char line[200], now[80], sql[256];
    int made[RD_DATABASES], db, all, n;
    client_t *k;
    size_t i;
    db_status_t status;
    memset(&b, 0, sizeof(b));
    memset(made, 0, sizeof(made));
    all = x->argc == 1;
    for (i = 1; i < x->argc; i++)
        if (rd_is(&x->argv[i], "ALL") || rd_is(&x->argv[i], "EVERYTHING") || rd_is(&x->argv[i], "DEFAULT")) all = 1;
#define RD_SECTION(name) (all || rd_section(x, name))
    if (RD_SECTION("server")) {
        sprintf(line, "# Server\r\nredis_version:7.2.0\r\nredis_mode:standalone\r\nos:dsadb\r\narch_bits:%d\r\n"
                "process_id:%ld\r\ntcp_port:%d\r\n\r\n", (int)(sizeof(void *) * 8), (long)getpid(),
                x->s->options.redis_port);
        rd_bytes_add(&b, line, strlen(line));
    }
    if (RD_SECTION("clients")) {
        for (n = 0, k = x->s->clients; k; k = k->next)
            if (k->redis && !k->closing) n++;
        sprintf(line, "# Clients\r\nconnected_clients:%d\r\n\r\n", n);
        rd_bytes_add(&b, line, strlen(line));
    }
    if (RD_SECTION("persistence")) {
        sprintf(line, "# Persistence\r\nloading:0\r\naof_enabled:1\r\nrdb_changes_since_last_save:0\r\n\r\n");
        rd_bytes_add(&b, line, strlen(line));
    }
    if (RD_SECTION("replication")) {
        sprintf(line, "# Replication\r\nrole:master\r\nconnected_slaves:0\r\n\r\n");
        rd_bytes_add(&b, line, strlen(line));
    }
    if (RD_SECTION("keyspace")) {
        rd_bytes_add(&b, "# Keyspace\r\n", 12);
        status = rd_plain(x->s, x->c, "CREATE SCHEMA IF NOT EXISTS \"redis\"");
        if (status == DB_OK)
            status = rd_run(x->s, x->c, "SELECT table_name FROM information_schema.tables WHERE table_schema = 'redis'",
                            NULL, 0, rd_made_row, made, NULL);
        if (status != DB_OK) {
            rd_bytes_free(&b);
            return status;
        }
        rd_stamp(rd_now_ms(), now);
        for (db = 0; db < RD_DATABASES; db++) {
            rd_count_pair_t pair;
            rd_param_t p[2];
            if (!made[db]) continue;
            memset(p, 0, sizeof(p));
            p[0].type = p[1].type = RP_STAMP;
            p[0].p = p[1].p = now;
            pair.keys = pair.expires = 0;
            rd_sql(sql, "SELECT count(*), count(*) FILTER (WHERE until IS NOT NULL) FROM # WHERE until IS NULL OR "
                   "until > ?", db, RK_NONE);
            status = rd_run(x->s, x->c, sql, p, 1, rd_count_row, &pair, NULL);
            if (status != DB_OK) {
                rd_bytes_free(&b);
                return status;
            }
            if (!pair.keys) continue;
            sprintf(line, "db%d:keys=%ld,expires=%ld,avg_ttl=0\r\n", db, pair.keys, pair.expires);
            rd_bytes_add(&b, line, strlen(line));
        }
    }
#undef RD_SECTION
    if (b.failed) {
        rd_bytes_free(&b);
        return DB_NOMEM;
    }
    rd_bulk(x->c, b.p ? b.p : "", b.n);
    rd_bytes_free(&b);
    return DB_OK;
}

/* ---- MULTI, EXEC and WATCH ------------------------------------------------------------------ */

static void rd_queue_free(client_t *c)
{
    while (c->redis_queue) {
        rd_queued_t *q;
        q = c->redis_queue;
        c->redis_queue = q->next;
        free(q->argv);
        free(q->bytes);
        free(q);
    }
    c->redis_queued = 0;
}

static void rd_unwatch(server_t *s, client_t *c)
{
    while (c->redis_watch) {
        rd_watch_t *w;
        w = c->redis_watch;
        c->redis_watch = w->next;
        *w->back = w->chain;
        if (w->chain) w->chain->back = w->back;
        free(w);
        if (s->redis_watch_count && !--s->redis_watch_count) rd_commit_on(s);
    }
}

/* A command for EXEC, its arguments copied. */
static int rd_enqueue(client_t *c, size_t argc, const rd_arg_t *argv)
{
    rd_queued_t *q, **tail;
    size_t i, total, at;
    q = (rd_queued_t *)calloc(1, sizeof(*q));
    if (!q) return 0;
    for (total = 0, i = 0; i < argc; i++) total += argv[i].n;
    q->argv = (rd_arg_t *)malloc(argc * sizeof(rd_arg_t));
    q->bytes = (char *)malloc(total + 1);
    if (!q->argv || !q->bytes) {
        free(q->argv);
        free(q->bytes);
        free(q);
        return 0;
    }
    for (at = 0, i = 0; i < argc; i++) {
        memcpy(q->bytes + at, argv[i].p, argv[i].n);
        q->argv[i].p = q->bytes + at;
        q->argv[i].n = argv[i].n;
        at += argv[i].n;
    }
    q->argc = argc;
    for (tail = &c->redis_queue; *tail; tail = &(*tail)->next) {}
    *tail = q;
    c->redis_queued++;
    return 1;
}

static db_status_t rd_multi(rd_ctx_t *x)
{
    if (x->c->redis_multi) {
        rd_error(x->c, "ERR MULTI calls can not be nested");
        return DB_OK;
    }
    x->c->redis_multi = 1;
    rd_ok(x->c);
    return DB_OK;
}

static db_status_t rd_discard(rd_ctx_t *x)
{
    if (!x->c->redis_multi) {
        rd_error(x->c, "ERR DISCARD without MULTI");
        return DB_OK;
    }
    rd_queue_free(x->c);
    x->c->redis_multi = 0;
    rd_unwatch(x->s, x->c);
    rd_ok(x->c);
    return DB_OK;
}

/* What a key is for WATCH: missing, or there with its deadline. */
typedef struct rd_seen {
    int found;
    double until;
} rd_seen_t;

static db_status_t rd_seen_row(void *user, const db_batch_t *b, size_t row)
{
    rd_seen_t *k;
    const char *p;
    size_t n;
    k = (rd_seen_t *)user;
    k->found = 1;
    k->until = rd_cell(b, 0, row, &p, &n) ? rd_stamp_ms(p, n) : -1;
    return DB_OK;
}

/* WATCH key [key ...]: each key as it is now, until EXEC, DISCARD or
 * UNWATCH; a key watched already stays as it was. */
static db_status_t rd_watch(rd_ctx_t *x)
{
    size_t i;
    if (rd_is(&x->argv[0], "UNWATCH")) {
        rd_unwatch(x->s, x->c);
        rd_ok(x->c);
        return DB_OK;
    }
    if (x->c->redis_multi) {
        rd_error(x->c, "ERR WATCH inside MULTI is not allowed");
        return DB_OK;
    }
    for (i = 1; i < x->argc; i++) {
        const rd_arg_t *key;
        rd_watch_t *w;
        rd_seen_t seen;
        rd_param_t p;
        char sql[128];
        db_status_t status;
        key = &x->argv[i];
        for (w = x->c->redis_watch; w; w = w->next)
            if (w->db == x->db && w->n == key->n && (!key->n || !memcmp(w->key, key->p, key->n))) break;
        if (w) continue;
        status = rd_ensure(x->s, x->c, x->db, RK_NONE);
        if (status != DB_OK) return status;
        memset(&p, 0, sizeof(p));
        p.type = RP_BLOB;
        p.p = key->p;
        p.n = key->n;
        seen.found = 0;
        seen.until = -1;
        rd_sql(sql, "SELECT until FROM # WHERE k = ?", x->db, RK_NONE);
        status = rd_run(x->s, x->c, sql, &p, 1, rd_seen_row, &seen, NULL);
        if (status != DB_OK) return status;
        w = (rd_watch_t *)malloc(sizeof(*w) + key->n + 1);
        if (!w) return DB_NOMEM;
        w->key = (char *)(w + 1);
        if (key->n) memcpy(w->key, key->p, key->n);
        w->n = key->n;
        w->db = x->db;
        w->touched = 0;
        w->until = seen.until;
        w->state = !seen.found ? RW_ABSENT : seen.until >= 0 && seen.until <= rd_now_ms() ? RW_EXPIRED : RW_LIVE;
        w->slot = rd_slot(x->db, key);
        w->next = x->c->redis_watch;
        x->c->redis_watch = w;
        w->chain = x->s->redis_watched[w->slot];
        if (w->chain) w->chain->back = &w->chain;
        w->back = &x->s->redis_watched[w->slot];
        x->s->redis_watched[w->slot] = w;
        if (!x->s->redis_watch_count++) rd_commit_on(x->s);
    }
    rd_ok(x->c);
    return DB_OK;
}

static db_status_t rd_reset(rd_ctx_t *x)
{
    rd_queue_free(x->c);
    rd_unwatch(x->s, x->c);
    x->c->redis_multi = 0;
    x->c->redis_db = 0;
    x->c->redis_proto = 2;
    x->c->redis_name[0] = '\0';
    rd_names_free(&x->c->redis_channels, &x->c->redis_channel_count);
    rd_names_free(&x->c->redis_patterns, &x->c->redis_pattern_count);
    rd_simple(x->c, "RESET");
    return DB_OK;
}

static db_status_t rd_run_command(server_t *s, client_t *c, const rd_command_t *k, size_t argc, const rd_arg_t *argv);

static db_status_t rd_exec(rd_ctx_t *x)
{
    client_t *c;
    rd_queued_t *q;
    rd_watch_t *w;
    db_status_t status;
    double now;
    int opened;
    c = x->c;
    if (!c->redis_multi) {
        rd_error(c, "ERR EXEC without MULTI");
        return DB_OK;
    }
    if (c->redis_multi == 2) {
        rd_queue_free(c);
        c->redis_multi = 0;
        rd_unwatch(x->s, c);
        rd_error(c, "EXECABORT Transaction discarded because of previous errors.");
        return DB_OK;
    }
    /* A watched key changed, or reached its deadline since WATCH: as in
     * Redis since 6.0.9, the transaction does not run. */
    now = rd_now_ms();
    for (w = c->redis_watch; w; w = w->next)
        if (w->touched || (w->state == RW_LIVE && w->until >= 0 && w->until <= now)) break;
    if (w) {
        rd_queue_free(c);
        c->redis_multi = 0;
        rd_unwatch(x->s, c);
        rd_null_array(c);
        return DB_OK;
    }
    /* One transaction; each command under a savepoint, so a failure
     * undoes its own changes only, as Redis keeps the others. */
    opened = !db_in_transaction(x->s->db);
    status = opened ? rd_plain(x->s, c, "BEGIN") : DB_OK;
    if (status != DB_OK) return status;
    rd_array(c, c->redis_queued);
    for (q = c->redis_queue; q; q = q->next) {
        const rd_command_t *k;
        k = rd_find(&q->argv[0]);
        status = rd_plain(x->s, c, "SAVEPOINT \"redis exec\"");
        if (status == DB_OK) status = rd_run_command(x->s, c, k, q->argc, q->argv);
        if (status == RD_WAIT) break;
        if (status != DB_OK) {
            const db_error_t *e;
            char message[260];
            e = db_last_error(x->s->db);
            sprintf(message, "ERR %.240s", e->message[0] ? e->message : "failed");
            (void)rd_plain(x->s, c, "ROLLBACK TO SAVEPOINT \"redis exec\"");
            rd_error(c, message);
            status = DB_OK;
        } else (void)rd_plain(x->s, c, "RELEASE SAVEPOINT \"redis exec\"");
    }
    if (status == RD_WAIT) {
        if (opened) (void)rd_plain(x->s, c, "ROLLBACK");
        return RD_WAIT;
    }
    if (opened) {
        status = rd_plain(x->s, c, "COMMIT");
        if (status != DB_OK) {
            (void)rd_plain(x->s, c, "ROLLBACK");
            return status;
        }
    }
    rd_queue_free(c);
    c->redis_multi = 0;
    rd_unwatch(x->s, c);
    return DB_OK;
}

/* ---- running a command --------------------------------------------------------------------------- */

/* A statement's failure answered, by its error's text (taken before a
 * rollback could clear it). */
static void rd_failed(client_t *c, db_status_t status, const char *text)
{
    char message[260];
    if (status == DB_NOMEM) {
        rd_error(c, "ERR out of memory");
        return;
    }
    sprintf(message, "ERR %.240s", text && text[0] ? text : "failed");
    rd_error(c, message);
}

/* The command run: a write as a transaction of its own (inside EXEC's, a
 * failure goes back to its savepoint), prepared statements again when
 * their tables went (dropped by SQL). A failure's reply replaces whatever
 * the command had written; a wait for another transaction's lock is
 * RD_WAIT, decided before a rollback forgets who holds it. */
static db_status_t rd_run_command(server_t *s, client_t *c, const rd_command_t *k, size_t argc, const rd_arg_t *argv)
{
    rd_ctx_t x;
    db_status_t status;
    size_t held;
    int opened, attempt, wait;
    for (attempt = 0;; attempt++) {
        char text[244], state[8];
        x.s = s;
        x.c = c;
        x.argc = argc;
        x.argv = argv;
        x.db = c->redis_db;
        x.opened = 0;
        held = c->held.used;
        status = (k->flags & RF_WRITE) && !(k->flags & RF_SOLO) ? rd_begin(&x) : DB_OK;
        if (status == DB_OK) status = k->fn(&x);
        opened = x.opened;
        if (status == DB_OK && opened) status = rd_plain(s, c, "COMMIT");
        if (status == DB_OK) return DB_OK;
        if (status == RD_WAIT || status == RD_BLOCK) {
            c->held.used = held;
            if (opened && db_in_transaction(s->db)) (void)rd_plain(s, c, "ROLLBACK");
            return status;
        }
        c->held.used = held;
        sprintf(text, "%.240s", db_last_error(s->db)->message);
        sprintf(state, "%.5s", db_last_error(s->db)->sqlstate);
        wait = status == DB_BUSY ? must_wait(s, c) : 0;
        if (opened && db_in_transaction(s->db)) (void)rd_plain(s, c, "ROLLBACK");
        else if (!opened && wait <= 0 && c->redis_multi && db_in_transaction(s->db))
            (void)rd_plain(s, c, "ROLLBACK TO SAVEPOINT \"redis exec\"");
        if (wait > 0) return RD_WAIT;
        if (wait < 0) return DB_OK;
        if (!attempt && status != DB_BUSY && !strcmp(state, "42P01")) {
            /* A table this server made is gone: made again. */
            memset(s->redis_made, 0, sizeof(s->redis_made));
            continue;
        }
        rd_failed(c, status, status == DB_BUSY && !text[0] ? "another transaction holds a row this writes" : text);
        return DB_OK;
    }
}

static void rd_unknown(client_t *c, size_t argc, const rd_arg_t *argv)
{
    char message[300];
    size_t i, n, at;
    strcpy(message, "ERR unknown command '");
    at = strlen(message);
    n = argv[0].n < 60 ? argv[0].n : 60;
    memcpy(message + at, argv[0].p, n);
    at += n;
    strcpy(message + at, "', with args beginning with: ");
    at = strlen(message);
    for (i = 1; i < argc && at < 250; i++) {
        n = argv[i].n < 30 ? argv[i].n : 30;
        message[at++] = '\'';
        memcpy(message + at, argv[i].p, n);
        at += n;
        message[at++] = '\'';
        message[at++] = ' ';
    }
    message[at] = '\0';
    rd_error(c, message);
}

/* One command of the client's: refused, queued for EXEC, or run. */
static db_status_t rd_dispatch(server_t *s, client_t *c, size_t argc, const rd_arg_t *argv)
{
    const rd_command_t *k;
    char message[96];
    k = rd_find(&argv[0]);
    if (!k) {
        rd_unknown(c, argc, argv);
        if (c->redis_multi) c->redis_multi = 2;
        return DB_OK;
    }
    if ((k->arity > 0 && argc != (size_t)k->arity) || (k->arity < 0 && argc < (size_t)-k->arity)) {
        sprintf(message, "ERR wrong number of arguments for '%s' command", k->name);
        rd_error(c, message);
        if (c->redis_multi) c->redis_multi = 2;
        return DB_OK;
    }
    if (c->redis_proto != 3 && rd_subscriptions(c) && strcmp(k->name, "subscribe") && strcmp(k->name, "psubscribe") &&
        strcmp(k->name, "unsubscribe") && strcmp(k->name, "punsubscribe") && strcmp(k->name, "ping") &&
        strcmp(k->name, "quit") && strcmp(k->name, "reset")) {
        char refused[200];
        sprintf(refused, "ERR Can't execute '%s': only (P|S)SUBSCRIBE / (P|S)UNSUBSCRIBE / PING / QUIT / RESET are "
                "allowed in this context", k->name);
        rd_error(c, refused);
        return DB_OK;
    }
    if (c->redis_multi && !(k->flags & RF_NOQUEUE)) {
        if (!rd_enqueue(c, argc, argv)) return DB_NOMEM;
        rd_simple(c, "QUEUED");
        return DB_OK;
    }
    return rd_run_command(s, c, k, argc, argv);
}

/* ---- reading commands ------------------------------------------------------------------------------ */

/* A line's length up to its CRLF from at, or 0 when it is not all here. */
static size_t rd_line_end(const unsigned char *p, size_t available, size_t at)
{
    size_t i;
    for (i = at; i + 1 < available; i++)
        if (p[i] == '\r' && p[i + 1] == '\n') return i - at;
    return (size_t)-1;
}

static int rd_header(const unsigned char *p, size_t n, long *out)
{
    return rd_long((const char *)p, n, out);
}

static int rd_grow_args(client_t *c, size_t count)
{
    if (count <= c->redis_argv_cap) return 1;
    {
        rd_arg_t *grown;
        size_t cap;
        cap = c->redis_argv_cap ? c->redis_argv_cap : 16;
        while (cap < count) cap *= 2;
        grown = (rd_arg_t *)realloc(c->redis_argv, cap * sizeof(rd_arg_t));
        if (!grown) return 0;
        c->redis_argv = grown;
        c->redis_argv_cap = cap;
    }
    return 1;
}

/* The command at c->consumed: 1 with its arguments in c->redis_argv
 * (*argc of them, pointing into the input) and its bytes (*length); 0
 * when it is not all here; -1 a protocol error (answered: the connection
 * closes, as Redis's does). An empty inline line is a command of none. */
static int rd_parse(client_t *c, size_t *argc, size_t *length)
{
    const unsigned char *p;
    size_t available, at, line, i;
    long count, size;
    p = c->in.data + c->consumed;
    available = c->in.used - c->consumed;
    *argc = 0;
    if (!available) return 0;
    if (p[0] != '*') {
        /* Inline: words split at spaces, a quoted one whole. */
        size_t end, k;
        for (end = 0; end < available && p[end] != '\n'; end++) {}
        if (end == available) {
            if (available > 65536) {
                rd_error(c, "ERR Protocol error: too big inline request");
                return -1;
            }
            return 0;
        }
        *length = end + 1;
        if (end && p[end - 1] == '\r') end--;
        for (k = 0; k < end;) {
            size_t from;
            while (k < end && (p[k] == ' ' || p[k] == '\t')) k++;
            if (k == end) break;
            if (!rd_grow_args(c, *argc + 1)) return -1;
            if (p[k] == '"' || p[k] == '\'') {
                int quote;
                quote = p[k++];
                from = k;
                while (k < end && p[k] != quote) k++;
                if (k == end) {
                    rd_error(c, "ERR Protocol error: unbalanced quotes in request");
                    return -1;
                }
                c->redis_argv[*argc].p = (const char *)p + from;
                c->redis_argv[*argc].n = k - from;
                k++;
            } else {
                from = k;
                while (k < end && p[k] != ' ' && p[k] != '\t') k++;
                c->redis_argv[*argc].p = (const char *)p + from;
                c->redis_argv[*argc].n = k - from;
            }
            (*argc)++;
        }
        return 1;
    }
    line = rd_line_end(p, available, 1);
    if (line == (size_t)-1) {
        if (available > 1024) {
            rd_error(c, "ERR Protocol error: too big mbulk count string");
            return -1;
        }
        return 0;
    }
    if (!rd_header(p + 1, line, &count) || count > (long)RD_MAX_ARGS) {
        rd_error(c, "ERR Protocol error: invalid multibulk length");
        return -1;
    }
    at = 1 + line + 2;
    if (count <= 0) {
        *length = at;
        return 1;
    }
    if (!rd_grow_args(c, (size_t)count)) {
        rd_error(c, "ERR Protocol error: invalid multibulk length");
        return -1;
    }
    for (i = 0; i < (size_t)count; i++) {
        if (at >= available) return 0;
        if (p[at] != '$') {
            char message[64];
            sprintf(message, "ERR Protocol error: expected '$', got '%c'", isprint(p[at]) ? p[at] : ' ');
            rd_error(c, message);
            return -1;
        }
        line = rd_line_end(p, available, at + 1);
        if (line == (size_t)-1) {
            if (available - at > 1024) {
                rd_error(c, "ERR Protocol error: too big bulk count string");
                return -1;
            }
            return 0;
        }
        if (!rd_header(p + at + 1, line, &size) || size < 0 || (unsigned long)size > RD_MAX_BULK) {
            rd_error(c, "ERR Protocol error: invalid bulk length");
            return -1;
        }
        at += 1 + line + 2;
        if (available < at + (size_t)size + 2) return 0;
        c->redis_argv[i].p = (const char *)p + at;
        c->redis_argv[i].n = (size_t)size;
        at += (size_t)size + 2;
    }
    *argc = (size_t)count;
    *length = at;
    return 1;
}

/* ---- the connection's messages ------------------------------------------------------------------- */

static void redis_login(server_t *s, client_t *c)
{
    db_status_t status;
    c->login_pending = 0;
    status = db_session_login(s->db, c->user);
    strcpy(c->role, "dsadb");
    if (status == DB_OK) strcpy(c->role, c->user);
    else if (status != DB_NOT_FOUND || c->strict_login) {
        c->closing = 1;
        return;
    }
    db_note_event(s->db, DB_EVENT_SESSION);
    if (s->options.verbose) fprintf(stderr, "dsadb: connection %ld: Redis's protocol, user %s\n", c->pid, c->user);
}

static void redis_state_error(client_t *c, const char *sqlstate, const char *message)
{
    char text[260];
    (void)sqlstate;
    sprintf(text, "ERR %.240s", message);
    rd_error(c, text);
}

/* A Redis connection's complete commands, as handle_messages does a
 * PostgreSQL connection's. */
static int redis_messages(server_t *s, client_t *c, int *budget)
{
    rd_server = s;
    while (*budget > 0 && !c->closing) {
        size_t argc, length, start, held;
        unsigned long serial;
        int got;
        db_status_t status;
        if (!c->startup && ((s->owner && s->owner != c) || c->waits_for || (s->draining && !c->in_transaction)))
            return 1;
        if (c->login_pending) {
            if (!use_session(s, c)) return 1;
            redis_login(s, c);
            continue;
        }
        if (c->in.used == c->consumed) return 1;
        if (c->redis_block && !c->redis_block->woken) return 1;
        if (c->startup) {
            /* The first command: a session, which logs in (trust) once
             * the database is free; the command is read then. */
            if (s->options.auth != DB_AUTH_TRUST || (s->options.require_tls && !c->tls)) {
                rd_error(c, s->options.auth != DB_AUTH_TRUST ?
                         "ERR this server asks for passwords, and Redis's AUTH is not supported here" :
                         "ERR the server requires TLS (--require-tls)");
                release_held(c);
                c->closing = 1;
                return 1;
            }
            if (db_session_new(s->db, &c->session) != DB_OK) {
                c->closing = 1;
                return 1;
            }
            (void)db_session_set_pid(c->session, c->pid);
            c->startup = 0;
            c->redis_proto = 2;
            strcpy(c->user, "dsadb");
            strcpy(c->application, "redis");
            c->login_pending = 1;
            continue;
        }
        got = rd_parse(c, &argc, &length);
        if (!got) return 1;
        if (got < 0) {
            release_held(c);
            c->closing = 1;
            return 1;
        }
        if (!argc) {
            c->consumed += length;
            continue;
        }
        if (c->session && !use_session(s, c)) return 1;
        if (c->redis_fsync_applied != s->redis_fsync_generation + 1) {
            /* appendfsync as synchronous_commit: always waits for the sync. */
            if (rd_plain(s, c, s->redis_fsync ? "SET synchronous_commit = off" : "SET synchronous_commit = on") ==
                DB_OK) c->redis_fsync_applied = s->redis_fsync_generation + 1;
        }
        (*budget)--;
        c->active = time(NULL);
        start = c->consumed;
        serial = db_stream_serial(s->db);
        held = c->held.used;
        status = rd_dispatch(s, c, argc, c->redis_argv);
        if (status == RD_BLOCK) {
            /* Blocked: the command stays to run again (redis_timers). */
            c->held.used = held;
            c->consumed = start;
            if (!disk_holds(s, c) && !sync_holds(s, c)) release_held(c);
            return 1;
        }
        if (status == RD_WAIT || c->busy) {
            /* Its statements wait for another transaction: the command
             * runs again, whole, when that one ends. */
            c->held.used = held;
            c->busy = 0;
            c->consumed = start;
            c->rerun = 1;
            if (!disk_holds(s, c) && !sync_holds(s, c)) release_held(c);
            return 1;
        }
        if (status != DB_OK) redis_state_error(c, "XX000", db_last_error(s->db)->message);
        c->consumed = start + length;
        if (c->session) {
            settle_owner(s, c);
            activity_end(s, c, 'Q');
        }
        c->wait_deadline = 0;
        if (db_stream_serial(s->db) != serial) sync_note(s, c);
        disk_note(s, c, db_stream_serial(s->db) != serial);
        if (!disk_holds(s, c) && !sync_holds(s, c)) release_held(c);
        if (c->redis_quit) {
            c->closing = 1;
            return 1;
        }
    }
    return 1;
}

/* Before the server's threads start: commits shown to rd_committed. */
static int redis_start(server_t *s)
{
    rd_server = s;
    return db_set_commit_watch(s->db, "redis", rd_committed, s) == DB_OK;
}

static void redis_client_free(client_t *c)
{
    rd_queue_free(c);
    if (rd_server) rd_unwatch(rd_server, c);
    rd_cache_free(c);
    rd_names_free(&c->redis_channels, &c->redis_channel_count);
    rd_names_free(&c->redis_patterns, &c->redis_pattern_count);
    if (rd_server) rd_unblock(rd_server, c);
    free(c->redis_argv);
    c->redis_argv = NULL;
    c->redis_argv_cap = 0;
}
