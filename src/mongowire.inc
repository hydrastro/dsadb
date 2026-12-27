/* MongoDB's wire protocol (OP_MSG, and OP_QUERY for the first handshake)
 * on --mongo-port, so MongoDB's drivers and shell connect. A database
 * is a schema, a collection the Document API's table (document.c): each
 * command becomes the API's calls, compiled into SQL, and documents go
 * between BSON and the JSON the tables keep (bson.c). Included by
 * server.c, which it shares buffers, sessions and waits with.
 *
 * A write command runs as one transaction: a document that fails rolls
 * back to its savepoint, and an ordered command stops there, as MongoDB's
 * do. A command that waits for another transaction's locks rolls back and
 * runs again whole once that one ends. find keeps its results past the
 * first batch for getMore. Only trust logins: no SCRAM here. */

#define MONGO_OP_REPLY 1
#define MONGO_OP_COMPRESSED 2012
#define MONGO_OP_QUERY 2004
#define MONGO_OP_MSG 2013
#define MONGO_MAX_MESSAGE 48000000UL
#define MONGO_MAX_BSON 16777216UL
#define MONGO_FIRST_BATCH 101
#define MONGO_SECTIONS 8
#define MONGO_WIRE_VERSION 21
/* A call whose BSON was not sound: no statement ran. */
#define MG_UNSOUND ((db_status_t)-100)

typedef struct mongo_cursor {
    struct mongo_cursor *next;
    long id;
    char ns[200];
    db_bson_out_t docs;            /* The documents not sent yet, one after another. */
    size_t at;
} mongo_cursor_t;

/* ---- little-endian integers ----------------------------------------------- */

static unsigned long mg_le32(const unsigned char *p)
{
    return (unsigned long)p[0] | ((unsigned long)p[1] << 8) | ((unsigned long)p[2] << 16) |
           ((unsigned long)p[3] << 24);
}

static unsigned long mg_le64(const unsigned char *p)
{
    return mg_le32(p) | ((mg_le32(p + 4) << 16) << 16);
}

static void mg_put_le(db_bson_out_t *b, unsigned long v, int bytes)
{
    unsigned char x[8];
    int i;
    for (i = 0; i < bytes; i++) {
        x[i] = (unsigned char)(v & 0xFF);
        v >>= 8;
    }
    db_bson_put(b, x, (size_t)bytes);
}

static long mg_signed32(unsigned long v)
{
    v &= 0xFFFFFFFFUL;
    return v & 0x80000000UL ? -(long)((~v & 0xFFFFFFFFUL) + 1) : (long)v;
}

static void mg_puts(db_bson_out_t *b, const char *text)
{
    db_bson_put(b, text, strlen(text));
}

/* ---- reading BSON ---------------------------------------------------------- */

typedef struct mg_elem {
    int type;
    const char *key;
    const unsigned char *value;
    size_t size;
} mg_elem_t;

/* The size of a value of type t with left bytes after it, or 0. */
static size_t mg_value_size(int t, const unsigned char *p, size_t left)
{
    unsigned long n;
    const unsigned char *z;
    switch (t) {
    case 0x01: case 0x09: case 0x11: case 0x12: return left >= 8 ? 8 : 0;
    case 0x10: return left >= 4 ? 4 : 0;
    case 0x08: return left >= 1 ? 1 : 0;
    case 0x07: return left >= 12 ? 12 : 0;
    case 0x13: return left >= 16 ? 16 : 0;
    case 0x06: case 0x0A: case 0xFF: case 0x7F: return (size_t)-1;
    case 0x02: case 0x0D: case 0x0E:
        if (left < 5) return 0;
        n = mg_le32(p);
        return n >= 1 && n <= left - 4 ? 4 + n : 0;
    case 0x03: case 0x04: case 0x0F:
        if (left < 5) return 0;
        n = mg_le32(p);
        return n >= 5 && n <= left ? n : 0;
    case 0x05:
        if (left < 5) return 0;
        n = mg_le32(p);
        return n <= left - 5 ? 5 + n : 0;
    case 0x0B:
        z = (const unsigned char *)memchr(p, 0, left);
        if (!z) return 0;
        z = (const unsigned char *)memchr(z + 1, 0, left - (size_t)(z + 1 - p));
        return z ? (size_t)(z + 1 - p) : 0;
    default: return 0;
    }
}

/* The next element of the document doc (n bytes) from *at (start at 4). */
static int mg_next(const unsigned char *doc, size_t n, size_t *at, mg_elem_t *e)
{
    const unsigned char *z;
    size_t size;
    if (*at + 1 >= n) return 0;
    e->type = doc[*at];
    if (!e->type) return 0;
    z = (const unsigned char *)memchr(doc + *at + 1, 0, n - *at - 1);
    if (!z) return 0;
    e->key = (const char *)doc + *at + 1;
    e->value = z + 1;
    size = mg_value_size(e->type, e->value, n - 1 - (size_t)(e->value - doc));
    if (!size) return 0;
    e->size = size == (size_t)-1 ? 0 : size;
    *at = (size_t)(e->value - doc) + e->size;
    return 1;
}

/* A document's bytes are sound: its length, its elements, its end. */
static int mg_sound(const unsigned char *doc, size_t n)
{
    size_t at;
    mg_elem_t e;
    if (n < 5 || mg_le32(doc) != n || doc[n - 1]) return 0;
    at = 4;
    while (mg_next(doc, n, &at, &e)) {}
    return at == n - 1;
}

static int mg_find(const unsigned char *doc, size_t n, const char *key, mg_elem_t *e)
{
    size_t at;
    at = 4;
    while (mg_next(doc, n, &at, e))
        if (!strcmp(e->key, key)) return 1;
    return 0;
}

static int mg_number(const mg_elem_t *e, double *out)
{
    unsigned long bits;
    unsigned char b[8], probe0;
    unsigned long probe;
    int i;
    switch (e->type) {
    case 0x10: *out = (double)mg_signed32(mg_le32(e->value)); return 1;
    case 0x12:
        bits = mg_le64(e->value);
        *out = (bits & 0x8000000000000000UL) ? -(double)(~bits + 1) : (double)bits;
        return 1;
    case 0x01:
        probe = 1;
        probe0 = *(unsigned char *)&probe;
        for (i = 0; i < 8; i++) b[i] = probe0 == 1 ? e->value[i] : e->value[7 - i];
        memcpy(out, b, 8);
        return 1;
    case 0x08: *out = e->value[0] ? 1 : 0; return 1;
    default: return 0;
    }
}

static long mg_long(const mg_elem_t *e, long otherwise)
{
    double d;
    if (!mg_number(e, &d)) return otherwise;
    return (long)d;
}

static int mg_truthy(const mg_elem_t *e)
{
    double d;
    if (e->type == 0x0A || e->type == 0x06) return 0;
    if (mg_number(e, &d)) return d != 0;
    return 1;
}

static int mg_field_long(const unsigned char *doc, size_t n, const char *key, long otherwise, long *out)
{
    mg_elem_t e;
    *out = otherwise;
    if (!mg_find(doc, n, key, &e)) return 0;
    *out = mg_long(&e, otherwise);
    return 1;
}

static int mg_field_true(const unsigned char *doc, size_t n, const char *key)
{
    mg_elem_t e;
    return mg_find(doc, n, key, &e) && mg_truthy(&e);
}

/* A string element's text (its NUL after it). */
static const char *mg_string(const mg_elem_t *e)
{
    return e->type == 0x02 ? (const char *)e->value + 4 : NULL;
}

static int mg_is_doc(const mg_elem_t *e)
{
    return e->type == 0x03 || e->type == 0x04;
}

/* ---- writing BSON ---------------------------------------------------------- */

static size_t mw_open(db_bson_out_t *b)
{
    size_t at;
    at = b->used;
    mg_put_le(b, 0, 4);
    return at;
}

static void mw_close(db_bson_out_t *b, size_t at)
{
    unsigned long n;
    db_bson_put(b, "", 1);
    if (b->failed) return;
    n = (unsigned long)(b->used - at);
    b->data[at] = (unsigned char)(n & 0xFF);
    b->data[at + 1] = (unsigned char)((n >> 8) & 0xFF);
    b->data[at + 2] = (unsigned char)((n >> 16) & 0xFF);
    b->data[at + 3] = (unsigned char)((n >> 24) & 0xFF);
}

static void mw_key(db_bson_out_t *b, int type, const char *key)
{
    unsigned char t;
    t = (unsigned char)type;
    db_bson_put(b, &t, 1);
    db_bson_put(b, key, strlen(key) + 1);
}

static void mw_double(db_bson_out_t *b, const char *key, double d)
{
    unsigned char x[8], y[8];
    unsigned long probe;
    int i;
    mw_key(b, 0x01, key);
    memcpy(x, &d, 8);
    probe = 1;
    for (i = 0; i < 8; i++) y[i] = *(unsigned char *)&probe == 1 ? x[i] : x[7 - i];
    db_bson_put(b, y, 8);
}

static void mw_int32(db_bson_out_t *b, const char *key, long v)
{
    mw_key(b, 0x10, key);
    mg_put_le(b, (unsigned long)v, 4);
}

static void mw_int64(db_bson_out_t *b, const char *key, long v)
{
    mw_key(b, 0x12, key);
    mg_put_le(b, (unsigned long)v, 8);
}

static void mw_bool(db_bson_out_t *b, const char *key, int v)
{
    unsigned char x;
    mw_key(b, 0x08, key);
    x = (unsigned char)(v != 0);
    db_bson_put(b, &x, 1);
}

static void mw_string(db_bson_out_t *b, const char *key, const char *s)
{
    size_t n;
    n = strlen(s);
    mw_key(b, 0x02, key);
    mg_put_le(b, (unsigned long)n + 1, 4);
    db_bson_put(b, s, n + 1);
}

static void mw_date(db_bson_out_t *b, const char *key, long ms)
{
    mw_key(b, 0x09, key);
    mg_put_le(b, (unsigned long)ms, 8);
}

static size_t mw_doc(db_bson_out_t *b, const char *key, int array)
{
    mw_key(b, array ? 0x04 : 0x03, key);
    return mw_open(b);
}

/* An element as it was read, under another key. */
static void mw_elem(db_bson_out_t *b, const char *key, const mg_elem_t *e)
{
    mw_key(b, e->type, key);
    db_bson_put(b, e->value, e->size);
}

static void mw_index(char *key, unsigned long i)
{
    sprintf(key, "%lu", i);
}

/* ---- the reply ---------------------------------------------------------------- */

/* A reply to the request being read: OP_MSG, or OP_REPLY to OP_QUERY. */
static void mg_send(server_t *s, client_t *c, const db_bson_out_t *doc)
{
    unsigned long length;
    unsigned char header[36];
    size_t n;
    if (c->mongo_quiet) return;
    if (doc->failed) {
        c->closing = 1;
        return;
    }
    n = c->mongo_legacy ? 36 : 21;
    length = (unsigned long)(n + doc->used);
    memset(header, 0, sizeof(header));
    header[0] = (unsigned char)(length & 0xFF);
    header[1] = (unsigned char)((length >> 8) & 0xFF);
    header[2] = (unsigned char)((length >> 16) & 0xFF);
    header[3] = (unsigned char)((length >> 24) & 0xFF);
    s->mongo_replies = (s->mongo_replies + 1) & 0x7FFFFFFFUL;
    header[4] = (unsigned char)(s->mongo_replies & 0xFF);
    header[5] = (unsigned char)((s->mongo_replies >> 8) & 0xFF);
    header[6] = (unsigned char)((s->mongo_replies >> 16) & 0xFF);
    header[7] = (unsigned char)((s->mongo_replies >> 24) & 0xFF);
    header[8] = (unsigned char)(c->mongo_request & 0xFF);
    header[9] = (unsigned char)((c->mongo_request >> 8) & 0xFF);
    header[10] = (unsigned char)((c->mongo_request >> 16) & 0xFF);
    header[11] = (unsigned char)((c->mongo_request >> 24) & 0xFF);
    if (c->mongo_legacy) {
        header[12] = MONGO_OP_REPLY;
        header[16] = 8;            /* AwaitCapable */
        header[32] = 1;            /* numberReturned */
    } else {
        header[12] = (unsigned char)(MONGO_OP_MSG & 0xFF);
        header[13] = (unsigned char)(MONGO_OP_MSG >> 8);
        /* flagBits 0, then a section of kind 0 */
    }
    put_bytes(&c->held, header, n);
    put_bytes(&c->held, doc->data, doc->used);
    c->mongo_answered = 1;
}

static const char *mg_code_name(long code)
{
    switch (code) {
    case 2: return "BadValue";
    case 9: return "FailedToParse";
    case 11: return "UserNotFound";
    case 13: return "Unauthorized";
    case 18: return "AuthenticationFailed";
    case 20: return "IllegalOperation";
    case 26: return "NamespaceNotFound";
    case 27: return "IndexNotFound";
    case 43: return "CursorNotFound";
    case 48: return "NamespaceExists";
    case 59: return "CommandNotFound";
    case 72: return "InvalidOptions";
    case 112: return "WriteConflict";
    case 115: return "CommandNotSupported";
    case 11000: return "DuplicateKey";
    default: return "InternalError";
    }
}

static void mg_error(server_t *s, client_t *c, long code, const char *message)
{
    db_bson_out_t r;
    size_t at;
    memset(&r, 0, sizeof(r));
    at = mw_open(&r);
    mw_double(&r, "ok", 0.0);
    mw_string(&r, "errmsg", message);
    mw_int32(&r, "code", code);
    mw_string(&r, "codeName", mg_code_name(code));
    mw_close(&r, at);
    mg_send(s, c, &r);
    db_bson_free(&r);
}

/* MongoDB's code for an SQLSTATE. */
static long mg_code_of(const char *sqlstate)
{
    if (!strcmp(sqlstate, "23505")) return 11000;
    if (!strcmp(sqlstate, "40P01") || !strcmp(sqlstate, "40001") || !strcmp(sqlstate, "55P03")) return 112;
    if (!strcmp(sqlstate, "42501")) return 13;
    if (!strcmp(sqlstate, "42P01")) return 26;
    if (!strncmp(sqlstate, "42", 2) || !strncmp(sqlstate, "22", 2) || !strcmp(sqlstate, "0A000")) return 2;
    return 1;
}

static server_t *mg_server;        /* For errors sent through send_error_fields. */

static void mongo_state_error(client_t *c, const char *sqlstate, const char *message)
{
    char text[300];
    long code;
    code = mg_code_of(sqlstate);
    if (code == 11000) sprintf(text, "E11000 duplicate key error: %.250s", message);
    else sprintf(text, "%.290s", message);
    if (mg_server) mg_error(mg_server, c, code, text);
}

/* ---- running the Document API's calls --------------------------------------- */

typedef db_status_t (*mg_row_t)(void *user, const db_batch_t *batch, size_t row);

/* What a statement of a command came to: done, or failed with the reply
 * sent (or a wait for another transaction's locks, c->busy). */
#define MG_DONE 0
#define MG_FAILED 1

/* sql's rows to each (a query's), and the rows it changed to *changes;
 * a failure: its error kept in *failure (the SQLSTATE) and DB_* back. */
static db_status_t mg_run(server_t *s, const char *sql, mg_row_t each, void *user, size_t *changes)
{
    db_stmt_t *stmt;
    db_status_t status;
    if (changes) *changes = 0;
    status = db_prepare(s->db, sql, &stmt);
    if (status != DB_OK) return status;
    status = db_execute(stmt);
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
    if (changes) *changes = db_changes(stmt);
    db_finalize(stmt);
    return status;
}

/* A statement's failure: a wait (c->busy), or the error sent. */
static void mg_failed(server_t *s, client_t *c, db_status_t status)
{
    const db_error_t *e;
    if (status == DB_BUSY && must_wait(s, c)) return;
    e = db_last_error(s->db);
    mongo_state_error(c, e->sqlstate[0] ? e->sqlstate : "XX000", e->message[0] ? e->message : "failed");
}

static void mg_literal(db_bson_out_t *b, const char *s)
{
    mg_puts(b, "'");
    for (; *s; s++) {
        if (*s == '\'') mg_puts(b, "'");
        db_bson_put(b, s, 1);
    }
    mg_puts(b, "'");
}

static void mg_ident(db_bson_out_t *b, const char *s)
{
    mg_puts(b, "\"");
    for (; *s; s++) {
        if (*s == '"') mg_puts(b, "\"");
        db_bson_put(b, s, 1);
    }
    mg_puts(b, "\"");
}

/* db.getCollection("name"). */
static void mg_collection(db_bson_out_t *b, const char *name)
{
    mg_puts(b, "db.getCollection(");
    {
        size_t i, n;
        n = strlen(name);
        mg_puts(b, "\"");
        for (i = 0; i < n; i++) {
            char esc[8];
            unsigned char ch;
            ch = (unsigned char)name[i];
            if (ch == '"' || ch == '\\') {
                esc[0] = '\\';
                esc[1] = (char)ch;
                db_bson_put(b, esc, 2);
            } else if (ch < 0x20) {
                sprintf(esc, "\\u%04x", ch);
                db_bson_put(b, esc, 6);
            } else db_bson_put(b, &name[i], 1);
        }
        mg_puts(b, "\")");
    }
}

/* A BSON document's JSON, appended; 0 when it is not sound. */
static int mg_json(db_bson_out_t *b, const unsigned char *doc, size_t n)
{
    if (!mg_sound(doc, n)) return 0;
    return db_bson_to_json(doc, n, b);
}

static int mg_text_end(db_bson_out_t *b)
{
    db_bson_put(b, "", 1);
    return !b->failed;
}

/* The schema of database name: set for the session; made when make. */
static int mg_use(server_t *s, client_t *c, const char *name, int make, int *missing)
{
    db_bson_out_t q;
    db_status_t status;
    *missing = 0;
    if (!name || !*name) name = "test";
    if (strlen(name) >= sizeof(c->mongo_db)) {
        mg_error(s, c, 73, "a database name has at most 63 bytes here");
        return 0;
    }
    if (!strcmp(c->mongo_db, name) && !c->mongo_db_missing) return 1;
    memset(&q, 0, sizeof(q));
    if (make) {
        mg_puts(&q, "CREATE SCHEMA IF NOT EXISTS ");
        mg_ident(&q, name);
        mg_text_end(&q);
        status = q.failed ? DB_NOMEM : mg_run(s, (const char *)q.data, NULL, NULL, NULL);
        q.used = 0;
        if (status != DB_OK) {
            db_bson_free(&q);
            mg_failed(s, c, status);
            return 0;
        }
    }
    mg_puts(&q, "SET SCHEMA ");
    mg_literal(&q, name);
    mg_text_end(&q);
    status = q.failed ? DB_NOMEM : mg_run(s, (const char *)q.data, NULL, NULL, NULL);
    db_bson_free(&q);
    if (status != DB_OK) {
        if (!strcmp(db_last_error(s->db)->sqlstate, "3F000") && !make) {
            /* No such database: its collections are empty. */
            *missing = 1;
            strcpy(c->mongo_db, name);
            c->mongo_db_missing = 1;
            return 1;
        }
        mg_failed(s, c, status);
        return 0;
    }
    strcpy(c->mongo_db, name);
    c->mongo_db_missing = 0;
    return 1;
}

static db_status_t mg_count_row(void *user, const db_batch_t *b, size_t r)
{
    const db_vector_t *v;
    v = &b->columns[0];
    *(long *)user = v->valid[r] ? (v->integers ? v->integers[r] : 1) : 0;
    return DB_OK;
}

/* Whether the collection is there, in the session's schema. */
static int mg_exists(server_t *s, client_t *c, const char *collection, int *exists)
{
    db_bson_out_t q;
    db_status_t status;
    long n;
    memset(&q, 0, sizeof(q));
    mg_puts(&q, "SELECT count(*) FROM information_schema.tables WHERE table_schema = ");
    mg_literal(&q, c->mongo_db);
    mg_puts(&q, " AND table_name = ");
    mg_literal(&q, collection);
    mg_text_end(&q);
    n = 0;
    status = q.failed ? DB_NOMEM : mg_run(s, (const char *)q.data, mg_count_row, &n, NULL);
    db_bson_free(&q);
    if (status != DB_OK) {
        mg_failed(s, c, status);
        return 0;
    }
    *exists = n > 0;
    return 1;
}

/* A new collection: the API's table, and _id unique as MongoDB keeps it. */
static db_status_t mg_create(server_t *s, const char *collection)
{
    db_bson_out_t q;
    db_status_t status;
    char index[160];
    memset(&q, 0, sizeof(q));
    mg_puts(&q, "db.createCollection(");
    {
        db_bson_out_t name;
        memset(&name, 0, sizeof(name));
        mg_collection(&name, collection);
        /* db.getCollection("x") → its argument: the quoted name. */
        if (!name.failed) db_bson_put(&q, name.data + 17, name.used - 18);
        db_bson_free(&name);
    }
    mg_puts(&q, ")");
    mg_text_end(&q);
    status = q.failed ? DB_NOMEM : mg_run(s, (const char *)q.data, NULL, NULL, NULL);
    q.used = 0;
    if (status == DB_OK) {
        sprintf(index, "%.120s__id_", collection);
        mg_puts(&q, "CREATE UNIQUE INDEX ");
        mg_ident(&q, index);
        mg_puts(&q, " ON ");
        mg_ident(&q, collection);
        mg_puts(&q, " ((JSON_QUERY(doc, '$.\"_id\"')))");
        mg_text_end(&q);
        status = q.failed ? DB_NOMEM : mg_run(s, (const char *)q.data, NULL, NULL, NULL);
    }
    db_bson_free(&q);
    return status;
}

static db_status_t mg_sql(server_t *s, const char *sql)
{
    return mg_run(s, sql, NULL, NULL, NULL);
}

/* ---- the command ------------------------------------------------------------- */

typedef struct mg_section {
    char identifier[64];
    const unsigned char *data;     /* Documents one after another. */
    size_t size;
} mg_section_t;

typedef struct mg_command {
    const unsigned char *body;
    size_t body_size;
    mg_section_t sections[MONGO_SECTIONS];
    size_t nsections;
    const char *name;              /* The command: the body's first key. */
    char db[64];
    char collection[128];
} mg_command_t;

/* The documents of the command's field name: a document sequence named
 * so, or the body's array of them. *next walks them. */
typedef struct mg_docs {
    const unsigned char *data;
    size_t size, at;
    int array;                     /* An array element's values, not a sequence. */
} mg_docs_t;

static int mg_docs_of(const mg_command_t *m, const char *name, mg_docs_t *d)
{
    size_t i;
    mg_elem_t e;
    memset(d, 0, sizeof(*d));
    for (i = 0; i < m->nsections; i++)
        if (!strcmp(m->sections[i].identifier, name)) {
            d->data = m->sections[i].data;
            d->size = m->sections[i].size;
            return 1;
        }
    if (mg_find(m->body, m->body_size, name, &e) && e.type == 0x04) {
        d->data = e.value;
        d->size = e.size;
        d->array = 1;
        d->at = 4;
        return 1;
    }
    return 0;
}

static int mg_docs_next(mg_docs_t *d, const unsigned char **doc, size_t *n)
{
    if (d->array) {
        mg_elem_t e;
        if (!mg_next(d->data, d->size, &d->at, &e)) return 0;
        if (e.type != 0x03) return 0;
        *doc = e.value;
        *n = e.size;
        return 1;
    }
    if (d->at + 5 > d->size) return 0;
    *n = mg_le32(d->data + d->at);
    if (*n < 5 || *n > d->size - d->at) return 0;
    *doc = d->data + d->at;
    d->at += *n;
    return 1;
}

/* An empty document, for a missing filter. */
static const unsigned char mg_empty[5] = {5, 0, 0, 0, 0};

static void mg_sub(const mg_command_t *m, const char *key, const unsigned char **doc, size_t *n)
{
    mg_elem_t e;
    *doc = mg_empty;
    *n = 5;
    if (mg_find(m->body, m->body_size, key, &e) && e.type == 0x03) {
        *doc = e.value;
        *n = e.size;
    }
}

/* A reply's start: the document, its ok last (mg_ok). */
static size_t mg_begin_reply(db_bson_out_t *r)
{
    memset(r, 0, sizeof(*r));
    return mw_open(r);
}

static void mg_ok(server_t *s, client_t *c, db_bson_out_t *r, size_t at)
{
    mw_double(r, "ok", 1.0);
    mw_close(r, at);
    mg_send(s, c, r);
    db_bson_free(r);
}

/* ---- results ------------------------------------------------------------------ */

typedef struct mg_rows {
    db_bson_out_t docs;            /* BSON documents, one after another. */
    size_t count;
    const unsigned char *projection;
    size_t projection_size;
    int bad;
} mg_rows_t;

/* Whether path (dotted) is named by the projection, or leads to one. */
static int mg_projected(const unsigned char *spec, size_t n, const char *path, int *value, int *deeper)
{
    size_t at, len;
    mg_elem_t e;
    len = strlen(path);
    *deeper = 0;
    at = 4;
    while (mg_next(spec, n, &at, &e)) {
        if (!strcmp(e.key, path)) {
            *value = mg_truthy(&e);
            return 1;
        }
        if (!strncmp(e.key, path, len) && e.key[len] == '.') *deeper = 1;
    }
    return 0;
}

/* doc with the projection applied: include (fields named, _id unless it
 * is 0) or exclude (fields named 0), dotted paths into documents. */
static void mg_project(const unsigned char *spec, size_t sn, int include, const unsigned char *doc, size_t n,
                       const char *prefix, db_bson_out_t *out)
{
    size_t at, top;
    mg_elem_t e;
    top = mw_open(out);
    at = 4;
    while (mg_next(doc, n, &at, &e)) {
        char path[512];
        int value, deeper, named;
        if (strlen(prefix) + strlen(e.key) + 2 > sizeof(path)) continue;
        strcpy(path, prefix);
        if (*prefix) strcat(path, ".");
        strcat(path, e.key);
        named = mg_projected(spec, sn, path, &value, &deeper);
        if (include) {
            if (named && value) mw_elem(out, e.key, &e);
            else if (!named && !*prefix && !strcmp(e.key, "_id")) mw_elem(out, e.key, &e);
            else if (deeper && e.type == 0x03) {
                mw_key(out, 0x03, e.key);
                mg_project(spec, sn, include, e.value, e.size, path, out);
            }
        } else {
            if (named && !value) continue;
            if (deeper && e.type == 0x03) {
                mw_key(out, 0x03, e.key);
                mg_project(spec, sn, include, e.value, e.size, path, out);
            } else mw_elem(out, e.key, &e);
        }
    }
    mw_close(out, top);
}

/* Whether a projection includes (1) or excludes (0) fields. */
static int mg_including(const unsigned char *spec, size_t n)
{
    size_t at;
    mg_elem_t e;
    at = 4;
    while (mg_next(spec, n, &at, &e))
        if (strcmp(e.key, "_id")) return mg_truthy(&e);
    /* {_id: 0} alone excludes; {_id: 1} alone includes it only. */
    at = 4;
    if (mg_next(spec, n, &at, &e)) return mg_truthy(&e);
    return 0;
}

/* A row of the API's find (id, doc): its document as BSON. */
static db_status_t mg_doc_row(void *user, const db_batch_t *b, size_t r)
{
    mg_rows_t *rows;
    const db_vector_t *v;
    db_bson_out_t one;
    rows = (mg_rows_t *)user;
    v = &b->columns[b->column_count - 1];
    if (!v->valid[r] || !v->texts) return DB_OK;
    memset(&one, 0, sizeof(one));
    if (!db_json_to_bson(v->texts[r].data, v->texts[r].size, &one)) {
        db_bson_free(&one);
        rows->bad = 1;
        return DB_OK;
    }
    if (rows->projection && rows->projection_size > 5)
        mg_project(rows->projection, rows->projection_size, mg_including(rows->projection, rows->projection_size),
                   one.data, one.used, "", &rows->docs);
    else db_bson_put(&rows->docs, one.data, one.used);
    db_bson_free(&one);
    rows->count++;
    return rows->docs.failed ? DB_NOMEM : DB_OK;
}

/* The API's find(filter).sort(sort).skip(n).limit(n) into rows: 0 with
 * the reply sent. *missing: no such collection (no rows). */
static int mg_find_rows(server_t *s, client_t *c, const char *collection, const unsigned char *filter, size_t fn,
                        const unsigned char *sort, size_t sn, long skip, long limit, mg_rows_t *rows)
{
    db_bson_out_t q;
    db_status_t status;
    char number[48];
    memset(&q, 0, sizeof(q));
    mg_collection(&q, collection);
    mg_puts(&q, ".find(");
    if (!mg_json(&q, filter, fn)) {
        db_bson_free(&q);
        mg_error(s, c, 9, "a filter that is no sound BSON document");
        return 0;
    }
    mg_puts(&q, ")");
    if (sort && sn > 5) {
        mg_puts(&q, ".sort(");
        mg_json(&q, sort, sn);
        mg_puts(&q, ")");
    }
    if (skip > 0) {
        sprintf(number, ".skip(%ld)", skip);
        db_bson_put(&q, number, strlen(number));
    }
    if (limit > 0) {
        sprintf(number, ".limit(%ld)", limit);
        db_bson_put(&q, number, strlen(number));
    }
    mg_text_end(&q);
    status = q.failed ? DB_NOMEM : mg_run(s, (const char *)q.data, mg_doc_row, rows, NULL);
    db_bson_free(&q);
    if (status != DB_OK) {
        if (!strcmp(db_last_error(s->db)->sqlstate, "42P01")) return 1;
        mg_failed(s, c, status);
        return 0;
    }
    if (rows->bad) {
        mg_error(s, c, 1, "a document that does not read as BSON");
        return 0;
    }
    return 1;
}

static void mg_cursor_free(mongo_cursor_t *k)
{
    db_bson_free(&k->docs);
    free(k);
}

/* {cursor: {firstBatch|nextBatch: [...], id, ns}}: up to batch documents
 * (and 16 MB) of docs from *at; what is left kept as a cursor. */
static void mg_reply_batch(server_t *s, client_t *c, const char *ns, const unsigned char *docs, size_t size,
                           size_t *at, long batch, long id, int first)
{
    db_bson_out_t r;
    size_t top, cursor, array;
    long sent;
    top = mg_begin_reply(&r);
    cursor = mw_doc(&r, "cursor", 0);
    array = mw_doc(&r, first ? "firstBatch" : "nextBatch", 1);
    for (sent = 0; *at < size && (batch <= 0 || sent < batch); sent++) {
        unsigned long n;
        char key[24];
        n = mg_le32(docs + *at);
        if (sent && r.used + n > MONGO_MAX_BSON - 1024) break;
        mw_index(key, (unsigned long)sent);
        mw_key(&r, 0x03, key);
        db_bson_put(&r, docs + *at, n);
        *at += n;
    }
    mw_close(&r, array);
    if (*at < size && !id) {
        mongo_cursor_t *k;
        k = (mongo_cursor_t *)calloc(1, sizeof(*k));
        if (k) {
            db_bson_put(&k->docs, docs + *at, size - *at);
            if (k->docs.failed) {
                mg_cursor_free(k);
                k = NULL;
            }
        }
        if (k) {
            s->mongo_cursor_ids++;
            k->id = (long)s->mongo_cursor_ids;
            strncpy(k->ns, ns, sizeof(k->ns) - 1);
            k->next = c->mongo_cursors;
            c->mongo_cursors = k;
            id = k->id;
        }
    } else if (*at >= size) id = 0;
    mw_int64(&r, "id", id);
    mw_string(&r, "ns", ns);
    mw_close(&r, cursor);
    mg_ok(s, c, &r, top);
}

static void mg_ns(char *ns, size_t room, const char *db, const char *collection)
{
    sprintf(ns, "%.*s.%.*s", 63, db, (int)(room > 70 ? room - 70 : 0), collection);
}

static void mg_find_command(server_t *s, client_t *c, mg_command_t *m)
{
    const unsigned char *filter, *sort, *projection;
    size_t fn, sn, pn, at;
    long skip, limit, batch;
    mg_rows_t rows;
    char ns[200];
    int missing;
    mg_sub(m, "filter", &filter, &fn);
    mg_sub(m, "sort", &sort, &sn);
    mg_sub(m, "projection", &projection, &pn);
    mg_field_long(m->body, m->body_size, "skip", 0, &skip);
    mg_field_long(m->body, m->body_size, "limit", 0, &limit);
    mg_field_long(m->body, m->body_size, "batchSize", MONGO_FIRST_BATCH, &batch);
    if (limit < 0) limit = -limit;   /* a single batch of so many */
    if (!mg_use(s, c, m->db, 0, &missing)) return;
    memset(&rows, 0, sizeof(rows));
    rows.projection = projection;
    rows.projection_size = pn;
    if (!missing && !mg_find_rows(s, c, m->collection, filter, fn, sort, sn, skip, limit, &rows)) {
        db_bson_free(&rows.docs);
        return;
    }
    mg_ns(ns, sizeof(ns), m->db, m->collection);
    at = 0;
    if (mg_field_true(m->body, m->body_size, "singleBatch")) batch = 0;
    mg_reply_batch(s, c, ns, rows.docs.data, rows.docs.used, &at, batch,
                   mg_field_true(m->body, m->body_size, "singleBatch") ? -1 : 0, 1);
    db_bson_free(&rows.docs);
}

static void mg_get_more(server_t *s, client_t *c, mg_command_t *m)
{
    mg_elem_t e;
    mongo_cursor_t **p, *k;
    long id, batch;
    if (!mg_find(m->body, m->body_size, "getMore", &e)) {
        mg_error(s, c, 9, "getMore takes a cursor id");
        return;
    }
    id = mg_long(&e, 0);
    mg_field_long(m->body, m->body_size, "batchSize", 0, &batch);
    for (p = &c->mongo_cursors; *p && (*p)->id != id; p = &(*p)->next) {}
    if (!*p) {
        char message[80];
        sprintf(message, "cursor id %ld not found", id);
        mg_error(s, c, 43, message);
        return;
    }
    k = *p;
    mg_reply_batch(s, c, k->ns, k->docs.data, k->docs.used, &k->at, batch, k->id, 0);
    if (k->at >= k->docs.used) {
        *p = k->next;
        mg_cursor_free(k);
    }
}

static void mg_kill_cursors(server_t *s, client_t *c, mg_command_t *m)
{
    mg_elem_t e, id;
    db_bson_out_t r;
    size_t top, killed, at;
    unsigned long n;
    char key[24];
    top = mg_begin_reply(&r);
    killed = mw_doc(&r, "cursorsKilled", 1);
    n = 0;
    if (mg_find(m->body, m->body_size, "cursors", &e) && e.type == 0x04) {
        at = 4;
        while (mg_next(e.value, e.size, &at, &id)) {
            mongo_cursor_t **p;
            long want;
            want = mg_long(&id, 0);
            for (p = &c->mongo_cursors; *p; p = &(*p)->next)
                if ((*p)->id == want) {
                    mongo_cursor_t *k;
                    k = *p;
                    *p = k->next;
                    mg_cursor_free(k);
                    mw_index(key, n++);
                    mw_int64(&r, key, want);
                    break;
                }
        }
    }
    mw_close(&r, killed);
    mw_close(&r, mw_doc(&r, "cursorsNotFound", 1));
    mw_close(&r, mw_doc(&r, "cursorsAlive", 1));
    mw_close(&r, mw_doc(&r, "cursorsUnknown", 1));
    mg_ok(s, c, &r, top);
}

/* A transaction for a write command, unless one is open. */
static int mg_begin(server_t *s, client_t *c, int *opened)
{
    db_status_t status;
    *opened = 0;
    if (db_in_transaction(s->db)) return 1;
    status = mg_sql(s, "BEGIN");
    if (status != DB_OK) {
        mg_failed(s, c, status);
        return 0;
    }
    *opened = 1;
    return 1;
}

static void mg_rollback(server_t *s, int opened)
{
    if (opened && db_in_transaction(s->db)) (void)mg_sql(s, "ROLLBACK");
}

static int mg_commit(server_t *s, client_t *c, int opened)
{
    db_status_t status;
    if (!opened) return 1;
    status = mg_sql(s, "COMMIT");
    if (status != DB_OK) {
        mg_rollback(s, opened);
        mg_failed(s, c, status);
        return 0;
    }
    return 1;
}

/* The collection there, made when it is not. */
static int mg_ensure(server_t *s, client_t *c, const char *collection)
{
    int exists;
    db_status_t status;
    if (!mg_exists(s, c, collection, &exists)) return 0;
    if (exists) return 1;
    status = mg_create(s, collection);
    if (status != DB_OK) {
        mg_failed(s, c, status);
        return 0;
    }
    return 1;
}

/* A document's JSON, its _id first (a new ObjectId when it has none). */
static int mg_doc_json(db_bson_out_t *q, const unsigned char *doc, size_t n, int *has_id)
{
    mg_elem_t e;
    *has_id = mg_find(doc, n, "_id", &e);
    if (*has_id) return mg_json(q, doc, n);
    {
        db_bson_out_t with;
        unsigned char id[12];
        size_t top, at;
        mg_elem_t f;
        int ok;
        memset(&with, 0, sizeof(with));
        top = mw_open(&with);
        db_bson_object_id(id);
        mw_key(&with, 0x07, "_id");
        db_bson_put(&with, id, 12);
        at = 4;
        while (mg_next(doc, n, &at, &f)) mw_elem(&with, f.key, &f);
        mw_close(&with, top);
        ok = !with.failed && mg_json(q, with.data, with.used);
        db_bson_free(&with);
        return ok;
    }
}

typedef struct mg_write_error {
    long index, code;
    char message[200];
} mg_write_error_t;

static void mg_note_error(server_t *s, mg_write_error_t *w, long index)
{
    const db_error_t *e;
    e = db_last_error(s->db);
    w->index = index;
    w->code = mg_code_of(e->sqlstate[0] ? e->sqlstate : "XX000");
    if (w->code == 11000) sprintf(w->message, "E11000 duplicate key error: %.150s", e->message);
    else sprintf(w->message, "%.190s", e->message);
}

static void mg_write_errors(db_bson_out_t *r, const mg_write_error_t *w, size_t n)
{
    size_t i, array;
    char key[24];
    if (!n) return;
    array = mw_doc(r, "writeErrors", 1);
    for (i = 0; i < n; i++) {
        size_t one;
        mw_index(key, (unsigned long)i);
        one = mw_doc(r, key, 0);
        mw_int32(r, "index", w[i].index);
        mw_int32(r, "code", w[i].code);
        mw_string(r, "errmsg", w[i].message);
        mw_close(r, one);
    }
    mw_close(r, array);
}

/* A failed statement within a write: a wait rolls the command back (it
 * runs again); any other failure is the document's. 1 for the latter. */
static int mg_document_failed(server_t *s, client_t *c, db_status_t status, int opened)
{
    if (status == DB_BUSY) {
        int wait;
        wait = must_wait(s, c);
        if (wait) {
            mg_rollback(s, opened);
            return 0;
        }
    }
    return 1;
}

static void mg_insert(server_t *s, client_t *c, mg_command_t *m)
{
    mg_docs_t docs;
    const unsigned char *doc;
    size_t n, inserted, nerrors;
    int opened, ordered, missing, has_id;
    mg_write_error_t *errors;
    long index;
    db_bson_out_t r;
    size_t top;
    if (!mg_docs_of(m, "documents", &docs)) {
        mg_error(s, c, 9, "insert takes its documents");
        return;
    }
    ordered = 1;
    {
        mg_elem_t e;
        if (mg_find(m->body, m->body_size, "ordered", &e)) ordered = mg_truthy(&e);
    }
    if (!mg_use(s, c, m->db, 1, &missing)) return;
    if (!mg_begin(s, c, &opened)) return;
    if (!mg_ensure(s, c, m->collection)) {
        mg_rollback(s, opened);
        return;
    }
    errors = NULL;
    nerrors = inserted = 0;
    for (index = 0; mg_docs_next(&docs, &doc, &n); index++) {
        db_bson_out_t q;
        db_status_t status;
        size_t changed;
        memset(&q, 0, sizeof(q));
        mg_puts(&q, "SAVEPOINT mongo_doc");
        mg_text_end(&q);
        status = mg_sql(s, (const char *)q.data);
        q.used = 0;
        if (status == DB_OK) {
            mg_collection(&q, m->collection);
            mg_puts(&q, ".insertOne(");
            if (!mg_doc_json(&q, doc, n, &has_id)) {
                db_bson_free(&q);
                free(errors);
                mg_rollback(s, opened);
                mg_error(s, c, 9, "a document that is no sound BSON");
                return;
            }
            mg_puts(&q, ")");
            mg_text_end(&q);
            status = q.failed ? DB_NOMEM : mg_run(s, (const char *)q.data, NULL, NULL, &changed);
        }
        db_bson_free(&q);
        if (status == DB_OK) {
            inserted++;
            (void)mg_sql(s, "RELEASE SAVEPOINT mongo_doc");
            continue;
        }
        if (!mg_document_failed(s, c, status, opened)) {
            free(errors);
            return;
        }
        {
            mg_write_error_t *grown;
            grown = (mg_write_error_t *)realloc(errors, (nerrors + 1) * sizeof(*errors));
            if (grown) {
                errors = grown;
                mg_note_error(s, &errors[nerrors++], index);
            }
        }
        (void)mg_sql(s, "ROLLBACK TO SAVEPOINT mongo_doc");
        if (ordered) break;
    }
    if (!mg_commit(s, c, opened)) {
        free(errors);
        return;
    }
    top = mg_begin_reply(&r);
    mw_int32(&r, "n", (long)inserted);
    mg_write_errors(&r, errors, nerrors);
    free(errors);
    mg_ok(s, c, &r, top);
}

/* An update document's operators ($set...) or a replacement. */
static int mg_replacement(const unsigned char *u, size_t n)
{
    size_t at;
    mg_elem_t e;
    at = 4;
    while (mg_next(u, n, &at, &e))
        if (e.key[0] == '$') return 0;
    return 1;
}

/* u without $setOnInsert, and $setOnInsert's members, apart. */
static void mg_split_update(const unsigned char *u, size_t n, db_bson_out_t *rest, db_bson_out_t *on_insert)
{
    size_t at, top;
    mg_elem_t e;
    top = mw_open(rest);
    at = 4;
    while (mg_next(u, n, &at, &e)) {
        if (!strcmp(e.key, "$setOnInsert") && e.type == 0x03) db_bson_put(on_insert, e.value, e.size);
        else mw_elem(rest, e.key, &e);
    }
    mw_close(rest, top);
}

/* The value a filter member gives a field by equality: the value, or
 * $eq's; 0 for an operator or a dotted name. */
static int mg_equal_value(const mg_elem_t *e, mg_elem_t *value)
{
    if (e->key[0] == '$' || strchr(e->key, '.')) return 0;
    if (e->type == 0x03) {
        size_t k;
        mg_elem_t f;
        k = 4;
        if (mg_next(e->value, e->size, &k, &f) && f.key[0] == '$') {
            if (strcmp(f.key, "$eq")) return 0;
            *value = f;
            return 1;
        }
    }
    *value = *e;
    return 1;
}

/* The document an upsert inserts: its _id first (the filter's, then
 * $setOnInsert's, else a new ObjectId), then the filter's equalities and
 * $setOnInsert's members; the update applies to it after. */
static void mg_seed(const unsigned char *q, size_t qn, const unsigned char *on_insert, size_t on, db_bson_out_t *out,
                    mg_elem_t *id)
{
    size_t at, top;
    mg_elem_t e, v;
    int has_id;
    has_id = 0;
    top = mw_open(out);
    at = 4;
    while (!has_id && mg_next(q, qn, &at, &e))
        if (!strcmp(e.key, "_id") && mg_equal_value(&e, &v)) {
            mw_elem(out, "_id", &v);
            has_id = 1;
        }
    if (!has_id && on && mg_find(on_insert, on, "_id", &e)) {
        mw_elem(out, "_id", &e);
        has_id = 1;
    }
    if (!has_id) {
        unsigned char oid[12];
        db_bson_object_id(oid);
        mw_key(out, 0x07, "_id");
        db_bson_put(out, oid, 12);
    }
    at = 4;
    while (mg_next(q, qn, &at, &e))
        if (strcmp(e.key, "_id") && mg_equal_value(&e, &v)) mw_elem(out, e.key, &v);
    if (on) {
        at = 4;
        while (mg_next(on_insert, on, &at, &e))
            if (strcmp(e.key, "_id")) mw_elem(out, e.key, &e);
    }
    mw_close(out, top);
    if (!out->failed) (void)mg_find(out->data, out->used, "_id", id);
}

/* {_id: <id>} as a filter. */
static void mg_id_filter(const mg_elem_t *id, db_bson_out_t *out)
{
    size_t top;
    top = mw_open(out);
    mw_elem(out, "_id", id);
    mw_close(out, top);
}

/* The API's call collection.method(first[, second]) and the rows it changed. */
static db_status_t mg_call(server_t *s, const char *collection, const char *method, const unsigned char *first,
                           size_t fn, const unsigned char *second, size_t sn, size_t *changed)
{
    db_bson_out_t q;
    db_status_t status;
    memset(&q, 0, sizeof(q));
    mg_collection(&q, collection);
    mg_puts(&q, ".");
    db_bson_put(&q, method, strlen(method));
    mg_puts(&q, "(");
    if (!mg_json(&q, first, fn)) {
        db_bson_free(&q);
        return MG_UNSOUND;
    }
    if (second) {
        mg_puts(&q, ", ");
        if (!mg_json(&q, second, sn)) {
            db_bson_free(&q);
            return MG_UNSOUND;
        }
    }
    mg_puts(&q, ")");
    mg_text_end(&q);
    status = q.failed ? DB_NOMEM : mg_run(s, (const char *)q.data, NULL, NULL, changed);
    db_bson_free(&q);
    return status;
}

/* An upsert's insert: the seed, then the update on it. Its _id to id. */
static db_status_t mg_upsert(server_t *s, const char *collection, const unsigned char *q, size_t qn,
                             const unsigned char *u, size_t un, int replacement, db_bson_out_t *seed, mg_elem_t *id)
{
    db_bson_out_t rest, on_insert, filter;
    db_status_t status;
    size_t changed;
    memset(&rest, 0, sizeof(rest));
    memset(&on_insert, 0, sizeof(on_insert));
    memset(&filter, 0, sizeof(filter));
    if (replacement) {
        /* The replacement, with the filter's _id when it gives one. */
        mg_elem_t qid, f;
        size_t top, at;
        top = mw_open(seed);
        if (!mg_find(u, un, "_id", &f)) {
            if (mg_find(q, qn, "_id", &qid) && qid.type != 0x03) mw_elem(seed, "_id", &qid);
            else {
                unsigned char oid[12];
                db_bson_object_id(oid);
                mw_key(seed, 0x07, "_id");
                db_bson_put(seed, oid, 12);
            }
        }
        at = 4;
        while (mg_next(u, un, &at, &f)) mw_elem(seed, f.key, &f);
        mw_close(seed, top);
        if (seed->failed || !mg_find(seed->data, seed->used, "_id", id)) return DB_NOMEM;
        return mg_call(s, collection, "insertOne", seed->data, seed->used, NULL, 0, &changed);
    }
    mg_split_update(u, un, &rest, &on_insert);
    mg_seed(q, qn, on_insert.data, on_insert.used, seed, id);
    status = seed->failed || rest.failed ? DB_NOMEM :
             mg_call(s, collection, "insertOne", seed->data, seed->used, NULL, 0, &changed);
    if (status == DB_OK && rest.used > 5) {
        mg_id_filter(id, &filter);
        status = filter.failed ? DB_NOMEM :
                 mg_call(s, collection, "updateOne", filter.data, filter.used, rest.data, rest.used, &changed);
    }
    db_bson_free(&rest);
    db_bson_free(&on_insert);
    db_bson_free(&filter);
    return status;
}

static void mg_update(server_t *s, client_t *c, mg_command_t *m)
{
    mg_docs_t updates;
    const unsigned char *entry;
    size_t n, matched, nerrors, nupserted;
    int opened, ordered, missing, exists;
    long index;
    mg_write_error_t *errors;
    db_bson_out_t r, upserted;
    size_t top, array;
    if (!mg_docs_of(m, "updates", &updates)) {
        mg_error(s, c, 9, "update takes its updates");
        return;
    }
    ordered = 1;
    {
        mg_elem_t e;
        if (mg_find(m->body, m->body_size, "ordered", &e)) ordered = mg_truthy(&e);
    }
    if (!mg_use(s, c, m->db, 1, &missing)) return;
    if (!mg_begin(s, c, &opened)) return;
    if (!mg_exists(s, c, m->collection, &exists)) {
        mg_rollback(s, opened);
        return;
    }
    errors = NULL;
    nerrors = matched = nupserted = 0;
    memset(&upserted, 0, sizeof(upserted));
    array = mw_open(&upserted);
    for (index = 0; mg_docs_next(&updates, &entry, &n); index++) {
        mg_elem_t qe, ue;
        const unsigned char *q, *u;
        size_t qn, un, changed;
        int multi, upsert, replacement;
        db_status_t status;
        q = mg_empty;
        qn = 5;
        if (mg_find(entry, n, "q", &qe) && qe.type == 0x03) {
            q = qe.value;
            qn = qe.size;
        }
        if (!mg_find(entry, n, "u", &ue) || !mg_is_doc(&ue)) {
            mg_rollback(s, opened);
            free(errors);
            db_bson_free(&upserted);
            mg_error(s, c, 9, "an update needs u, an update document");
            return;
        }
        if (ue.type == 0x04) {
            mg_rollback(s, opened);
            free(errors);
            db_bson_free(&upserted);
            mg_error(s, c, 2, "an update pipeline is not supported here: write its operators");
            return;
        }
        u = ue.value;
        un = ue.size;
        multi = mg_field_true(entry, n, "multi");
        upsert = mg_field_true(entry, n, "upsert");
        replacement = mg_replacement(u, un);
        status = mg_sql(s, "SAVEPOINT mongo_doc");
        changed = 0;
        if (status == DB_OK && !exists && upsert) {
            status = mg_create(s, m->collection);
            if (status == DB_OK) exists = 1;
        }
        if (status == DB_OK && exists) {
            db_bson_out_t rest, on_insert;
            memset(&rest, 0, sizeof(rest));
            memset(&on_insert, 0, sizeof(on_insert));
            if (!replacement) mg_split_update(u, un, &rest, &on_insert);
            if (replacement) status = mg_call(s, m->collection, "replaceOne", q, qn, u, un, &changed);
            else if (rest.used > 5)
                status = mg_call(s, m->collection, multi ? "updateMany" : "updateOne", q, qn, rest.data, rest.used,
                                 &changed);
            else {
                /* Only $setOnInsert: the matches change nothing. */
                long count;
                db_bson_out_t text;
                memset(&text, 0, sizeof(text));
                mg_collection(&text, m->collection);
                mg_puts(&text, ".countDocuments(");
                mg_json(&text, q, qn);
                mg_puts(&text, ")");
                mg_text_end(&text);
                count = 0;
                status = text.failed ? DB_NOMEM : mg_run(s, (const char *)text.data, mg_count_row, &count, NULL);
                db_bson_free(&text);
                changed = (size_t)(count > 0 ? (multi ? count : 1) : 0);
            }
            db_bson_free(&rest);
            db_bson_free(&on_insert);
            if (status == MG_UNSOUND) {
                mg_rollback(s, opened);
                free(errors);
                db_bson_free(&upserted);
                mg_error(s, c, 9, "a filter or update that is no sound BSON");
                return;
            }
        }
        if (status == DB_OK && !changed && upsert) {
            db_bson_out_t seed;
            mg_elem_t id;
            memset(&seed, 0, sizeof(seed));
            status = mg_upsert(s, m->collection, q, qn, u, un, replacement, &seed, &id);
            if (status == DB_OK) {
                size_t one;
                char key[24];
                mw_index(key, (unsigned long)nupserted++);
                one = mw_doc(&upserted, key, 0);
                mw_int32(&upserted, "index", index);
                mw_elem(&upserted, "_id", &id);
                mw_close(&upserted, one);
            }
            db_bson_free(&seed);
        } else if (status == DB_OK) matched += changed;
        if (status == DB_OK) {
            (void)mg_sql(s, "RELEASE SAVEPOINT mongo_doc");
            continue;
        }
        if (!mg_document_failed(s, c, status, opened)) {
            free(errors);
            db_bson_free(&upserted);
            return;
        }
        {
            mg_write_error_t *grown;
            grown = (mg_write_error_t *)realloc(errors, (nerrors + 1) * sizeof(*errors));
            if (grown) {
                errors = grown;
                mg_note_error(s, &errors[nerrors++], index);
            }
        }
        (void)mg_sql(s, "ROLLBACK TO SAVEPOINT mongo_doc");
        if (ordered) break;
    }
    if (!mg_commit(s, c, opened)) {
        free(errors);
        db_bson_free(&upserted);
        return;
    }
    mw_close(&upserted, array);
    top = mg_begin_reply(&r);
    mw_int32(&r, "n", (long)(matched + nupserted));
    mw_int32(&r, "nModified", (long)matched);
    if (nupserted && !upserted.failed) {
        mw_key(&r, 0x04, "upserted");
        db_bson_put(&r, upserted.data, upserted.used);
    }
    mg_write_errors(&r, errors, nerrors);
    free(errors);
    db_bson_free(&upserted);
    mg_ok(s, c, &r, top);
}

static void mg_delete(server_t *s, client_t *c, mg_command_t *m)
{
    mg_docs_t deletes;
    const unsigned char *entry;
    size_t n, removed, nerrors;
    int opened, ordered, missing, exists;
    long index;
    mg_write_error_t *errors;
    db_bson_out_t r;
    size_t top;
    if (!mg_docs_of(m, "deletes", &deletes)) {
        mg_error(s, c, 9, "delete takes its deletes");
        return;
    }
    ordered = 1;
    {
        mg_elem_t e;
        if (mg_find(m->body, m->body_size, "ordered", &e)) ordered = mg_truthy(&e);
    }
    if (!mg_use(s, c, m->db, 0, &missing)) return;
    exists = 0;
    if (!missing && !mg_exists(s, c, m->collection, &exists)) return;
    if (!exists) {
        top = mg_begin_reply(&r);
        mw_int32(&r, "n", 0);
        mg_ok(s, c, &r, top);
        return;
    }
    if (!mg_begin(s, c, &opened)) return;
    errors = NULL;
    nerrors = removed = 0;
    for (index = 0; mg_docs_next(&deletes, &entry, &n); index++) {
        mg_elem_t qe;
        const unsigned char *q;
        size_t qn, changed;
        long limit;
        db_status_t status;
        q = mg_empty;
        qn = 5;
        if (mg_find(entry, n, "q", &qe) && qe.type == 0x03) {
            q = qe.value;
            qn = qe.size;
        }
        mg_field_long(entry, n, "limit", 0, &limit);
        status = mg_sql(s, "SAVEPOINT mongo_doc");
        if (status == DB_OK)
            status = mg_call(s, m->collection, limit == 1 ? "deleteOne" : "deleteMany", q, qn, NULL, 0, &changed);
        if (status == MG_UNSOUND) {
            mg_rollback(s, opened);
            free(errors);
            mg_error(s, c, 9, "a filter that is no sound BSON");
            return;
        }
        if (status == DB_OK) {
            removed += changed;
            (void)mg_sql(s, "RELEASE SAVEPOINT mongo_doc");
            continue;
        }
        if (!mg_document_failed(s, c, status, opened)) {
            free(errors);
            return;
        }
        {
            mg_write_error_t *grown;
            grown = (mg_write_error_t *)realloc(errors, (nerrors + 1) * sizeof(*errors));
            if (grown) {
                errors = grown;
                mg_note_error(s, &errors[nerrors++], index);
            }
        }
        (void)mg_sql(s, "ROLLBACK TO SAVEPOINT mongo_doc");
        if (ordered) break;
    }
    if (!mg_commit(s, c, opened)) {
        free(errors);
        return;
    }
    top = mg_begin_reply(&r);
    mw_int32(&r, "n", (long)removed);
    mg_write_errors(&r, errors, nerrors);
    free(errors);
    mg_ok(s, c, &r, top);
}

/* The API's countDocuments(filter) into *count; 0 with the reply sent. */
static int mg_count_of(server_t *s, client_t *c, const char *collection, const unsigned char *q, size_t qn,
                       long *count)
{
    db_bson_out_t text;
    db_status_t status;
    *count = 0;
    memset(&text, 0, sizeof(text));
    mg_collection(&text, collection);
    mg_puts(&text, ".countDocuments(");
    if (!mg_json(&text, q, qn)) {
        db_bson_free(&text);
        mg_error(s, c, 9, "a filter that is no sound BSON");
        return 0;
    }
    mg_puts(&text, ")");
    mg_text_end(&text);
    status = text.failed ? DB_NOMEM : mg_run(s, (const char *)text.data, mg_count_row, count, NULL);
    db_bson_free(&text);
    if (status != DB_OK) {
        if (!strcmp(db_last_error(s->db)->sqlstate, "42P01")) return 1;
        mg_failed(s, c, status);
        return 0;
    }
    return 1;
}

static void mg_count(server_t *s, client_t *c, mg_command_t *m)
{
    const unsigned char *q;
    size_t qn, top;
    long count, skip, limit;
    int missing;
    db_bson_out_t r;
    mg_sub(m, "query", &q, &qn);
    mg_field_long(m->body, m->body_size, "skip", 0, &skip);
    mg_field_long(m->body, m->body_size, "limit", 0, &limit);
    if (!mg_use(s, c, m->db, 0, &missing)) return;
    count = 0;
    if (!missing && !mg_count_of(s, c, m->collection, q, qn, &count)) return;
    count -= skip > 0 ? skip : 0;
    if (count < 0) count = 0;
    if (limit < 0) limit = -limit;
    if (limit > 0 && count > limit) count = limit;
    top = mg_begin_reply(&r);
    mw_int32(&r, "n", count);
    mg_ok(s, c, &r, top);
}

/* aggregate: the stages a find has ($match, $sort, $skip, $limit,
 * $project), and a count: $group of a constant _id with {$sum: 1}, as
 * drivers count documents. The full pipeline is the Document API's next
 * part. */
static void mg_aggregate(server_t *s, client_t *c, mg_command_t *m)
{
    mg_elem_t pipeline, stage, op;
    const unsigned char *match, *sort, *project;
    size_t mn, sn, pn, at, inner;
    long skip, limit, batch;
    int counting, missing;
    char count_field[128];
    mg_elem_t group_id;
    char ns[200];
    mg_rows_t rows;
    db_bson_out_t r;
    match = sort = project = mg_empty;
    mn = sn = pn = 5;
    skip = limit = 0;
    counting = 0;
    memset(&group_id, 0, sizeof(group_id));
    if (!mg_find(m->body, m->body_size, "pipeline", &pipeline) || pipeline.type != 0x04) {
        mg_error(s, c, 9, "aggregate takes a pipeline");
        return;
    }
    at = 4;
    while (mg_next(pipeline.value, pipeline.size, &at, &stage)) {
        if (stage.type != 0x03 || counting) goto unsupported;
        inner = 4;
        if (!mg_next(stage.value, stage.size, &inner, &op)) goto unsupported;
        if (!strcmp(op.key, "$match") && op.type == 0x03 && mn == 5 && sn == 5 && !skip && !limit) {
            match = op.value;
            mn = op.size;
        } else if (!strcmp(op.key, "$sort") && op.type == 0x03 && !skip && !limit) {
            sort = op.value;
            sn = op.size;
        } else if (!strcmp(op.key, "$skip") && !limit) skip += mg_long(&op, 0);
        else if (!strcmp(op.key, "$limit")) limit = limit ? (mg_long(&op, 0) < limit ? mg_long(&op, 0) : limit)
                                                        : mg_long(&op, 0);
        else if (!strcmp(op.key, "$project") && op.type == 0x03) {
            project = op.value;
            pn = op.size;
        } else if (!strcmp(op.key, "$group") && op.type == 0x03) {
            /* {_id: <constant>, n: {$sum: 1}} */
            size_t g;
            mg_elem_t f, sum;
            int fields;
            g = 4;
            fields = 0;
            while (mg_next(op.value, op.size, &g, &f)) {
                if (!strcmp(f.key, "_id")) {
                    if (f.type == 0x02 && mg_string(&f)[0] == '$') goto unsupported;
                    if (f.type == 0x03) goto unsupported;
                    group_id = f;
                } else {
                    size_t k;
                    k = 4;
                    if (f.type != 0x03 || !mg_next(f.value, f.size, &k, &sum) || strcmp(sum.key, "$sum") ||
                        mg_long(&sum, 0) != 1 || strlen(f.key) >= sizeof(count_field))
                        goto unsupported;
                    strcpy(count_field, f.key);
                    fields++;
                }
            }
            if (fields != 1 || !group_id.key) goto unsupported;
            counting = 1;
        } else goto unsupported;
    }
    if (!mg_use(s, c, m->db, 0, &missing)) return;
    mg_ns(ns, sizeof(ns), m->db, m->collection);
    if (counting) {
        long count;
        size_t top, cursor, array;
        count = 0;
        if (!missing && !mg_count_of(s, c, m->collection, match, mn, &count)) return;
        count -= skip;
        if (count < 0) count = 0;
        if (limit > 0 && count > limit) count = limit;
        top = mg_begin_reply(&r);
        cursor = mw_doc(&r, "cursor", 0);
        array = mw_doc(&r, "firstBatch", 1);
        if (count > 0) {
            size_t one;
            one = mw_doc(&r, "0", 0);
            mw_elem(&r, "_id", &group_id);
            mw_int32(&r, count_field, count);
            mw_close(&r, one);
        }
        mw_close(&r, array);
        mw_int64(&r, "id", 0);
        mw_string(&r, "ns", ns);
        mw_close(&r, cursor);
        mg_ok(s, c, &r, top);
        return;
    }
    memset(&rows, 0, sizeof(rows));
    rows.projection = pn > 5 ? project : NULL;
    rows.projection_size = pn;
    if (!missing && !mg_find_rows(s, c, m->collection, match, mn, sort, sn, skip, limit, &rows)) {
        db_bson_free(&rows.docs);
        return;
    }
    {
        mg_elem_t cursor, size;
        batch = MONGO_FIRST_BATCH;
        if (mg_find(m->body, m->body_size, "cursor", &cursor) && cursor.type == 0x03 &&
            mg_find(cursor.value, cursor.size, "batchSize", &size))
            batch = mg_long(&size, MONGO_FIRST_BATCH);
        at = 0;
        mg_reply_batch(s, c, ns, rows.docs.data, rows.docs.used, &at, batch, 0, 1);
    }
    db_bson_free(&rows.docs);
    return;
unsupported:
    mg_error(s, c, 2, "this aggregation stage is not supported here yet: $match, $sort, $skip, $limit and "
                      "$project run, and $group counting documents");
}

/* distinct: the values of a field across the documents a query finds,
 * arrays' elements one by one, each once. */
static void mg_distinct(server_t *s, client_t *c, mg_command_t *m)
{
    mg_elem_t key;
    const unsigned char *q, *doc;
    size_t qn, at, top, array;
    mg_rows_t rows;
    db_bson_out_t r, seen;
    unsigned long count;
    int missing;
    if (!mg_find(m->body, m->body_size, "key", &key) || key.type != 0x02) {
        mg_error(s, c, 9, "distinct takes a key");
        return;
    }
    mg_sub(m, "query", &q, &qn);
    if (!mg_use(s, c, m->db, 0, &missing)) return;
    memset(&rows, 0, sizeof(rows));
    if (!missing && !mg_find_rows(s, c, m->collection, q, qn, NULL, 0, 0, 0, &rows)) {
        db_bson_free(&rows.docs);
        return;
    }
    top = mg_begin_reply(&r);
    array = mw_doc(&r, "values", 1);
    memset(&seen, 0, sizeof(seen));
    count = 0;
    for (at = 0; at + 4 <= rows.docs.used; at += mg_le32(rows.docs.data + at)) {
        const unsigned char *here;
        size_t here_n;
        char path[256], *part, *dot;
        mg_elem_t e;
        int found;
        doc = rows.docs.data + at;
        here = doc;
        here_n = mg_le32(doc);
        strncpy(path, mg_string(&key), sizeof(path) - 1);
        path[sizeof(path) - 1] = '\0';
        found = 0;
        for (part = path;; part = dot + 1) {
            dot = strchr(part, '.');
            if (dot) *dot = '\0';
            if (!mg_find(here, here_n, part, &e)) break;
            if (!dot) {
                found = 1;
                break;
            }
            if (e.type != 0x03) break;
            here = e.value;
            here_n = e.size;
        }
        if (!found) continue;
        {
            mg_elem_t one, items[1];
            size_t k;
            int is_array;
            is_array = e.type == 0x04;
            k = 4;
            items[0] = e;
            for (;;) {
                size_t s2;
                int dup;
                if (is_array) {
                    if (!mg_next(e.value, e.size, &k, &one)) break;
                } else one = items[0];
                /* Seen: the type and bytes of each value. */
                dup = 0;
                for (s2 = 0; s2 + 5 <= seen.used;) {
                    unsigned long len;
                    len = mg_le32(seen.data + s2);
                    if (seen.data[s2 + 4] == one.type && len == one.size + 1 &&
                        !memcmp(seen.data + s2 + 5, one.value, one.size)) {
                        dup = 1;
                        break;
                    }
                    s2 += 4 + len;
                }
                if (!dup) {
                    char index[24];
                    unsigned char t;
                    mg_put_le(&seen, (unsigned long)one.size + 1, 4);
                    t = (unsigned char)one.type;
                    db_bson_put(&seen, &t, 1);
                    db_bson_put(&seen, one.value, one.size);
                    mw_index(index, count++);
                    mw_elem(&r, index, &one);
                }
                if (!is_array) break;
            }
        }
    }
    mw_close(&r, array);
    db_bson_free(&seen);
    db_bson_free(&rows.docs);
    mg_ok(s, c, &r, top);
}

/* findAndModify: the first document (by sort) the query finds, removed,
 * replaced or updated (by its _id), before or after (new). */
static void mg_find_and_modify(server_t *s, client_t *c, mg_command_t *m)
{
    const unsigned char *q, *sort, *fields;
    size_t qn, sn, fn, top;
    mg_elem_t ue, id;
    int removing, after, upsert, opened, missing, replacement, has_update;
    mg_rows_t rows, again;
    db_bson_out_t r, filter, seed;
    db_status_t status;
    size_t changed;
    mg_sub(m, "query", &q, &qn);
    mg_sub(m, "sort", &sort, &sn);
    mg_sub(m, "fields", &fields, &fn);
    removing = mg_field_true(m->body, m->body_size, "remove");
    after = mg_field_true(m->body, m->body_size, "new");
    upsert = mg_field_true(m->body, m->body_size, "upsert");
    has_update = mg_find(m->body, m->body_size, "update", &ue) && mg_is_doc(&ue);
    if (removing == has_update) {
        mg_error(s, c, 9, "findAndModify takes remove or update");
        return;
    }
    if (has_update && ue.type == 0x04) {
        mg_error(s, c, 2, "an update pipeline is not supported here: write its operators");
        return;
    }
    replacement = has_update && mg_replacement(ue.value, ue.size);
    if (!mg_use(s, c, m->db, !removing && upsert, &missing)) return;
    memset(&rows, 0, sizeof(rows));
    memset(&again, 0, sizeof(again));
    memset(&filter, 0, sizeof(filter));
    memset(&seed, 0, sizeof(seed));
    if (!mg_begin(s, c, &opened)) return;
    if (!missing && !mg_find_rows(s, c, m->collection, q, qn, sort, sn, 0, 1, &rows)) {
        mg_rollback(s, opened);
        db_bson_free(&rows.docs);
        return;
    }
    status = DB_OK;
    changed = 0;
    memset(&id, 0, sizeof(id));
    if (rows.count) {
        if (!mg_find(rows.docs.data, rows.docs.used, "_id", &id)) {
            mg_rollback(s, opened);
            db_bson_free(&rows.docs);
            mg_error(s, c, 2, "findAndModify needs the document's _id");
            return;
        }
        mg_id_filter(&id, &filter);
        if (removing) status = mg_call(s, m->collection, "deleteOne", filter.data, filter.used, NULL, 0, &changed);
        else {
            db_bson_out_t rest, on_insert;
            memset(&rest, 0, sizeof(rest));
            memset(&on_insert, 0, sizeof(on_insert));
            if (replacement)
                status = mg_call(s, m->collection, "replaceOne", filter.data, filter.used, ue.value, ue.size,
                                 &changed);
            else {
                mg_split_update(ue.value, ue.size, &rest, &on_insert);
                if (rest.used > 5)
                    status = mg_call(s, m->collection, "updateOne", filter.data, filter.used, rest.data, rest.used,
                                     &changed);
                changed = 1;
            }
            db_bson_free(&rest);
            db_bson_free(&on_insert);
        }
    } else if (!removing && upsert) {
        int exists;
        exists = 0;
        if (!mg_exists(s, c, m->collection, &exists)) {
            mg_rollback(s, opened);
            db_bson_free(&rows.docs);
            return;
        }
        if (!exists) status = mg_create(s, m->collection);
        if (status == DB_OK)
            status = mg_upsert(s, m->collection, q, qn, ue.value, ue.size, replacement, &seed, &id);
        if (status == DB_OK) {
            db_bson_free(&filter);
            memset(&filter, 0, sizeof(filter));
            mg_id_filter(&id, &filter);
        }
    }
    if (status != DB_OK) {
        if (status == DB_BUSY && must_wait(s, c)) mg_rollback(s, opened);
        else {
            const db_error_t *e;
            e = db_last_error(s->db);
            mg_rollback(s, opened);
            if (status == MG_UNSOUND) mg_error(s, c, 9, "a query or update that is no sound BSON");
            else mongo_state_error(c, e->sqlstate[0] ? e->sqlstate : "XX000", e->message);
        }
        db_bson_free(&rows.docs);
        db_bson_free(&filter);
        db_bson_free(&seed);
        return;
    }
    /* The document after: read again by its _id. */
    if (after && !removing && (rows.count || upsert)) {
        again.projection = fn > 5 ? fields : NULL;
        again.projection_size = fn;
        if (!mg_find_rows(s, c, m->collection, filter.data, filter.used, NULL, 0, 0, 1, &again)) {
            mg_rollback(s, opened);
            db_bson_free(&rows.docs);
            db_bson_free(&filter);
            db_bson_free(&seed);
            db_bson_free(&again.docs);
            return;
        }
    }
    if (!mg_commit(s, c, opened)) {
        db_bson_free(&rows.docs);
        db_bson_free(&filter);
        db_bson_free(&seed);
        db_bson_free(&again.docs);
        return;
    }
    top = mg_begin_reply(&r);
    {
        size_t le;
        le = mw_doc(&r, "lastErrorObject", 0);
        mw_int32(&r, "n", rows.count || (!removing && upsert) ? 1 : 0);
        if (!removing) mw_bool(&r, "updatedExisting", rows.count > 0);
        if (!rows.count && !removing && upsert && id.key) mw_elem(&r, "upserted", &id);
        mw_close(&r, le);
    }
    if (after && again.count) {
        mw_key(&r, 0x03, "value");
        db_bson_put(&r, again.docs.data, again.docs.used);
    } else if (!after && rows.count) {
        mw_key(&r, 0x03, "value");
        if (fn > 5) {
            db_bson_out_t projected;
            memset(&projected, 0, sizeof(projected));
            mg_project(fields, fn, mg_including(fields, fn), rows.docs.data, rows.docs.used, "", &projected);
            db_bson_put(&r, projected.data, projected.used);
            db_bson_free(&projected);
        } else db_bson_put(&r, rows.docs.data, rows.docs.used);
    } else {
        mw_key(&r, 0x0A, "value");
    }
    db_bson_free(&rows.docs);
    db_bson_free(&filter);
    db_bson_free(&seed);
    db_bson_free(&again.docs);
    mg_ok(s, c, &r, top);
}

/* ---- the catalog ------------------------------------------------------------- */

typedef struct mg_names {
    db_bson_out_t *r;
    unsigned long count;
    int databases, name_only;
    const char *want;
} mg_names_t;

static db_status_t mg_name_row(void *user, const db_batch_t *b, size_t row)
{
    mg_names_t *n;
    const db_vector_t *v;
    char name[256], key[24];
    size_t one, size;
    n = (mg_names_t *)user;
    v = &b->columns[0];
    if (!v->valid[row] || !v->texts) return DB_OK;
    size = v->texts[row].size < sizeof(name) - 1 ? v->texts[row].size : sizeof(name) - 1;
    memcpy(name, v->texts[row].data, size);
    name[size] = '\0';
    if (n->want && strcmp(n->want, name)) return DB_OK;
    mw_index(key, n->count++);
    one = mw_doc(n->r, key, 0);
    mw_string(n->r, "name", name);
    if (n->databases) {
        mw_double(n->r, "sizeOnDisk", 0.0);
        mw_bool(n->r, "empty", 0);
    } else {
        mw_string(n->r, "type", "collection");
        if (!n->name_only) {
            size_t options, info, index, key_doc;
            options = mw_doc(n->r, "options", 0);
            mw_close(n->r, options);
            info = mw_doc(n->r, "info", 0);
            mw_bool(n->r, "readOnly", 0);
            mw_close(n->r, info);
            index = mw_doc(n->r, "idIndex", 0);
            mw_int32(n->r, "v", 2);
            key_doc = mw_doc(n->r, "key", 0);
            mw_int32(n->r, "_id", 1);
            mw_close(n->r, key_doc);
            mw_string(n->r, "name", "_id_");
            mw_close(n->r, index);
        }
    }
    mw_close(n->r, one);
    return n->r->failed ? DB_NOMEM : DB_OK;
}

/* A collection: a table of the API's two columns, id and doc. */
#define MG_COLLECTIONS "SELECT t.table_name FROM information_schema.tables t WHERE t.table_schema = %s AND " \
    "(SELECT count(*) FROM information_schema.columns k WHERE k.table_schema = t.table_schema AND " \
    "k.table_name = t.table_name) = 2 AND EXISTS (SELECT 1 FROM information_schema.columns k WHERE " \
    "k.table_schema = t.table_schema AND k.table_name = t.table_name AND k.column_name = 'doc') ORDER BY 1"

static void mg_list_collections(server_t *s, client_t *c, mg_command_t *m)
{
    db_bson_out_t r, q, name;
    size_t top, cursor, array;
    mg_names_t n;
    db_status_t status;
    char ns[200];
    const unsigned char *filter;
    size_t fn;
    mg_elem_t want;
    mg_sub(m, "filter", &filter, &fn);
    memset(&q, 0, sizeof(q));
    memset(&name, 0, sizeof(name));
    mg_literal(&name, m->db);
    mg_text_end(&name);
    {
        char *sql;
        sql = (char *)malloc(strlen(MG_COLLECTIONS) + name.used + 8);
        if (!sql) {
            db_bson_free(&name);
            mg_error(s, c, 1, "out of memory");
            return;
        }
        sprintf(sql, MG_COLLECTIONS, (const char *)name.data);
        top = mg_begin_reply(&r);
        cursor = mw_doc(&r, "cursor", 0);
        array = mw_doc(&r, "firstBatch", 1);
        memset(&n, 0, sizeof(n));
        n.r = &r;
        n.name_only = mg_field_true(m->body, m->body_size, "nameOnly");
        n.want = mg_find(filter, fn, "name", &want) && want.type == 0x02 ? mg_string(&want) : NULL;
        status = mg_run(s, sql, mg_name_row, &n, NULL);
        free(sql);
    }
    db_bson_free(&name);
    db_bson_free(&q);
    if (status != DB_OK) {
        db_bson_free(&r);
        mg_failed(s, c, status);
        return;
    }
    mw_close(&r, array);
    mw_int64(&r, "id", 0);
    mg_ns(ns, sizeof(ns), m->db, "$cmd.listCollections");
    mw_string(&r, "ns", ns);
    mw_close(&r, cursor);
    mg_ok(s, c, &r, top);
}

static void mg_list_databases(server_t *s, client_t *c, mg_command_t *m)
{
    db_bson_out_t r;
    size_t top, array;
    mg_names_t n;
    db_status_t status;
    top = mg_begin_reply(&r);
    array = mw_doc(&r, "databases", 1);
    memset(&n, 0, sizeof(n));
    n.r = &r;
    n.databases = 1;
    status = mg_run(s, "SELECT schema_name FROM information_schema.schemata WHERE schema_name NOT IN "
                       "('information_schema', 'pg_catalog', 'dsadb', 'cql') ORDER BY 1", mg_name_row, &n, NULL);
    (void)m;
    if (status != DB_OK) {
        db_bson_free(&r);
        mg_failed(s, c, status);
        return;
    }
    mw_close(&r, array);
    mw_double(&r, "totalSize", 0.0);
    mg_ok(s, c, &r, top);
}

static void mg_create_command(server_t *s, client_t *c, mg_command_t *m)
{
    db_bson_out_t r;
    size_t top;
    int exists, opened, missing;
    db_status_t status;
    if (!mg_use(s, c, m->db, 1, &missing)) return;
    if (!mg_exists(s, c, m->collection, &exists)) return;
    if (exists) {
        char message[240];
        sprintf(message, "Collection %.60s.%.120s already exists.", m->db, m->collection);
        mg_error(s, c, 48, message);
        return;
    }
    if (!mg_begin(s, c, &opened)) return;
    status = mg_create(s, m->collection);
    if (status != DB_OK) {
        mg_rollback(s, opened);
        mg_failed(s, c, status);
        return;
    }
    if (!mg_commit(s, c, opened)) return;
    top = mg_begin_reply(&r);
    mg_ok(s, c, &r, top);
}

static void mg_drop(server_t *s, client_t *c, mg_command_t *m)
{
    db_bson_out_t r, q;
    size_t top;
    int exists, missing;
    db_status_t status;
    char ns[200];
    if (!mg_use(s, c, m->db, 0, &missing)) return;
    exists = 0;
    if (!missing && !mg_exists(s, c, m->collection, &exists)) return;
    if (exists) {
        memset(&q, 0, sizeof(q));
        mg_collection(&q, m->collection);
        mg_puts(&q, ".drop()");
        mg_text_end(&q);
        status = q.failed ? DB_NOMEM : mg_sql(s, (const char *)q.data);
        db_bson_free(&q);
        if (status != DB_OK) {
            mg_failed(s, c, status);
            return;
        }
    }
    top = mg_begin_reply(&r);
    mg_ns(ns, sizeof(ns), m->db, m->collection);
    mw_string(&r, "ns", ns);
    mw_int32(&r, "nIndexesWas", exists ? 1 : 0);
    mg_ok(s, c, &r, top);
}

static void mg_drop_database(server_t *s, client_t *c, mg_command_t *m)
{
    db_bson_out_t r, q;
    size_t top;
    db_status_t status;
    memset(&q, 0, sizeof(q));
    mg_puts(&q, "DROP SCHEMA IF EXISTS ");
    mg_ident(&q, m->db);
    mg_puts(&q, " CASCADE");
    mg_text_end(&q);
    if (!strcmp(c->mongo_db, m->db)) (void)mg_sql(s, "SET SCHEMA 'public'");
    c->mongo_db[0] = '\0';
    status = q.failed ? DB_NOMEM : mg_sql(s, (const char *)q.data);
    db_bson_free(&q);
    if (status != DB_OK) {
        mg_failed(s, c, status);
        return;
    }
    top = mg_begin_reply(&r);
    mw_string(&r, "dropped", m->db);
    mg_ok(s, c, &r, top);
}

static void mg_create_indexes(server_t *s, client_t *c, mg_command_t *m)
{
    mg_elem_t indexes, one, key, field;
    db_bson_out_t r;
    size_t top, at, k;
    int opened, missing;
    long made;
    if (!mg_find(m->body, m->body_size, "indexes", &indexes) || indexes.type != 0x04) {
        mg_error(s, c, 9, "createIndexes takes its indexes");
        return;
    }
    if (!mg_use(s, c, m->db, 1, &missing)) return;
    if (!mg_begin(s, c, &opened)) return;
    if (!mg_ensure(s, c, m->collection)) {
        mg_rollback(s, opened);
        return;
    }
    made = 0;
    at = 4;
    while (mg_next(indexes.value, indexes.size, &at, &one)) {
        db_bson_out_t keys, numbers;
        size_t kt, nt;
        int numeric;
        db_status_t status;
        size_t changed;
        if (one.type != 0x03 || !mg_find(one.value, one.size, "key", &key) || key.type != 0x03) {
            mg_rollback(s, opened);
            mg_error(s, c, 9, "an index takes a key");
            return;
        }
        /* {field: 1}: the API's index of each field's text; an _id is
         * there already. */
        memset(&keys, 0, sizeof(keys));
        memset(&numbers, 0, sizeof(numbers));
        kt = mw_open(&keys);
        nt = mw_open(&numbers);
        numeric = 0;
        k = 4;
        while (mg_next(key.value, key.size, &k, &field)) {
            if (!strcmp(field.key, "_id")) continue;
            if (field.type == 0x02) {
                db_bson_free(&keys);
                db_bson_free(&numbers);
                mg_rollback(s, opened);
                mg_error(s, c, 2, "only ascending and descending indexes here (text, 2dsphere and hashed are not)");
                return;
            }
            mw_int32(&keys, field.key, 1);
        }
        mw_close(&keys, kt);
        mw_string(&numbers, "kind", numeric ? "number" : "text");
        mw_close(&numbers, nt);
        status = DB_OK;
        if (keys.used > 5) {
            status = mg_call(s, m->collection, "createIndex", keys.data, keys.used, numbers.data, numbers.used,
                             &changed);
            if (status != DB_OK && !strcmp(db_last_error(s->db)->sqlstate, "42P07")) status = DB_OK;
            else if (status == DB_OK) made++;
        }
        db_bson_free(&keys);
        db_bson_free(&numbers);
        if (status != DB_OK) {
            mg_rollback(s, opened);
            mg_failed(s, c, status);
            return;
        }
    }
    if (!mg_commit(s, c, opened)) return;
    top = mg_begin_reply(&r);
    mw_int32(&r, "numIndexesBefore", 1);
    mw_int32(&r, "numIndexesAfter", 1 + made);
    mw_bool(&r, "createdCollectionAutomatically", 0);
    mg_ok(s, c, &r, top);
}

static db_status_t mg_index_row(void *user, const db_batch_t *b, size_t row)
{
    mg_names_t *n;
    const db_vector_t *v;
    char name[200], key[24];
    size_t one, size, kd;
    n = (mg_names_t *)user;
    v = &b->columns[0];
    if (!v->valid[row] || !v->texts) return DB_OK;
    size = v->texts[row].size < sizeof(name) - 1 ? v->texts[row].size : sizeof(name) - 1;
    memcpy(name, v->texts[row].data, size);
    name[size] = '\0';
    mw_index(key, n->count++);
    one = mw_doc(n->r, key, 0);
    mw_int32(n->r, "v", 2);
    kd = mw_doc(n->r, "key", 0);
    {
        /* collection_field_1[_field_1...]: its fields again. */
        const char *at, *end;
        size_t base;
        base = strlen(n->want) + 1;
        at = strlen(name) > base ? name + base : "";
        while (*at) {
            char field[128];
            size_t len;
            end = strstr(at, "_1");
            if (!end) break;
            len = (size_t)(end - at) < sizeof(field) - 1 ? (size_t)(end - at) : sizeof(field) - 1;
            memcpy(field, at, len);
            field[len] = '\0';
            if (strcmp(field, "number")) mw_int32(n->r, field, 1);
            at = end + 2;
            if (*at == '_') at++;
        }
    }
    mw_close(n->r, kd);
    mw_string(n->r, "name", name);
    mw_close(n->r, one);
    return n->r->failed ? DB_NOMEM : DB_OK;
}

static void mg_list_indexes(server_t *s, client_t *c, mg_command_t *m)
{
    db_bson_out_t r, q;
    size_t top, cursor, array, one, kd;
    mg_names_t n;
    db_status_t status;
    int missing, exists;
    char ns[200];
    if (!mg_use(s, c, m->db, 0, &missing)) return;
    exists = 0;
    if (!missing && !mg_exists(s, c, m->collection, &exists)) return;
    if (!exists) {
        char message[240];
        sprintf(message, "ns does not exist: %.60s.%.120s", m->db, m->collection);
        mg_error(s, c, 26, message);
        return;
    }
    top = mg_begin_reply(&r);
    cursor = mw_doc(&r, "cursor", 0);
    array = mw_doc(&r, "firstBatch", 1);
    one = mw_doc(&r, "0", 0);
    mw_int32(&r, "v", 2);
    kd = mw_doc(&r, "key", 0);
    mw_int32(&r, "_id", 1);
    mw_close(&r, kd);
    mw_string(&r, "name", "_id_");
    mw_close(&r, one);
    memset(&n, 0, sizeof(n));
    n.r = &r;
    n.count = 1;
    n.want = m->collection;
    memset(&q, 0, sizeof(q));
    mg_puts(&q, "SELECT indexname FROM pg_indexes WHERE schemaname = ");
    mg_literal(&q, m->db);
    mg_puts(&q, " AND tablename = ");
    mg_literal(&q, m->collection);
    mg_puts(&q, " AND indexname NOT LIKE '%__id_' AND indexname NOT LIKE 'pk_%' ORDER BY 1");
    mg_text_end(&q);
    status = q.failed ? DB_NOMEM : mg_run(s, (const char *)q.data, mg_index_row, &n, NULL);
    db_bson_free(&q);
    if (status != DB_OK) {
        db_bson_free(&r);
        mg_failed(s, c, status);
        return;
    }
    mw_close(&r, array);
    mw_int64(&r, "id", 0);
    mg_ns(ns, sizeof(ns), m->db, m->collection);
    mw_string(&r, "ns", ns);
    mw_close(&r, cursor);
    mg_ok(s, c, &r, top);
}

static void mg_drop_indexes(server_t *s, client_t *c, mg_command_t *m)
{
    mg_elem_t index;
    db_bson_out_t r, q;
    size_t top;
    db_status_t status;
    int missing;
    if (!mg_find(m->body, m->body_size, "index", &index)) {
        mg_error(s, c, 9, "dropIndexes takes an index");
        return;
    }
    if (!mg_use(s, c, m->db, 0, &missing)) return;
    if (index.type == 0x02 && strcmp(mg_string(&index), "*")) {
        memset(&q, 0, sizeof(q));
        mg_puts(&q, "DROP INDEX ");
        mg_ident(&q, mg_string(&index));
        mg_text_end(&q);
        status = q.failed ? DB_NOMEM : mg_sql(s, (const char *)q.data);
        db_bson_free(&q);
        if (status != DB_OK) {
            if (!strcmp(db_last_error(s->db)->sqlstate, "42704") || !strcmp(db_last_error(s->db)->sqlstate, "42P01"))
                mg_error(s, c, 27, "index not found");
            else mg_failed(s, c, status);
            return;
        }
    } else if (index.type != 0x02) {
        mg_error(s, c, 2, "dropIndexes takes an index by its name here");
        return;
    }
    top = mg_begin_reply(&r);
    mw_int32(&r, "nIndexesWas", 1);
    mg_ok(s, c, &r, top);
}

/* ---- the handshake and the commands that answer alone ------------------------- */

static void mg_hello(server_t *s, client_t *c, int legacy_name)
{
    db_bson_out_t r;
    size_t top;
    struct timeval now;
    top = mg_begin_reply(&r);
    if (legacy_name) mw_bool(&r, "ismaster", 1);
    else mw_bool(&r, "isWritablePrimary", 1);
    mw_bool(&r, "helloOk", 1);
    mw_int32(&r, "maxBsonObjectSize", (long)MONGO_MAX_BSON);
    mw_int32(&r, "maxMessageSizeBytes", (long)MONGO_MAX_MESSAGE);
    mw_int32(&r, "maxWriteBatchSize", 100000);
    gettimeofday(&now, NULL);
    mw_date(&r, "localTime", (long)now.tv_sec * 1000L + (long)(now.tv_usec / 1000));
    mw_int32(&r, "logicalSessionTimeoutMinutes", 30);
    mw_int32(&r, "connectionId", c->pid);
    mw_int32(&r, "minWireVersion", 0);
    mw_int32(&r, "maxWireVersion", MONGO_WIRE_VERSION);
    mw_bool(&r, "readOnly", 0);
    mg_ok(s, c, &r, top);
}

static void mg_build_info(server_t *s, client_t *c)
{
    db_bson_out_t r;
    size_t top, array;
    top = mg_begin_reply(&r);
    mw_string(&r, "version", "7.0.0");
    mw_string(&r, "gitVersion", "dsadb");
    array = mw_doc(&r, "versionArray", 1);
    mw_int32(&r, "0", 7);
    mw_int32(&r, "1", 0);
    mw_int32(&r, "2", 0);
    mw_int32(&r, "3", 0);
    mw_close(&r, array);
    mw_int32(&r, "bits", 64);
    mw_bool(&r, "debug", 0);
    mw_int32(&r, "maxBsonObjectSize", (long)MONGO_MAX_BSON);
    mg_ok(s, c, &r, top);
}

static void mg_simple(server_t *s, client_t *c, const char *field, const char *value)
{
    db_bson_out_t r;
    size_t top;
    top = mg_begin_reply(&r);
    if (field) mw_string(&r, field, value);
    mg_ok(s, c, &r, top);
}

static void mg_connection_status(server_t *s, client_t *c)
{
    db_bson_out_t r;
    size_t top, info;
    top = mg_begin_reply(&r);
    info = mw_doc(&r, "authInfo", 0);
    mw_close(&r, mw_doc(&r, "authenticatedUsers", 1));
    mw_close(&r, mw_doc(&r, "authenticatedUserRoles", 1));
    mw_close(&r, info);
    mg_ok(s, c, &r, top);
}

/* The command a body names: its first key, and its collection when that
 * key's value is a string. */
static int mg_read_command(mg_command_t *m)
{
    size_t at;
    mg_elem_t e;
    at = 4;
    if (!mg_next(m->body, m->body_size, &at, &e)) return 0;
    m->name = e.key;
    m->collection[0] = '\0';
    if (e.type == 0x02 && strlen(mg_string(&e)) < sizeof(m->collection)) strcpy(m->collection, mg_string(&e));
    strcpy(m->db, "test");
    if (mg_find(m->body, m->body_size, "$db", &e) && e.type == 0x02 && strlen(mg_string(&e)) < sizeof(m->db))
        strcpy(m->db, mg_string(&e));
    return 1;
}

static int mg_is(const char *a, const char *b)
{
    for (; *a && *b; a++, b++)
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
    return !*a && !*b;
}

static void mg_command(server_t *s, client_t *c, mg_command_t *m)
{
    const char *name;
    if (!mg_read_command(m)) {
        mg_error(s, c, 9, "an empty command");
        return;
    }
    name = m->name;
    activity_start(s, c, 'Q', name, strlen(name));
    {
        mg_elem_t e;
        if (mg_find(m->body, m->body_size, "startTransaction", &e) || mg_find(m->body, m->body_size, "txnNumber", &e)) {
            mg_error(s, c, 20, "Transaction numbers are only allowed on a replica set member or mongos");
            return;
        }
    }
    if (mg_is(name, "hello")) mg_hello(s, c, 0);
    else if (mg_is(name, "isMaster")) mg_hello(s, c, 1);
    else if (mg_is(name, "ping") || mg_is(name, "endSessions") || mg_is(name, "killAllSessions") ||
             mg_is(name, "refreshSessions") || mg_is(name, "getParameter") || mg_is(name, "getCmdLineOpts") ||
             mg_is(name, "logout") || mg_is(name, "setParameter") || mg_is(name, "getLog"))
        mg_simple(s, c, NULL, NULL);
    else if (mg_is(name, "buildInfo")) mg_build_info(s, c);
    else if (mg_is(name, "whatsmyuri")) {
        char you[96];
        sprintf(you, "%.60s:%d", c->addr[0] ? c->addr : "127.0.0.1", c->port);
        mg_simple(s, c, "you", you);
    } else if (mg_is(name, "connectionStatus")) mg_connection_status(s, c);
    else if (mg_is(name, "hostInfo") || mg_is(name, "serverStatus") || mg_is(name, "dbStats") ||
             mg_is(name, "collStats") || mg_is(name, "getFreeMonitoringStatus"))
        mg_simple(s, c, "host", "dsadb");
    else if (mg_is(name, "listDatabases")) mg_list_databases(s, c, m);
    else if (mg_is(name, "listCollections")) mg_list_collections(s, c, m);
    else if (mg_is(name, "create")) mg_create_command(s, c, m);
    else if (mg_is(name, "drop")) mg_drop(s, c, m);
    else if (mg_is(name, "dropDatabase")) mg_drop_database(s, c, m);
    else if (mg_is(name, "insert")) mg_insert(s, c, m);
    else if (mg_is(name, "find")) mg_find_command(s, c, m);
    else if (mg_is(name, "getMore")) mg_get_more(s, c, m);
    else if (mg_is(name, "killCursors")) mg_kill_cursors(s, c, m);
    else if (mg_is(name, "update")) mg_update(s, c, m);
    else if (mg_is(name, "delete")) mg_delete(s, c, m);
    else if (mg_is(name, "count")) mg_count(s, c, m);
    else if (mg_is(name, "aggregate")) mg_aggregate(s, c, m);
    else if (mg_is(name, "distinct")) mg_distinct(s, c, m);
    else if (mg_is(name, "findAndModify")) mg_find_and_modify(s, c, m);
    else if (mg_is(name, "createIndexes")) mg_create_indexes(s, c, m);
    else if (mg_is(name, "listIndexes")) mg_list_indexes(s, c, m);
    else if (mg_is(name, "dropIndexes")) mg_drop_indexes(s, c, m);
    else if (mg_is(name, "saslStart") || mg_is(name, "authenticate") || mg_is(name, "saslContinue"))
        mg_error(s, c, 18, "this server logs connections in without passwords (trust); MongoDB's SCRAM is not "
                           "supported here");
    else {
        char message[160];
        sprintf(message, "no such command: '%.100s'", name);
        mg_error(s, c, 59, message);
    }
}

/* One request: OP_MSG's sections, or OP_QUERY's command. */
static void mongo_request(server_t *s, client_t *c, long op, const unsigned char *p, size_t n)
{
    mg_command_t m;
    memset(&m, 0, sizeof(m));
    c->mongo_quiet = 0;
    c->mongo_legacy = 0;
    if (op == MONGO_OP_MSG) {
        unsigned long flags;
        size_t at;
        if (n < 5) {
            c->closing = 1;
            return;
        }
        flags = mg_le32(p);
        if (flags & 1) {
            if (n < 9) {
                c->closing = 1;
                return;
            }
            n -= 4;                /* its CRC-32C, not checked */
        }
        c->mongo_quiet = (flags & 2) != 0;
        at = 4;
        while (at < n) {
            int kind;
            unsigned long size;
            kind = p[at++];
            if (at + 4 > n) break;
            size = mg_le32(p + at);
            if (size < 5 || size > n - at) break;
            if (kind == 0) {
                if (!mg_sound(p + at, size)) break;
                m.body = p + at;
                m.body_size = size;
            } else if (kind == 1 && m.nsections < MONGO_SECTIONS) {
                const unsigned char *z;
                size_t id_len;
                z = (const unsigned char *)memchr(p + at + 4, 0, size - 4);
                if (!z) break;
                id_len = (size_t)(z - (p + at + 4));
                if (id_len >= sizeof(m.sections[0].identifier)) break;
                memcpy(m.sections[m.nsections].identifier, p + at + 4, id_len);
                m.sections[m.nsections].identifier[id_len] = '\0';
                m.sections[m.nsections].data = z + 1;
                m.sections[m.nsections].size = size - 4 - id_len - 1;
                m.nsections++;
            } else break;
            at += size;
        }
        if (at != n || !m.body) {
            mg_error(s, c, 9, "a malformed OP_MSG");
            return;
        }
        mg_command(s, c, &m);
        return;
    }
    if (op == MONGO_OP_QUERY) {
        /* flags, the collection's full name, skip, return, the query. */
        const unsigned char *z;
        size_t at;
        unsigned long size;
        mg_elem_t e;
        c->mongo_legacy = 1;
        if (n < 4) {
            c->closing = 1;
            return;
        }
        z = (const unsigned char *)memchr(p + 4, 0, n - 4);
        if (!z) {
            c->closing = 1;
            return;
        }
        at = (size_t)(z + 1 - p) + 8;
        if (at + 5 > n) {
            c->closing = 1;
            return;
        }
        size = mg_le32(p + at);
        if (size > n - at || !mg_sound(p + at, size)) {
            c->closing = 1;
            return;
        }
        m.body = p + at;
        m.body_size = size;
        /* {$query: {...}}: the command inside. */
        if (mg_find(m.body, m.body_size, "$query", &e) && e.type == 0x03) {
            m.body = e.value;
            m.body_size = e.size;
        }
        if (n - 4 > 5 && !strncmp((const char *)p + 4, "admin.", 6)) {
            /* the database of "db.$cmd" */
        }
        mg_command(s, c, &m);
        return;
    }
    if (op == MONGO_OP_COMPRESSED) {
        mg_error(s, c, 2, "compressed messages are not supported here: connect without compressors");
        return;
    }
    c->closing = 1;
}

static void mongo_login(server_t *s, client_t *c)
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
    strcpy(c->mongo_db, "public");
    if (s->options.verbose) fprintf(stderr, "dsadb: connection %ld: MongoDB's protocol, user %s\n", c->pid, c->user);
}

/* A MongoDB connection's complete messages, as handle_messages does a
 * PostgreSQL connection's. */
static int mongo_messages(server_t *s, client_t *c, int *budget)
{
    mg_server = s;
    while (*budget > 0 && !c->closing) {
        size_t available, length, start;
        const unsigned char *p;
        long op;
        unsigned long serial;
        if (!c->startup && ((s->owner && s->owner != c) || c->waits_for || (s->draining && !c->in_transaction)))
            return 1;
        if (c->login_pending) {
            if (!use_session(s, c)) return 1;
            mongo_login(s, c);
            continue;
        }
        available = c->in.used - c->consumed;
        p = c->in.data + c->consumed;
        if (available < 16) return 1;
        length = mg_le32(p);
        if (length < 16 || length > MONGO_MAX_MESSAGE) {
            c->closing = 1;
            return 1;
        }
        if (available < length) return 1;
        if (c->startup) {
            /* The first message: a session, which logs in (trust) once the
             * database is free; the message is read then. */
            if (s->options.auth != DB_AUTH_TRUST || (s->options.require_tls && !c->tls)) {
                c->mongo_request = (long)mg_le32(p + 4);
                c->mongo_legacy = mg_le32(p + 12) == MONGO_OP_QUERY;
                mg_error(s, c, 18, s->options.auth != DB_AUTH_TRUST ?
                         "this server asks for passwords, and MongoDB's SCRAM is not supported here" :
                         "the server requires TLS (--require-tls)");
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
            strcpy(c->user, "dsadb");
            strcpy(c->application, "mongodb");
            c->login_pending = 1;
            continue;
        }
        (*budget)--;
        c->active = time(NULL);
        start = c->consumed;
        c->consumed += length;
        c->mongo_request = (long)mg_le32(p + 4);
        op = (long)mg_le32(p + 12);
        if (c->session && !use_session(s, c)) {
            c->consumed = start;
            return 1;
        }
        serial = db_stream_serial(s->db);
        c->mongo_answered = 0;
        {
            size_t held;
            held = c->held.used;
            mongo_request(s, c, op, p + 16, length - 16);
            if (c->busy) {
                /* Its statements wait for another transaction: the
                 * message runs again, whole, when that one ends. */
                c->held.used = held;
                c->busy = 0;
                c->consumed = start;
                c->rerun = 1;
                if (!disk_holds(s, c) && !sync_holds(s, c)) release_held(c);
                return 1;
            }
        }
        if (c->session) {
            settle_owner(s, c);
            activity_end(s, c, 'Q');
        }
        c->wait_deadline = 0;
        if (db_stream_serial(s->db) != serial) sync_note(s, c);
        disk_note(s, c, db_stream_serial(s->db) != serial);
        if (!disk_holds(s, c) && !sync_holds(s, c)) release_held(c);
    }
    return 1;
}

static void mongo_client_free(client_t *c)
{
    while (c->mongo_cursors) {
        mongo_cursor_t *k;
        k = c->mongo_cursors;
        c->mongo_cursors = k->next;
        mg_cursor_free(k);
    }
}
