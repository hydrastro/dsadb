/* Functions of PostgreSQL's contrib modules, built in: pg_trgm's
 * trigrams (similarity, word_similarity, strict_word_similarity,
 * show_trgm, the % and <-> operators on text), unaccent, fuzzystrmatch's
 * levenshtein and its phonetic codes (phonetic.c), pgcrypto's digest, hmac,
 * gen_random_bytes, crypt and gen_salt (crypt.c), and uuid-ossp's
 * generators and namespaces. Each gives what the module gives: trigrams
 * are made as pg_trgm makes them (words of letters and digits,
 * lower-cased, two spaces before and one after, a trigram of other
 * characters folded by PostgreSQL's legacy CRC-32), so the numbers match
 * its. */
#include "internal.h"

#include <stdio.h>
#include <string.h>

static const struct { const char *name; int code; size_t lo, hi; int type; } functions[] = {
    {"similarity", CONTRIB_SIMILARITY, 2, 2, DB_DOUBLE},
    {"word_similarity", CONTRIB_WORD_SIMILARITY, 2, 2, DB_DOUBLE},
    {"strict_word_similarity", CONTRIB_STRICT_WORD_SIMILARITY, 2, 2, DB_DOUBLE},
    {"similarity_dist", CONTRIB_TRGM_DISTANCE, 2, 2, DB_DOUBLE},
    {"similarity_op", CONTRIB_TRGM_MATCH, 2, 2, DB_BOOLEAN},
    {"show_trgm", CONTRIB_SHOW_TRGM, 1, 1, DB_ARRAY + DB_TEXT},
    {"show_limit", CONTRIB_SHOW_LIMIT, 0, 0, DB_DOUBLE},
    {"set_limit", CONTRIB_SET_LIMIT, 1, 1, DB_DOUBLE},
    {"unaccent", CONTRIB_UNACCENT, 1, 2, DB_TEXT},
    {"levenshtein", CONTRIB_LEVENSHTEIN, 2, 5, DB_INTEGER},
    {"levenshtein_less_equal", CONTRIB_LEVENSHTEIN_LE, 3, 6, DB_INTEGER},
    {"soundex", CONTRIB_SOUNDEX, 1, 1, DB_TEXT},
    {"difference", CONTRIB_DIFFERENCE, 2, 2, DB_INTEGER},
    {"metaphone", CONTRIB_METAPHONE, 2, 2, DB_TEXT}, {"dmetaphone", CONTRIB_DMETAPHONE, 1, 1, DB_TEXT},
    {"dmetaphone_alt", CONTRIB_DMETAPHONE_ALT, 1, 1, DB_TEXT},
    {"daitch_mokotoff", CONTRIB_DAITCH_MOKOTOFF, 1, 1, DB_ARRAY + DB_TEXT},
    {"digest", CONTRIB_DIGEST, 2, 2, DB_BINARY},
    {"hmac", CONTRIB_HMAC, 3, 3, DB_BINARY},
    {"gen_random_bytes", CONTRIB_RANDOM_BYTES, 1, 1, DB_BINARY},
    {"uuid_generate_v1", CONTRIB_UUID_V1, 0, 0, DB_TEXT},
    {"uuid_generate_v1mc", CONTRIB_UUID_V1MC, 0, 0, DB_TEXT},
    {"uuid_generate_v3", CONTRIB_UUID_V3, 2, 2, DB_TEXT},
    {"uuid_generate_v5", CONTRIB_UUID_V5, 2, 2, DB_TEXT},
    {"uuid_nil", CONTRIB_UUID_NIL, 0, 0, DB_TEXT},
    {"uuid_ns_dns", CONTRIB_UUID_NS_DNS, 0, 0, DB_TEXT},
    {"uuid_ns_url", CONTRIB_UUID_NS_URL, 0, 0, DB_TEXT},
    {"uuid_ns_oid", CONTRIB_UUID_NS_OID, 0, 0, DB_TEXT},
    {"uuid_ns_x500", CONTRIB_UUID_NS_X500, 0, 0, DB_TEXT},
    /* Network addresses (inet.c): inet('...') casts as ::inet does. */
    {"inet", CONTRIB_INET_IN, 1, 1, DB_TEXT}, {"cidr", CONTRIB_CIDR_IN, 1, 1, DB_TEXT},
    {"macaddr", CONTRIB_MACADDR_IN, 1, 1, DB_TEXT}, {"macaddr8", CONTRIB_MACADDR8_IN, 1, 1, DB_TEXT},
    {"host", CONTRIB_INET_HOST, 1, 1, DB_TEXT}, {"abbrev", CONTRIB_INET_ABBREV, 1, 1, DB_TEXT},
    /* An inet cast to text (db_check_program), its mask always; no name to call. */
    {" inet text", CONTRIB_INET_TEXT, 1, 1, DB_TEXT},
    {"masklen", CONTRIB_INET_MASKLEN, 1, 1, DB_INTEGER}, {"family", CONTRIB_INET_FAMILY, 1, 1, DB_INTEGER},
    {"network", CONTRIB_INET_NETWORK, 1, 1, DB_TEXT}, {"broadcast", CONTRIB_INET_BROADCAST, 1, 1, DB_TEXT},
    {"netmask", CONTRIB_INET_NETMASK, 1, 1, DB_TEXT}, {"hostmask", CONTRIB_INET_HOSTMASK, 1, 1, DB_TEXT},
    {"set_masklen", CONTRIB_INET_SET_MASKLEN, 2, 2, DB_TEXT},
    {"inet_same_family", CONTRIB_INET_SAME_FAMILY, 2, 2, DB_BOOLEAN},
    {"inet_merge", CONTRIB_INET_MERGE, 2, 2, DB_TEXT},
    {"network_sub", CONTRIB_INET_SUBNET, 2, 2, DB_BOOLEAN}, {"network_subeq", CONTRIB_INET_SUBNET_EQ, 2, 2, DB_BOOLEAN},
    {"network_sup", CONTRIB_INET_SUPERNET, 2, 2, DB_BOOLEAN},
    {"network_supeq", CONTRIB_INET_SUPERNET_EQ, 2, 2, DB_BOOLEAN},
    {"network_overlap", CONTRIB_INET_OVERLAP, 2, 2, DB_BOOLEAN},
    {"sha224", CONTRIB_SHA224, 1, 1, DB_BINARY}, {"sha384", CONTRIB_SHA384, 1, 1, DB_BINARY},
    {"sha512", CONTRIB_SHA512, 1, 1, DB_BINARY},
    {"crypt", CONTRIB_CRYPT, 2, 2, DB_TEXT}, {"gen_salt", CONTRIB_GEN_SALT, 1, 2, DB_TEXT},
    /* Ranges (range.c): the constructors, the functions, and the operators
     * db_check_program and the parser put in (no names to call). */
    {"int4range", CONTRIB_INT4RANGE, 2, 3, DB_TEXT}, {"int8range", CONTRIB_INT8RANGE, 2, 3, DB_TEXT},
    {"numrange", CONTRIB_NUMRANGE, 2, 3, DB_TEXT}, {"daterange", CONTRIB_DATERANGE, 2, 3, DB_TEXT},
    {"tsrange", CONTRIB_TSRANGE, 2, 3, DB_TEXT}, {"tstzrange", CONTRIB_TSTZRANGE, 2, 3, DB_TEXT},
    {"isempty", CONTRIB_RANGE_ISEMPTY, 1, 1, DB_BOOLEAN}, {"lower_inc", CONTRIB_RANGE_LOWER_INC, 1, 1, DB_BOOLEAN},
    {"upper_inc", CONTRIB_RANGE_UPPER_INC, 1, 1, DB_BOOLEAN},
    {"lower_inf", CONTRIB_RANGE_LOWER_INF, 1, 1, DB_BOOLEAN},
    {"upper_inf", CONTRIB_RANGE_UPPER_INF, 1, 1, DB_BOOLEAN}, {"range_merge", CONTRIB_RANGE_MERGE, 1, 2, DB_TEXT},
    {" range @>", CONTRIB_RANGE_CONTAINS, 2, 2, DB_BOOLEAN}, {" range <@", CONTRIB_RANGE_CONTAINED, 2, 2, DB_BOOLEAN},
    {" range @> element", CONTRIB_RANGE_CONTAINS_ELEM, 2, 2, DB_BOOLEAN},
    {" element <@ range", CONTRIB_ELEM_CONTAINED, 2, 2, DB_BOOLEAN},
    {" range &&", CONTRIB_RANGE_OVERLAPS, 2, 2, DB_BOOLEAN}, {" range <<", CONTRIB_RANGE_BEFORE, 2, 2, DB_BOOLEAN},
    {" range >>", CONTRIB_RANGE_AFTER, 2, 2, DB_BOOLEAN}, {" range &<", CONTRIB_RANGE_OVERLEFT, 2, 2, DB_BOOLEAN},
    {" range &>", CONTRIB_RANGE_OVERRIGHT, 2, 2, DB_BOOLEAN},
    {" range -|-", CONTRIB_RANGE_ADJACENT, 2, 2, DB_BOOLEAN}, {" range +", CONTRIB_RANGE_UNION, 2, 2, DB_TEXT},
    {" range *", CONTRIB_RANGE_INTERSECT, 2, 2, DB_TEXT}, {" range -", CONTRIB_RANGE_MINUS, 2, 2, DB_TEXT},
    {" range lower", CONTRIB_RANGE_LOWER, 1, 1, DB_TEXT}, {" range upper", CONTRIB_RANGE_UPPER, 1, 1, DB_TEXT},
    {"int4multirange", CONTRIB_INT4MULTIRANGE, 0, 64, DB_TEXT},
    {"int8multirange", CONTRIB_INT8MULTIRANGE, 0, 64, DB_TEXT},
    {"nummultirange", CONTRIB_NUMMULTIRANGE, 0, 64, DB_TEXT},
    {"datemultirange", CONTRIB_DATEMULTIRANGE, 0, 64, DB_TEXT},
    {"tsmultirange", CONTRIB_TSMULTIRANGE, 0, 64, DB_TEXT},
    {"tstzmultirange", CONTRIB_TSTZMULTIRANGE, 0, 64, DB_TEXT},
    {"multirange", CONTRIB_MULTIRANGE, 1, 1, DB_TEXT}, {" range_agg", CONTRIB_RANGE_AGG, 1, 1, DB_TEXT},
    {" range_intersect_agg", CONTRIB_RANGE_INTERSECT_AGG, 1, 1, DB_TEXT},
    {" multirange count", CONTRIB_MULTIRANGE_COUNT, 1, 1, DB_INTEGER},
    {" multirange at", CONTRIB_MULTIRANGE_AT, 2, 2, DB_TEXT}
};

#define FUNCTION_COUNT (sizeof(functions) / sizeof(functions[0]))

/* The modules' functions, then the built-in ones of builtins.c. */
int db_contrib_function(const char *name, size_t args)
{
    size_t i;
    for (i = 0; i < FUNCTION_COUNT; i++)
        if (!strcmp(functions[i].name, name) && args >= functions[i].lo && args <= functions[i].hi)
            return functions[i].code;
    return db_builtin_function(name, args);
}

int db_contrib_named(const char *name)
{
    size_t i;
    for (i = 0; i < FUNCTION_COUNT; i++)
        if (!strcmp(functions[i].name, name)) return 1;
    return db_builtin_named(name);
}

/* Those that give something new each time: never folded, never kept. */
int db_contrib_volatile(int code)
{
    if (code >= BUILTIN_FIRST) return db_builtin_volatile(code);
    return code == CONTRIB_RANDOM_BYTES || code == CONTRIB_UUID_V1 || code == CONTRIB_UUID_V1MC ||
           code == CONTRIB_SET_LIMIT || code == CONTRIB_SHOW_LIMIT || code == CONTRIB_TRGM_MATCH ||
           code == CONTRIB_GEN_SALT;
}

int db_contrib_small(int code, const db_value_t *args, size_t count)
{
    int pg;
    switch (code) {
    case CONTRIB_UUID_V1: case CONTRIB_UUID_V1MC: case CONTRIB_UUID_V3: case CONTRIB_UUID_V5: case CONTRIB_UUID_NIL:
    case CONTRIB_UUID_NS_DNS: case CONTRIB_UUID_NS_URL: case CONTRIB_UUID_NS_OID: case CONTRIB_UUID_NS_X500:
    case BUILTIN_UUIDV7: case BUILTIN_UUID_IN:
        pg = DB_PG_UUID;
        break;
    case CONTRIB_INET_IN: case CONTRIB_INET_BROADCAST: case CONTRIB_INET_NETMASK: case CONTRIB_INET_HOSTMASK:
        pg = DB_PG_INET;
        break;
    case CONTRIB_INET_SET_MASKLEN:
        /* set_masklen(cidr, n) is a cidr, of an inet an inet. */
        pg = count && args[0].zone == DB_SMALL_PG + DB_PG_CIDR ? DB_PG_CIDR : DB_PG_INET;
        break;
    case CONTRIB_CIDR_IN: case CONTRIB_INET_NETWORK: case CONTRIB_INET_MERGE: pg = DB_PG_CIDR; break;
    case CONTRIB_MACADDR_IN: pg = DB_PG_MACADDR; break;
    case CONTRIB_MACADDR8_IN: pg = DB_PG_MACADDR8; break;
    case CONTRIB_INT4RANGE: case CONTRIB_INT8RANGE: case CONTRIB_NUMRANGE: case CONTRIB_DATERANGE:
    case CONTRIB_TSRANGE: case CONTRIB_TSTZRANGE:
        pg = DB_PG_INT4RANGE + (code - CONTRIB_INT4RANGE);
        break;
    case CONTRIB_RANGE_UNION: case CONTRIB_RANGE_INTERSECT: case CONTRIB_RANGE_MINUS: case CONTRIB_RANGE_MERGE:
        /* Its operands' range, their multirange where one is; a merge is
         * a range. */
        {
            int first, second;
            first = count ? db_small_pg(args[0].zone) : 0;
            second = count > 1 ? db_small_pg(args[1].zone) : 0;
            pg = db_pg_ranged(first) ? first : second;
            if (!db_pg_ranged(pg)) return DB_SMALL_NO;
            pg = db_range_of(pg);
            if (code != CONTRIB_RANGE_MERGE && (db_pg_multirange(first) || db_pg_multirange(second)))
                pg = db_multirange_of(pg);
        }
        break;
    case CONTRIB_INT4MULTIRANGE: case CONTRIB_INT8MULTIRANGE: case CONTRIB_NUMMULTIRANGE:
    case CONTRIB_DATEMULTIRANGE: case CONTRIB_TSMULTIRANGE: case CONTRIB_TSTZMULTIRANGE:
        pg = DB_PG_INT4MULTIRANGE + (code - CONTRIB_INT4MULTIRANGE);
        break;
    case CONTRIB_MULTIRANGE: case CONTRIB_RANGE_AGG: case CONTRIB_RANGE_INTERSECT_AGG: case CONTRIB_MULTIRANGE_AT:
        /* Of its operand's (or its array's) range: a multirange, but the
         * n-th range and the intersection of ranges. */
        pg = count ? db_small_pg(args[0].zone) : 0;
        if (!db_pg_ranged(pg)) return DB_SMALL_NO;
        if (code == CONTRIB_MULTIRANGE_AT) pg = db_range_of(pg);
        else if (code != CONTRIB_RANGE_INTERSECT_AGG) pg = db_multirange_of(db_range_of(pg));
        break;
    default: return DB_SMALL_NO;
    }
    return DB_SMALL_PG + pg;
}

/* The result's type; arguments of other types fail (42883). */
db_status_t db_contrib_type(db_t *db, int code, const db_value_t *args, size_t count, size_t offset, int *out)
{
    size_t i;
    int type, text_like;
    if (code >= BUILTIN_FIRST) return db_builtin_type(db, code, args, count, offset, out);
    for (i = 0; i < FUNCTION_COUNT && functions[i].code != code; i++) continue;
    if (i == FUNCTION_COUNT) return db_fail(db, DB_ERROR, offset, "unknown contrib function");
    *out = functions[i].type;
    if (code >= CONTRIB_INT4RANGE && code <= CONTRIB_RANGE_LAST) {
        /* Ranges: their bounds' types, lower and upper a bound's; the
         * values themselves are checked as they are read. */
        if ((code == CONTRIB_RANGE_LOWER || code == CONTRIB_RANGE_UPPER) && count &&
            db_pg_ranged(db_small_pg(args[0].zone)))
            *out = db_range_subtype(db_range_of(db_small_pg(args[0].zone)));
        return DB_OK;
    }
    for (i = 0; i < count; i++) {
        type = (int)args[i].u.basic.integer;
        if (type == DB_NULL || type == DB_UNKNOWN) continue;
        text_like = type == DB_TEXT || ((code == CONTRIB_DIGEST || code == CONTRIB_HMAC) && i < 2 &&
                                        type == DB_BINARY) || (code >= CONTRIB_SHA224 && type == DB_BINARY);
        if (code == CONTRIB_SET_LIMIT || (code == CONTRIB_INET_SET_MASKLEN && i == 1)) text_like = db_is_numeric(type);
        else if ((code == CONTRIB_LEVENSHTEIN || code == CONTRIB_LEVENSHTEIN_LE) && i >= 2)
            text_like = type == DB_INTEGER;
        else if (code == CONTRIB_RANDOM_BYTES || (code == CONTRIB_GEN_SALT && i == 1))
            text_like = type == DB_INTEGER || type == DB_BIGINT;
        else if (code == CONTRIB_METAPHONE && i == 1) text_like = type == DB_INTEGER;
        if (!text_like)
            return db_fail_state(db, "42883", DB_TYPE, offset, "function does not exist for these argument types");
    }
    return DB_OK;
}

/* ---- trigrams (pg_trgm) ------------------------------------------------ */

typedef struct trgm { char c[3]; } trgm_t;

#define TRGM_LEFT 1
#define TRGM_RIGHT 2

/* PostgreSQL's legacy CRC-32: the reflected table run most significant
 * byte first, as compact_trigram folds a trigram of more than 3 bytes. */
static unsigned long legacy_crc(const unsigned char *data, size_t size)
{
    static unsigned long table[256];
    static int ready;
    unsigned long crc;
    size_t i;
    if (!ready) {
        unsigned long c;
        int k;
        for (i = 0; i < 256; i++) {
            c = (unsigned long)i;
            for (k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320UL ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
        ready = 1;
    }
    crc = 0xFFFFFFFFUL;
    for (i = 0; i < size; i++) crc = table[((crc >> 24) ^ data[i]) & 0xFF] ^ ((crc << 8) & 0xFFFFFFFFUL);
    return crc ^ 0xFFFFFFFFUL;
}

/* A word character: a letter or a digit. */
static int word_char(unsigned long c)
{
    int category;
    if (c < 0x80) return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
    category = db_unicode_category(c);
    return category <= 4 || category == 8;
}

typedef struct trigrams {
    trgm_t *list;
    unsigned char *bounds;         /* TRGM_LEFT, TRGM_RIGHT: a word's first and last (word similarity). */
    size_t count, capacity;
} trigrams_t;

static int trigram_add(db_t *db, trigrams_t *t, const char *bytes, size_t size, unsigned char bound)
{
    trgm_t g;
    if (t->count == t->capacity) {
        trgm_t *list;
        unsigned char *bounds;
        size_t capacity;
        capacity = t->capacity ? t->capacity * 2 : 32;
        list = (trgm_t *)db_alloc(db, capacity * sizeof(*list));
        bounds = (unsigned char *)db_alloc(db, capacity);
        if (!list || !bounds) {
            db_free(db, list);
            db_free(db, bounds);
            return 0;
        }
        if (t->count) {
            memcpy(list, t->list, t->count * sizeof(*list));
            memcpy(bounds, t->bounds, t->count);
        }
        db_free(db, t->list);
        db_free(db, t->bounds);
        t->list = list;
        t->bounds = bounds;
        t->capacity = capacity;
    }
    if (size == 3) memcpy(g.c, bytes, 3);
    else {
        unsigned long crc;
        crc = legacy_crc((const unsigned char *)bytes, size);
        g.c[0] = (char)(crc & 0xFF);
        g.c[1] = (char)((crc >> 8) & 0xFF);
        g.c[2] = (char)((crc >> 16) & 0xFF);
    }
    t->list[t->count] = g;
    t->bounds[t->count] = bound;
    t->count++;
    return 1;
}

static void trigrams_free(db_t *db, trigrams_t *t)
{
    db_free(db, t->list);
    db_free(db, t->bounds);
    memset(t, 0, sizeof(*t));
}

/* The trigrams of text, word by word, in order: each word lower-cased,
 * with two spaces before it and one after. */
static db_status_t make_trigrams(db_t *db, const db_text_t *text, trigrams_t *t)
{
    char *word;
    size_t *starts, at, size, chars, i, room;
    unsigned long c;
    memset(t, 0, sizeof(*t));
    room = 4 * text->size + 8;
    word = (char *)db_alloc(db, room);
    starts = (size_t *)db_alloc(db, (text->size + 4) * sizeof(size_t));
    if (!word || !starts) {
        db_free(db, word);
        db_free(db, starts);
        return db_alloc_error(db);
    }
    at = 0;
    while (at < text->size) {
        size_t before;
        before = at;
        c = db_utf8_next(text, &at);
        if (!word_char(c)) continue;
        /* A word: its characters, lower-cased, padded. */
        size = 0;
        chars = 0;
        starts[chars++] = size;
        word[size++] = ' ';
        starts[chars++] = size;
        word[size++] = ' ';
        at = before;
        while (at < text->size) {
            size_t mark;
            mark = at;
            c = db_utf8_next(text, &at);
            if (!word_char(c)) { at = mark; break; }
            starts[chars++] = size;
            size += db_utf8_put(db_unicode_lower(c), word + size);
        }
        starts[chars++] = size;
        word[size++] = ' ';
        starts[chars] = size;
        for (i = 0; i + 3 <= chars; i++) {
            unsigned char bound;
            bound = (unsigned char)((i == 0 ? TRGM_LEFT : 0) | (i + 3 == chars ? TRGM_RIGHT : 0));
            if (!trigram_add(db, t, word + starts[i], starts[i + 3] - starts[i], bound)) {
                db_free(db, word);
                db_free(db, starts);
                trigrams_free(db, t);
                return db_alloc_error(db);
            }
        }
    }
    db_free(db, word);
    db_free(db, starts);
    return DB_OK;
}

/* pg_trgm's order: its three bytes as (signed) chars. */
static int trgm_compare(const trgm_t *a, const trgm_t *b)
{
    int i;
    for (i = 0; i < 3; i++)
        if (a->c[i] != b->c[i]) return (signed char)a->c[i] < (signed char)b->c[i] ? -1 : 1;
    return 0;
}

static int trgm_order(const void *x, const void *y)
{
    return trgm_compare((const trgm_t *)x, (const trgm_t *)y);
}

/* Sorted and without repeats. */
static void unique_trigrams(trigrams_t *t)
{
    size_t i, n;
    if (!t->count) return;
    qsort(t->list, t->count, sizeof(trgm_t), trgm_order);
    for (i = 1, n = 1; i < t->count; i++)
        if (trgm_compare(&t->list[i], &t->list[n - 1])) t->list[n++] = t->list[i];
    t->count = n;
}

static double similarity(const trigrams_t *a, const trigrams_t *b)
{
    size_t i, j, common;
    int c;
    if (!a->count || !b->count) return 0.0;
    i = j = common = 0;
    while (i < a->count && j < b->count) {
        c = trgm_compare(&a->list[i], &b->list[j]);
        if (!c) { common++; i++; j++; }
        else if (c < 0) i++;
        else j++;
    }
    return (double)(float)((float)common / (float)(a->count + b->count - common));
}

typedef struct positional { trgm_t g; long index; } positional_t;

static int positional_order(const void *x, const void *y)
{
    const positional_t *a, *b;
    int c;
    a = (const positional_t *)x;
    b = (const positional_t *)y;
    c = trgm_compare(&a->g, &b->g);
    if (c) return c;
    return a->index < b->index ? -1 : a->index > b->index;
}

#define CALCSML(count, len1, len2) ((float)(count) / (float)((len1) + (len2) - (count)))

/* pg_trgm's calc_word_similarity: the greatest similarity between the
 * first text's trigrams and a run of the second's, the run's ends at
 * word ends when strict. */
static db_status_t word_similarity(db_t *db, const db_text_t *x, const db_text_t *y, int strict, double *out)
{
    trigrams_t a, b;
    positional_t *merged;
    long *indexes, *lastpos;
    unsigned char *found;
    size_t len, len1, len2, i, j, ulen1;
    long ulen2, count, upper, lower;
    float best, current;
    db_status_t status;
    *out = 0.0;
    status = make_trigrams(db, x, &a);
    if (status != DB_OK) return status;
    status = make_trigrams(db, y, &b);
    if (status != DB_OK) { trigrams_free(db, &a); return status; }
    len1 = a.count;
    len2 = b.count;
    len = len1 + len2;
    if (!len1 || !len2) {
        trigrams_free(db, &a);
        trigrams_free(db, &b);
        return DB_OK;
    }
    merged = (positional_t *)db_alloc(db, len * sizeof(*merged));
    indexes = (long *)db_alloc(db, len2 * sizeof(*indexes));
    lastpos = (long *)db_alloc(db, len * sizeof(*lastpos));
    found = (unsigned char *)db_alloc(db, len);
    if (!merged || !indexes || !lastpos || !found) {
        status = db_alloc_error(db);
        goto done;
    }
    for (i = 0; i < len1; i++) {
        merged[i].g = a.list[i];
        merged[i].index = -1;
    }
    for (i = 0; i < len2; i++) {
        merged[len1 + i].g = b.list[i];
        merged[len1 + i].index = (long)i;
    }
    qsort(merged, len, sizeof(*merged), positional_order);
    memset(found, 0, len);
    ulen1 = 0;
    j = 0;
    for (i = 0; i < len; i++) {
        if (i > 0 && trgm_compare(&merged[i - 1].g, &merged[i].g)) {
            if (found[j]) ulen1++;
            j++;
        }
        if (merged[i].index >= 0) indexes[merged[i].index] = (long)j;
        else found[j] = 1;
    }
    if (found[j]) ulen1++;
    /* iterate_word_similarity */
    for (i = 0; i < len; i++) lastpos[i] = -1;
    ulen2 = count = 0;
    upper = -1;
    lower = strict ? 0 : -1;
    best = 0.0f;
    for (i = 0; i < len2; i++) {
        long index;
        index = indexes[i];
        if (lower >= 0 || found[index]) {
            if (lastpos[index] < 0) {
                ulen2++;
                if (found[index]) count++;
            }
            lastpos[index] = (long)i;
        }
        if (strict ? (b.bounds[i] & TRGM_RIGHT) != 0 : found[index] != 0) {
            long prev_lower, tmp_ulen2, tmp_lower, tmp_count;
            upper = (long)i;
            if (lower == -1) {
                lower = (long)i;
                ulen2 = 1;
            }
            current = CALCSML(count, (long)ulen1, ulen2);
            tmp_count = count;
            tmp_ulen2 = ulen2;
            prev_lower = lower;
            for (tmp_lower = lower; tmp_lower <= upper; tmp_lower++) {
                long tmp_index;
                if (!strict || (b.bounds[tmp_lower] & TRGM_LEFT)) {
                    float tmp;
                    tmp = CALCSML(tmp_count, (long)ulen1, tmp_ulen2);
                    if (tmp > current) {
                        current = tmp;
                        ulen2 = tmp_ulen2;
                        lower = tmp_lower;
                        count = tmp_count;
                    }
                }
                tmp_index = indexes[tmp_lower];
                if (lastpos[tmp_index] == tmp_lower) {
                    tmp_ulen2--;
                    if (found[tmp_index]) tmp_count--;
                }
            }
            if (current > best) best = current;
            for (tmp_lower = prev_lower; tmp_lower < lower; tmp_lower++) {
                long tmp_index;
                tmp_index = indexes[tmp_lower];
                if (lastpos[tmp_index] == tmp_lower) lastpos[tmp_index] = -1;
            }
        }
    }
    *out = (double)best;
done:
    db_free(db, merged);
    db_free(db, indexes);
    db_free(db, lastpos);
    db_free(db, found);
    trigrams_free(db, &a);
    trigrams_free(db, &b);
    return status;
}

static db_status_t text_similarity(db_t *db, const db_text_t *x, const db_text_t *y, double *out)
{
    trigrams_t a, b;
    db_status_t status;
    status = make_trigrams(db, x, &a);
    if (status != DB_OK) return status;
    status = make_trigrams(db, y, &b);
    if (status != DB_OK) { trigrams_free(db, &a); return status; }
    unique_trigrams(&a);
    unique_trigrams(&b);
    *out = similarity(&a, &b);
    trigrams_free(db, &a);
    trigrams_free(db, &b);
    return DB_OK;
}

/* pg_trgm.similarity_threshold: SET's value, else 0.3. */
static double threshold(db_t *db)
{
    const char *value;
    double v;
    value = db_custom_get(db, "pg_trgm.similarity_threshold", 28);
    if (!value || sscanf(value, "%lf", &v) != 1 || v < 0.0 || v > 1.0) return 0.3;
    return v;
}

/* text % text: whether their similarity reaches the threshold. */
db_status_t db_trigram_match(db_t *db, const db_value_t *a, const db_value_t *b, db_value_t *out)
{
    double v;
    db_status_t status;
    db_value_clear(out);
    if (a->type != DB_TEXT || b->type != DB_TEXT) return DB_OK;
    status = text_similarity(db, &a->u.basic.text, &b->u.basic.text, &v);
    if (status != DB_OK) return status;
    out->type = DB_BOOLEAN;
    out->u.basic.integer = (float)v >= (float)threshold(db);
    return DB_OK;
}

/* text <-> text: one less their similarity. */
db_status_t db_trigram_distance(db_t *db, const db_value_t *a, const db_value_t *b, db_value_t *out)
{
    double v;
    db_status_t status;
    db_value_clear(out);
    if (a->type != DB_TEXT || b->type != DB_TEXT) return DB_OK;
    status = text_similarity(db, &a->u.basic.text, &b->u.basic.text, &v);
    if (status != DB_OK) return status;
    return db_double_value(db, (double)(1.0f - (float)v), 0, out);
}

/* Whether text reads as a vector ([...] or {...}), for <->. */
int db_trigram_text(const db_value_t *v)
{
    size_t i;
    if (v->type != DB_TEXT) return 0;
    for (i = 0; i < v->u.basic.text.size && (v->u.basic.text.data[i] == ' ' || v->u.basic.text.data[i] == '\t'); i++)
        continue;
    return i == v->u.basic.text.size || (v->u.basic.text.data[i] != '[' && v->u.basic.text.data[i] != '{');
}

/* show_trgm: the trigrams, sorted; one of other characters as 0x and its
 * three bytes in hex. */
static db_status_t show_trgm(db_stmt_t *s, const db_text_t *text, db_value_t *out)
{
    trigrams_t t;
    db_value_t *elements;
    char *texts;
    size_t i;
    db_status_t status;
    status = make_trigrams(s->db, text, &t);
    if (status != DB_OK) return status;
    unique_trigrams(&t);
    elements = (db_value_t *)db_alloc(s->db, (t.count + 1) * sizeof(*elements));
    texts = (char *)db_alloc(s->db, (t.count + 1) * 12);
    if (!elements || !texts) status = db_alloc_error(s->db);
    for (i = 0; status == DB_OK && i < t.count; i++) {
        const unsigned char *g;
        char *p;
        int printable, k;
        g = (const unsigned char *)t.list[i].c;
        p = texts + i * 12;
        printable = 1;
        for (k = 0; k < 3; k++)
            if (!(g[k] == ' ' || (g[k] < 0x80 && ((g[k] >= 'a' && g[k] <= 'z') || (g[k] >= 'A' && g[k] <= 'Z') ||
                                                   (g[k] >= '0' && g[k] <= '9'))))) printable = 0;
        if (printable) {
            memcpy(p, g, 3);
            p[3] = '\0';
        } else sprintf(p, "0x%06lx", ((unsigned long)g[0] << 16) | ((unsigned long)g[1] << 8) | g[2]);
        memset(&elements[i], 0, sizeof(elements[i]));
        elements[i].type = DB_TEXT;
        elements[i].u.basic.text.data = p;
        elements[i].u.basic.text.size = strlen(p);
    }
    if (status == DB_OK) status = db_collection_pack(s->db, s, DB_ARRAY + DB_TEXT, elements, t.count, out);
    db_free(s->db, elements);
    db_free(s->db, texts);
    trigrams_free(s->db, &t);
    return status;
}

/* ---- fuzzystrmatch -------------------------------------------------------- */

#define MAX_LEVENSHTEIN 255

/* The text's code points into out, at most room of them: how many
 * characters it has, counted on past room. */
static long code_points(const db_text_t *text, unsigned long *out, long room)
{
    const unsigned char *p;
    unsigned long c;
    size_t at;
    long n;
    p = (const unsigned char *)text->data;
    for (at = 0, n = 0; at < text->size; n++) {
        if (p[at] < 0x80) c = p[at++];
        else c = db_utf8_next(text, &at);
        if (n < room) out[n] = c;
    }
    return n;
}

/* What making the rest of both as long costs from a cell net columns
 * right of where they would be (insertions), or left (deletions). */
static long residual(long net, long ins, long del)
{
    return net > 0 ? net * ins : -net * del;
}

/* The distance from s to t, the matrix filled a row (a character of t)
 * at a time. With a limit of 0 or more only the band of columns whose
 * cells can still end within it is filled: a limit no path meets gives
 * the limit and one, one every path meets fills it all, else the band
 * narrows row by row, its closing giving the limit and one, and a
 * distance past the limit from the band stays what it is. */
static long edit_distance(const unsigned long *s, long m, const unsigned long *t, long n, long ins, long del,
                          long sub, long limit)
{
    long rows[2][MAX_LEVENSHTEIN + 1], *prev, *curr, *swap;
    long i, j, start, stop;
    prev = rows[0];
    curr = rows[1];
    start = 0;
    stop = m + 1;
    if (limit >= 0) {
        long grow, fewest, most, first;
        grow = n - m;
        fewest = residual(grow, ins, del);
        if (fewest > limit) return limit + 1;
        if (ins + del < sub) sub = ins + del;
        most = fewest + sub * (m < n ? m : n);
        if (limit >= most) limit = -1;
        else if (ins + del > 0) {
            first = (grow < 0 ? -grow : 0) + (limit - fewest) / (ins + del) + 1;
            stop = first < m + 1 ? first : m + 1;
        }
    }
    for (i = start; i < stop; i++) prev[i] = i * del;
    for (j = 1; j <= n; j++) {
        if (stop < m + 1) prev[stop++] = limit + 1;
        if (start == 0) {
            curr[0] = j * ins;
            i = 1;
        } else i = start;
        for (; i < stop; i++) {
            long a, b, c;
            a = prev[i] + ins;
            b = curr[i - 1] + del;
            c = prev[i - 1] + (s[i - 1] == t[j - 1] ? 0 : sub);
            curr[i] = a < b ? (a < c ? a : c) : (b < c ? b : c);
        }
        swap = prev;
        prev = curr;
        curr = swap;
        if (limit >= 0) {
            long even;
            even = j - (n - m);        /* the column where the rest of both are as long */
            while (stop > 0 && prev[stop - 1] + residual(stop - 1 - even, ins, del) > limit) stop--;
            while (start < stop && prev[start] + residual(start - even, ins, del) > limit) {
                prev[start] = curr[start] = limit + 1;
                start++;
            }
            if (start >= stop) return limit + 1;
        }
    }
    return prev[m];
}

/* levenshtein(s, t [, ins, del, sub]) and levenshtein_less_equal(...,
 * limit) as fuzzystrmatch gives them: an empty string's distance whole,
 * else at most 255 characters each (22023); outside integer range 22003. */
static db_status_t levenshtein(db_t *db, const db_value_t *args, size_t count, int bounded, size_t offset,
                               db_value_t *out)
{
    unsigned long s[MAX_LEVENSHTEIN], t[MAX_LEVENSHTEIN];
    long ins, del, sub, limit, m, n, result;
    ins = del = sub = 1;
    limit = -1;
    if (count >= 5) {
        ins = (long)db_to_double(&args[2]);
        del = (long)db_to_double(&args[3]);
        sub = (long)db_to_double(&args[4]);
    }
    if (bounded) limit = (long)db_to_double(&args[count - 1]);
    m = code_points(&args[0].u.basic.text, s, MAX_LEVENSHTEIN);
    n = code_points(&args[1].u.basic.text, t, MAX_LEVENSHTEIN);
    if (!m) result = n * ins;
    else if (!n) result = m * del;
    else if (m > MAX_LEVENSHTEIN || n > MAX_LEVENSHTEIN)
        return db_fail_state(db, "22023", DB_RANGE, offset,
                             "levenshtein argument exceeds maximum length of 255 characters");
    else result = edit_distance(s, m, t, n, ins, del, sub, limit);
    if (result < -2147483647L - 1 || result > 2147483647L)
        return db_fail_state(db, "22003", DB_RANGE, offset, "levenshtein distance out of range");
    out->type = DB_INTEGER;
    out->u.basic.integer = result;
    return DB_OK;
}

/* ---- pgcrypto ------------------------------------------------------------- */

/* SHA-224: SHA-256 from its own start, its first 28 bytes. */
static void sha224(const unsigned char *data, size_t size, unsigned char out[28])
{
    static const unsigned long start[8] = {
        0xc1059ed8UL, 0x367cd507UL, 0x3070dd17UL, 0xf70e5939UL, 0xffc00b31UL, 0x68581511UL, 0x64f98fa7UL,
        0xbefa4fa4UL
    };
    unsigned long h[8];
    unsigned char block[64];
    size_t i, rest;
    memcpy(h, start, sizeof(h));
    for (i = 0; i + 64 <= size; i += 64) db_sha256_compress(h, data + i);
    rest = size - i;
    memset(block, 0, sizeof(block));
    if (rest) memcpy(block, data + i, rest);
    block[rest] = 0x80;
    if (rest >= 56) {
        db_sha256_compress(h, block);
        memset(block, 0, sizeof(block));
    }
    for (i = 0; i < 4; i++) {
        block[63 - i] = (unsigned char)((((unsigned long)size << 3) & 0xFFFFFFFFUL) >> (8 * i));
        block[59 - i] = (unsigned char)(((unsigned long)size >> 29) >> (8 * i));
    }
    db_sha256_compress(h, block);
    for (i = 0; i < 28; i++) out[i] = (unsigned char)(h[i / 4] >> (24 - 8 * (i % 4)));
}

typedef struct digest_kind { const char *name; size_t size, block; } digest_kind_t;

static const digest_kind_t digests[] = {
    {"md5", 16, 64}, {"sha1", 20, 64}, {"sha224", 28, 64}, {"sha256", 32, 64}, {"sha384", 48, 128},
    {"sha512", 64, 128}
};

static const digest_kind_t *digest_named(const db_text_t *name)
{
    char lower[16];
    size_t i;
    if (name->size >= sizeof(lower)) return NULL;
    for (i = 0; i < name->size; i++) {
        lower[i] = name->data[i];
        if (lower[i] >= 'A' && lower[i] <= 'Z') lower[i] = (char)(lower[i] + 32);
    }
    lower[i] = '\0';
    for (i = 0; i < sizeof(digests) / sizeof(digests[0]); i++)
        if (!strcmp(digests[i].name, lower)) return &digests[i];
    return NULL;
}

static void digest_run(const digest_kind_t *k, const unsigned char *data, size_t size, unsigned char *out)
{
    if (!strcmp(k->name, "md5")) db_md5_digest(data, size, out);
    else if (!strcmp(k->name, "sha1")) db_sha1_digest(data, size, out);
    else if (!strcmp(k->name, "sha224")) sha224(data, size, out);
    else if (!strcmp(k->name, "sha256")) db_sha256_digest(data, size, out);
    else db_sha512_digest(data, size, out, k->size);
}

static db_status_t binary_result(db_stmt_t *s, const unsigned char *data, size_t size, db_value_t *out)
{
    char *dst;
    dst = (char *)db_text_alloc(s, size + 1);
    if (!dst) return db_alloc_error(s->db);
    if (size) memcpy(dst, data, size);
    dst[size] = '\0';
    out->type = DB_BINARY;
    out->u.basic.text.data = dst;
    out->u.basic.text.size = size;
    return DB_OK;
}

/* HMAC (RFC 2104) of the digest. */
static db_status_t hmac(db_stmt_t *s, const digest_kind_t *k, const db_text_t *data, const db_text_t *key,
                        db_value_t *out)
{
    unsigned char pad[128], inner[64], sum[64], *buffer;
    size_t i, size;
    memset(pad, 0, sizeof(pad));
    if (key->size > k->block) digest_run(k, (const unsigned char *)key->data, key->size, pad);
    else if (key->size) memcpy(pad, key->data, key->size);
    size = k->block + (data->size > k->size ? data->size : k->size);
    buffer = (unsigned char *)db_alloc(s->db, size);
    if (!buffer) return db_alloc_error(s->db);
    for (i = 0; i < k->block; i++) buffer[i] = (unsigned char)(pad[i] ^ 0x36);
    if (data->size) memcpy(buffer + k->block, data->data, data->size);
    digest_run(k, buffer, k->block + data->size, inner);
    for (i = 0; i < k->block; i++) buffer[i] = (unsigned char)(pad[i] ^ 0x5c);
    memcpy(buffer + k->block, inner, k->size);
    digest_run(k, buffer, k->block + k->size, sum);
    db_free(s->db, buffer);
    return binary_result(s, sum, k->size, out);
}

/* ---- uuid-ossp ------------------------------------------------------------ */

static void uuid_text(const unsigned char b[16], char out[37])
{
    static const char hex[] = "0123456789abcdef";
    size_t i, n;
    for (i = n = 0; i < 16; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10) out[n++] = '-';
        out[n++] = hex[b[i] >> 4];
        out[n++] = hex[b[i] & 15];
    }
    out[n] = '\0';
}

static int hex_digit(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* A UUID's 16 bytes from its text (hyphens anywhere between pairs, braces
 * around, as PostgreSQL's uuid input takes them). */
static int uuid_bytes(const db_text_t *text, unsigned char out[16])
{
    size_t at, n, end;
    int hi, lo;
    at = 0;
    end = text->size;
    if (end >= 2 && text->data[0] == '{' && text->data[end - 1] == '}') {
        at = 1;
        end--;
    }
    for (n = 0; n < 16; n++) {
        if (n && at < end && text->data[at] == '-' && (n % 2 == 0)) at++;
        if (at + 2 > end) return 0;
        hi = hex_digit((unsigned char)text->data[at]);
        lo = hex_digit((unsigned char)text->data[at + 1]);
        if (hi < 0 || lo < 0) return 0;
        out[n] = (unsigned char)(hi * 16 + lo);
        at += 2;
    }
    return at == end;
}

static db_status_t uuid_result(db_stmt_t *s, const unsigned char b[16], db_value_t *out)
{
    char *dst;
    dst = (char *)db_text_alloc(s, 37);
    if (!dst) return db_alloc_error(s->db);
    uuid_text(b, dst);
    out->type = DB_TEXT;
    out->u.basic.text.data = dst;
    out->u.basic.text.size = 36;
    return DB_OK;
}

/* Version 1: 100 ns ticks since 1582-10-15, a random clock sequence and
 * a random node with the multicast bit, as RFC 4122 asks of a node that
 * names no network card (v1mc's in PostgreSQL; here v1's too). The ticks
 * are counted exactly, in doubles below 2^53. */
db_status_t db_uuid_v1_format(db_t *db, char out[37])
{
    unsigned char b[16];
    db_temporal_t now;
    double seconds, s_hi, s_lo, a, a_hi, a_lo, c, high, low;
    unsigned long time_low, time_mid, time_high, r;
    size_t i;
    if (db_read_clock(db, &now) != DB_OK) return db->error.code;
    /* Days from 1582-10-15 (the ordinal 577735) and the day's seconds. */
    seconds = ((double)now.day - 577735.0) * 86400.0 + (double)now.second;
    s_hi = (double)(long)(seconds / 65536.0);
    s_lo = seconds - s_hi * 65536.0;
    a = s_hi * 10000000.0;
    a_hi = (double)(long)(a / 65536.0);
    a_lo = a - a_hi * 65536.0;
    c = a_lo * 65536.0 + s_lo * 10000000.0 + (double)now.microsecond * 10.0;
    high = a_hi + (double)(long)(c / 4294967296.0);
    low = c - (double)(long)(c / 4294967296.0) * 4294967296.0;
    time_low = (unsigned long)low;
    time_mid = (unsigned long)((long)high & 0xFFFFL);
    time_high = (unsigned long)(((long)high >> 16) & 0x0FFFL);
    for (i = 0; i < 4; i++) b[i] = (unsigned char)(time_low >> (24 - 8 * i));
    b[4] = (unsigned char)(time_mid >> 8);
    b[5] = (unsigned char)time_mid;
    b[6] = (unsigned char)(0x10 | (time_high >> 8));
    b[7] = (unsigned char)time_high;
    r = db_random32(db);
    b[8] = (unsigned char)(0x80 | ((r >> 8) & 0x3F));
    b[9] = (unsigned char)r;
    r = db_random32(db);
    for (i = 10; i < 14; i++) b[i] = (unsigned char)(r >> (8 * (i - 10)));
    r = db_random32(db);
    b[14] = (unsigned char)r;
    b[15] = (unsigned char)(r >> 8);
    b[10] |= 0x01;
    uuid_text(b, out);
    return DB_OK;
}

db_status_t db_uuid_v1_value(db_stmt_t *s, db_value_t *out)
{
    char *dst;
    db_status_t status;
    db_value_clear(out);
    dst = (char *)db_text_alloc(s, 37);
    if (!dst) return db_alloc_error(s->db);
    status = db_uuid_v1_format(s->db, dst);
    if (status != DB_OK) return status;
    out->type = DB_TEXT;
    out->u.basic.text.data = dst;
    out->u.basic.text.size = 36;
    return DB_OK;
}

/* Versions 3 and 5: the digest (MD5, SHA-1) of the namespace's bytes and
 * the name. */
static db_status_t uuid_named(db_stmt_t *s, int version, const db_text_t *space, const db_text_t *name,
                              db_value_t *out)
{
    unsigned char ns[16], sum[20], *buffer;
    if (!uuid_bytes(space, ns))
        return db_fail_state(s->db, "22P02", DB_TYPE, 0, "invalid input syntax for type uuid");
    buffer = (unsigned char *)db_alloc(s->db, 16 + name->size + 1);
    if (!buffer) return db_alloc_error(s->db);
    memcpy(buffer, ns, 16);
    if (name->size) memcpy(buffer + 16, name->data, name->size);
    if (version == 3) db_md5_digest(buffer, 16 + name->size, sum);
    else db_sha1_digest(buffer, 16 + name->size, sum);
    db_free(s->db, buffer);
    sum[6] = (unsigned char)((version << 4) | (sum[6] & 0x0F));
    sum[8] = (unsigned char)(0x80 | (sum[8] & 0x3F));
    return uuid_result(s, sum, out);
}

static db_status_t text_result(db_stmt_t *s, const char *text, db_value_t *out)
{
    size_t n;
    char *dst;
    n = strlen(text);
    dst = (char *)db_text_alloc(s, n + 1);
    if (!dst) return db_alloc_error(s->db);
    memcpy(dst, text, n + 1);
    out->type = DB_TEXT;
    out->u.basic.text.data = dst;
    out->u.basic.text.size = n;
    return DB_OK;
}

/* ---- calls ---------------------------------------------------------------- */

db_status_t db_contrib_call(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    db_t *db;
    double v;
    int code;
    size_t i;
    db_status_t status;
    db = s->db;
    code = (int)ins->value.u.basic.integer;
    if (code >= BUILTIN_FIRST) return db_builtin_call(s, ins, args, out);
    db_value_clear(out);
    if (code == CONTRIB_SET_LIMIT) {
        /* set_limit(x): SET pg_trgm.similarity_threshold = x, x again. */
        char text[40];
        if (args[0].type == DB_NULL) return DB_OK;
        v = db_to_double(&args[0]);
        if (v < 0.0 || v > 1.0)
            return db_fail_state(db, "22023", DB_RANGE, ins->offset,
                                 "invalid value for parameter \"pg_trgm.similarity_threshold\"");
        sprintf(text, "%.6g", v);
        status = db_custom_set(db, "pg_trgm.similarity_threshold", 28, text, strlen(text), 0);
        if (status != DB_OK) return status;
        return db_double_value(db, (double)(float)v, ins->offset, out);
    }
    if (code == CONTRIB_SHOW_LIMIT) return db_double_value(db, (double)(float)threshold(db), ins->offset, out);
    if (code == CONTRIB_UUID_V1 || code == CONTRIB_UUID_V1MC) return db_uuid_v1_value(s, out);
    if (code >= CONTRIB_UUID_NIL && code <= CONTRIB_UUID_NS_X500) {
        static const char *const fixed[] = {
            "00000000-0000-0000-0000-000000000000", "6ba7b810-9dad-11d1-80b4-00c04fd430c8",
            "6ba7b811-9dad-11d1-80b4-00c04fd430c8", "6ba7b812-9dad-11d1-80b4-00c04fd430c8",
            "6ba7b814-9dad-11d1-80b4-00c04fd430c8"
        };
        return text_result(s, fixed[code - CONTRIB_UUID_NIL], out);
    }
    if (code >= CONTRIB_INT4RANGE && code <= CONTRIB_RANGE_LAST) return db_range_function(s, code, ins, args, out);
    /* The rest are strict: NULL for a NULL argument. */
    for (i = 0; i < ins->index; i++) if (args[i].type == DB_NULL) return DB_OK;
    if (code >= CONTRIB_INET_IN && code <= CONTRIB_MACADDR8_IN)
        return db_inet_cast(s, DB_INET_INET + (code - CONTRIB_INET_IN), &args[0], ins->offset, out);
    if (code >= CONTRIB_INET_SUBNET && code <= CONTRIB_INET_OVERLAP)
        return db_inet_compare_op(db, DB_INET_SUBNET + (code - CONTRIB_INET_SUBNET), &args[0], &args[1], ins->offset,
                                  out);
    if (code >= CONTRIB_INET_HOST && code <= CONTRIB_INET_MERGE)
        return db_inet_function(s, DB_INET_HOST + (code - CONTRIB_INET_HOST), args, ins->offset, out);
    switch (code) {
    case CONTRIB_SIMILARITY: case CONTRIB_TRGM_DISTANCE:
        status = text_similarity(db, &args[0].u.basic.text, &args[1].u.basic.text, &v);
        if (status != DB_OK) return status;
        if (code == CONTRIB_TRGM_DISTANCE) v = (double)(1.0f - (float)v);
        return db_double_value(db, v, ins->offset, out);
    case CONTRIB_TRGM_MATCH: return db_trigram_match(db, &args[0], &args[1], out);
    case CONTRIB_WORD_SIMILARITY: case CONTRIB_STRICT_WORD_SIMILARITY:
        status = word_similarity(db, &args[0].u.basic.text, &args[1].u.basic.text,
                                 code == CONTRIB_STRICT_WORD_SIMILARITY, &v);
        if (status != DB_OK) return status;
        return db_double_value(db, v, ins->offset, out);
    case CONTRIB_SHOW_TRGM: return show_trgm(s, &args[0].u.basic.text, out);
    case CONTRIB_UNACCENT: {
        db_text_t result;
        const db_value_t *text;
        text = &args[ins->index - 1];
        if (ins->index == 2 && !(args[0].u.basic.text.size == 8 && !memcmp(args[0].u.basic.text.data, "unaccent", 8)) &&
            !(args[0].u.basic.text.size == 15 && !memcmp(args[0].u.basic.text.data, "public.unaccent", 15)))
            return db_fail_state(db, "42704", DB_NOT_FOUND, ins->offset, "text search dictionary does not exist");
        status = db_unaccent_text(s, &text->u.basic.text, &result);
        if (status != DB_OK) return status;
        out->type = DB_TEXT;
        out->u.basic.text = result;
        return DB_OK;
    }
    case CONTRIB_LEVENSHTEIN: case CONTRIB_LEVENSHTEIN_LE:
        if ((code == CONTRIB_LEVENSHTEIN && ins->index != 2 && ins->index != 5) ||
            (code == CONTRIB_LEVENSHTEIN_LE && ins->index != 3 && ins->index != 6))
            return db_fail_state(db, "42883", DB_TYPE, ins->offset, "function does not exist for these arguments");
        return levenshtein(db, args, ins->index, code == CONTRIB_LEVENSHTEIN_LE, ins->offset, out);
    case CONTRIB_SOUNDEX: {
        char code4[5];
        db_soundex(&args[0].u.basic.text, code4);
        return text_result(s, code4, out);
    }
    case CONTRIB_DIFFERENCE: {
        /* The places where the codes agree, the empty code's too. */
        char a[5], b[5];
        int same;
        db_soundex(&args[0].u.basic.text, a);
        db_soundex(&args[1].u.basic.text, b);
        for (i = 0, same = 0; i < 4; i++) same += a[i] == b[i];
        out->type = DB_INTEGER;
        out->u.basic.integer = same;
        return DB_OK;
    }
    case CONTRIB_METAPHONE: {
        char phonemes[256];
        status = db_metaphone(db, &args[0].u.basic.text, db_to_double(&args[1]), ins->offset, phonemes);
        if (status != DB_OK) return status;
        return text_result(s, phonemes, out);
    }
    case CONTRIB_DMETAPHONE: case CONTRIB_DMETAPHONE_ALT: {
        char primary[5], alternate[5];
        db_double_metaphone(&args[0].u.basic.text, primary, alternate);
        return text_result(s, code == CONTRIB_DMETAPHONE ? primary : alternate, out);
    }
    case CONTRIB_DAITCH_MOKOTOFF: return db_daitch_mokotoff(s, &args[0].u.basic.text, out);
    case CONTRIB_DIGEST: case CONTRIB_HMAC: {
        const digest_kind_t *k;
        unsigned char sum[64];
        k = digest_named(&args[ins->index - 1].u.basic.text);
        if (!k) {
            char message[120];
            sprintf(message, "Cannot use \"%.*s\": No such hash algorithm",
                    (int)(args[ins->index - 1].u.basic.text.size <= 60 ? args[ins->index - 1].u.basic.text.size : 60),
                    args[ins->index - 1].u.basic.text.data);
            return db_fail_state(db, "22023", DB_RANGE, ins->offset, message);
        }
        if (code == CONTRIB_HMAC) return hmac(s, k, &args[0].u.basic.text, &args[1].u.basic.text, out);
        digest_run(k, (const unsigned char *)args[0].u.basic.text.data, args[0].u.basic.text.size, sum);
        return binary_result(s, sum, k->size, out);
    }
    case CONTRIB_RANDOM_BYTES: {
        unsigned char bytes[1024];
        long n;
        unsigned long r;
        n = (long)db_to_double(&args[0]);
        if (n < 1 || n > 1024)
            return db_fail_state(db, "22023", DB_RANGE, ins->offset, "Length not in range");
        for (i = 0, r = 0; i < (size_t)n; i++) {
            if (i % 4 == 0) r = db_random32(db);
            bytes[i] = (unsigned char)(r >> (8 * (i % 4)));
        }
        return binary_result(s, bytes, (size_t)n, out);
    }
    case CONTRIB_SHA224: case CONTRIB_SHA384: case CONTRIB_SHA512: {
        db_text_t name;
        unsigned char sum[64];
        const digest_kind_t *k;
        name.data = code == CONTRIB_SHA224 ? "sha224" : code == CONTRIB_SHA384 ? "sha384" : "sha512";
        name.size = 6;
        k = digest_named(&name);
        digest_run(k, (const unsigned char *)args[0].u.basic.text.data, args[0].u.basic.text.size, sum);
        return binary_result(s, sum, k->size, out);
    }
    case CONTRIB_CRYPT: return db_crypt(s, &args[0].u.basic.text, &args[1].u.basic.text, out);
    case CONTRIB_GEN_SALT: {
        long rounds;
        rounds = 0;
        if (ins->index == 2 && !db_value_long(&args[1], &rounds)) rounds = -1;
        return db_gen_salt(s, &args[0].u.basic.text, ins->index == 2, rounds, out);
    }
    case CONTRIB_UUID_V3: case CONTRIB_UUID_V5:
        return uuid_named(s, code == CONTRIB_UUID_V3 ? 3 : 5, &args[0].u.basic.text, &args[1].u.basic.text, out);
    default: return db_fail(db, DB_ERROR, ins->offset, "unknown contrib function");
    }
}
