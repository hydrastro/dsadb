/* Password logins: SCRAM-SHA-256 (RFC 5802, RFC 7677) as PostgreSQL's
 * protocol carries it, and passwords sent as they are, checked against
 * the verifier CREATE or ALTER ROLE ... PASSWORD stored (authorization.c
 * keeps it in the hidden table ".logins"). The verifier has PostgreSQL's
 * pg_authid.rolpassword form,
 *   SCRAM-SHA-256$<iterations>:<salt>$<StoredKey>:<ServerKey>
 * (base64), so ALTER ROLE ... PASSWORD 'SCRAM-SHA-256$...' from its dumps
 * carries a login over; the password itself is never kept. */
#include "internal.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#define SCRAM_ITERATIONS 4096
#define SCRAM_SALT 16
#define SCRAM_NONCE 18
#define SCRAM_TEXT 1024

/* ---- SHA-256, HMAC, PBKDF2 ------------------------------------------- */

typedef struct sha {
    unsigned long h[8];
    unsigned char block[64];
    size_t used;
    unsigned long total;            /* Bytes so far (messages here are small). */
} sha_t;

static void sha_init(sha_t *s)
{
    s->h[0] = 0x6a09e667UL; s->h[1] = 0xbb67ae85UL; s->h[2] = 0x3c6ef372UL; s->h[3] = 0xa54ff53aUL;
    s->h[4] = 0x510e527fUL; s->h[5] = 0x9b05688cUL; s->h[6] = 0x1f83d9abUL; s->h[7] = 0x5be0cd19UL;
    s->used = 0;
    s->total = 0;
}

static void sha_update(sha_t *s, const unsigned char *data, size_t size)
{
    while (size) {
        size_t n;
        n = 64 - s->used;
        if (n > size) n = size;
        memcpy(s->block + s->used, data, n);
        s->used += n;
        s->total += (unsigned long)n;
        data += n;
        size -= n;
        if (s->used == 64) {
            db_sha256_compress(s->h, s->block);
            s->used = 0;
        }
    }
}

static void sha_final(sha_t *s, unsigned char out[32])
{
    unsigned long bits_low, bits_high;
    int i;
    bits_low = (s->total << 3) & 0xFFFFFFFFUL;
    bits_high = (s->total >> 29) & 0xFFFFFFFFUL;
    s->block[s->used++] = 0x80;
    if (s->used > 56) {
        memset(s->block + s->used, 0, 64 - s->used);
        db_sha256_compress(s->h, s->block);
        s->used = 0;
    }
    memset(s->block + s->used, 0, 56 - s->used);
    for (i = 0; i < 4; i++) {
        s->block[63 - i] = (unsigned char)(bits_low >> (8 * i));
        s->block[59 - i] = (unsigned char)(bits_high >> (8 * i));
    }
    db_sha256_compress(s->h, s->block);
    for (i = 0; i < 32; i++) out[i] = (unsigned char)(s->h[i / 4] >> (24 - 8 * (i % 4)));
}

static void sha256_of(const unsigned char *data, size_t size, unsigned char out[32])
{
    sha_t s;
    sha_init(&s);
    sha_update(&s, data, size);
    sha_final(&s, out);
}

/* An HMAC key's two padded states, computed once for many messages. */
typedef struct hmac { sha_t inner, outer; } hmac_t;

static void hmac_key(hmac_t *h, const unsigned char *key, size_t size)
{
    unsigned char k[64], pad[64];
    int i;
    memset(k, 0, sizeof(k));
    if (size > 64) sha256_of(key, size, k);
    else memcpy(k, key, size);
    for (i = 0; i < 64; i++) pad[i] = (unsigned char)(k[i] ^ 0x36);
    sha_init(&h->inner);
    sha_update(&h->inner, pad, 64);
    for (i = 0; i < 64; i++) pad[i] = (unsigned char)(k[i] ^ 0x5c);
    sha_init(&h->outer);
    sha_update(&h->outer, pad, 64);
}

/* HMAC of a then b (b may be empty). */
static void hmac_of(const hmac_t *h, const unsigned char *a, size_t na, const unsigned char *b, size_t nb,
                    unsigned char out[32])
{
    sha_t s;
    unsigned char inner[32];
    s = h->inner;
    sha_update(&s, a, na);
    if (nb) sha_update(&s, b, nb);
    sha_final(&s, inner);
    s = h->outer;
    sha_update(&s, inner, 32);
    sha_final(&s, out);
}

/* Hi(password, salt, i) of RFC 5802: PBKDF2 with HMAC-SHA-256, one block. */
static void salted_password(const unsigned char *password, size_t size, const unsigned char *salt,
                            size_t salt_size, long iterations, unsigned char out[32])
{
    static const unsigned char one[4] = { 0, 0, 0, 1 };
    hmac_t h;
    unsigned char u[32], next[32];
    long i;
    int j;
    hmac_key(&h, password, size);
    hmac_of(&h, salt, salt_size, one, 4, u);
    memcpy(out, u, 32);
    for (i = 1; i < iterations; i++) {
        hmac_of(&h, u, 32, NULL, 0, next);
        memcpy(u, next, 32);
        for (j = 0; j < 32; j++) out[j] ^= u[j];
    }
}

/* The same for cipher.c's keys, with the rounds' full range. */
void db_pbkdf2_sha256(const unsigned char *password, size_t size, const unsigned char *salt, size_t salt_size,
                      unsigned long rounds, unsigned char out[32])
{
    salted_password(password, size, salt, salt_size, rounds > 0x7FFFFFFFUL ? 0x7FFFFFFFL : (long)rounds, out);
}

static void scram_keys(const unsigned char salted[32], unsigned char client_key[32], unsigned char stored_key[32],
                       unsigned char server_key[32])
{
    hmac_t h;
    hmac_key(&h, salted, 32);
    hmac_of(&h, (const unsigned char *)"Client Key", 10, NULL, 0, client_key);
    hmac_of(&h, (const unsigned char *)"Server Key", 10, NULL, 0, server_key);
    sha256_of(client_key, 32, stored_key);
}

/* ---- base64 ------------------------------------------------------------ */

static const char b64_digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

/* Writes the encoding and a NUL; its length. */
static size_t b64_encode(const unsigned char *in, size_t n, char *out)
{
    size_t i, used;
    used = 0;
    for (i = 0; i < n; i += 3) {
        unsigned long bits;
        bits = (unsigned long)in[i] << 16;
        if (i + 1 < n) bits |= (unsigned long)in[i + 1] << 8;
        if (i + 2 < n) bits |= (unsigned long)in[i + 2];
        out[used++] = b64_digits[(bits >> 18) & 63];
        out[used++] = b64_digits[(bits >> 12) & 63];
        out[used++] = i + 1 < n ? b64_digits[(bits >> 6) & 63] : '=';
        out[used++] = i + 2 < n ? b64_digits[bits & 63] : '=';
    }
    out[used] = '\0';
    return used;
}

static int b64_value(int c)
{
    const char *at;
    if (!c) return -1;
    at = strchr(b64_digits, c);
    return at ? (int)(at - b64_digits) : -1;
}

/* Decodes n characters (padded, no white space); the length, or -1. */
static long b64_decode(const char *in, size_t n, unsigned char *out, size_t capacity)
{
    size_t i, used;
    if (n % 4) return -1;
    used = 0;
    for (i = 0; i < n; i += 4) {
        int v[4], k, pads;
        unsigned long bits;
        pads = 0;
        for (k = 0; k < 4; k++) {
            if (in[i + k] == '=' && i + 4 == n && k >= 2) {
                v[k] = 0;
                pads++;
            } else {
                if (pads) return -1;
                v[k] = b64_value((unsigned char)in[i + k]);
                if (v[k] < 0) return -1;
            }
        }
        bits = ((unsigned long)v[0] << 18) | ((unsigned long)v[1] << 12) | ((unsigned long)v[2] << 6) |
               (unsigned long)v[3];
        if (used + 3 - (size_t)pads > capacity) return -1;
        out[used++] = (unsigned char)(bits >> 16);
        if (pads < 2) out[used++] = (unsigned char)(bits >> 8);
        if (pads < 1) out[used++] = (unsigned char)bits;
    }
    return (long)used;
}

/* ---- randomness -------------------------------------------------------- */

static void random_bytes(db_t *db, unsigned char *out, size_t n)
{
    FILE *f;
    size_t got, i;
    got = 0;
    f = fopen("/dev/urandom", "rb");
    if (f) {
        got = fread(out, 1, n, f);
        fclose(f);
    }
    /* No /dev/urandom: the handle's generator, seeded by the clock. */
    for (i = got; i < n; i++) out[i] = (unsigned char)(db_random32(db) >> 13);
}

/* ---- verifiers --------------------------------------------------------- */

typedef struct verifier {
    long iterations;
    unsigned char salt[64];
    size_t salt_size;
    unsigned char stored_key[32], server_key[32];
} verifier_t;

/* SCRAM-SHA-256$<iterations>:<salt>$<StoredKey>:<ServerKey>; 1 when text is one. */
static int parse_verifier(const char *text, verifier_t *v)
{
    const char *p, *colon, *dollar, *colon2;
    long n;
    if (strncmp(text, "SCRAM-SHA-256$", 14)) return 0;
    p = text + 14;
    n = 0;
    if (*p < '0' || *p > '9') return 0;
    while (*p >= '0' && *p <= '9') {
        n = n * 10 + (*p - '0');
        if (n > 100000000L) return 0;
        p++;
    }
    if (*p != ':' || n < 1) return 0;
    v->iterations = n;
    colon = p;
    dollar = strchr(colon + 1, '$');
    if (!dollar) return 0;
    n = b64_decode(colon + 1, (size_t)(dollar - colon - 1), v->salt, sizeof(v->salt));
    if (n < 1) return 0;
    v->salt_size = (size_t)n;
    colon2 = strchr(dollar + 1, ':');
    if (!colon2) return 0;
    if (b64_decode(dollar + 1, (size_t)(colon2 - dollar - 1), v->stored_key, 32) != 32) return 0;
    if (b64_decode(colon2 + 1, strlen(colon2 + 1), v->server_key, 32) != 32) return 0;
    return 1;
}

static int md5_hash(const char *text)
{
    int i;
    if (strncmp(text, "md5", 3) || strlen(text) != 35) return 0;
    for (i = 3; i < 35; i++)
        if (!((text[i] >= '0' && text[i] <= '9') || (text[i] >= 'a' && text[i] <= 'f'))) return 0;
    return 1;
}

/* Reads one UTF-8 character; its length, 0 when malformed. */
static size_t utf8_char(const unsigned char *p, unsigned long *cp)
{
    size_t n, i;
    if (p[0] < 0x80) { *cp = p[0]; return 1; }
    if ((p[0] & 0xE0) == 0xC0) { n = 2; *cp = p[0] & 0x1F; }
    else if ((p[0] & 0xF0) == 0xE0) { n = 3; *cp = p[0] & 0x0F; }
    else if ((p[0] & 0xF8) == 0xF0) { n = 4; *cp = p[0] & 0x07; }
    else return 0;
    for (i = 1; i < n; i++) {
        if ((p[i] & 0xC0) != 0x80) return 0;
        *cp = (*cp << 6) | (p[i] & 0x3F);
    }
    return n;
}

static size_t utf8_put(unsigned long cp, char *out)
{
    if (cp < 0x80) { out[0] = (char)cp; return 1; }
    if (cp < 0x800) {
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | (cp >> 18));
    out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    out[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

static int space_character(unsigned long cp)   /* RFC 3454 C.1.2 */
{
    return cp == 0xA0 || cp == 0x1680 || (cp >= 0x2000 && cp <= 0x200B) || cp == 0x202F || cp == 0x205F ||
           cp == 0x3000;
}

static int mapped_to_nothing(unsigned long cp)   /* B.1 */
{
    return cp == 0xAD || cp == 0x34F || cp == 0x1806 || (cp >= 0x180B && cp <= 0x180D) || cp == 0x200C ||
           cp == 0x200D || cp == 0x2060 || (cp >= 0xFE00 && cp <= 0xFE0F) || cp == 0xFEFF;
}

static int prohibited(unsigned long cp)   /* C.2 to C.9, after mapping */
{
    return cp < 0x20 || cp == 0x7F || (cp >= 0x80 && cp <= 0x9F) || cp == 0x6DD || cp == 0x70F ||
           cp == 0x180E || (cp >= 0x200E && cp <= 0x200F) || (cp >= 0x2028 && cp <= 0x202E) ||
           (cp >= 0x2060 && cp <= 0x206F) || cp == 0xFEFF || (cp >= 0xFFF9 && cp <= 0xFFFD) ||
           (cp >= 0x1D173 && cp <= 0x1D17A) || (cp >= 0xE000 && cp <= 0xF8FF) || cp >= 0xF0000 ||
           (cp >= 0xFDD0 && cp <= 0xFDEF) || (cp & 0xFFFE) == 0xFFFE || (cp >= 0xD800 && cp <= 0xDFFF) ||
           (cp >= 0x2FF0 && cp <= 0x2FFB) || cp == 0xE0001 || (cp >= 0xE0020 && cp <= 0xE007F) ||
           (cp >= 0x340 && cp <= 0x341);
}

/* SASLprep (RFC 4013) as PostgreSQL applies it: a password of ASCII, or
 * one that is not UTF-8 or holds a prohibited character, is used as it
 * is; otherwise its spaces map to U+0020, what maps to nothing goes, and
 * it is normalized (NFKC). *out: a copy to free with db_free. */
static db_status_t saslprep(db_t *db, const char *password, char **out)
{
    const unsigned char *p;
    char *mapped, *result;
    size_t used, n, size;
    unsigned long cp;
    int ascii;
    db_stmt_t *s;
    const db_batch_t *batch;
    db_status_t status;
    size = strlen(password);
    ascii = 1;
    for (p = (const unsigned char *)password; *p; p++)
        if (*p >= 0x80) ascii = 0;
    *out = NULL;
    if (ascii) goto as_is;
    mapped = (char *)db_alloc(db, size * 2 + 1);
    if (!mapped) return db_alloc_error(db);
    used = 0;
    for (p = (const unsigned char *)password; *p; p += n) {
        n = utf8_char(p, &cp);
        if (!n) {
            db_free(db, mapped);
            goto as_is;
        }
        if (mapped_to_nothing(cp)) continue;
        if (space_character(cp)) cp = 0x20;
        used += utf8_put(cp, mapped + used);
    }
    mapped[used] = '\0';
    result = NULL;
    status = db_prepare(db, "SELECT NORMALIZE(CAST(? AS VARCHAR), NFKC)", &s);
    if (status == DB_OK) {
        status = db_bind_text(s, 1, mapped, used);
        if (status == DB_OK) status = db_execute(s);
        if (status == DB_OK) status = db_next(s, &batch);
        if (status == DB_ROW && batch->row_count == 1 && batch->columns[0].valid[0]) {
            const db_text_t *t;
            t = &batch->columns[0].texts[0];
            result = (char *)db_alloc(db, t->size + 1);
            if (result) {
                memcpy(result, t->data, t->size);
                result[t->size] = '\0';
            }
            status = result ? DB_OK : db_alloc_error(db);
        } else if (status == DB_ROW || status == DB_DONE) status = DB_ERROR;
        db_finalize(s);
    }
    db_free(db, mapped);
    if (status != DB_OK) {
        if (result) db_free(db, result);
        return status;
    }
    for (p = (const unsigned char *)result; *p; p += n) {
        n = utf8_char(p, &cp);
        if (!n || prohibited(cp)) {
            db_free(db, result);
            goto as_is;
        }
    }
    *out = result;
    return DB_OK;
as_is:
    *out = (char *)db_alloc(db, size + 1);
    if (!*out) return db_alloc_error(db);
    memcpy(*out, password, size + 1);
    return DB_OK;
}

db_status_t db_password_verifier(db_t *db, const char *password, char *out, size_t capacity)
{
    verifier_t v;
    unsigned char salted[32], client_key[32];
    char salt[32], stored[48], server[48];
    char *prepared;
    db_status_t status;
    if (parse_verifier(password, &v) || md5_hash(password)) {
        if (strlen(password) >= capacity) return db_fail(db, DB_CONSTRAINT, 0, "password verifier too long");
        strcpy(out, password);
        return DB_OK;
    }
    status = saslprep(db, password, &prepared);
    if (status != DB_OK) return status;
    random_bytes(db, v.salt, SCRAM_SALT);
    salted_password((const unsigned char *)prepared, strlen(prepared), v.salt, SCRAM_SALT, SCRAM_ITERATIONS,
                    salted);
    memset(prepared, 0, strlen(prepared));
    db_free(db, prepared);
    scram_keys(salted, client_key, v.stored_key, v.server_key);
    b64_encode(v.salt, SCRAM_SALT, salt);
    b64_encode(v.stored_key, 32, stored);
    b64_encode(v.server_key, 32, server);
    if (capacity < 160) return db_fail(db, DB_ERROR, 0, "verifier buffer too small");
    sprintf(out, "SCRAM-SHA-256$%d:%s$%s:%s", SCRAM_ITERATIONS, salt, stored, server);
    return DB_OK;
}

/* ---- the exchange ------------------------------------------------------ */

struct db_login {
    db_t *db;
    char user[64];
    int known;                      /* A real verifier, and the role may use it now. */
    verifier_t v;
    char *md5;                      /* A stored md5 hash (the password method only). */
    int step;                       /* 0 before client-first, 1 after server-first, 2 done. */
    char gs2[8];                    /* "n,," or "y,,". */
    char first_bare[SCRAM_TEXT];
    char server_first[SCRAM_TEXT];
    char nonce[300];                /* The client's nonce (at most 255) and the server's. */
};

/* A role with no usable password gets made-up keys and a salt derived
 * from its name, as PostgreSQL does, so the exchange looks the same. */
static void mock(db_login_t *l)
{
    static unsigned char secret[32];
    static int ready;
    hmac_t h;
    unsigned char mac[32];
    if (!ready) {
        random_bytes(l->db, secret, sizeof(secret));
        ready = 1;
    }
    hmac_key(&h, secret, sizeof(secret));
    hmac_of(&h, (const unsigned char *)l->user, strlen(l->user), NULL, 0, mac);
    memcpy(l->v.salt, mac, SCRAM_SALT);
    l->v.salt_size = SCRAM_SALT;
    l->v.iterations = SCRAM_ITERATIONS;
    random_bytes(l->db, l->v.stored_key, 32);
    random_bytes(l->db, l->v.server_key, 32);
    l->known = 0;
}

static int same_word(const char *a, const char *b)
{
    for (; *a && *b; a++, b++)
        if ((*a >= 'A' && *a <= 'Z' ? *a + 32 : *a) != *b) return 0;
    return !*a && !*b;
}

/* One text result of sql with text bound to its parameter; 0 if it fails. */
static int text_query(db_t *db, const char *sql, const char *text, char *out, size_t capacity)
{
    db_stmt_t *s;
    const db_batch_t *batch;
    db_status_t status;
    int ok;
    ok = 0;
    if (db_prepare(db, sql, &s) != DB_OK) return 0;
    status = db_bind_text(s, 1, text, strlen(text));
    if (status == DB_OK) status = db_execute(s);
    if (status == DB_OK) status = db_next(s, &batch);
    if (status == DB_ROW && batch->row_count == 1 && batch->columns[0].valid[0] && batch->columns[0].texts &&
        batch->columns[0].texts[0].size < capacity) {
        memcpy(out, batch->columns[0].texts[0].data, batch->columns[0].texts[0].size);
        out[batch->columns[0].texts[0].size] = '\0';
        ok = 1;
    }
    db_finalize(s);
    return ok;
}

/* VALID UNTIL's time as it is kept: infinity, -infinity, or a timestamp
 * with time zone (a date, or a timestamp without one, in UTC). */
db_status_t db_valid_until(db_t *db, const char *text, char *out, size_t capacity)
{
    static const char *const casts[3] = {
        "SELECT CAST(CAST(? AS TIMESTAMP WITH TIME ZONE) AS VARCHAR)",
        "SELECT CAST(CAST(CAST(? AS TIMESTAMP) AS TIMESTAMP WITH TIME ZONE) AS VARCHAR)",
        "SELECT CAST(CAST(CAST(CAST(? AS DATE) AS TIMESTAMP) AS TIMESTAMP WITH TIME ZONE) AS VARCHAR)"
    };
    int i;
    if (same_word(text, "infinity") || same_word(text, "-infinity")) {
        if (capacity < 10) return DB_ERROR;
        strcpy(out, text[0] == '-' ? "-infinity" : "infinity");
        return DB_OK;
    }
    for (i = 0; i < 3; i++)
        if (text_query(db, casts[i], text, out, capacity)) {
            db_clear_error(db);
            return DB_OK;
        }
    return db_fail_state(db, "22007", DB_RANGE, 0, "invalid VALID UNTIL time");
}

/* Whether VALID UNTIL's time has passed (an unreadable one has). */
static int expired(db_t *db, const char *valid_until)
{
    db_stmt_t *s;
    const db_batch_t *batch;
    db_status_t status;
    int past;
    if (!valid_until || !strcmp(valid_until, "infinity")) return 0;
    if (!strcmp(valid_until, "-infinity")) return 1;
    past = 1;
    status = db_prepare(db, "SELECT CAST(? AS TIMESTAMP WITH TIME ZONE) < "
                        "CAST(CURRENT_TIMESTAMP AS TIMESTAMP WITH TIME ZONE)", &s);
    if (status != DB_OK) {
        db_clear_error(db);
        return 1;
    }
    status = db_bind_text(s, 1, valid_until, strlen(valid_until));
    if (status == DB_OK) status = db_execute(s);
    if (status == DB_OK) status = db_next(s, &batch);
    if (status == DB_ROW && batch->row_count == 1 && batch->columns[0].valid[0])
        past = batch->columns[0].integers && batch->columns[0].integers[0] != 0;
    db_finalize(s);
    db_clear_error(db);
    return past;
}

db_status_t db_login_start(db_t *db, const char *user, db_login_t **out)
{
    db_login_t *l;
    char *verifier, *valid_until;
    int can_login, found;
    if (!db || !user || !out) return DB_ERROR;
    *out = NULL;
    l = (db_login_t *)db_alloc(db, sizeof(*l));
    if (!l) return db_alloc_error(db);
    memset(l, 0, sizeof(*l));
    l->db = db;
    strncpy(l->user, user, sizeof(l->user) - 1);
    verifier = valid_until = NULL;
    can_login = 0;
    found = db_login_row(db, user, &verifier, &can_login, &valid_until);
    if (found < 0) {
        db_free(db, l);
        return db->error.code != DB_OK ? db->error.code : DB_ERROR;
    }
    mock(l);
    if (found && verifier && !expired(db, valid_until)) {
        if (parse_verifier(verifier, &l->v)) l->known = 1;
        else if (md5_hash(verifier)) {
            l->md5 = (char *)db_alloc(db, strlen(verifier) + 1);
            if (l->md5) strcpy(l->md5, verifier);
        }
    }
    if (verifier) db_free(db, verifier);
    if (valid_until) db_free(db, valid_until);
    *out = l;
    return DB_OK;
}

static db_status_t malformed(db_login_t *l, const char *why)
{
    l->step = 2;
    return db_fail(l->db, DB_SYNTAX, 0, why);
}

static db_status_t refused(db_login_t *l)
{
    char message[120];
    l->step = 2;
    sprintf(message, "password authentication failed for user \"%.60s\"", l->user);
    return db_fail_state(l->db, "28P01", DB_DENIED, 0, message);
}

/* A printable SCRAM value: no comma, printable ASCII. */
static int printable(const char *p, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++)
        if (p[i] < 0x21 || p[i] > 0x7E || p[i] == ',') return 0;
    return 1;
}

/* client-first-message: gs2-header client-first-message-bare, the bare
 * part "n=<user>,r=<nonce>[,extensions]". PostgreSQL ignores the name in
 * it (the startup message's user counts) and so does this. */
static db_status_t client_first(db_login_t *l, const char *in, size_t size, char *out, size_t capacity)
{
    const char *bare, *r, *end;
    unsigned char raw[SCRAM_NONCE];
    char server_nonce[32], salt[96];
    size_t n;
    if (size < 3 || size >= SCRAM_TEXT) return malformed(l, "malformed SCRAM message");
    if (in[0] == 'p') return malformed(l, "channel binding is not supported (no TLS)");
    if ((in[0] != 'n' && in[0] != 'y') || in[1] != ',') return malformed(l, "malformed SCRAM message");
    if (in[2] != ',') return malformed(l, "client uses authorization identity, which is not supported");
    memcpy(l->gs2, in, 3);
    l->gs2[3] = '\0';
    bare = in + 3;
    n = size - 3;
    if (n < 4 || bare[0] != 'n' || bare[1] != '=') return malformed(l, "malformed SCRAM message");
    memcpy(l->first_bare, bare, n);
    l->first_bare[n] = '\0';
    if (strlen(l->first_bare) != n) return malformed(l, "malformed SCRAM message");
    r = strstr(l->first_bare, ",r=");
    if (!r) return malformed(l, "malformed SCRAM message: no nonce");
    r += 3;
    end = strchr(r, ',');
    n = end ? (size_t)(end - r) : strlen(r);
    if (!n || !printable(r, n) || n > 255) return malformed(l, "malformed SCRAM message: nonce");
    random_bytes(l->db, raw, SCRAM_NONCE);
    b64_encode(raw, SCRAM_NONCE, server_nonce);
    memcpy(l->nonce, r, n);
    strcpy(l->nonce + n, server_nonce);
    b64_encode(l->v.salt, l->v.salt_size, salt);
    {
        char iterations[24];
        sprintf(iterations, "%ld", l->v.iterations);
        strcpy(l->server_first, "r=");
        strcat(l->server_first, l->nonce);
        strcat(l->server_first, ",s=");
        strcat(l->server_first, salt);
        strcat(l->server_first, ",i=");
        strcat(l->server_first, iterations);
    }
    if (strlen(l->server_first) >= capacity) return db_fail(l->db, DB_ERROR, 0, "SCRAM reply buffer too small");
    strcpy(out, l->server_first);
    l->step = 1;
    return DB_OK;
}

/* client-final-message: "c=<base64 of the gs2 header>,r=<nonce>[,ext],p=<proof>". */
static db_status_t client_final(db_login_t *l, const char *in, size_t size, char *out, size_t capacity, int *done)
{
    char text[SCRAM_TEXT], expect[16], *proof_at, *r, *end;
    unsigned char proof[64], signature[32], client_key[32], check[32], server_signature[32];
    size_t without, i;
    long n;
    hmac_t h;
    sha_t s;
    unsigned char differ;
    if (size >= sizeof(text)) return malformed(l, "malformed SCRAM message");
    memcpy(text, in, size);
    text[size] = '\0';
    if (strlen(text) != size) return malformed(l, "malformed SCRAM message");
    b64_encode((const unsigned char *)l->gs2, 3, expect);
    if (strncmp(text, "c=", 2) || strncmp(text + 2, expect, strlen(expect)) || text[2 + strlen(expect)] != ',')
        return malformed(l, "SCRAM channel binding check failed");
    r = text + 3 + strlen(expect);
    if (strncmp(r, "r=", 2)) return malformed(l, "malformed SCRAM message: no nonce");
    r += 2;
    end = strchr(r, ',');
    if (!end || (size_t)(end - r) != strlen(l->nonce) || strncmp(r, l->nonce, strlen(l->nonce)))
        return malformed(l, "SCRAM nonce does not match");
    proof_at = strstr(text, ",p=");
    if (!proof_at) return malformed(l, "malformed SCRAM message: no proof");
    without = (size_t)(proof_at - text);
    n = b64_decode(proof_at + 3, strlen(proof_at + 3), proof, sizeof(proof));
    if (n != 32) return malformed(l, "malformed SCRAM message: proof");
    /* AuthMessage = client-first-bare "," server-first "," client-final-without-proof */
    hmac_key(&h, l->v.stored_key, 32);
    s = h.inner;
    sha_update(&s, (const unsigned char *)l->first_bare, strlen(l->first_bare));
    sha_update(&s, (const unsigned char *)",", 1);
    sha_update(&s, (const unsigned char *)l->server_first, strlen(l->server_first));
    sha_update(&s, (const unsigned char *)",", 1);
    sha_update(&s, (const unsigned char *)text, without);
    {
        unsigned char inner[32];
        sha_final(&s, inner);
        s = h.outer;
        sha_update(&s, inner, 32);
        sha_final(&s, signature);
    }
    for (i = 0; i < 32; i++) client_key[i] = (unsigned char)(proof[i] ^ signature[i]);
    sha256_of(client_key, 32, check);
    differ = 0;
    for (i = 0; i < 32; i++) differ |= (unsigned char)(check[i] ^ l->v.stored_key[i]);
    if (differ || !l->known) return refused(l);
    hmac_key(&h, l->v.server_key, 32);
    s = h.inner;
    sha_update(&s, (const unsigned char *)l->first_bare, strlen(l->first_bare));
    sha_update(&s, (const unsigned char *)",", 1);
    sha_update(&s, (const unsigned char *)l->server_first, strlen(l->server_first));
    sha_update(&s, (const unsigned char *)",", 1);
    sha_update(&s, (const unsigned char *)text, without);
    {
        unsigned char inner[32];
        sha_final(&s, inner);
        s = h.outer;
        sha_update(&s, inner, 32);
        sha_final(&s, server_signature);
    }
    if (capacity < 48) return db_fail(l->db, DB_ERROR, 0, "SCRAM reply buffer too small");
    strcpy(out, "v=");
    b64_encode(server_signature, 32, out + 2);
    l->step = 2;
    *done = 1;
    return DB_OK;
}

db_status_t db_login_scram(db_login_t *login, const char *in, size_t size, char *out, size_t capacity, int *done)
{
    if (!login || !in || !out || !done) return DB_ERROR;
    *done = 0;
    db_clear_error(login->db);
    if (login->step == 0) return client_first(login, in, size, out, capacity);
    if (login->step == 1) return client_final(login, in, size, out, capacity, done);
    return malformed(login, "the SCRAM exchange is over");
}

db_status_t db_login_password(db_login_t *login, const char *password)
{
    char *prepared;
    unsigned char salted[32], client_key[32], stored[32], server[32], differ;
    db_status_t status;
    size_t i;
    if (!login || !password) return DB_ERROR;
    db_clear_error(login->db);
    if (login->md5) {
        /* PostgreSQL's md5 hash: "md5" and md5(password || user) in hex. */
        unsigned char digest[16];
        char hex[36], *joined;
        size_t a, b;
        a = strlen(password);
        b = strlen(login->user);
        joined = (char *)db_alloc(login->db, a + b + 1);
        if (!joined) return db_alloc_error(login->db);
        memcpy(joined, password, a);
        memcpy(joined + a, login->user, b + 1);
        db_md5_digest((const unsigned char *)joined, a + b, digest);
        db_free(login->db, joined);
        strcpy(hex, "md5");
        for (i = 0; i < 16; i++) sprintf(hex + 3 + 2 * i, "%02x", digest[i]);
        return strcmp(hex, login->md5) ? refused(login) : DB_OK;
    }
    status = saslprep(login->db, password, &prepared);
    if (status != DB_OK) return status;
    salted_password((const unsigned char *)prepared, strlen(prepared), login->v.salt, login->v.salt_size,
                    login->v.iterations, salted);
    memset(prepared, 0, strlen(prepared));
    db_free(login->db, prepared);
    scram_keys(salted, client_key, stored, server);
    differ = 0;
    for (i = 0; i < 32; i++) differ |= (unsigned char)(stored[i] ^ login->v.stored_key[i]);
    if (differ || !login->known) return refused(login);
    return DB_OK;
}

void db_login_free(db_login_t *login)
{
    db_t *db;
    if (!login) return;
    db = login->db;
    if (login->md5) db_free(db, login->md5);
    memset(login, 0, sizeof(*login));
    db_free(db, login);
}

/* ---- SCRAM-SHA-256's client side ----------------------------------------- */

/* For a replica logging in to its primary (RFC 5802 and 7677, as libpq
 * does it): the first message, with a nonce of 18 random bytes; the final
 * message from the server's first and the password (used as given); and
 * the check of the server's signature in its final message. */
size_t db_scram_client_first(db_scram_client_t *c, char *out, size_t capacity)
{
    unsigned char random[18];
    FILE *f;
    size_t got, i;
    got = 0;
    f = fopen("/dev/urandom", "rb");
    if (f) {
        got = fread(random, 1, sizeof(random), f);
        fclose(f);
    }
    for (i = got; i < sizeof(random); i++) random[i] = (unsigned char)(rand() >> 7);
    memset(c, 0, sizeof(*c));
    b64_encode(random, sizeof(random), c->nonce);
    sprintf(c->bare, "n=,r=%s", c->nonce);
    i = strlen(c->bare);
    if (i + 4 > capacity) return 0;
    memcpy(out, "n,,", 3);
    memcpy(out + 3, c->bare, i + 1);
    return i + 3;
}

/* The value of attribute key (a letter) in a SCRAM message: its start and
 * length, or NULL. */
static const char *scram_attribute(const char *message, size_t n, char key, size_t *length)
{
    size_t i, j;
    for (i = 0; i + 1 < n; i = j + 1) {
        for (j = i; j < n && message[j] != ','; j++) {}
        if (message[i] == key && message[i + 1] == '=') {
            *length = j - i - 2;
            return message + i + 2;
        }
    }
    return NULL;
}

size_t db_scram_client_final(db_scram_client_t *c, const char *password, const char *server_first, size_t n,
                             char *out, size_t capacity)
{
    const char *nonce, *salt_text, *count_text;
    size_t nonce_size, salt_size, count_size, without_size, auth_size;
    unsigned char salt[128], salted[32], client_key[32], stored_key[32], server_key[32], signature[32], proof[32];
    char without[256], auth[768], digits[16], proof_text[64];
    long salt_bytes, iterations;
    hmac_t h;
    size_t i;
    nonce = scram_attribute(server_first, n, 'r', &nonce_size);
    salt_text = scram_attribute(server_first, n, 's', &salt_size);
    count_text = scram_attribute(server_first, n, 'i', &count_size);
    if (!nonce || !salt_text || !count_text || nonce_size > 120 || count_size == 0 || count_size >= sizeof(digits) ||
        nonce_size < strlen(c->nonce) || memcmp(nonce, c->nonce, strlen(c->nonce)))
        return 0;
    salt_bytes = b64_decode(salt_text, salt_size, salt, sizeof(salt));
    memcpy(digits, count_text, count_size);
    digits[count_size] = '\0';
    iterations = strtol(digits, NULL, 10);
    if (salt_bytes <= 0 || iterations < 1 || iterations > 10000000L || n > 400) return 0;
    sprintf(without, "c=biws,r=%.*s", (int)nonce_size, nonce);
    without_size = strlen(without);
    sprintf(auth, "%s,%.*s,%s", c->bare, (int)n, server_first, without);
    auth_size = strlen(auth);
    salted_password((const unsigned char *)password, strlen(password), salt, (size_t)salt_bytes, iterations, salted);
    scram_keys(salted, client_key, stored_key, server_key);
    hmac_key(&h, stored_key, 32);
    hmac_of(&h, (const unsigned char *)auth, auth_size, NULL, 0, signature);
    for (i = 0; i < 32; i++) proof[i] = (unsigned char)(client_key[i] ^ signature[i]);
    hmac_key(&h, server_key, 32);
    hmac_of(&h, (const unsigned char *)auth, auth_size, NULL, 0, c->signature);
    b64_encode(proof, 32, proof_text);
    i = strlen(proof_text);
    if (without_size + 3 + i + 1 > capacity) return 0;
    memcpy(out, without, without_size);
    memcpy(out + without_size, ",p=", 3);
    memcpy(out + without_size + 3, proof_text, i + 1);
    return without_size + 3 + i;
}

int db_scram_client_verify(const db_scram_client_t *c, const char *server_final, size_t n)
{
    const char *value;
    size_t size;
    unsigned char got[64];
    value = scram_attribute(server_final, n, 'v', &size);
    return value && b64_decode(value, size, got, sizeof(got)) == 32 && !memcmp(got, c->signature, 32);
}
